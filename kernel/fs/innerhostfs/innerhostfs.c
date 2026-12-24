// SPDX-License-Identifier: GPL-2.0
/*
 * innerhostfs - the host's file tree as a Linux filesystem (docs/HOST_FS.md).
 *
 * Not called hostfs: User-Mode Linux already has one.  Like it, every file is a host path and every inode / directory operation is a host call; unlike it, the host
 * is not a process we may call libc in but the machine under the guest, reached through the host op `host_fs` (arch/lkl/kernel/hostfs.c -> core/host/host_fs.c ->
 * the platform's backend).  Calls are path based and stateless: no host descriptor is kept, so nothing leaks and any guest thread may call.
 *
 *   mount -t innerhostfs none /mnt/host [-o write,root=/path,uid=N,gid=N]
 *
 * Read-only unless mounted writable (`write`; a plain VFS `rw` is honoured where the mount tool passes it to the kernel, but mount(8) strips it, hence the option) and
 * unless the backend can write.  File modes are shown as the host has them; the owner is the uid= / gid= of the mount (default 0 / 0) and permissions are not enforced
 * here beyond read-only and the execute bit (the host enforces its own on the call).
 *
 * Reads and writes go through the guest's page cache.  Dirty pages go to the host through normal writeback, at the latest when the file is closed; consecutive
 * pages are gathered into one host call that stays inside one 64 KiB aligned block (the host filesystem's block: smaller writes make it read and rewrite that
 * much each time).  While a file has data the host has not seen, the guest's size and mtime are the authoritative ones.
 */
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/rwsem.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/writeback.h>
#include <asm/hostfs.h>
#include "innerhostfs.h"

#define IHFS_DIR_BUF	(32 * 1024)
#define IHFS_BLOCK_SHIFT	16			/* one host transfer: a naturally aligned 64 KiB block of the file, or part of it */
#define IHFS_BLOCK_PAGES	(1 << (IHFS_BLOCK_SHIFT - PAGE_SHIFT))

struct ihfs_sb {
	char *root;			/* host path of the mount's root, no trailing slash ("" = "/") */
	size_t root_len;
	kuid_t uid;
	kgid_t gid;
	bool write;			/* requested by an option */
	struct rw_semaphore move;	/* readers: a writeback from the path lookup to the host write; writers: whatever changes what a path names or how long it is */
};

struct ihfs_param {			/* fs_context private */
	struct ihfs_sb sb;
	bool write;
};

struct ihfs_inode {
	struct inode vfs_inode;
	u64 dev;			/* st_dev of the host file: with the inode number it names the file */
	u64 hsize;			/* size and mtime the host last reported: a change drops the cached pages */
	s64 hmtime_sec;
	u32 hmtime_nsec;
	u32 wseq;			/* under i_lock: bumped by every change of the data or the size made here */
	u32 truncating;			/* under i_lock */
};

static struct kmem_cache *ihfs_inode_cache;
static const struct inode_operations ihfs_file_iops, ihfs_dir_iops, ihfs_link_iops;
static const struct file_operations ihfs_file_fops, ihfs_dir_fops;
static const struct address_space_operations ihfs_aops;
static const struct dentry_operations ihfs_dentry_ops;

static inline struct ihfs_inode *IHFS_I(struct inode *inode)
{
	return container_of(inode, struct ihfs_inode, vfs_inode);
}

static inline struct ihfs_sb *IHFS_SB(struct super_block *sb)
{
	return sb->s_fs_info;
}

/* ---- paths ---------------------------------------------------------------------------------------------------------------------------------------------- */

/* The host path of @dentry in a __getname() buffer: the mount's root, then the dentry's path below the mount's root dentry. */
static char *ihfs_dentry_path(struct dentry *dentry)
{
	struct ihfs_sb *sbi = IHFS_SB(dentry->d_sb);
	char *name = __getname(), *p;
	size_t rl = sbi->root_len, pl;

	if (!name)
		return NULL;
	p = dentry_path_raw(dentry, name, PATH_MAX);
	if (IS_ERR(p)) {
		__putname(name);
		return NULL;
	}
	pl = strlen(p);
	if (p[0] == '/' && pl == 1)
		pl = 0;				/* the root: just the mount's root */
	if (rl + pl + 1 > PATH_MAX) {
		__putname(name);
		return NULL;
	}
	/* dentry_path_raw() put the path at the END of the buffer: shift it into place behind the root, memmove handles the overlap. */
	if (pl)
		memmove(name + rl, p, pl + 1);
	else
		name[rl] = 0;			/* the mount's root: p is "/", which must not follow the root */
	memcpy(name, sbi->root, rl);
	if (rl + pl == 0) {
		name[0] = '/';
		name[1] = 0;
	}
	return name;
}

char *innerhostfs_host_path(struct file *file, char *buf)
{
	char *name;

	if (file->f_path.dentry->d_sb->s_op == NULL || file->f_path.dentry->d_sb->s_magic != INNERHOSTFS_SUPER_MAGIC)
		return NULL;
	name = ihfs_dentry_path(file->f_path.dentry);
	if (!name)
		return NULL;
	strscpy(buf, name, PATH_MAX);
	__putname(name);
	return buf;
}

/* ---- host calls ----------------------------------------------------------------------------------------------------------------------------------------- */

