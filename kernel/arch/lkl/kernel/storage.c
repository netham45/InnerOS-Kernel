// SPDX-License-Identifier: GPL-2.0
/*
 * storage.c - the host asks for a guest whose disks can be cut off.
 *
 * SYNC:   everything written so far is on the disks; the guest goes on.
 * FREEZE: the same, then every filesystem on a disk is frozen: the journal is empty, the filesystem is marked clean,
 *         and writers wait.  A guest that is cut off now needs no recovery at its next mount.
 * A SYNC after a FREEZE thaws.
 *
 * freeze_super() waits for writers and cannot be interrupted, so the work runs on a kworker and the host waits for its
 * ticket with a bound of its own.
 */
#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/workqueue.h>
#include <asm/cpu.h>
#include <asm/external_tasks.h>
#include <asm/sched.h>

struct held_sb {
	struct list_head link;
	struct super_block *sb;		/* with an active reference */
	bool frozen;
};

static LIST_HEAD(held_sbs);		/* newest mount first; the work item only */
static bool frozen;			/* the work item only */
static bool want_frozen;
static u32 asked, answered;		/* tickets */
static int answer;

/* A mount that came later can be a file on an earlier one (loop): newest first freezes it before the disk under it.
 * FUSE has no journal of ours and its server may itself be waiting for a frozen disk. */
static void hold_sb(struct super_block *sb, void *arg)
{
	struct held_sb *held;
	int *err = arg;

	if (!(sb->s_type->fs_flags & FS_REQUIRES_DEV) ||
	    (sb->s_type->fs_flags & FS_HAS_SUBTYPE) || sb_rdonly(sb))
		return;
	held = kzalloc(sizeof(*held), GFP_NOFS);
	if (!held) {
		*err = -ENOMEM;
		return;
	}
	if (!atomic_inc_not_zero(&sb->s_active)) {
		kfree(held);
		return;
	}
	held->sb = sb;
	list_add(&held->link, &held_sbs);
}

static int freeze_all(void)
{
	struct held_sb *held;
	int first = 0;

	iterate_supers(hold_sb, &first);
	list_for_each_entry(held, &held_sbs, link) {
		int err = freeze_super(held->sb, FREEZE_HOLDER_KERNEL);

		held->frozen = !err;
		if (!err && held->sb->s_bdev)
			err = blkdev_issue_flush(held->sb->s_bdev);
		if (err && !first)
			first = err;
	}
	return first;
}

static void thaw_all(void)
{
	struct held_sb *held, *next;

	list_for_each_entry_safe_reverse(held, next, &held_sbs, link) {
		if (held->frozen)
			thaw_super(held->sb, FREEZE_HOLDER_KERNEL);
		list_del(&held->link);
		deactivate_super(held->sb);
		kfree(held);
	}
}

static void storage_work_fn(struct work_struct *work)
{
	const u32 ticket = smp_load_acquire(&asked);
	int err = 0;

	if (READ_ONCE(want_frozen)) {
		if (!frozen) {
			ksys_sync();	/* most of the data goes out before any writer has to wait */
			err = freeze_all();
			if (err)
				thaw_all();
			else
				frozen = true;
		}
	} else {
		if (frozen) {
			thaw_all();
			frozen = false;
		}
		ksys_sync();
	}
	WRITE_ONCE(answer, err);
	smp_store_release(&answered, ticket);
}
static DECLARE_WORK(storage_work, storage_work_fn);

/* Under the launcher's binding.  A ticket for lkl_storage_answer(), or a negative errno. */
long lkl_storage_request(int freeze)
{
	struct task_struct *task;
	int err = 0;
	long ret;

#ifdef CONFIG_LKL_SMP
	ret = lkl_external_syscall_cpu_get();
#else
	ret = lkl_cpu_get();
#endif
	if (ret < 0)
		return ret;
	task = lkl_external_syscall_task(false, &err);
	if (!task) {
		ret = err;
		goto out;
	}
	switch_to_host_task(task);
	WRITE_ONCE(want_frozen, freeze != 0);
	ret = (u32)(asked + 1);
	smp_store_release(&asked, (u32)ret);
	queue_work(system_unbound_wq, &storage_work);
out:
	lkl_cpu_put();
	return ret;
}

/* Any thread, no CPU: 1 = not answered yet, 0 = done, a negative errno = failed (nothing is frozen). */
int lkl_storage_answer(long ticket)
{
	if ((s32)(smp_load_acquire(&answered) - (u32)ticket) < 0)
		return 1;
	return READ_ONCE(answer);
}
