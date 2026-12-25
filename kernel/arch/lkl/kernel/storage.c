// SPDX-License-Identifier: GPL-2.0
/*
 * storage.c - the host asks for a guest whose disks can be cut off.
 *
 * SYNC:   everything written so far is on the disks; the guest goes on.
 * FREEZE: the same, then every filesystem on a disk is frozen: the journal is empty, the filesystem is marked clean,
 *         and writers wait.  A guest that is cut off now needs no recovery at its next mount.
 * A SYNC after a FREEZE thaws.
 *
 * sync, freeze_super() and thaw_super() wait for the disk and for writers, have no bound and cannot be interrupted.  Every
 * filesystem has a work item of its own that does all three, so one that hangs (a disk that was pulled out) holds up neither
 * the others nor a later request.  storage_work hands them out; the host waits for its ticket with a bound of its own.
 */
#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <asm/cpu.h>
#include <asm/external_tasks.h>
#include <asm/sched.h>

#define REST_WAIT	(2 * HZ)

struct disk {
	struct list_head link;
	struct super_block *sb;		/* with an active reference */
	struct work_struct work;
	u32 ticket;			/* the request it last worked for, 0 = none */
	bool freeze;			/* what storage_work wants from the work; the work never looks at want_frozen */
	bool busy;			/* frozen and err belong to the work while set, to storage_work while not */
	bool frozen;
	int err;
};

static LIST_HEAD(disks);		/* storage_work only */
static DECLARE_WAIT_QUEUE_HEAD(storage_wait);
static atomic_t ends;			/* works that ended */
static bool rest_busy;
static bool want_frozen;
static atomic_t asked;			/* tickets */
static u32 answered;
static int answer;
static int find_err;

void __iterate_supers(void (*f)(struct super_block *));		/* fs/super.c */
struct super_block *loop_backing_sb(struct block_device *bdev);	/* drivers/block/loop.c */

static void work_ended(bool *busy)
{
	smp_store_release(busy, false);	/* *busy may be gone from here on */
	atomic_inc_return(&ends);	/* ordered after it */
	wake_up_all(&storage_wait);
}

static void disk_work_fn(struct work_struct *work)
{
	struct disk *disk = container_of(work, struct disk, work);
	struct super_block *sb = disk->sb;
	int err = 0;

	if (disk->frozen && !disk->freeze) {
		err = thaw_super(sb, FREEZE_HOLDER_KERNEL);
		disk->frozen = err;
	}
	if (!disk->frozen) {
		down_read(&sb->s_umount);
		err = sync_filesystem(sb);	/* most of the data goes out before any writer has to wait */
		up_read(&sb->s_umount);
		if (disk->freeze) {
			int e = freeze_super(sb, FREEZE_HOLDER_KERNEL);

			disk->frozen = !e;
			if (!e && sb->s_bdev)
				e = blkdev_issue_flush(sb->s_bdev);
			if (!err)
				err = e;
		}
	}
	disk->err = err;
	work_ended(&disk->busy);
}

/* What is not on a disk of ours (network, FUSE) gets a sync too, but its server may never answer. */
static void rest_work_fn(struct work_struct *work)
{
	ksys_sync();
	work_ended(&rest_busy);
}
static DECLARE_WORK(rest_work, rest_work_fn);

/* FUSE has no journal of ours and its server may itself be waiting for a frozen disk. */
static void find_disk(struct super_block *sb)
{
	struct disk *disk;

	if (!(smp_load_acquire(&sb->s_flags) & SB_BORN) ||
	    !(sb->s_type->fs_flags & FS_REQUIRES_DEV) ||
	    (sb->s_type->fs_flags & FS_HAS_SUBTYPE) || sb_rdonly(sb))
		return;
	list_for_each_entry(disk, &disks, link)
		if (disk->sb == sb)
			return;
	disk = kzalloc(sizeof(*disk), GFP_NOFS);
	if (!disk) {
		find_err = -ENOMEM;
		return;
	}
	if (!atomic_inc_not_zero(&sb->s_active)) {
		kfree(disk);
		return;
	}
	disk->sb = sb;
	INIT_WORK(&disk->work, disk_work_fn);
	list_add(&disk->link, &disks);
}