/*
 * -EAGAIN is the host being unable to take a momentary try-lock (the PS5's process list, which every call reads): nothing was done, so wait and ask again.
 * A killed task gives up, except on a write, whose data would be lost.
 */
static int ihfs_call(int op, const char *path, struct lkl_host_fs_request *r)
{
	unsigned int ms = 1;
	int err;

	r->path = path;
	while ((err = lkl_host_fs_call(op, r)) == -EAGAIN) {
		if (op != LKL_HOST_FS_WRITE && fatal_signal_pending(current))
			return -EINTR;
		if (op == LKL_HOST_FS_WRITE)
			schedule_timeout_uninterruptible(msecs_to_jiffies(ms));
		else
			schedule_timeout_killable(msecs_to_jiffies(ms));
		if (ms < 20)
			ms *= 2;
	}
	/* A host call that fails other than "not found" is named in the guest log with its operation, path and errno, so a failure is attributable to the guest side (this line, no
	 * "ps5: hostfs:" line before it) or to the host's own call (both). */
	if (err && err != -ENOENT)
		pr_info_ratelimited("innerhostfs: host op %d %s: %d\n", op, path, err);
	return err;
}

static int ihfs_stat(const char *path, struct lkl_host_fs_stat *st)
{
	struct lkl_host_fs_request r = { .buffer = st, .length = sizeof(*st) };

	return ihfs_call(LKL_HOST_FS_STAT, path, &r);
}


/* ---- inodes --------------------------------------------------------------------------------------------------------------------------------------------- */

/* Under i_lock: data or a size the host has not been told yet, or is being told right now. */
static bool ihfs_local(struct inode *inode)
{
	return IHFS_I(inode)->truncating || mapping_tagged(inode->i_mapping, PAGECACHE_TAG_DIRTY) ||
	       mapping_tagged(inode->i_mapping, PAGECACHE_TAG_WRITEBACK);
}

static void ihfs_changed(struct inode *inode)
{
	spin_lock(&inode->i_lock);
	IHFS_I(inode)->wseq++;
	spin_unlock(&inode->i_lock);
}

#define IHFS_STALE	(~0ULL)

/* Taken before a host stat of @inode: what ihfs_refresh() needs to tell whether a write or truncate ran beside it. */
static u64 ihfs_snapshot(struct inode *inode)
{
	u64 snap;

	spin_lock(&inode->i_lock);
	snap = ihfs_local(inode) ? IHFS_STALE : IHFS_I(inode)->wseq;
	spin_unlock(&inode->i_lock);
	return snap;
}

/*
 * Apply a host stat taken after @snap.  Its size, mtime and block count are dropped when a write or truncate ran meanwhile or data is still on its way to the
 * host: they would describe the file from before it, and a size set back under an append makes the next append overwrite the last one.
 */
static void ihfs_refresh(struct inode *inode, const struct lkl_host_fs_stat *st, u64 snap)
{
	struct ihfs_inode *hi = IHFS_I(inode);
	bool changed = false;

	spin_lock(&inode->i_lock);
	inode->i_mode = (inode->i_mode & S_IFMT) | (st->mode & ~S_IFMT & 07777);
	set_nlink(inode, st->nlink ? st->nlink : 1);
	inode_set_atime(inode, st->atime_sec, st->atime_nsec);
	inode_set_ctime(inode, st->ctime_sec, st->ctime_nsec);
	if (snap == hi->wseq && !ihfs_local(inode)) {
		if (S_ISREG(inode->i_mode) &&
		    (hi->hsize != st->size || hi->hmtime_sec != st->mtime_sec || hi->hmtime_nsec != st->mtime_nsec))
			changed = true;
		hi->hsize = st->size;
		hi->hmtime_sec = st->mtime_sec;
		hi->hmtime_nsec = st->mtime_nsec;
		inode_set_mtime(inode, st->mtime_sec, st->mtime_nsec);
		i_size_write(inode, st->size);
		inode->i_blocks = st->blocks;
	}
	spin_unlock(&inode->i_lock);
	if (changed)
		invalidate_mapping_pages(inode->i_mapping, 0, -1);	/* clean pages only */
}

static bool ihfs_same_file(struct inode *inode, const struct lkl_host_fs_stat *st)
{
	return inode->i_ino == st->ino && IHFS_I(inode)->dev == st->dev && (inode->i_mode & S_IFMT) == (st->mode & S_IFMT);
}

/* Stat @path and, when it still names @inode's file, refresh the inode from it. */
static void ihfs_restat(struct inode *inode, const char *path)
{
	u64 snap = ihfs_snapshot(inode);
	struct lkl_host_fs_stat st;

	if (ihfs_stat(path, &st) == 0 && ihfs_same_file(inode, &st))
		ihfs_refresh(inode, &st, snap);
}

struct ihfs_key {
	u64 ino, dev;
	const struct lkl_host_fs_stat *st;
};

static int ihfs_test(struct inode *inode, void *data)
{
	const struct ihfs_key *k = data;

	return inode->i_ino == k->ino && IHFS_I(inode)->dev == k->dev &&
	       (inode->i_mode & S_IFMT) == (k->st->mode & S_IFMT);
}

