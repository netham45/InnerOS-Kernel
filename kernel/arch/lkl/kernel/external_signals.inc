/*
 * external_tasks.c: stuck/census snapshots, signal queueing and delivery, mm release, halt.
 * Part of external_tasks.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

/*
 * Patch 0330: report external tasks that are ptraced, stopped or hold a
 * pending signal while not runnable (or have been off a core for at least
 * @min_off_ms), so an unkillable / never-stopping tracee can be named from the
 * periodic dump.
 */
/* Patch 0335: exit / signal / group state of a stuck task or its siblings. */
#ifdef CONFIG_LKL_SMP
static void lkl_snapshot_comm(char *comm, const struct task_struct *task)
{
	unsigned int i;

	for (i = 0; i < TASK_COMM_LEN - 1; i++)
		comm[i] = READ_ONCE(task->comm[i]);
	comm[i] = '\0';
}
#endif

static void lkl_external_stuck_fill_task(struct lkl_external_stuck_task *e,
					 struct task_struct *t, s32 sibling_of)
{
	struct signal_struct *sig = t->signal;
#ifdef CONFIG_LKL_SMP
	struct mm_struct *mm;
#else
	struct mm_struct *mm = READ_ONCE(t->mm);
#endif

	e->task_flags = READ_ONCE(t->flags);
	e->exit_state = READ_ONCE(t->exit_state);
	e->signal_flags = sig ? READ_ONCE(sig->flags) : 0;
	e->nr_threads = sig ? READ_ONCE(sig->nr_threads) : 0;
	e->live = sig ? atomic_read(&sig->live) : 0;
#ifdef CONFIG_LKL_SMP
	e->mm_users = -1;
	if (spin_trylock(&t->alloc_lock)) {
		mm = READ_ONCE(t->mm);
		e->mm_users = mm ? atomic_read(&mm->mm_users) : -1;
		task_unlock(t);
	}
	e->sig_pending = READ_ONCE(t->pending.signal.sig[0]);
	e->sig_shared_pending = sig ? READ_ONCE(sig->shared_pending.signal.sig[0]) : 0;
	e->sig_blocked = READ_ONCE(t->blocked.sig[0]);
	e->host_tid = (u64)READ_ONCE(task_thread_info(t)->tid);
#else
	e->mm_users = mm ? atomic_read(&mm->mm_users) : -1;
	e->sig_pending = t->pending.signal.sig[0];
	e->sig_shared_pending = sig ? sig->shared_pending.signal.sig[0] : 0;
	e->sig_blocked = t->blocked.sig[0];
	e->host_tid = (u64)task_thread_info(t)->tid;
#endif
	e->sibling_of = sibling_of;
	e->exit_stage = READ_ONCE(t->thread.exit_stage);
	for (unsigned int i = 0; i < 3; i++) {
		unsigned long pc = READ_ONCE(t->thread.sleep_pc[i]);

		e->sleep_pc[i] = pc ? pc - (unsigned long)&lkl_cpu_get : 0;
	}
}