static bool has_open_image(const struct disk *disk, u32 ticket);

/* Is it as the request wants it, or did it fail? */
static bool disk_settled(const struct disk *disk, bool freeze, u32 ticket)
{
	if (smp_load_acquire(&disk->busy))
		return false;
	if (!freeze)
		return disk->ticket == ticket && !disk->freeze;
	return (disk->frozen || (disk->ticket == ticket && disk->freeze)) && !has_open_image(disk, ticket);
}

/* A filesystem in a file on this one still has to write: this one may be synced, not frozen. */
static bool has_open_image(const struct disk *disk, u32 ticket)
{
	const struct disk *image;

	list_for_each_entry(image, &disks, link)
		if (image->sb->s_bdev && loop_backing_sb(image->sb->s_bdev) == disk->sb && !disk_settled(image, true, ticket))
			return true;
	return false;
}

static void start_disk(struct disk *disk, bool freeze, u32 ticket)
{
	if (smp_load_acquire(&disk->busy))
		return;
	freeze = freeze && !has_open_image(disk, ticket);
	if (disk->ticket == ticket && disk->freeze == freeze)
		return;			/* synced, waits for its image */
	disk->ticket = ticket;
	disk->freeze = freeze;
	disk->busy = true;
	queue_work(system_unbound_wq, &disk->work);
}

/* 0, a negative errno, or 1: a newer request came. */
static int settle(u32 ticket)
{
	const bool freeze = READ_ONCE(want_frozen);
	const unsigned long rest_until = jiffies + REST_WAIT;
	struct disk *disk, *next;
	int err;

	if (!smp_load_acquire(&rest_busy)) {
		rest_busy = true;
		queue_work(system_unbound_wq, &rest_work);
	}
	find_err = 0;
	__iterate_supers(find_disk);
	err = find_err;
	for (;;) {
		const int seen = atomic_read(&ends);
		bool waiting = false;

		list_for_each_entry_safe(disk, next, &disks, link) {
			if (!disk_settled(disk, freeze, ticket)) {
				start_disk(disk, freeze, ticket);
				waiting = true;
				continue;
			}
			if (!err)
				err = disk->err;
			if (freeze || disk->frozen)
				continue;
			list_del(&disk->link);
			deactivate_super(disk->sb);
			kfree(disk);
		}
		if (!waiting && (!smp_load_acquire(&rest_busy) || time_after_eq(jiffies, rest_until)))
			return err;
		wait_event_timeout(storage_wait, atomic_read(&ends) != seen || (u32)atomic_read(&asked) != ticket, HZ);
		if ((u32)atomic_read(&asked) != ticket)
			return 1;
	}
}

static void storage_work_fn(struct work_struct *work)
{
	u32 ticket;

	while ((ticket = (u32)atomic_read_acquire(&asked)) != answered) {
		int err = settle(ticket);

		if (err > 0)
			continue;
		WRITE_ONCE(answer, err);
		smp_store_release(&answered, ticket);
	}
}
static DECLARE_WORK(storage_work, storage_work_fn);

/* Any thread, no CPU: what Linux is to do from the next lkl_storage_kick() on.  A ticket for lkl_storage_answer(). */
u32 lkl_storage_want(int freeze)
{
	WRITE_ONCE(want_frozen, freeze != 0);
	return (u32)atomic_inc_return(&asked);
}

/* Under the launcher's binding.  0 or a negative errno. */
long lkl_storage_kick(void)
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
	ret = 0;
	task = lkl_external_syscall_task(false, &err);
	if (!task) {
		ret = err;
		goto out;
	}
	switch_to_host_task(task);
	queue_work(system_unbound_wq, &storage_work);
	wake_up_all(&storage_wait);
out:
	lkl_cpu_put();
	return ret;
}

/* Any thread, no CPU: 1 = not answered yet, 0 = done, a negative errno = failed on a filesystem (the others are done). */
int lkl_storage_answer(u32 ticket)
{
	if ((s32)(smp_load_acquire(&answered) - ticket) < 0)
		return 1;
	return READ_ONCE(answer);
}