static int ihfs_set(struct inode *inode, void *data)
{
	const struct ihfs_key *k = data;
	const struct lkl_host_fs_stat *st = k->st;
	struct ihfs_sb *sbi = IHFS_SB(inode->i_sb);

	inode->i_ino = k->ino;
	IHFS_I(inode)->dev = k->dev;
	inode->i_mode = st->mode & (S_IFMT | 07777);
	inode->i_uid = sbi->uid;
	inode->i_gid = sbi->gid;
	switch (st->mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &ihfs_file_iops;
		inode->i_fop = &ihfs_file_fops;
		inode->i_mapping->a_ops = &ihfs_aops;
		break;
	case S_IFDIR:
		inode->i_op = &ihfs_dir_iops;
		inode->i_fop = &ihfs_dir_fops;
		break;
	case S_IFLNK:
		inode->i_op = &ihfs_link_iops;
		break;
	case S_IFCHR:
	case S_IFBLK:
		/* A host device number means nothing here: the node shows, opening it is ENXIO. */
		init_special_inode(inode, st->mode & S_IFMT, 0);
		inode->i_op = &ihfs_file_iops;
		break;
	case S_IFIFO:
	case S_IFSOCK:
		init_special_inode(inode, st->mode & S_IFMT, 0);
		inode->i_op = &ihfs_file_iops;
		break;
	default:
		return -EIO;
	}
	return 0;
}

static struct inode *ihfs_iget_path(struct super_block *sb, const char *path)
{
	struct lkl_host_fs_stat st;
	struct ihfs_key key;
	struct inode *inode;
	int err = ihfs_stat(path, &st);

	if (err)
		return ERR_PTR(err);
	key = (struct ihfs_key){ .ino = st.ino, .dev = st.dev, .st = &st };
	inode = iget5_locked(sb, (unsigned long)(st.ino ^ (st.dev << 24)), ihfs_test, ihfs_set, &key);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (inode->i_state & I_NEW) {
		ihfs_refresh(inode, &st, 0);		/* nobody can have written to it yet */
		unlock_new_inode(inode);
	} else {
		ihfs_restat(inode, path);		/* in use: the stat above may predate a write */
	}
	return inode;
}

static struct inode *ihfs_alloc_inode(struct super_block *sb)
{
	struct ihfs_inode *hi = alloc_inode_sb(sb, ihfs_inode_cache, GFP_KERNEL);

	if (!hi)
		return NULL;
	hi->dev = 0;
	hi->hsize = ~0ULL;
	hi->hmtime_sec = 0;
	hi->hmtime_nsec = 0;
	hi->wseq = 0;
	hi->truncating = 0;
	return &hi->vfs_inode;
}

static void ihfs_free_inode(struct inode *inode)
{
	kmem_cache_free(ihfs_inode_cache, IHFS_I(inode));
}

static void ihfs_evict_inode(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
}

static int ihfs_statfs(struct dentry *dentry, struct kstatfs *sf)
{
	/* The host call set has no statfs: the sizes are not known, the names are. */
	memset(sf, 0, sizeof(*sf));
	sf->f_type = INNERHOSTFS_SUPER_MAGIC;
	sf->f_bsize = PAGE_SIZE;
	sf->f_namelen = NAME_MAX;
	return 0;
}

static int ihfs_show_options(struct seq_file *m, struct dentry *root)
{
	struct ihfs_sb *sbi = IHFS_SB(root->d_sb);

	seq_show_option(m, "root", sbi->root_len ? sbi->root : "/");
	seq_printf(m, ",uid=%u,gid=%u", from_kuid_munged(&init_user_ns, sbi->uid), from_kgid_munged(&init_user_ns, sbi->gid));
	return 0;
}

static const struct super_operations ihfs_sops = {
	.alloc_inode	= ihfs_alloc_inode,
	.free_inode	= ihfs_free_inode,
	.drop_inode	= generic_delete_inode,
	.evict_inode	= ihfs_evict_inode,
	.statfs		= ihfs_statfs,
	.show_options	= ihfs_show_options,
};

/* ---- dentries ------------------------------------------------------------------------------------------------------------------------------------------- */

/* A cached dentry is trusted only as far as the host still agrees: one host stat per use, which also refreshes the inode's attributes. */
static int ihfs_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct lkl_host_fs_stat st;
	struct inode *inode;
	u64 snap = 0;
	char *path;
	int err, ok = 1;

	if (flags & LOOKUP_RCU)
		return -ECHILD;
	if (IS_ROOT(dentry))
		return 1;
	path = ihfs_dentry_path(dentry);
	if (!path)
		return 1;
	inode = d_inode(dentry);
	if (inode)
		snap = ihfs_snapshot(inode);
	err = ihfs_stat(path, &st);
	__putname(path);
	if (!inode)
		return err == -ENOENT ? 1 : 0;			/* a negative dentry stays valid while the name is absent */
	if (err)
		return err == -ENOENT ? 0 : 1;			/* gone; any other error keeps the dentry (the use will report it) */
	if (!ihfs_same_file(inode, &st))
		ok = 0;
	else
		ihfs_refresh(inode, &st, snap);
	return ok;
}

static const struct dentry_operations ihfs_dentry_ops = {
	.d_revalidate	= ihfs_d_revalidate,
};

static struct dentry *ihfs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct inode *inode;
	char *path = ihfs_dentry_path(dentry);

	if (!path)
		return ERR_PTR(-ENOMEM);
	inode = ihfs_iget_path(dir->i_sb, path);
	__putname(path);
	if (inode == ERR_PTR(-ENOENT))
		inode = NULL;
	return d_splice_alias(inode, dentry);
}

