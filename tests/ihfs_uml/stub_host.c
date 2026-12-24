// SPDX-License-Identifier: GPL-2.0
/*
 * The host under innerhostfs and binfmt_host for tests/ihfs_uml_host.py: a few files in kernel memory behind lkl_host_fs_call / lkl_host_exec_call, driven and
 * observed through /proc/ihfs_test.  Test code only.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <asm/hostfs.h>

#define NFILES	32
#define CAP	(4UL << 20)
#define OP_FSYNC 14		/* LKL_HOST_FS_FSYNC, spelled out so the stub also builds against a tree without it */

struct hfile {
	char path[128];
	unsigned int mode;
	u64 ino, size, mtime;
	char *data;
};

static struct hfile files[NFILES];
static u64 next_ino = 2, clock = 1;

/* what the test reads back */
static unsigned long writes, write_crossing, write_max, fsyncs, eagains, starts, closes;
static int eagain_left;
static int stuck;
static int held, release_count;
static DECLARE_WAIT_QUEUE_HEAD(hold_wq);

static struct hfile *find(const char *path)
{
	int i;

	for (i = 0; i < NFILES; i++)
		if (files[i].path[0] && !strcmp(files[i].path, path))
			return &files[i];
	return NULL;
}

static struct hfile *create(const char *path, unsigned int mode)
{
	int i;

	for (i = 0; i < NFILES; i++)
		if (!files[i].path[0]) {
			strscpy(files[i].path, path, sizeof(files[i].path));
			files[i].mode = mode;
			files[i].ino = next_ino++;
			files[i].size = 0;
			files[i].mtime = clock++;
			if (!files[i].data)
				files[i].data = vzalloc(CAP);
			else
				memset(files[i].data, 0, CAP);
			return &files[i];
		}
	return NULL;
}

int lkl_host_fs_call(int op, struct lkl_host_fs_request *r)
{
	struct hfile *f;
	unsigned int i;
	u64 off, done = 0;

	if (op == LKL_HOST_FS_QUERY) {
		r->result_flags = LKL_HOST_FS_CAP_PRESENT | LKL_HOST_FS_CAP_WRITE;
		return 0;
	}
	if (eagain_left > 0) {
		eagain_left--;
		eagains++;
		return -EAGAIN;
	}
	f = find(r->path);
	switch (op) {
	case LKL_HOST_FS_STAT: {
		struct lkl_host_fs_stat *st = r->buffer;

		if (!f)
			return -ENOENT;
		memset(st, 0, sizeof(*st));
		st->ino = f->ino;
		st->dev = 1;
		st->mode = f->mode;
		st->nlink = 1;
		st->size = f->size;		/* sampled before the hold: the answer is old when it arrives */
		st->mtime_sec = f->mtime;
		if (!strcmp(current->comm, "staller")) {
			held++;
			wake_up(&hold_wq);
			wait_event(hold_wq, release_count > 0);
			release_count--;
		}
		return 0;
	}
	case LKL_HOST_FS_OPEN:
		if (!f) {
			if (!(r->flags & LKL_HOST_FS_O_CREAT))
				return -ENOENT;
			if (!create(r->path, S_IFREG | r->mode))
				return -ENOSPC;
		}
		return 0;
	case LKL_HOST_FS_READ:
	case LKL_HOST_FS_WRITE:
		if (!f)
			return -ENOENT;
		off = r->offset;
		for (i = 0; i < (r->iov ? r->iovcnt : 1); i++) {
			void *base = r->iov ? r->iov[i].base : r->buffer;
			size_t len = r->iov ? r->iov[i].len : r->length;

			if (op == LKL_HOST_FS_WRITE) {
				if (off + len > CAP)
					return -EFBIG;
				memcpy(f->data + off, base, len);
				f->size = max_t(u64, f->size, off + len);
			} else {
				len = off < f->size ? min_t(u64, len, f->size - off) : 0;
				memcpy(base, f->data + off, len);
			}
			off += len;
			done += len;
		}
		if (op == LKL_HOST_FS_WRITE) {
			writes++;
			write_max = max_t(unsigned long, write_max, done);
			if (done && (r->offset >> 16) != ((r->offset + done - 1) >> 16))
				write_crossing++;
			f->mtime = clock++;
		}
		r->length = done;
		return 0;
	case LKL_HOST_FS_TRUNCATE:
		if (!f)
			return -ENOENT;
		if (r->offset < f->size)
			memset(f->data + r->offset, 0, f->size - r->offset);
		f->size = r->offset;
		f->mtime = clock++;
		return 0;
	case LKL_HOST_FS_UNLINK:
		if (!f)
			return -ENOENT;
		f->path[0] = 0;
		return 0;
	case LKL_HOST_FS_RENAME: {
		struct hfile *to = find(r->path2);

		if (!f)
			return -ENOENT;
		if (to)
			to->path[0] = 0;
		strscpy(f->path, r->path2, sizeof(f->path));
		return 0;
	}
	case OP_FSYNC:
		if (!f)
			return -ENOENT;
		fsyncs++;
		return 0;
	default:
		return -ENOSYS;
	}
}