int lkl_external_stuck_snapshot(struct lkl_external_stuck *out,
				unsigned int min_off_ms)
{
	struct lkl_external_task *handle;
	bool locked;
	unsigned int guard = 0;

	if (!out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	/* A token lets this host use Linux RCU, but does not freeze other CPUs. */
	if (!lkl_cpu_ready() || READ_ONCE(system_state) < SYSTEM_SCHEDULING ||
	    !lkl_cpu_try_get_nowait())
		return -EAGAIN;
	locked = true;
#else
	/*
	 * Never wait for the lease: this exists to report a wedged system.  If
	 * it is busy walk the task list without it (the holder cannot change
	 * the list while it is stuck; a racing change can only make the
	 * snapshot stale, see lkl_cpu_lease_peek()).
	 */
	locked = lkl_cpu_try_get_nowait();
#endif
	memset(out, 0, sizeof(*out));
	out->version = 1;
#ifdef CONFIG_LKL_SMP
	out->lockfree = 1;	/* the registry and task links are RCU snapshots */
#else
	out->lockfree = !locked;
#endif
	out->sleep_base = (u64)(unsigned long)&lkl_cpu_get;
#ifdef CONFIG_LKL_SMP
	external_registry_read_lock();
	for_each_external_handle(handle) {
		struct task_struct *t = handle->task;

		struct lkl_external_stuck_task *e;
		u32 state;
		bool pending, traced;
		u64 off_ms = 0, off_start;
		struct task_struct *parent;

		if (++guard > 65536 || READ_ONCE(handle->magic) != LKL_EXT_MAGIC)
			break;

		if (!t || READ_ONCE(t->exit_state))
			continue;
		out->scanned++;
		state = READ_ONCE(t->__state);
		if (!state)
			continue;
		pending = test_tsk_thread_flag(t, TIF_SIGPENDING);
		traced = READ_ONCE(t->ptrace) || (READ_ONCE(t->jobctl) & (JOBCTL_STOP_PENDING |
			JOBCTL_TRAP_MASK | JOBCTL_STOPPED | JOBCTL_TRACED));
		if (!traced && !pending)
			continue;
		off_start = READ_ONCE(t->thread.acct_off_start);
		if (off_start) {
			u64 now = lkl_cpu_acct_tsc();

			if (now > off_start)
				off_ms = lkl_tsc_cycles_to_ns(now - off_start) / 1000000;
		}
		if (!READ_ONCE(t->ptrace) && off_ms < min_off_ms)
			continue;
		if (out->count >= LKL_EXTERNAL_STUCK_MAX)
			continue;
		e = &out->tasks[out->count++];
		e->pid = task_pid_vnr(t);
		e->tgid = task_tgid_vnr(t);
		parent = rcu_dereference_raw(t->parent);
		e->tracer = READ_ONCE(t->ptrace) && parent ? task_pid_vnr(parent) : 0;
		e->state = state;
		e->jobctl = READ_ONCE(t->jobctl);
		e->ptrace = READ_ONCE(t->ptrace);
		e->thread_flags = (u32)READ_ONCE(task_thread_info(t)->flags);
		e->handle_state = READ_ONCE(handle->state);
		e->flags = (READ_ONCE(t->thread.ext_user_active) ? 1 : 0) |
			(READ_ONCE(handle->notifier) ? 2 : 0) |
			(READ_ONCE(handle->exec_detach_pending) ? 4 : 0) |
			(READ_ONCE(handle->wait_cancel_pending) ? 8 : 0) |
			(READ_ONCE(handle->syscall_active) ? 16 : 0) | (pending ? 32 : 0) |
			(READ_ONCE(t->thread.ext_user_is_syscall) ? 64 : 0) |
			(fatal_signal_pending(t) ? 128 : 0);
		e->syscall_number = READ_ONCE(handle->syscall_number);
		e->off_ms = off_ms;
		{
			u64 now = lkl_cpu_acct_tsc();
			u64 enter = READ_ONCE(handle->acct_stamps.enter_tsc);
			u64 rel = READ_ONCE(handle->acct_stamps.released_tsc);
			u64 note = READ_ONCE(handle->notify_tsc);

			e->enter_ms_ago = enter && now > enter ?
				lkl_tsc_cycles_to_ns(now - enter) / 1000000 : 0;
			e->release_ms_ago = rel && now > rel ?
				lkl_tsc_cycles_to_ns(now - rel) / 1000000 : 0;
			e->notify_ms_ago = note && now > note ?
				lkl_tsc_cycles_to_ns(now - note) / 1000000 : 0;
			e->notify_count = READ_ONCE(handle->notify_count);
			e->notify_missing = READ_ONCE(handle->notify_missing);
			/* The runner re-entered after the last kick. */
			e->notify_acked = note && enter >= note;
		}
		lkl_snapshot_comm(e->comm, t);
#else
	list_for_each_entry(handle, &external_tasks, list) {
		struct task_struct *t = handle->task;

		if (++guard > 65536 || handle->magic != LKL_EXT_MAGIC)
			break;
		struct lkl_external_stuck_task *e;
		u32 state;
		bool pending, traced;
		u64 off_ms = 0;

		if (!t || READ_ONCE(t->exit_state))
			continue;
		out->scanned++;
		state = READ_ONCE(t->__state);
		if (!state)
			continue;
		pending = test_tsk_thread_flag(t, TIF_SIGPENDING);
		traced = t->ptrace || (t->jobctl & (JOBCTL_STOP_PENDING |
			JOBCTL_TRAP_MASK | JOBCTL_STOPPED | JOBCTL_TRACED));
		if (!traced && !pending)
			continue;
		if (t->thread.acct_off_start) {
			u64 now = lkl_cpu_acct_tsc();

			if (now > t->thread.acct_off_start)
				off_ms = lkl_tsc_cycles_to_ns(
					now - t->thread.acct_off_start) / 1000000;
		}
		if (!t->ptrace && off_ms < min_off_ms)
			continue;
		if (out->count >= LKL_EXTERNAL_STUCK_MAX)
			continue;
		e = &out->tasks[out->count++];
		e->pid = task_pid_vnr(t);
		e->tgid = task_tgid_vnr(t);
		e->tracer = t->ptrace && t->parent ? task_pid_vnr(t->parent) : 0;
		e->state = state;
		e->jobctl = t->jobctl;
		e->ptrace = t->ptrace;
		e->thread_flags = (u32)task_thread_info(t)->flags;
		e->handle_state = handle->state;
		e->flags = (t->thread.ext_user_active ? 1 : 0) |
			(READ_ONCE(handle->notifier) ? 2 : 0) |
			(handle->exec_detach_pending ? 4 : 0) |
			(handle->wait_cancel_pending ? 8 : 0) |
			(handle->syscall_active ? 16 : 0) | (pending ? 32 : 0) |
			(t->thread.ext_user_is_syscall ? 64 : 0) |
			(fatal_signal_pending(t) ? 128 : 0);
		e->syscall_number = handle->syscall_number;
		e->off_ms = off_ms;
		{
			u64 now = lkl_cpu_acct_tsc();
			u64 enter = handle->acct_stamps.enter_tsc;
			u64 rel = handle->acct_stamps.released_tsc;
			u64 note = handle->notify_tsc;

			e->enter_ms_ago = enter && now > enter ?
				lkl_tsc_cycles_to_ns(now - enter) / 1000000 : 0;
			e->release_ms_ago = rel && now > rel ?
				lkl_tsc_cycles_to_ns(now - rel) / 1000000 : 0;
			e->notify_ms_ago = note && now > note ?
				lkl_tsc_cycles_to_ns(now - note) / 1000000 : 0;
			e->notify_count = handle->notify_count;
			e->notify_missing = handle->notify_missing;
			/* The runner re-entered after the last kick. */
			e->notify_acked = note && enter >= note;
		}
		memcpy(e->comm, t->comm, sizeof(e->comm));
#endif
		lkl_external_stuck_fill_task(e, t, 0);
		/* Every other thread of its group, exited ones included: a
		 * stuck exit is usually waiting for a sibling. */
		if (t->signal) {
			struct task_struct *sibling;
			unsigned int seen = 0;

			rcu_read_lock();
			list_for_each_entry_rcu(sibling, &t->signal->thread_head,
						thread_node) {
				struct lkl_external_stuck_task *s;

				if (++seen > 32 || out->count >= LKL_EXTERNAL_STUCK_MAX)
					break;
				if (sibling == t)
					continue;
				s = &out->tasks[out->count++];
				s->pid = task_pid_vnr(sibling);
				s->tgid = e->tgid;
				s->state = READ_ONCE(sibling->__state);
				s->flags = 0;
#ifdef CONFIG_LKL_SMP
				lkl_snapshot_comm(s->comm, sibling);
#else
				memcpy(s->comm, sibling->comm, sizeof(s->comm));
#endif
				lkl_external_stuck_fill_task(s, sibling, e->pid);
			}
			rcu_read_unlock();
		}
	}
#ifdef CONFIG_LKL_SMP
	external_registry_read_unlock();
#endif
	if (locked)
		lkl_cpu_put();
	return 0;
}

#ifdef CONFIG_LKL_SMP
/* Per task: how long it has been blocked (not runnable) in its current schedule(), and the owner / waiters of its mm's projection_lock (the lock the
 * v15.4 stalls were blocked on: the holder is invisible without this). */
#else
/* Per task: how long it has been blocked (not runnable) in its current schedule(), and the owner / waiters of its mm's projection_lock (the lock the
 * v15.4 stalls were blocked on: the holder is invisible without this).  Lease held by the caller. */
#endif
static void lkl_census_blocked_and_lock(struct lkl_external_guest_task *entry, struct task_struct *task)
{
#ifdef CONFIG_LKL_SMP
	struct mm_struct *mm;
#else
	struct mm_struct *mm = READ_ONCE(task->mm);
#endif

#ifdef LKL_SLEEP_DIAG
	{
		u64 since = READ_ONCE(task->thread.sleep_tsc);

		if (READ_ONCE(task->__state) != TASK_RUNNING && since) {
			u64 ms = lkl_tsc_cycles_to_ns(lkl_cpu_acct_tsc() - since) / 1000000;

			entry->blocked_since_ms = ms > 0xffffffffULL ? 0xffffffffU : (u32)ms;
		}
	}
#endif
#ifdef CONFIG_LKL_SMP
	if (!spin_trylock(&task->alloc_lock))
		return;
	mm = READ_ONCE(task->mm);
#endif
	if (mm)
		(void)lkl_ext_user_mm_projection_lock_info(mm, &entry->lock_owner_pid, &entry->lock_owner_state, &entry->lock_waiters, &entry->mm_id);
#ifdef CONFIG_LKL_SMP
	task_unlock(task);
#endif
}

int lkl_external_guest_census_snapshot(struct lkl_external_guest_census *out)
{
	struct lkl_external_task *handle;
	unsigned int guard = 0, pass;

	if (!out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	/*
	 * Callable while the core is still BOOTING (a boot that never finishes, e.g. an attach deadlock, is when the lock owner is wanted).  What is
	 * undefined before RUNNING: the lease itself (cpu.lock is created by lkl_cpu_init(); try_get on a NULL host mutex faults) and the scheduler
	 * (lkl_cpu_put() may run thread_sched_jb(), which needs the runqueues of sched_init()).  Both are gated here: before them there are no Linux
	 * tasks to report. On SMP the token supplies RCU context only; the
	 * registry and process/thread lists are independently RCU protected.
	 */
#else
	/*
	 * Callable while the core is still BOOTING (a boot that never finishes, e.g. an attach deadlock, is when the lock owner is wanted).  What is
	 * undefined before RUNNING: the lease itself (cpu.lock is created by lkl_cpu_init(); try_get on a NULL host mutex faults) and the scheduler
	 * (lkl_cpu_put() may run thread_sched_jb(), which needs the runqueues of sched_init()).  Both are gated here: before them there are no Linux
	 * tasks to report, and the caller gets an empty census (valid = 0).  From then on Linux code runs only under the lease, which this function
	 * holds for the whole walk, so the task lists are as consistent against the booting kernel as against a running one.
	 */
#endif
	if (!lkl_cpu_ready() || READ_ONCE(system_state) < SYSTEM_SCHEDULING)
		return -ENXIO;
#ifdef CONFIG_LKL_SMP
	/* Never wait for a token to report a stuck boot or guest. */
#else
	/* The owner never blocks on another Linux CPU holder while reporting.
	 * Unlike the emergency stuck snapshot, task-list reads must not be racy. */
#endif
	if (!lkl_cpu_try_get_nowait())
		return -EAGAIN;
	memset(out, 0, sizeof(*out));
	out->version = 2;
	out->valid = LKL_CENSUS_V_LOCKINFO;
#ifdef LKL_SLEEP_DIAG
	out->valid |= LKL_CENSUS_V_BLOCKED | LKL_CENSUS_V_FRAMES12;
#endif
	out->sleep_base = (u64)(unsigned long)&lkl_cpu_get;
	rcu_read_lock();
	/* Two passes: the tasks that are not plainly asleep first, so a snapshot smaller than the task list (a Chrome has 300+
	 * threads) never cuts the stuck ones off. */
	for (pass = 0; pass < 2; ++pass) {
	guard = 0;
#ifdef CONFIG_LKL_SMP
	for_each_external_handle(handle) {
#else
	list_for_each_entry(handle, &external_tasks, list) {
#endif
		bool interesting;
		struct lkl_external_guest_task *entry;
		struct task_struct *task = handle->task;
		struct signal_struct *signal;
		unsigned int i;

#ifdef CONFIG_LKL_SMP
		if (++guard > 65536 || READ_ONCE(handle->magic) != LKL_EXT_MAGIC)
#else
		if (++guard > 65536 || handle->magic != LKL_EXT_MAGIC)
#endif
			break;
		if (!task)
			continue;
#ifdef CONFIG_LKL_SMP
		signal = READ_ONCE(task->signal);
		interesting = READ_ONCE(task->__state) != TASK_INTERRUPTIBLE ||
			READ_ONCE(task->pending.signal.sig[0]) != 0 ||
			(signal && READ_ONCE(signal->shared_pending.signal.sig[0]) != 0) ||
			READ_ONCE(handle->notify_missing) != 0 || READ_ONCE(handle->syscall_active) ||
#else
		interesting = READ_ONCE(task->__state) != TASK_INTERRUPTIBLE ||
			task->pending.signal.sig[0] != 0 ||
			(READ_ONCE(task->signal) && task->signal->shared_pending.signal.sig[0] != 0) ||
			handle->notify_missing != 0 || handle->syscall_active ||
#endif
			READ_ONCE(task->exit_state) != 0;
		if ((pass == 0) != interesting)
			continue;
		if (pass == 0)
			out->scanned++;
		if (out->count >= LKL_EXTERNAL_GUEST_CENSUS_MAX) {
			out->overflow++;
			continue;
		}
		entry = &out->tasks[out->count++];
		entry->pid = task_pid_nr(task);
		entry->tgid = task_tgid_nr(task);
		entry->ppid = task_ppid_nr(task);
#ifdef CONFIG_LKL_SMP
		entry->syscall_number = READ_ONCE(handle->syscall_number);
#else
		entry->syscall_number = handle->syscall_number;
#endif
		entry->state = READ_ONCE(task->__state);
		entry->exit_state = READ_ONCE(task->exit_state);
#ifdef CONFIG_LKL_SMP
		entry->handle_state = READ_ONCE(handle->state);
		entry->flags = (READ_ONCE(handle->syscall_active) ? 4 : 0) |
			(READ_ONCE(task->thread.ext_user_active) ? 8 : 0);
		entry->notify_count = READ_ONCE(handle->notify_count);
		entry->notify_missing = READ_ONCE(handle->notify_missing);
		entry->pending_signals = READ_ONCE(task->pending.signal.sig[0]);
		entry->shared_signals = signal ?
			READ_ONCE(signal->shared_pending.signal.sig[0]) : 0;
		lkl_snapshot_comm(entry->comm, task);
#else
		entry->handle_state = handle->state;
		entry->flags = 			(handle->syscall_active ? 4 : 0) |
			(task->thread.ext_user_active ? 8 : 0);
		entry->notify_count = handle->notify_count;
		entry->notify_missing = handle->notify_missing;
		entry->pending_signals = task->pending.signal.sig[0];
		signal = READ_ONCE(task->signal);
		entry->shared_signals = signal ?
			signal->shared_pending.signal.sig[0] : 0;
		memcpy(entry->comm, task->comm, sizeof(entry->comm));
#endif
		for (i = 0; i < ARRAY_SIZE(entry->sleep_pc); ++i) {
			unsigned long pc = i < LKL_SLEEP_PC_N ? READ_ONCE(task->thread.sleep_pc[i]) : 0;

			entry->sleep_pc[i] = pc ?
				(s64)pc - (s64)(unsigned long)&lkl_cpu_get : 0;
		}
		lkl_census_blocked_and_lock(entry, task);
	}
	}
	/* Kernel threads (jbd2, kworkers, writeback: not external tasks) that are not idle-asleep: a guest user task blocked in a
	 * mutex or a journal wait is waiting for one of these (native Chrome stall: tasks in __mutex_lock/wait_transaction_locked,
	 * the holder invisible). Flag bit 16 marks the entry. */
	{
		struct task_struct *g, *t;

		for_each_process_thread(g, t) {
			struct lkl_external_guest_task *entry;
			unsigned int i;
			unsigned int state = READ_ONCE(t->__state);

#ifdef CONFIG_LKL_SMP
			if (!(READ_ONCE(t->flags) & PF_KTHREAD) || t == current)
#else
			if (!(t->flags & PF_KTHREAD) || t == current)
#endif
				continue;
			if ((state & ~TASK_NOLOAD & ~TASK_NEW) == TASK_INTERRUPTIBLE || (state & TASK_IDLE) == TASK_IDLE)
				continue;	/* plainly idle */
			out->scanned++;
			if (out->count >= LKL_EXTERNAL_GUEST_CENSUS_MAX) {
				out->overflow++;
				continue;
			}
			entry = &out->tasks[out->count++];
			entry->pid = task_pid_nr(t);
			entry->tgid = task_tgid_nr(t);
			entry->ppid = 0;
			entry->syscall_number = -1;
			entry->state = state;
			entry->exit_state = READ_ONCE(t->exit_state);
			entry->flags = 16;
#ifdef CONFIG_LKL_SMP
			lkl_snapshot_comm(entry->comm, t);
#else
			memcpy(entry->comm, t->comm, sizeof(entry->comm));
#endif
			for (i = 0; i < ARRAY_SIZE(entry->sleep_pc); ++i) {
				unsigned long pc = i < LKL_SLEEP_PC_N ? READ_ONCE(t->thread.sleep_pc[i]) : 0;

				entry->sleep_pc[i] = pc ? (s64)pc - (s64)(unsigned long)&lkl_cpu_get : 0;
			}
			lkl_census_blocked_and_lock(entry, t);
		}
	}
	rcu_read_unlock();
	lkl_cpu_put();
	return 0;
}

#if defined(LKL_PF) && LKL_PF
/*
 * The host PF printer calls this after sealing a window, not on the
 * sampled thread. Read the guest's VMA and root rather than the native
 * shadow map, which has no Linux file names. All references are scoped
 * to this lookup. A contended/retired address space is left unresolved.
 */
int lkl_pf_resolve_user_pc(u32 tid, unsigned long pc, char *buf,
			  unsigned int len, u64 out[3]);
int lkl_pf_resolve_user_pc(u32 tid, unsigned long pc, char *buf,
			  unsigned int len, u64 out[3])
{
	struct task_struct *task;
	struct mm_struct *mm = NULL;
	struct path root = { };
	struct vm_area_struct *vma;
	const char *name;
	int ret = -ESRCH;

	if (!lkl_cpu_ready() || READ_ONCE(system_state) < SYSTEM_SCHEDULING ||
	    !lkl_cpu_try_get_nowait())
		return -EAGAIN;
	rcu_read_lock();
	task = find_task_by_pid_ns(tid, &init_pid_ns);
	if (task && spin_trylock(&task->alloc_lock)) {
		mm = task->mm;
		if (mm)
			mmget(mm);
		if (mm && task->fs)
			get_fs_root(task->fs, &root);
		task_unlock(task);
	}
	rcu_read_unlock();
	if (!mm)
		goto put_cpu;
	ret = -EAGAIN;
	if (!mmap_read_trylock(mm))
		goto put_mm;
	vma = vma_lookup(mm, pc);
	if (!vma) {
		ret = -ENOENT;
		goto unlock_mm;
	}
	out[0] = vma->vm_start;
	out[1] = vma->vm_end;
	out[2] = (u64)vma->vm_pgoff << PAGE_SHIFT;
	if (vma->vm_file) {
		name = root.mnt ? __d_path(&vma->vm_file->f_path, &root, buf, len) : NULL;
		if (!name || IS_ERR(name))
			name = file_path(vma->vm_file, buf, len);
	} else {
		name = vma->vm_ops && vma->vm_ops->name ? vma->vm_ops->name(vma) : NULL;
		if (!name)
			name = "[anon]";
	}
	if (IS_ERR(name)) {
		buf[0] = '\0';
	} else {
		size_t n = strnlen(name, len - 1);

		memmove(buf, name, n);
		buf[n] = '\0';
	}
	ret = 0;
unlock_mm:
	mmap_read_unlock(mm);
put_mm:
	if (root.mnt)
		path_put(&root);
	mmput_async(mm);
put_cpu:
	lkl_cpu_put();
	return ret;
}
#endif

void lkl_external_signal_wake(struct task_struct *task)
{
	struct lkl_external_task *handle;
	lkl_external_signal_notifier notifier;
	void *opaque;
#ifdef CONFIG_LKL_SMP
	unsigned long flags;

	if (!READ_ONCE(external_mode))
		return;
	external_registry_lock_irqsave(flags);
#else

	if (!external_mode)
		return;
#endif
	list_for_each_entry(handle, &external_tasks, list) {
		if (handle->task != task)
			continue;
		notifier = READ_ONCE(handle->notifier);
		opaque = handle->notifier_opaque;
		handle->notify_tsc = lkl_cpu_acct_tsc();
		/* The execing task set group_exec_task before zap_other_threads.
		 * Refresh for every notifier so unrelated future signals cannot
		 * reuse this sibling's old exec stamp. */
		WRITE_ONCE(handle->mn_exec_signal_tsc,
			   READ_ONCE(task->signal->group_exec_task) &&
			   READ_ONCE(task->signal->group_exec_task) != task ?
			   handle->notify_tsc : 0);
		if (notifier) {
			handle->notify_count++;
			notifier(opaque);
		} else {
			handle->notify_missing++;
		}
#ifdef CONFIG_LKL_SMP
		break;
	}
	external_registry_unlock_irqrestore(flags);
#else
		return;
	}
#endif
}

/* Called only from the synchronous signal notifier on its own task handle.
 * No lease acquisition: the callback is already running in Linux. */
u64 lkl_external_task_mn_exec_signal_tsc(struct lkl_external_task *handle)
{
	return handle ? READ_ONCE(handle->mn_exec_signal_tsc) : 0;
}

#ifdef CONFIG_LKL_SMP
static int external_queue_signal_locked(struct task_struct *task,
#else
static int external_queue_signal_locked(struct lkl_external_task *handle,
#endif
					const struct lkl_external_siginfo *external)
{
	kernel_siginfo_t info;

	if (external->signo <= 0 || external->signo > _NSIG)
		return -EINVAL;
	clear_siginfo(&info);
	info.si_signo = external->signo;
	info.si_errno = external->error;
	info.si_code = external->code;
	if (external->signo == SIGCHLD) {
		info.si_pid = external->pid;
		info.si_uid = external->uid;
		info.si_status = external->status;
	} else if (sig_kernel_coredump(external->signo) ||
		   external->signo == SIGBUS || external->signo == SIGTRAP) {
		info.si_addr = (void __user *)(unsigned long)external->address;
	} else {
		info.si_pid = external->pid;
		info.si_uid = external->uid;
		info.si_int = external->value;
	}
#ifdef CONFIG_LKL_SMP
	return do_send_sig_info(external->signo, &info, task,
#else
	return do_send_sig_info(external->signo, &info, handle->task,
#endif
				PIDTYPE_TGID);
}

#ifdef CONFIG_LKL_SMP
static int external_task_queue_signal(struct lkl_external_task *handle, u64 generation,
				      const struct lkl_external_siginfo *external)
{
	int ret;
	struct task_struct *task;

	if (!handle || !external)
		return -EINVAL;
	if (external->signo <= 0 || external->signo > _NSIG)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	task = external_snapshot_task_gen(handle, generation);
	if (!task) {
		lkl_cpu_put();
		return -ESRCH;
	}
	ret = external_queue_signal_locked(task, external);
	external_snapshot_task_put(task);
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_queue_signal(struct lkl_external_task *handle,
				   const struct lkl_external_siginfo *external)
{
	return external_task_queue_signal(handle, 0, external);
}

int lkl_external_task_queue_signal_checked(struct lkl_external_task *handle, u64 generation,
					  const struct lkl_external_siginfo *external)
{
	return generation ? external_task_queue_signal(handle, generation, external) : -ESRCH;
}
#else
int lkl_external_task_queue_signal(struct lkl_external_task *handle,
				   const struct lkl_external_siginfo *external)
{
	int ret;

	if (!handle || !external)
		return -EINVAL;
	if (external->signo <= 0 || external->signo > _NSIG)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	/* also called by the core's kill thread (lkl-sig) for an endpoint whose task may have been released meanwhile (handle_registered_cpu_held) */
	if (!handle_registered_cpu_held(handle) || validate_handle(handle)) {
		lkl_cpu_put();
		return -ESRCH;
	}
	ret = external_queue_signal_locked(handle, external);
	lkl_cpu_put();
	return ret;
}
#endif

static bool external_fault_signal(int sig)
{
	switch (sig) {
	case SIGILL:
	case SIGTRAP:
	case SIGBUS:
	case SIGFPE:
	case SIGSEGV:
		return true;
	default:
		return false;
	}
}

int lkl_external_task_force_fault(struct lkl_external_task *handle, int sig,
				  int code, u64 address)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	if (!external_fault_signal(sig) || code <= 0)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	ret = force_sig_fault_to_task(sig, code,
				      (void __user *)(unsigned long)address,
				      handle->task);
out:
	lkl_cpu_put();
	return ret;
}

static void external_stack_to_linux(stack_t *linux_stack,
				    const struct lkl_external_sigaltstack *external)
{
	memset(linux_stack, 0, sizeof(*linux_stack));
	linux_stack->ss_sp =
		(void __user *)(unsigned long)external->stack_pointer;
	linux_stack->ss_flags = external->flags;
	linux_stack->ss_size = external->size;
}

static void linux_stack_to_external(struct lkl_external_sigaltstack *external,
				    const stack_t *linux_stack)
{
	memset(external, 0, sizeof(*external));
	external->stack_pointer = (unsigned long)linux_stack->ss_sp;
	external->flags = linux_stack->ss_flags;
	external->size = linux_stack->ss_size;
}

int lkl_external_task_sigaltstack(
	struct lkl_external_task *handle,
	const struct lkl_external_sigaltstack *new_external, u64 stack_pointer,
	struct lkl_external_sigaltstack *old_external)
{
	stack_t new_stack, old_stack;
	int ret = validate_handle(handle);

	BUILD_BUG_ON(sizeof(struct lkl_external_sigaltstack) != 24);
	BUILD_BUG_ON(sizeof(stack_t) != 24);
	BUILD_BUG_ON(offsetof(stack_t, ss_flags) != 8);
	BUILD_BUG_ON(offsetof(stack_t, ss_size) != 16);
	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	if (new_external)
		external_stack_to_linux(&new_stack, new_external);
	ret = do_sigaltstack(new_external ? &new_stack : NULL,
			     old_external ? &old_stack : NULL,
			     (unsigned long)stack_pointer, MINSIGSTKSZ);
	if (!ret && old_external)
		linux_stack_to_external(old_external, &old_stack);
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_signal_enter(struct lkl_external_task *handle)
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
	switch_to_host_task(handle->task);
	if (current->sas_ss_flags & SS_AUTODISARM)
		sas_ss_reset(current);
	ret = 0;
out:
	lkl_cpu_put();
	return ret;
}

static int default_action(int sig)
{
	if (sig_kernel_ignore(sig))
		return sig == SIGCONT ? LKL_EXT_SIGNAL_DEFAULT_CONTINUE :
			LKL_EXT_SIGNAL_DEFAULT_IGNORE;
	if (sig_kernel_stop(sig))
		return LKL_EXT_SIGNAL_DEFAULT_STOP;
	if (sig_kernel_coredump(sig))
		return LKL_EXT_SIGNAL_DEFAULT_CORE;
	return LKL_EXT_SIGNAL_DEFAULT_TERMINATE;
}

int lkl_external_task_select_signal(struct lkl_external_task *handle,
				    struct lkl_external_signal *external)
{
	struct k_sigaction *action;
	kernel_siginfo_t info;
	siginfo_t user_info;
	enum pid_type type;
	bool group_stop = false;
	int sig, ret = validate_handle(handle);

	if (ret || !external)
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	lkl_external_signal_notify_cld();
	memset(external, 0, sizeof(*external));
	external->size = sizeof(*external);
	BUILD_BUG_ON(sizeof(user_info) != LKL_EXT_SIGINFO_SIZE);
	BUILD_BUG_ON(sizeof(*external) != 224);
	BUILD_BUG_ON(offsetof(siginfo_t, si_signo) != 0);
	BUILD_BUG_ON(offsetof(siginfo_t, si_errno) != 4);
	BUILD_BUG_ON(offsetof(siginfo_t, si_code) != 8);
	BUILD_BUG_ON(offsetof(siginfo_t, si_addr) != 16);

	spin_lock_irq(&current->sighand->siglock);
	if (handle->signal_stopped &&
	    !(current->signal->flags & SIGNAL_STOP_STOPPED)) {
		handle->signal_stopped = false;
		external->signo = SIGCONT;
		external->action = LKL_EXT_SIGNAL_DEFAULT_CONTINUE;
		ret = 1;
		goto selected;
	}
	for (;;) {
		sig = dequeue_signal(&current->blocked, &info, &type);
		if (!sig) {
			ret = 0;
			break;
		}
		action = &current->sighand->action[sig - 1];
		if (action->sa.sa_handler == SIG_IGN)
			continue;

		external->signo = sig;
		external->handler = (unsigned long)action->sa.sa_handler;
		external->restorer = (unsigned long)action->sa.sa_restorer;
		external->flags = action->sa.sa_flags;
		external->action_mask = action->sa.sa_mask.sig[0];
		external->blocked_before = sigmask_to_save()->sig[0];
		external->info.signo = info.si_signo;
		external->info.error = info.si_errno;
		external->info.code = info.si_code;
		external->info.pid = info.si_pid;
		external->info.uid = info.si_uid;
		external->info.status = info.si_status;
		external->info.value = info.si_int;
		external->info.address = (unsigned long)info.si_addr;
		copy_siginfo_to_external(&user_info, &info);
		memcpy(external->linux_siginfo, &user_info, sizeof(user_info));

		if (action->sa.sa_handler == SIG_DFL) {
			external->action = default_action(sig);
			group_stop =
				external->action == LKL_EXT_SIGNAL_DEFAULT_STOP;
		} else {
			external->action = LKL_EXT_SIGNAL_HANDLER;
			/* The original mask is now in the external signal frame and
			 * rt_sigreturn will restore it.  Match signal_delivered(). */
			clear_restore_sigmask();
			if (action->sa.sa_flags & SA_RESETHAND)
				action->sa.sa_handler = SIG_DFL;
			sigorsets(&current->blocked, &current->blocked,
				  &action->sa.sa_mask);
			if (!(action->sa.sa_flags & SA_NODEFER))
				sigaddset(&current->blocked, sig);
			sigdelsetmask(&current->blocked,
				      sigmask(SIGKILL) | sigmask(SIGSTOP));
			recalc_sigpending();
		}
		ret = 1;
		break;
	}
selected:
	spin_unlock_irq(&current->sighand->siglock);
	if (group_stop) {
		ret = lkl_external_signal_group_stop(sig);
		if (ret)
			goto out;
		ret = 1;
		handle->signal_stopped = true;
	}
	if (!ret)
		restore_saved_sigmask();
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_signal_complete(
	struct lkl_external_task *handle, u64 restored_mask,
	const struct lkl_external_sigaltstack *restored_external,
	u64 stack_pointer)
{
	stack_t restored_stack;
	int ret = validate_handle(handle);

	if (ret || !restored_external)
		return ret ? ret : -EINVAL;
	external_stack_to_linux(&restored_stack, restored_external);
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	spin_lock_irq(&current->sighand->siglock);
	current->blocked.sig[0] = restored_mask;
	sigdelsetmask(&current->blocked, sigmask(SIGKILL) | sigmask(SIGSTOP));
	recalc_sigpending();
	spin_unlock_irq(&current->sighand->siglock);
	(void)do_sigaltstack(&restored_stack, NULL,
			     (unsigned long)stack_pointer, MINSIGSTKSZ);
	ret = 0;
out:
	lkl_cpu_put();
	return ret;
}

static int external_release_mm_cpu_held(struct lkl_external_task *handle)
{
#ifndef CONFIG_LKL_SMP
	struct lkl_external_task *cursor;
#endif
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = require_bound(handle);
	if (ret)
		return ret;
	if (handle->state != LKL_EXT_INIT &&
	    handle->state != LKL_EXT_HALTING)
		return -EINVAL;
	/*
	 * The sole-handle check below makes every remaining mapping and file
	 * reference belong to this task's mm.  exit_mmap() must release those
	 * records; requiring empty registries here would make PID 1's mapped
	 * executable prevent its own mm release.
	 */
#ifdef CONFIG_LKL_SMP
	if (!external_only_handle(handle))
		return -EBUSY;
#else
	list_for_each_entry(cursor, &external_tasks, list) {
		if (cursor != handle)
			return -EBUSY;
	}
#endif
	switch_to_host_task(handle->task);
	if (handle->task->mm) {
		handle->task->thread.ext_user_task = handle;
		handle->task->thread.ext_user_active = true;
		lkl_external_exit_mm();
		handle->task->thread.ext_user_active = false;
		handle->task->thread.ext_user_task = NULL;
	}
	/*
	 * exit_mmap() may make mapped files' final fput() task work pending.
	 * These direct entry points do not pass through run_syscall(), so drain
	 * it before the caller destroys the projection or unmounts the image.
	 */
	task_work_run();
	flush_delayed_fput();
	return 0;
}

int lkl_external_task_release_mm(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = external_release_mm_cpu_held(handle);
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_prepare_halt_cpu_held(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_task_binding *binding;
	struct file *exe;
	unsigned long flags;
#else
	struct lkl_external_task *cursor;
	struct lkl_task_binding *binding;
#endif
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	{
		ret = require_bound(handle);
		if (ret)
			goto out;
	}
	if (handle->state != LKL_EXT_INIT) {
		ret = -EINVAL;
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	exe = external_swap_executable(handle, NULL);
	if (exe) {
		if (current != handle->task)
			switch_to_host_task(handle->task);
		allow_write_access(exe);
		external_file_put(exe);
	}
	if (!xa_empty(&external_file_refs) || !xa_empty(&external_mappings) ||
	    external_mapping_notifiers_present()) {
		ret = -EBUSY;
		goto out;
	}
	if (!external_only_handle(handle)) {
		ret = -EBUSY;
		goto out;
	}
	external_vfork_put(external_vfork_take_child(handle, NULL));
	external_registry_lock_irqsave(flags);
	WRITE_ONCE(handle->notifier, NULL);
	external_registry_unlock_irqrestore(flags);
#else
	if (handle->executable) {
		if (current != handle->task)
			switch_to_host_task(handle->task);
		allow_write_access(handle->executable);
		external_file_put(handle->executable);
		handle->executable = NULL;
	}
	if (!xa_empty(&external_file_refs) || !xa_empty(&external_mappings) ||
	    !list_empty(&external_mapping_notifiers)) {
		pr_emerg("prepare_halt_busy why=refs file_refs=%d mappings=%d notifiers=%d\n",
			 !xa_empty(&external_file_refs),
			 !xa_empty(&external_mappings),
			 !list_empty(&external_mapping_notifiers));
		ret = -EBUSY;
		goto out;
	}
	list_for_each_entry(cursor, &external_tasks, list) {
		if (cursor != handle) {
			ret = -EBUSY;
			goto out;
		}
	}
	external_vfork_put(handle->vfork_child);
	handle->vfork_child = NULL;
	handle->notifier = NULL;
#endif
	kfree(handle->mapping_storage);
	handle->mapping_storage = NULL;
	if (current != handle->task)
		switch_to_host_task(handle->task);
	/*
	 * Linux init cannot pass through do_exit(), so it otherwise retains its
	 * final executable VMAs and file-backed mappings until lkl_sys_halt().
	 * The service must unmount the image first.  Worker cleanup normally
	 * releases the mm while the native vmspace is still valid.  exit_mm() is
	 * not safe to call again after that release because exit_mm_release()
	 * revisits user robust-list memory even when current->mm is NULL.
	 */
	if (handle->task->mm) {
		handle->task->thread.ext_user_task = handle;
		handle->task->thread.ext_user_active = true;
		lkl_external_exit_mm();
		handle->task->thread.ext_user_active = false;
		handle->task->thread.ext_user_task = NULL;
	}
	handle->state = LKL_EXT_HALTING;
	/*
	 * PID 1 cannot run do_exit(), so release the filesystem references
	 * which ordinary task teardown drops before a zombie is reaped.
	 */
	exit_files(handle->task);
	exit_fs(handle->task);
	task_work_run();
	flush_delayed_fput();
	binding = current_binding();
	binding->task = halt_host;
	binding->external = NULL;
	binding->legacy = true;
#ifdef CONFIG_LKL_SMP
	external_registry_lock_irqsave(flags);
	WRITE_ONCE(handle->owner, 0);
	external_registry_unlock_irqrestore(flags);
#else
	handle->owner = 0;
#endif
	switch_to_host_task(halt_host);
	ret = 0;
out:
	return ret;
}