/* Instantiate @dentry with what the host now has at its path. */
static int ihfs_instantiate(struct dentry *dentry, const char *path)
{
	struct inode *inode = ihfs_iget_path(dentry->d_sb, path);

	if (IS_ERR(inode))
		return PTR_ERR(inode);
	d_instantiate(dentry, inode);
	return 0;
}

static int ihfs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, bool excl)
{
	struct lkl_host_fs_request r = { .flags = LKL_HOST_FS_O_RDWR | LKL_HOST_FS_O_CREAT | (excl ? LKL_HOST_FS_O_EXCL : 0), .mode = mode & 07777 };
	char *path = ihfs_dentry_path(dentry);
	int err;

	if (!path)
		return -ENOMEM;
	err = ihfs_call(LKL_HOST_FS_OPEN, path, &r);
	if (!err)
		err = ihfs_instantiate(dentry, path);
	__putname(path);
	return err;
}

static int ihfs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode)
{
	struct lkl_host_fs_request r = { .mode = mode & 07777 };
	char *path = ihfs_dentry_path(dentry);
	int err;

	if (!path)
		return -ENOMEM;
	err = ihfs_call(LKL_HOST_FS_MKDIR, path, &r);
	if (!err)
		err = ihfs_instantiate(dentry, path);
	__putname(path);
	return err;
}

static int ihfs_simple(int op, struct dentry *dentry)
{
	struct lkl_host_fs_request r = { };
	char *path = ihfs_dentry_path(dentry);
	int err;

	if (!path)
		return -ENOMEM;
	err = ihfs_call(op, path, &r);
	__putname(path);
	return err;
}

static int ihfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct ihfs_sb *sbi = IHFS_SB(dir->i_sb);
	int err;

	down_write(&sbi->move);
	err = ihfs_simple(LKL_HOST_FS_UNLINK, dentry);
	if (!err)
		d_drop(dentry);		/* a writeback after us finds no name and drops the deleted file's pages */
	up_write(&sbi->move);
	return err;
}

static int ihfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	return ihfs_simple(LKL_HOST_FS_RMDIR, dentry);
}

static int ihfs_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, const char *target)
{
	struct lkl_host_fs_request r = { .path2 = target };
	char *path = ihfs_dentry_path(dentry);
	int err;

	if (!path)
		return -ENOMEM;
	err = ihfs_call(LKL_HOST_FS_SYMLINK, path, &r);
	if (!err)
		err = ihfs_instantiate(dentry, path);
	__putname(path);
	return err;
}

static int ihfs_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *old_dentry, struct inode *new_dir, struct dentry *new_dentry,
		       unsigned int flags)
{
	struct ihfs_sb *sbi = IHFS_SB(old_dir->i_sb);
	struct lkl_host_fs_request r = { };
	char *from, *to;
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	from = ihfs_dentry_path(old_dentry);
	to = ihfs_dentry_path(new_dentry);
	if (!from || !to) {
		err = -ENOMEM;
		goto out;
	}
	if (flags & RENAME_NOREPLACE) {
		struct lkl_host_fs_stat st;

		if (ihfs_stat(to, &st) == 0) {
			err = -EEXIST;
			goto out;
		}
	}
	r.path2 = to;
	down_write(&sbi->move);
	err = ihfs_call(LKL_HOST_FS_RENAME, from, &r);
	if (!err)
		d_move(old_dentry, new_dentry);	/* FS_RENAME_DOES_D_MOVE: no writeback sees the old name after the host's rename */
	up_write(&sbi->move);
out:
	if (from)
		__putname(from);
	if (to)
		__putname(to);
	return err;
}

static int ihfs_permission(struct mnt_idmap *idmap, struct inode *inode, int mask)
{
	/* Not enforced: the host does it on the call.  What a regular file without any execute bit cannot be is executed. */
	if ((mask & MAY_EXEC) && S_ISREG(inode->i_mode) && !(inode->i_mode & 0111))
		return -EACCES;
	return 0;
}

static int ihfs_getattr(struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, u32 request_mask, unsigned int flags)
{
	struct dentry *dentry = path->dentry;
	struct inode *inode = d_inode(dentry);
	char *name = ihfs_dentry_path(dentry);

	if (name) {
		ihfs_restat(inode, name);
		__putname(name);
	}
	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);
	return 0;
}

static int ihfs_setsize(struct dentry *dentry, loff_t size)
{
	struct inode *inode = d_inode(dentry);
	struct ihfs_sb *sbi = IHFS_SB(inode->i_sb);
	struct lkl_host_fs_request r = { .offset = size };
	loff_t old;
	char *path;
	int err;

	if (!S_ISREG(inode->i_mode)) {
		truncate_setsize(inode, size);
		return 0;
	}
	path = ihfs_dentry_path(dentry);
	if (!path)
		return -ENOMEM;
	down_write(&sbi->move);			/* a writeback must not extend the host file again behind the truncate */
	spin_lock(&inode->i_lock);
	IHFS_I(inode)->truncating++;
	spin_unlock(&inode->i_lock);
	err = ihfs_call(LKL_HOST_FS_TRUNCATE, path, &r);
	spin_lock(&inode->i_lock);
	old = i_size_read(inode);
	if (!err)
		i_size_write(inode, size);
	IHFS_I(inode)->truncating--;
	IHFS_I(inode)->wseq++;
	spin_unlock(&inode->i_lock);
	up_write(&sbi->move);
	__putname(path);
	if (err)
		return err;
	if (size > old)
		pagecache_isize_extended(inode, old, size);
	truncate_pagecache(inode, size);
	return 0;
}