int lkl_host_exec_call(int op, struct lkl_host_exec_request *r)
{
	switch (op) {
	case LKL_HOST_EXEC_QUERY:
		r->result = LKL_HOST_EXEC_CAP_PRESENT;
		return 0;
	case LKL_HOST_EXEC_PROBE:
		r->result = r->length > 7 && ((const u8 *)r->buffer)[7] == 9;
		return 0;
	case LKL_HOST_EXEC_START:
		if (!r->handle)
			starts++;
		r->handle = 1;
		r->result = 0;
		return stuck ? -EINPROGRESS : 0;
	case LKL_HOST_EXEC_POLL:
		r->length = 0;
		r->state = LKL_HOST_EXEC_ST_EXITED;
		r->status = 0;
		return 0;
	case LKL_HOST_EXEC_CLOSE:
		closes++;
		return 0;
	default:
		return -ENOSYS;
	}
}

static int ctl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "writes %lu\ncrossing %lu\nwrite_max %lu\nfsyncs %lu\neagains %lu\nstarts %lu\ncloses %lu\nheld %d\n",
		   writes, write_crossing, write_max, fsyncs, eagains, starts, closes, held);
	return 0;
}

static int ctl_open(struct inode *inode, struct file *file)
{
	return single_open(file, ctl_show, NULL);
}

/* reset | eagain N | stuck 0|1 | release */
static ssize_t ctl_write(struct file *file, const char __user *ubuf, size_t len, loff_t *pos)
{
	char cmd[64] = { };
	int v;

	if (len >= sizeof(cmd) || copy_from_user(cmd, ubuf, len))
		return -EINVAL;
	if (!strncmp(cmd, "reset", 5)) {
		writes = write_crossing = write_max = fsyncs = eagains = starts = closes = 0;
		held = 0;
	} else if (sscanf(cmd, "eagain %d", &v) == 1) {
		eagain_left = v;
	} else if (sscanf(cmd, "stuck %d", &v) == 1) {
		stuck = v;
	} else if (!strncmp(cmd, "release", 7)) {
		release_count++;
		wake_up(&hold_wq);
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct proc_ops ctl_ops = {
	.proc_open	= ctl_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= ctl_write,
};

/* The host side of a file, for the test to seed and compare: /proc/ihfs_host/<name> is the root file /<name>. */
static ssize_t host_read(struct file *file, char __user *ubuf, size_t len, loff_t *pos)
{
	struct hfile *f = find(pde_data(file_inode(file)));

	return f ? simple_read_from_buffer(ubuf, len, pos, f->data, f->size) : -ENOENT;
}

static const struct proc_ops host_ops = {
	.proc_read	= host_read,
	.proc_lseek	= default_llseek,
};

static int __init stub_init(void)
{
	static const char *names[] = { "/log", "/seq", "/part", "/map", "/sync", "/eagain", "/trunc", "/ren", "/ren2", "/del", "/prog" };
	struct proc_dir_entry *dir;
	struct hfile *f;
	int i;

	create("/", S_IFDIR | 0755);
	f = create("/log", S_IFREG | 0644);
	memset(f->data, 'x', 4096);
	f->size = 4096;
	f = create("/part", S_IFREG | 0644);
	for (i = 0; i < 20000; i++)
		f->data[i] = i * 7;
	f->size = 20000;
	f = create("/eagain", S_IFREG | 0644);
	strscpy(f->data, "still here", CAP);
	f->size = 10;
	f = create("/prog", S_IFREG | 0755);
	memcpy(f->data, "\177ELF\2\1\1\11", 8);	/* EI_OSABI = FreeBSD: a host program */
	f->data[16] = 2;				/* ET_EXEC */
	f->data[18] = 62;				/* EM_X86_64 */
	f->size = 4096;
	proc_create("ihfs_test", 0600, NULL, &ctl_ops);
	dir = proc_mkdir("ihfs_host", NULL);
	for (i = 0; i < ARRAY_SIZE(names); i++)
		proc_create_data(names[i] + 1, 0400, dir, &host_ops, (void *)names[i]);
	return 0;
}
late_initcall(stub_init);
