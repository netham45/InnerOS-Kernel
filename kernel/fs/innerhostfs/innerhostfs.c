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
 * here beyond read-only and the execute bit (the host enforces its own on the call).  Reads and writes go through the guest's page cache; writes are written
 * through to the host at once.
 */
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/writeback.h>
#include <asm/hostfs.h>
#include "innerhostfs.h"

#define IHFS_DIR_BUF	(32 * 1024)
#define IHFS_RA_FOLIOS	32

struct ihfs_sb {
	char *root;			/* host path of the mount's root, no trailing slash ("" = "/") */
	size_t root_len;
	kuid_t uid;
	kgid_t gid;
	bool write;			/* requested by an option */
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

static char *ihfs_inode_path(struct inode *inode)
{
	struct dentry *dentry = d_find_alias(inode);
	char *name;

	if (!dentry)
		return NULL;
	name = ihfs_dentry_path(dentry);
	dput(dentry);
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

static int ihfs_call(int op, const char *path, struct lkl_host_fs_request *r)
{
	int err;

	r->path = path;
	err = lkl_host_fs_call(op, r);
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

static void ihfs_refresh(struct inode *inode, const struct lkl_host_fs_stat *st)
{
	struct ihfs_inode *hi = IHFS_I(inode);
	bool changed = false;

	spin_lock(&inode->i_lock);
	if (S_ISREG(inode->i_mode) &&
	    (hi->hsize != st->size || hi->hmtime_sec != st->mtime_sec || hi->hmtime_nsec != st->mtime_nsec))
		changed = true;
	hi->hsize = st->size;
	hi->hmtime_sec = st->mtime_sec;
	hi->hmtime_nsec = st->mtime_nsec;
	inode->i_mode = (inode->i_mode & S_IFMT) | (st->mode & ~S_IFMT & 07777);
	set_nlink(inode, st->nlink ? st->nlink : 1);
	inode_set_atime(inode, st->atime_sec, st->atime_nsec);
	inode_set_mtime(inode, st->mtime_sec, st->mtime_nsec);
	inode_set_ctime(inode, st->ctime_sec, st->ctime_nsec);
	i_size_write(inode, st->size);
	inode->i_blocks = st->blocks;
	spin_unlock(&inode->i_lock);
	if (changed)
		invalidate_mapping_pages(inode->i_mapping, 0, -1);	/* clean pages only; our own writes are written through */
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

static struct inode *ihfs_iget(struct super_block *sb, const struct lkl_host_fs_stat *st)
{
	struct ihfs_key key = { .ino = st->ino, .dev = st->dev, .st = st };
	struct inode *inode = iget5_locked(sb, (unsigned long)(st->ino ^ (st->dev << 24)), ihfs_test, ihfs_set, &key);

	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (inode->i_state & I_NEW)
		unlock_new_inode(inode);
	ihfs_refresh(inode, st);
	return inode;
}

static struct inode *ihfs_iget_path(struct super_block *sb, const char *path)
{
	struct lkl_host_fs_stat st;
	int err = ihfs_stat(path, &st);

	if (err)
		return ERR_PTR(err);
	return ihfs_iget(sb, &st);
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
	char *path;
	int err, ok = 1;

	if (flags & LOOKUP_RCU)
		return -ECHILD;
	if (IS_ROOT(dentry))
		return 1;
	path = ihfs_dentry_path(dentry);
	if (!path)
		return 1;
	err = ihfs_stat(path, &st);
	__putname(path);
	inode = d_inode(dentry);
	if (!inode)
		return err == -ENOENT ? 1 : 0;			/* a negative dentry stays valid while the name is absent */
	if (err)
		return err == -ENOENT ? 0 : 1;			/* gone; any other error keeps the dentry (the use will report it) */
	if (inode->i_ino != st.ino || IHFS_I(inode)->dev != st.dev || (inode->i_mode & S_IFMT) != (st.mode & S_IFMT))
		ok = 0;
	else
		ihfs_refresh(inode, &st);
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
	return ihfs_simple(LKL_HOST_FS_UNLINK, dentry);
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
	err = ihfs_call(LKL_HOST_FS_RENAME, from, &r);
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
	struct lkl_host_fs_stat st;
	char *name = ihfs_dentry_path(dentry);

	if (name) {
		if (ihfs_stat(name, &st) == 0 && st.ino == inode->i_ino && IHFS_I(inode)->dev == st.dev)
			ihfs_refresh(inode, &st);
		__putname(name);
	}
	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);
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
		struct lkl_host_fs_request r = { .offset = attr->ia_size };

		if (S_ISREG(inode->i_mode)) {
			char *path = ihfs_dentry_path(dentry);

			if (!path)
				return -ENOMEM;
			err = ihfs_call(LKL_HOST_FS_TRUNCATE, path, &r);
			__putname(path);
			if (err)
				return err;
		}
		if (attr->ia_size != i_size_read(inode))
			truncate_setsize(inode, attr->ia_size);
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
	struct lkl_host_fs_stat st;
	char *path = ihfs_dentry_path(file_dentry(file));
	int err;

	if (!path)
		return -ENOMEM;
	if (file->f_mode & FMODE_WRITE)
		r.flags = LKL_HOST_FS_O_RDWR;
	err = ihfs_call(LKL_HOST_FS_OPEN, path, &r);	/* the host's own verdict on this open */
	if (!err && ihfs_stat(path, &st) == 0 && st.ino == inode->i_ino && IHFS_I(inode)->dev == st.dev)
		ihfs_refresh(inode, &st);			/* close-to-open: a host change shows from here */
	__putname(path);
	return err;
}

static char *ihfs_file_path(struct file *file, struct inode *inode)
{
	return file ? ihfs_dentry_path(file_dentry(file)) : ihfs_inode_path(inode);
}

/* Read the folios in fol[0..n) (consecutive, locked, not uptodate) with one host call and finish them. */
static void ihfs_read_folios(struct file *file, struct inode *inode, struct folio **fol, unsigned int n)
{
	struct lkl_host_iovec iov[IHFS_RA_FOLIOS];
	struct lkl_host_fs_request r = { .offset = folio_pos(fol[0]), .iov = iov, .iovcnt = n };
	unsigned long got = 0, off;
	char *path = ihfs_file_path(file, inode);
	unsigned int i;
	int err = -ENOMEM;

	if (path) {
		for (i = 0; i < n; i++) {
			iov[i].base = folio_address(fol[i]);
			iov[i].len = folio_size(fol[i]);
			r.length += folio_size(fol[i]);
		}
		err = ihfs_call(LKL_HOST_FS_READ, path, &r);
		__putname(path);
		got = r.length;
	}
	for (i = 0, off = 0; i < n; i++) {
		size_t sz = folio_size(fol[i]);
		size_t have = err ? 0 : (got > off ? min_t(unsigned long, got - off, sz) : 0);

		if (!err && have < sz)
			memset(folio_address(fol[i]) + have, 0, sz - have);	/* the host file is shorter than the cache believed: zeros past its end */
		folio_end_read(fol[i], err == 0);
		off += sz;
	}
}

static int ihfs_read_folio(struct file *file, struct folio *folio)
{
	ihfs_read_folios(file, folio->mapping->host, &folio, 1);
	return 0;
}

static void ihfs_readahead(struct readahead_control *rac)
{
	struct folio *fol[IHFS_RA_FOLIOS], *f;
	unsigned int n = 0;

	while ((f = readahead_folio(rac))) {
		if (n && folio_index(f) != folio_index(fol[n - 1]) + folio_nr_pages(fol[n - 1])) {
			ihfs_read_folios(rac->file, rac->mapping->host, fol, n);
			n = 0;
		}
		fol[n++] = f;
		if (n == IHFS_RA_FOLIOS) {
			ihfs_read_folios(rac->file, rac->mapping->host, fol, n);
			n = 0;
		}
	}
	if (n)
		ihfs_read_folios(rac->file, rac->mapping->host, fol, n);
}

static int ihfs_write_through(struct file *file, struct inode *inode, loff_t pos, void *data, size_t len)
{
	struct lkl_host_iovec iov = { .base = data, .len = len };
	struct lkl_host_fs_request r = { .offset = pos, .iov = &iov, .iovcnt = 1, .length = len };
	char *path = ihfs_file_path(file, inode);
	int err;

	if (!path)
		return -ENOMEM;
	err = ihfs_call(LKL_HOST_FS_WRITE, path, &r);
	__putname(path);
	if (err)
		return err;
	return r.length;
}

static int ihfs_write_begin(struct file *file, struct address_space *mapping, loff_t pos, unsigned int len, struct folio **foliop, void **fsdata)
{
	*foliop = __filemap_get_folio(mapping, pos >> PAGE_SHIFT, FGP_WRITEBEGIN, mapping_gfp_mask(mapping));
	if (IS_ERR(*foliop))
		return PTR_ERR(*foliop);
	return 0;
}

static int ihfs_write_end(struct file *file, struct address_space *mapping, loff_t pos, unsigned int len, unsigned int copied, struct folio *folio,
			  void *fsdata)
{
	struct inode *inode = mapping->host;
	size_t from = offset_in_folio(folio, pos);
	int done = ihfs_write_through(file, inode, pos, folio_address(folio) + from, copied);

	if (done > 0) {
		if (!folio_test_uptodate(folio) && done == folio_size(folio))
			folio_mark_uptodate(folio);
		if (pos + done > i_size_read(inode))
			i_size_write(inode, pos + done);
	}
	folio_unlock(folio);
	folio_put(folio);
	return done;
}

/* A shared mmap dirtied a page: write it back through. */
static int ihfs_writepage(struct page *page, struct writeback_control *wbc)
{
	struct folio *folio = page_folio(page);
	struct inode *inode = folio->mapping->host;
	loff_t pos = folio_pos(folio), size = i_size_read(inode);
	size_t len = folio_size(folio);
	int err = 0;

	if (pos >= size) {
		folio_unlock(folio);
		return 0;
	}
	if (pos + len > size)
		len = size - pos;
	folio_start_writeback(folio);
	err = ihfs_write_through(NULL, inode, pos, folio_address(folio), len);
	if (err != (int)len) {
		mapping_set_error(folio->mapping, err < 0 ? err : -EIO);
		/* the caller cleared the dirty bit; the error is reported through the mapping */
		err = err < 0 ? err : -EIO;
	} else
		err = 0;
	folio_end_writeback(folio);
	folio_unlock(folio);
	return err;
}

static int ihfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	return file_write_and_wait_range(file, start, end);	/* writes are written through; nothing more to flush on the host */
}

static const struct address_space_operations ihfs_aops = {
	.read_folio	= ihfs_read_folio,
	.readahead	= ihfs_readahead,
	.writepage	= ihfs_writepage,
	.dirty_folio	= filemap_dirty_folio,
	.write_begin	= ihfs_write_begin,
	.write_end	= ihfs_write_end,
};

static const struct file_operations ihfs_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= generic_file_read_iter,
	.write_iter	= generic_file_write_iter,
	.mmap		= generic_file_mmap,
	.open		= ihfs_open,
	.fsync		= ihfs_fsync,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
};

static const struct file_operations ihfs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= ihfs_readdir,
	.open		= ihfs_open,
	.fsync		= noop_fsync,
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