static int ihfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err = setattr_prepare(&nop_mnt_idmap, dentry, attr);

	if (err)
		return err;
	/* The host call set carries sizes only: mode and owner changes are refused, time changes are accepted without reaching the host. */
	if (((attr->ia_valid & ATTR_MODE) && attr->ia_mode != inode->i_mode) ||
	    ((attr->ia_valid & ATTR_UID) && !uid_eq(attr->ia_uid, inode->i_uid)) ||
	    ((attr->ia_valid & ATTR_GID) && !gid_eq(attr->ia_gid, inode->i_gid)))
		return -EPERM;
	if (attr->ia_valid & ATTR_SIZE) {
		err = ihfs_setsize(dentry, attr->ia_size);
		if (err)
			return err;
	}
	setattr_copy(&nop_mnt_idmap, inode, attr);
	return 0;
}

static const char *ihfs_get_link(struct dentry *dentry, struct inode *inode, struct delayed_call *done)
{
	struct lkl_host_fs_request r;
	char *link, *path;
	int err;

	if (!dentry)
		return ERR_PTR(-ECHILD);
	link = kmalloc(PATH_MAX, GFP_KERNEL);
	path = ihfs_dentry_path(dentry);
	if (!link || !path) {
		kfree(link);
		if (path)
			__putname(path);
		return ERR_PTR(-ENOMEM);
	}
	r = (struct lkl_host_fs_request){ .buffer = link, .length = PATH_MAX - 1 };
	err = ihfs_call(LKL_HOST_FS_READLINK, path, &r);
	__putname(path);
	if (err) {
		kfree(link);
		return ERR_PTR(err);
	}
	link[r.length] = 0;
	set_delayed_call(done, kfree_link, link);
	return link;
}

static const struct inode_operations ihfs_file_iops = {
	.permission	= ihfs_permission,
	.getattr	= ihfs_getattr,
	.setattr	= ihfs_setattr,
};

static const struct inode_operations ihfs_dir_iops = {
	.lookup		= ihfs_lookup,
	.create		= ihfs_create,
	.mkdir		= ihfs_mkdir,
	.rmdir		= ihfs_rmdir,
	.unlink		= ihfs_unlink,
	.symlink	= ihfs_symlink,
	.rename		= ihfs_rename,
	.permission	= ihfs_permission,
	.getattr	= ihfs_getattr,
	.setattr	= ihfs_setattr,
};

static const struct inode_operations ihfs_link_iops = {
	.get_link	= ihfs_get_link,
	.getattr	= ihfs_getattr,
};

/* ---- directories ---------------------------------------------------------------------------------------------------------------------------------------- */

static int ihfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct lkl_host_fs_request r;
	char *path, *buf;
	u64 index;
	int err = 0;

	if (!dir_emit_dots(file, ctx))
		return 0;
	path = ihfs_dentry_path(file_dentry(file));
	buf = kmalloc(IHFS_DIR_BUF, GFP_KERNEL);
	if (!path || !buf) {
		err = -ENOMEM;
		goto out;
	}
	index = ctx->pos - 2;
	for (;;) {
		struct lkl_host_fs_dirent *d = (struct lkl_host_fs_dirent *)buf;
		unsigned int i;

		r = (struct lkl_host_fs_request){ .offset = index, .buffer = buf, .length = IHFS_DIR_BUF };
		err = ihfs_call(LKL_HOST_FS_READDIR, path, &r);
		if (err)
			break;
		for (i = 0; i < r.count; i++) {
			if (!dir_emit(ctx, d->name, d->namlen, d->ino, d->type))
				goto out;
			index++;
			ctx->pos = 2 + index;
			d = (struct lkl_host_fs_dirent *)((char *)d + d->reclen);
		}
		if ((r.result_flags & LKL_HOST_FS_EOF) || r.count == 0)
			break;
	}
out:
	kfree(buf);
	if (path)
		__putname(path);
	return err;
}

/* ---- files ---------------------------------------------------------------------------------------------------------------------------------------------- */

static int ihfs_open(struct inode *inode, struct file *file)
{
	struct lkl_host_fs_request r = { .flags = LKL_HOST_FS_O_RDONLY };
	char *path = ihfs_dentry_path(file_dentry(file));
	int err;

	if (!path)
		return -ENOMEM;
	if (file->f_mode & FMODE_WRITE)
		r.flags = LKL_HOST_FS_O_RDWR;
	err = ihfs_call(LKL_HOST_FS_OPEN, path, &r);	/* the host's own verdict on this open */
	if (!err)
		ihfs_restat(inode, path);			/* close-to-open: a host change shows from here */
	__putname(path);
	return err;
}

/* One host transfer of @r->iov at @r->offset, repeated after a short write so the host's own error comes back. */
static int ihfs_write_iov(const char *path, struct lkl_host_fs_request *r, struct lkl_host_iovec *iov, unsigned int n, size_t len)
{
	loff_t pos = r->offset;
	unsigned int first = 0;

	while (len) {
		size_t done;
		int err;

		r->offset = pos;
		r->iov = iov + first;
		r->iovcnt = n - first;
		r->length = len;
		err = ihfs_call(LKL_HOST_FS_WRITE, path, r);
		if (err)
			return err;
		done = r->length;
		if (!done)
			return -EIO;
		pos += done;
		len -= done;
		while (first < n && done >= iov[first].len)
			done -= iov[first++].len;
		if (done) {
			iov[first].base += done;
			iov[first].len -= done;
		}
	}
	return 0;
}

/* Read the folios in fol[0..n) (consecutive, locked, inside one 64 KiB block) with one host call; past the host file's end they are zeros. */
static int ihfs_fill(struct file *file, struct folio **fol, unsigned int n)
{
	struct lkl_host_iovec iov[IHFS_BLOCK_PAGES];
	struct lkl_host_fs_request r = { .offset = folio_pos(fol[0]), .iov = iov, .iovcnt = n };
	unsigned long got, off;
	char *path = ihfs_dentry_path(file_dentry(file));
	unsigned int i;
	int err;

	if (!path)
		return -ENOMEM;
	for (i = 0; i < n; i++) {
		iov[i].base = folio_address(fol[i]);
		iov[i].len = folio_size(fol[i]);
		r.length += folio_size(fol[i]);
	}
	err = ihfs_call(LKL_HOST_FS_READ, path, &r);
	__putname(path);
	if (err)
		return err;
	got = r.length;
	for (i = 0, off = 0; i < n; i++) {
		size_t sz = folio_size(fol[i]);
		size_t have = got > off ? min_t(unsigned long, got - off, sz) : 0;

		if (have < sz)
			memset(folio_address(fol[i]) + have, 0, sz - have);
		off += sz;
	}
	return 0;
}

static void ihfs_read_folios(struct file *file, struct folio **fol, unsigned int n)
{
	int err = ihfs_fill(file, fol, n);
	unsigned int i;

	for (i = 0; i < n; i++)
		folio_end_read(fol[i], err == 0);
}

static int ihfs_read_folio(struct file *file, struct folio *folio)
{
	ihfs_read_folios(file, &folio, 1);
	return 0;
}

/* Does @next go into the same host transfer as the @n folios already in fol[]? */
static bool ihfs_joins(struct folio **fol, unsigned int n, struct folio *next)
{
	return folio_index(next) == folio_index(fol[n - 1]) + folio_nr_pages(fol[n - 1]) &&
	       folio_pos(next) >> IHFS_BLOCK_SHIFT == folio_pos(fol[0]) >> IHFS_BLOCK_SHIFT;
}

static void ihfs_readahead(struct readahead_control *rac)
{
	struct folio *fol[IHFS_BLOCK_PAGES], *f;
	unsigned int n = 0;

	while ((f = readahead_folio(rac))) {
		if (n && !ihfs_joins(fol, n, f)) {
			ihfs_read_folios(rac->file, fol, n);
			n = 0;
		}
		fol[n++] = f;
	}
	if (n)
		ihfs_read_folios(rac->file, fol, n);
}

static int ihfs_write_begin(struct file *file, struct address_space *mapping, loff_t pos, unsigned int len, struct folio **foliop, void **fsdata)
{
	struct folio *folio = __filemap_get_folio(mapping, pos >> PAGE_SHIFT, FGP_WRITEBEGIN, mapping_gfp_mask(mapping));
	int err;

	if (IS_ERR(folio))
		return PTR_ERR(folio);
	*foliop = folio;
	if (folio_test_uptodate(folio) || len == folio_size(folio))
		return 0;
	/* Part of a page: the rest of it must be what the file holds, since the whole page is written back. */
	if (folio_pos(folio) >= i_size_read(mapping->host)) {
		folio_zero_range(folio, 0, folio_size(folio));
	} else {
		err = ihfs_fill(file, &folio, 1);
		if (err) {
			folio_unlock(folio);
			folio_put(folio);
			return err;
		}
	}
	folio_mark_uptodate(folio);
	return 0;
}

static int ihfs_write_end(struct file *file, struct address_space *mapping, loff_t pos, unsigned int len, unsigned int copied, struct folio *folio,
			  void *fsdata)
{
	struct inode *inode = mapping->host;

	if (!folio_test_uptodate(folio)) {
		if (copied < len)
			copied = 0;		/* a whole page that did not arrive whole: retried */
		else
			folio_mark_uptodate(folio);
	}
	if (copied) {
		folio_mark_dirty(folio);
		spin_lock(&inode->i_lock);
		if (pos + copied > i_size_read(inode))
			i_size_write(inode, pos + copied);
		IHFS_I(inode)->wseq++;
		spin_unlock(&inode->i_lock);
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	}
	folio_unlock(folio);
	folio_put(folio);
	return copied;
}

/* Write the folios in fol[0..n) (under writeback, consecutive, inside one 64 KiB block) with one host call, as far as the file reaches. */
static int ihfs_write_folios(struct inode *inode, struct folio **fol, unsigned int n)
{
	struct ihfs_sb *sbi = IHFS_SB(inode->i_sb);
	struct lkl_host_iovec iov[IHFS_BLOCK_PAGES];
	struct lkl_host_fs_request r = { .offset = folio_pos(fol[0]) };
	struct dentry *dentry;
	size_t len = 0;
	unsigned int i, cnt = 0;
	loff_t size;
	char *path;
	int err = 0;

	down_read(&sbi->move);
	size = i_size_read(inode);
	for (i = 0; i < n && folio_pos(fol[i]) < size; i++, cnt++) {
		iov[i].base = folio_address(fol[i]);
		iov[i].len = min_t(loff_t, folio_size(fol[i]), size - folio_pos(fol[i]));
		len += iov[i].len;
	}
	dentry = d_find_alias(inode);		/* none: the file was deleted, nothing can read the data back */
	if (dentry && len) {
		path = ihfs_dentry_path(dentry);
		if (path) {
			err = ihfs_write_iov(path, &r, iov, cnt, len);
			__putname(path);
		} else {
			err = -ENOMEM;
		}
	}
	dput(dentry);
	up_read(&sbi->move);
	if (err)
		mapping_set_error(inode->i_mapping, err);
	ihfs_changed(inode);
	for (i = 0; i < n; i++)
		folio_end_writeback(fol[i]);
	return err;
}

static int ihfs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct folio *fol[IHFS_BLOCK_PAGES], *folio = NULL;
	unsigned int n = 0;
	int error = 0, ret = 0, err;

	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		if (n && !ihfs_joins(fol, n, folio)) {
			err = ihfs_write_folios(mapping->host, fol, n);
			ret = ret ?: err;
			n = 0;
		}
		folio_start_writeback(folio);
		folio_unlock(folio);
		fol[n++] = folio;
	}
	if (n) {
		err = ihfs_write_folios(mapping->host, fol, n);
		ret = ret ?: err;
	}
	return ret ?: error;
}

/*
 * close() and the last reference (which a mapping holds after the descriptor is gone) both write the file back: host calls are by path, and the name is certain
 * to be known only while the file is open.
 */
static int ihfs_flush(struct file *file, fl_owner_t id)
{
	return file->f_mode & FMODE_WRITE ? filemap_write_and_wait(file->f_mapping) : 0;
}

static int ihfs_release(struct inode *inode, struct file *file)
{
	if (file->f_mode & FMODE_WRITE)
		filemap_write_and_wait(inode->i_mapping);
	return 0;
}

/* The host makes the file (or directory) durable: a new size may still be only in its memory. */
static int ihfs_host_fsync(struct file *file)
{
	struct lkl_host_fs_request r = { };
	char *path;
	int err;

	if (d_unlinked(file_dentry(file)))
		return 0;
	path = ihfs_dentry_path(file_dentry(file));
	if (!path)
		return -ENOMEM;
	err = ihfs_call(LKL_HOST_FS_FSYNC, path, &r);
	__putname(path);
	return err;
}

static int ihfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	int err = file_write_and_wait_range(file, start, end);

	return err ? err : ihfs_host_fsync(file);
}

static int ihfs_dir_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	return ihfs_host_fsync(file);
}

static const struct address_space_operations ihfs_aops = {
	.read_folio	= ihfs_read_folio,
	.readahead	= ihfs_readahead,
	.writepages	= ihfs_writepages,
	.dirty_folio	= filemap_dirty_folio,
	.write_begin	= ihfs_write_begin,
	.write_end	= ihfs_write_end,
	.migrate_folio	= filemap_migrate_folio,
};

static const struct file_operations ihfs_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= generic_file_read_iter,
	.write_iter	= generic_file_write_iter,
	.mmap		= generic_file_mmap,
	.open		= ihfs_open,
	.flush		= ihfs_flush,
	.release	= ihfs_release,
	.fsync		= ihfs_fsync,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
};

static const struct file_operations ihfs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= ihfs_readdir,
	.open		= ihfs_open,
	.fsync		= ihfs_dir_fsync,
};

/* ---- mounting ------------------------------------------------------------------------------------------------------------------------------------------- */

enum { Opt_root, Opt_uid, Opt_gid, Opt_write };

static const struct fs_parameter_spec ihfs_param_specs[] = {
	fsparam_string("root", Opt_root),
	fsparam_u32("uid", Opt_uid),
	fsparam_u32("gid", Opt_gid),
	fsparam_flag("write", Opt_write),
	{}
};

static int ihfs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct ihfs_param *p = fc->fs_private;
	struct fs_parse_result result;
	int opt = fs_parse(fc, ihfs_param_specs, param, &result);

	if (opt < 0)
		return opt;			/* -ENOPARAM lets the VFS take `source` and the generic flags */
	switch (opt) {
	case Opt_root: {
		char *s = param->string;
		size_t n = strlen(s);

		if (s[0] != '/')
			return invalf(fc, "innerhostfs: root must be an absolute path");
		while (n > 1 && s[n - 1] == '/')
			n--;
		kfree(p->sb.root);
		p->sb.root = kstrndup(s, n == 1 ? 0 : n, GFP_KERNEL);	/* "/" is the empty root: paths below it start with their own slash */
		if (!p->sb.root)
			return -ENOMEM;
		p->sb.root_len = strlen(p->sb.root);
		/* kstrndup copied the string: the parameter keeps its own for the VFS to free */
		break;
	}
	case Opt_uid:
		p->sb.uid = make_kuid(current_user_ns(), result.uint_32);
		if (!uid_valid(p->sb.uid))
			return invalf(fc, "innerhostfs: invalid uid");
		break;
	case Opt_gid:
		p->sb.gid = make_kgid(current_user_ns(), result.uint_32);
		if (!gid_valid(p->sb.gid))
			return invalf(fc, "innerhostfs: invalid gid");
		break;
	case Opt_write:
		p->write = true;
		break;
	}
	return 0;
}

static bool ihfs_host_writable(void)
{
	struct lkl_host_fs_request r = { };

	return lkl_host_fs_call(LKL_HOST_FS_QUERY, &r) == 0 && (r.result_flags & LKL_HOST_FS_CAP_WRITE);
}

static int ihfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct ihfs_sb *sbi = sb->s_fs_info;
	struct lkl_host_fs_request q = { };
	struct inode *root;
	char *path;
	int err;

	err = lkl_host_fs_call(LKL_HOST_FS_QUERY, &q);
	if (err)
		return err == -ENODEV ? -ENODEV : err;
	if (!(q.result_flags & LKL_HOST_FS_CAP_PRESENT))
		return -ENOSYS;		/* the host backend has no file tree */
	sb->s_magic = INNERHOSTFS_SUPER_MAGIC;
	sb->s_op = &ihfs_sops;
	sb->s_d_op = &ihfs_dentry_ops;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	err = super_setup_bdi(sb);
	if (err)
		return err;
	path = kstrdup(sbi->root_len ? sbi->root : "/", GFP_KERNEL);
	if (!path)
		return -ENOMEM;
	root = ihfs_iget_path(sb, path);
	kfree(path);
	if (IS_ERR(root))
		return PTR_ERR(root);
	if (!S_ISDIR(root->i_mode)) {
		iput(root);
		return -ENOTDIR;
	}
	sb->s_root = d_make_root(root);
	return sb->s_root ? 0 : -ENOMEM;
}

static int ihfs_get_tree(struct fs_context *fc)
{
	struct ihfs_param *p = fc->fs_private;
	struct ihfs_sb *sbi;
	bool explicit_rw = (fc->sb_flags_mask & SB_RDONLY) && !(fc->sb_flags & SB_RDONLY);

	/* Read-only unless asked otherwise and the backend can write; an explicit ro always wins. */
	if (!(fc->sb_flags & SB_RDONLY) && !(p->write || explicit_rw))
		fc->sb_flags |= SB_RDONLY;
	if (!(fc->sb_flags & SB_RDONLY) && !ihfs_host_writable())
		fc->sb_flags |= SB_RDONLY;
	sbi = kmemdup(&p->sb, sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	if (p->sb.root) {
		sbi->root = kstrdup(p->sb.root, GFP_KERNEL);
		if (!sbi->root) {
			kfree(sbi);
			return -ENOMEM;
		}
	} else
		sbi->root = kstrdup("", GFP_KERNEL);
	sbi->write = !(fc->sb_flags & SB_RDONLY);
	init_rwsem(&sbi->move);
	fc->s_fs_info = sbi;
	return get_tree_nodev(fc, ihfs_fill_super);
}

static int ihfs_reconfigure(struct fs_context *fc)
{
	/* mount -o remount,rw: allowed when the backend can write. */
	if (!(fc->sb_flags & SB_RDONLY) && (fc->sb_flags_mask & SB_RDONLY) && !ihfs_host_writable())
		return -EROFS;
	sync_filesystem(fc->root->d_sb);
	return 0;
}

static void ihfs_fc_free(struct fs_context *fc)
{
	struct ihfs_param *p = fc->fs_private;
	struct ihfs_sb *sbi = fc->s_fs_info;

	if (sbi) {
		kfree(sbi->root);
		kfree(sbi);
	}
	if (p) {
		kfree(p->sb.root);
		kfree(p);
	}
}

static const struct fs_context_operations ihfs_context_ops = {
	.parse_param	= ihfs_parse_param,
	.get_tree	= ihfs_get_tree,
	.reconfigure	= ihfs_reconfigure,
	.free		= ihfs_fc_free,
};

static int ihfs_init_fs_context(struct fs_context *fc)
{
	struct ihfs_param *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (!p)
		return -ENOMEM;
	p->sb.uid = GLOBAL_ROOT_UID;
	p->sb.gid = GLOBAL_ROOT_GID;
	fc->fs_private = p;
	fc->ops = &ihfs_context_ops;
	return 0;
}

static void ihfs_kill_sb(struct super_block *sb)
{
	struct ihfs_sb *sbi = sb->s_fs_info;

	kill_anon_super(sb);
	if (sbi) {
		kfree(sbi->root);
		kfree(sbi);
	}
}

static struct file_system_type ihfs_type = {
	.owner			= THIS_MODULE,
	.name			= "innerhostfs",
	.init_fs_context	= ihfs_init_fs_context,
	.kill_sb		= ihfs_kill_sb,
	.fs_flags		= FS_RENAME_DOES_D_MOVE,
};
MODULE_ALIAS_FS("innerhostfs");

static void ihfs_inode_init_once(void *foo)
{
	inode_init_once(&((struct ihfs_inode *)foo)->vfs_inode);
}

static int __init ihfs_init(void)
{
	ihfs_inode_cache = kmem_cache_create("innerhostfs_inode", sizeof(struct ihfs_inode), 0, SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT,
					     ihfs_inode_init_once);
	if (!ihfs_inode_cache)
		return -ENOMEM;
	return register_filesystem(&ihfs_type);
}
fs_initcall(ihfs_init);
