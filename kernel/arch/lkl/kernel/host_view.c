// SPDX-License-Identifier: GPL-2.0
/*
 * /proc/host: the guest's view of its host (docs/HOST_VIEW.md).
 *
 *   mem                  the host's memory counters and platform pools
 *   phys                 the host's raw physical memory, read like /dev/mem (stat() reports a character device, which is what tools such as dmidecode insist on): pread/pwrite in chunks of a page or less, lseek,
 *                        mmap of the pages the host VM has a descriptor for; pwrite only with host.phys_rw=1.  A page the host's direct map does not cover reads as EFAULT, a mapping of one fails with ENXIO
 *   proc/<pid>/          one directory per host process, listed fresh on every readdir: name, state, nthreads, mem, maps, and the backend's extra fields (titleid ...)
 *   active               the foreground host process: "<pid> <name>"; writing a pid switches it (when the backend can)
 *
 * Every file is backed by one core operation (LKL_CTL_HOST_*, asm/host_view.h) through the host op `host_ctl`.  A file whose operation the host backend does not provide
 * (ENOSYS at probe time) is not created.  The calls release the CPU lease while the host works.  The backend, not this file, refuses an unmapped physical page (docs/HOST_VIEW.md).
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/sched/signal.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <asm/cpu.h>
#include <asm/cpu_acct.h>
#include <asm/host_ops.h>
#include <asm/host_view.h>
#include "../../../fs/proc/internal.h"

/* Boot option host.phys_rw=1: allow pwrite and writable mmap of /proc/host/phys (default 0: read-only).  A __setup, not a module_param: a built-in's parameter prefix is its object name. */
static bool phys_rw;

static int __init host_phys_rw_setup(char *str)
{
	return kstrtobool(str, &phys_rw) == 0;
}
__setup("host.phys_rw=", host_phys_rw_setup);

/* ---- the host call -------------------------------------------------------------------------------------------------------------------------------------- */

/* The core returns FreeBSD errno values (positive in the op, negated by the host op). */
static int host_errno(int e)
{
	if (e >= 0)
		return e;
	switch (-e) {
	case 78: return -ENOSYS;
	case 35: return -EAGAIN;
	case 45: return -EOPNOTSUPP;
	default: return e;	/* 1..34 are shared (EPERM, ENOENT, ESRCH, ENXIO, ENOMEM, EFAULT, EBUSY, ENODEV, EINVAL ...) */
	}
}

static int host_call(unsigned int op, void *args)
{
	int r;

	if (!lkl_ops->host_ctl)
		return -ENOSYS;
#ifdef CONFIG_LKL_SMP
	{
		struct lkl_hostop_park state;

		if (lkl_cpu_hostop_release(&state)) {
			r = lkl_ops->host_ctl(op, args);
			lkl_cpu_hostop_reacquire(&state);
			return host_errno(r);
		}
	}
#endif
	r = LKL_CPU_HOSTOP(101, lkl_ops->host_ctl(op, args));
	return host_errno(r);
}

#define ARGS_INIT(a) do { memset(&(a), 0, sizeof(a)); (a).size = sizeof(a); } while (0)

/* ---- mem ----------------------------------------------------------------------------------------------------------------------------------------------- */

static int mem_show(struct seq_file *m, void *unused)
{
	struct lkl_ctl_host_mem_args a;
	unsigned int i;
	int err;

	ARGS_INIT(a);
	err = host_call(LKL_CTL_HOST_MEM, &a);
	if (err)
		return err;
	seq_printf(m, "PageSize:     %llu\n", a.info.page_size);
	if (a.info.valid & LKL_HOST_MEM_V_TOTAL)
		seq_printf(m, "PagesTotal:   %llu\n", a.info.total_pages);
	if (a.info.valid & LKL_HOST_MEM_V_FREE)
		seq_printf(m, "PagesFree:    %llu\n", a.info.free_pages);
	if (a.info.valid & LKL_HOST_MEM_V_WIRED)
		seq_printf(m, "PagesWired:   %llu\n", a.info.wired_pages);
	for (i = 0; i < a.info.npools && i < LKL_HOST_POOL_MAX; i++) {
		const struct lkl_host_pool *p = &a.info.pool[i];
		char name[17];

		memcpy(name, p->name, 16);
		name[16] = 0;
		if (p->valid & LKL_HOST_POOL_V_TOTAL)
			seq_printf(m, "%sTotal:   %llu bytes\n", name, p->total);
		if (p->valid & LKL_HOST_POOL_V_FREE)
			seq_printf(m, "%sFree:    %llu bytes\n", name, p->free);
		if (p->valid & LKL_HOST_POOL_V_LARGEST)
			seq_printf(m, "%sLargest: %llu bytes\n", name, p->largest);
	}
	return 0;
}

/* ---- phys ---------------------------------------------------------------------------------------------------------------------------------------------- */

static u64 phys_max, phys_alias_base;
static unsigned long phys_alias_pfn, phys_alias_pages;

bool lkl_host_phys_pfn(unsigned long pfn)
{
	return pfn - phys_alias_pfn < phys_alias_pages;
}
static bool phys_can_write;

static ssize_t phys_rw_chunks(struct file *file, char __user *ubuf, const char __user *wbuf, size_t count, loff_t *ppos, bool write)
{
	struct lkl_ctl_host_phys_args a;
	size_t done = 0;
	void *bounce;
	int err = 0;

	if (write && (!phys_rw || !phys_can_write))
		return -EPERM;
	if (*ppos < 0 || (u64)*ppos >= phys_max)
		return write ? -ENOSPC : 0;
	if (count > phys_max - *ppos)
		count = phys_max - *ppos;
	bounce = (void *)__get_free_page(GFP_KERNEL);
	if (!bounce)
		return -ENOMEM;
	while (done < count) {
		size_t n = min_t(size_t, count - done, PAGE_SIZE - ((*ppos) & (PAGE_SIZE - 1)));

		if (fatal_signal_pending(current) || (done && signal_pending(current)))
			break;
		if (write && copy_from_user(bounce, wbuf + done, n)) {
			err = -EFAULT;
			break;
		}
		ARGS_INIT(a);
		a.pa = *ppos;
		a.buf = (unsigned long)bounce;
		a.len = n;
		err = host_call(write ? LKL_CTL_HOST_PHYS_WRITE : LKL_CTL_HOST_PHYS_READ, &a);
		if (err)
			break;
		if (!write && copy_to_user(ubuf + done, bounce, n)) {
			err = -EFAULT;
			break;
		}
		*ppos += n;
		done += n;
		cond_resched();
	}
	free_page((unsigned long)bounce);
	return done ? done : err;
}

static ssize_t phys_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	return phys_rw_chunks(file, buf, NULL, count, ppos, false);
}

static ssize_t phys_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	return phys_rw_chunks(file, NULL, buf, count, ppos, true);
}

static loff_t phys_llseek(struct file *file, loff_t off, int whence)
{
	return generic_file_llseek_size(file, off, whence, phys_max, phys_max);
}

static vm_fault_t phys_fault(struct vm_fault *vmf)
{
	/* The Linux-visible alias of host physical address pa is phys_alias_base + pa; the core's projection resolves it to the host page. */
	unsigned long pfn = (phys_alias_base >> PAGE_SHIFT) + vmf->pgoff;

	if ((u64)vmf->pgoff << PAGE_SHIFT >= phys_max)
		return VM_FAULT_SIGBUS;
	return vmf_insert_pfn(vmf->vma, vmf->address, pfn);
}

static const struct vm_operations_struct phys_vm_ops = {
	.fault = phys_fault,
};

/* Ask the host whether the alias can enter every page of [pgoff, pgoff + pages): a page with no host vm_page would bus-error the reader on first touch. */
static int phys_mappable(unsigned long pgoff, unsigned long pages)
{
	while (pages) {
		struct lkl_ctl_host_phys_map_args a;
		unsigned long n = min_t(unsigned long, pages, LKL_HOST_PHYS_MAP_PAGES);
		int err;

		if (fatal_signal_pending(current))
			return -EINTR;
		ARGS_INIT(a);
		a.pa = (u64)pgoff << PAGE_SHIFT;
		a.npages = n;
		err = host_call(LKL_CTL_HOST_PHYS_MAPPABLE, &a);
		if (err)
			return err;
		pgoff += n;
		pages -= n;
		cond_resched();
	}
	return 0;
}

static int phys_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long pages = (vma->vm_end - vma->vm_start) >> PAGE_SHIFT;
	int err;

	if (vma->vm_pgoff + pages < vma->vm_pgoff || ((u64)(vma->vm_pgoff + pages)) << PAGE_SHIFT > phys_max)
		return -EINVAL;
	if (vma->vm_flags & VM_WRITE) {
		if (!phys_rw || !phys_can_write)
			return -EPERM;
		if (!(vma->vm_flags & VM_SHARED))
			return -EINVAL;		/* a private writable pfn mapping would copy-on-write host memory into guest RAM */
	}
	err = phys_mappable(vma->vm_pgoff, pages);
	if (err)
		return err;
	vm_flags_set(vma, VM_PFNMAP | VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	vm_flags_clear(vma, VM_MAYEXEC | VM_EXEC);
	if (!phys_rw || !phys_can_write)
		vm_flags_clear(vma, VM_MAYWRITE);
	vma->vm_ops = &phys_vm_ops;
	return 0;
}

/*
 * stat() of the file says "character device", like /dev/mem.  dmidecode (and others) run as root refuse a memory file that is not S_ISCHR ("Can't read memory from ...") before they read a
 * byte.  Only the reported mode changes: the inode stays a regular proc file (the proc code binds its file operations by S_ISREG), so open/read/lseek/mmap are the proc_ops below.
 */
static int phys_getattr(struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, u32 request_mask, unsigned int query_flags)
{
	generic_fillattr(idmap, request_mask, d_inode(path->dentry), stat);
	stat->mode = (stat->mode & ~S_IFMT) | S_IFCHR;
	return 0;
}

static struct inode_operations phys_iops;

static const struct proc_ops phys_proc_ops = {
	.proc_flags = PROC_ENTRY_PERMANENT,
	.proc_read = phys_read,
	.proc_write = phys_write,
	.proc_lseek = phys_llseek,
	.proc_mmap = phys_mmap,
};

/* ---- active ---------------------------------------------------------------------------------------------------------------------------------------------- */

static int active_show(struct seq_file *m, void *unused)
{
	struct lkl_ctl_host_active_args a;
	int err;

	ARGS_INIT(a);
	err = host_call(LKL_CTL_HOST_ACTIVE_GET, &a);
	if (err)
		return err;
	a.name[LKL_HOST_NAME_MAX - 1] = 0;
	seq_printf(m, "%u %s\n", a.pid, a.name);
	return 0;
}

static int active_open(struct inode *inode, struct file *file)
{
	return single_open(file, active_show, NULL);
}

static ssize_t active_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct lkl_ctl_host_active_args a;
	char tmp[16];
	unsigned int pid;
	int err;

	if (count == 0 || count >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, count))
		return -EFAULT;
	tmp[count] = 0;
	err = kstrtouint(strim(tmp), 10, &pid);
	if (err)
		return err;
	ARGS_INIT(a);
	a.pid = pid;
	err = host_call(LKL_CTL_HOST_ACTIVE_SET, &a);
	return err ? err : count;
}

static const struct proc_ops active_proc_ops = {
	.proc_flags = PROC_ENTRY_PERMANENT,
	.proc_open = active_open,
	.proc_read = seq_read,
	.proc_write = active_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ---- proc/<pid>/ ------------------------------------------------------------------------------------------------------------------------------------------ */

enum { F_NAME, F_STATE, F_NTHREADS, F_MEM, F_MAPS, F_FIXED, F_EXTRA = 16 };
static const char *const fixed_names[F_FIXED] = { "name", "state", "nthreads", "mem", "maps" };

static unsigned long pack(u32 pid, unsigned int kind)
{
	return ((unsigned long)pid << 8) | kind;
}

static int get_info(u32 pid, struct lkl_ctl_host_proc_info_args *a)
{
	ARGS_INIT(*a);
	a->pid = pid;
	return host_call(LKL_CTL_HOST_PROC_INFO, a);
}

static char *cstr(char *dst, const char *src, size_t cap)
{
	memcpy(dst, src, cap);
	dst[cap - 1] = 0;
	return dst;
}

static const char *state_str(u32 s)
{
	return s == LKL_HOST_PS_NORMAL ? "R (normal)" : s == LKL_HOST_PS_ZOMBIE ? "Z (zombie)" : "N (new)";
}

/* The maps snapshot: the whole map in 64-entry windows, restarted when its change stamp moves between windows (bounded). */
#define MAPS_WINDOW 64u
#define MAPS_MAX 262144u

static struct lkl_host_map_entry *maps_snapshot(u32 pid, u32 *count)
{
	struct lkl_host_map_entry *all = NULL;
	unsigned int attempt;

	for (attempt = 0; attempt < 8; attempt++) {
		struct lkl_ctl_host_proc_maps_args a;
		u32 have = 0, total = 0;
		u64 gen = 0;
		bool again = false;
		int err;

		kvfree(all);
		all = NULL;
		do {
			struct lkl_host_map_entry *win = kmalloc_array(MAPS_WINDOW, sizeof(*win), GFP_KERNEL);

			if (!win)
				return ERR_PTR(-ENOMEM);
			ARGS_INIT(a);
			a.pid = pid;
			a.max = MAPS_WINDOW;
			a.buf = (unsigned long)win;
			a.skip = have;
			err = host_call(LKL_CTL_HOST_PROC_MAPS, &a);
			if (err) {
				kfree(win);
				kvfree(all);
				return ERR_PTR(err);
			}
			if (have && a.gen != gen) {
				kfree(win);
				again = true;
				break;
			}
			gen = a.gen;
			total = min(a.total, MAPS_MAX);
			if (!all) {
				all = kvmalloc_array(total ? total : 1, sizeof(*all), GFP_KERNEL);
				if (!all) {
					kfree(win);
					return ERR_PTR(-ENOMEM);
				}
			}
			if (a.count > total - have)
				a.count = total - have;
			memcpy(&all[have], win, a.count * sizeof(*win));
			have += a.count;
			kfree(win);
			if (a.count == 0)
				break;
		} while (have < total);
		if (!again) {
			*count = have;
			return all;
		}
	}
	kvfree(all);
	return ERR_PTR(-EAGAIN);
}

static int maps_show(struct seq_file *m, void *unused)
{
	u32 pid = (unsigned long)m->private >> 8, n = 0, i;
	struct lkl_host_map_entry *e = maps_snapshot(pid, &n);

	if (IS_ERR(e))
		return PTR_ERR(e);
	for (i = 0; i < n; i++) {
		char name[LKL_HOST_MAP_NAME_MAX + 1];

		cstr(name, e[i].name, sizeof(e[i].name));
		seq_setwidth(m, 25 + sizeof(void *) * 6 - 1);
		seq_printf(m, "%08llx-%08llx %c%c%c%c %08llx 00:00 %llu ", e[i].start, e[i].end,
			   e[i].prot & LKL_HOST_MAP_R ? 'r' : '-', e[i].prot & LKL_HOST_MAP_W ? 'w' : '-',
			   e[i].prot & LKL_HOST_MAP_X ? 'x' : '-', e[i].flags & LKL_HOST_MAP_F_SHARED ? 's' : 'p',
			   e[i].offset, e[i].inode);
		if (name[0]) {
			seq_pad(m, ' ');
			seq_puts(m, name);
		}
		seq_putc(m, '\n');
	}
	kvfree(e);
	return 0;
}

static int pidfile_show(struct seq_file *m, void *unused)
{
	unsigned long key = (unsigned long)m->private;
	u32 pid = key >> 8;
	unsigned int kind = key & 0xff, i;
	struct lkl_ctl_host_proc_info_args *a;
	char tmp[64];
	int err;

	if (kind == F_MAPS)
		return maps_show(m, unused);
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	err = get_info(pid, a);
	if (err) {
		kfree(a);
		return err;
	}
	switch (kind) {
	case F_NAME:
		seq_printf(m, "%s\n", cstr(tmp, a->info.name, LKL_HOST_NAME_MAX));
		break;
	case F_STATE:
		seq_printf(m, "%s\n", state_str(a->info.state));
		break;
	case F_NTHREADS:
		seq_printf(m, "%u\n", a->info.nthreads);
		break;
	case F_MEM:
		for (i = 0; i < a->info.nmem && i < LKL_HOST_PROC_MEMT_MAX; i++) {
			char nm[17];

			memcpy(nm, a->info.mem[i].name, 16);
			nm[16] = 0;
			seq_printf(m, "%s: %llu\n", nm, a->info.mem[i].bytes);
		}
		break;
	default:
		i = kind - F_EXTRA;
		if (i >= a->info.nextra || i >= LKL_HOST_PROC_EXTRA_MAX) {
			err = -ENOENT;
			break;
		}
		{
			char val[49];

			memcpy(val, a->info.extra[i].value, 48);
			val[48] = 0;
			seq_printf(m, "%s\n", val);
		}
	}
	kfree(a);
	return err;
}

static int pidfile_open(struct inode *inode, struct file *file)
{
	return single_open_size(file, pidfile_show, inode->i_private, PAGE_SIZE);
}

static const struct file_operations pidfile_fops = {
	.open = pidfile_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct dentry_operations host_dentry_ops = {
	.d_delete = always_delete_dentry,
};

static struct inode *host_new_inode(struct super_block *sb, umode_t mode, unsigned long key)
{
	struct inode *inode = new_inode(sb);

	if (!inode)
		return NULL;
	inode->i_ino = get_next_ino();
	inode->i_mode = mode;
	inode->i_private = (void *)key;
	simple_inode_init_ts(inode);
	return inode;
}

/* proc/<pid>/ directory */
static const struct inode_operations pid_dir_iops;
static const struct file_operations pid_dir_fops;

static struct dentry *pid_dir_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	u32 pid = (unsigned long)dir->i_private >> 8;
	unsigned int kind = F_FIXED, i;
	struct lkl_ctl_host_proc_info_args *a;
	struct inode *inode;
	int err;

	for (i = 0; i < F_FIXED; i++)
		if (dentry->d_name.len == strlen(fixed_names[i]) && !memcmp(dentry->d_name.name, fixed_names[i], dentry->d_name.len))
			kind = i;
	if (kind == F_FIXED) {		/* a backend extra */
		a = kzalloc(sizeof(*a), GFP_KERNEL);
		if (!a)
			return ERR_PTR(-ENOMEM);
		err = get_info(pid, a);
		if (!err)
			for (i = 0; i < a->info.nextra && i < LKL_HOST_PROC_EXTRA_MAX; i++) {
				char nm[17];

				memcpy(nm, a->info.extra[i].name, 16);
				nm[16] = 0;
				if (dentry->d_name.len == strlen(nm) && !memcmp(dentry->d_name.name, nm, dentry->d_name.len))
					kind = F_EXTRA + i;
			}
		kfree(a);
		if (kind == F_FIXED)
			return d_splice_alias(NULL, dentry);
	}
	inode = host_new_inode(dir->i_sb, S_IFREG | 0444, pack(pid, kind));
	if (!inode)
		return ERR_PTR(-ENOMEM);
	inode->i_fop = &pidfile_fops;
	d_set_d_op(dentry, &host_dentry_ops);
	return d_splice_alias(inode, dentry);
}

static int pid_dir_readdir(struct file *file, struct dir_context *ctx)
{
	u32 pid = (unsigned long)file_inode(file)->i_private >> 8;
	struct lkl_ctl_host_proc_info_args *a;
	unsigned int i, nextra = 0;
	char nm[17];
	int err;

	if (!dir_emit_dots(file, ctx))
		return 0;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	err = get_info(pid, a);
	if (err) {
		kfree(a);
		return err;
	}
	nextra = min_t(u32, a->info.nextra, LKL_HOST_PROC_EXTRA_MAX);
	for (i = ctx->pos - 2; i < F_FIXED + nextra; i++, ctx->pos++) {
		const char *name;

		if (i < F_FIXED) {
			name = fixed_names[i];
		} else {
			memcpy(nm, a->info.extra[i - F_FIXED].name, 16);
			nm[16] = 0;
			name = nm;
		}
		if (!dir_emit(ctx, name, strlen(name), 0x20000000 + pid * 32 + i, DT_REG))
			break;
	}
	kfree(a);
	return 0;
}

static const struct inode_operations pid_dir_iops = {
	.lookup = pid_dir_lookup,
};

static const struct file_operations pid_dir_fops = {
	.read = generic_read_dir,
	.iterate_shared = pid_dir_readdir,
	.llseek = generic_file_llseek,
};

/* proc/ : the pids, fresh on every readdir and lookup */
static struct dentry *procdir_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct lkl_ctl_host_proc_info_args *a;
	struct inode *inode;
	unsigned int pid;
	char tmp[16];
	int err;

	if (dentry->d_name.len >= sizeof(tmp))
		return d_splice_alias(NULL, dentry);
	memcpy(tmp, dentry->d_name.name, dentry->d_name.len);
	tmp[dentry->d_name.len] = 0;
	if (kstrtouint(tmp, 10, &pid))
		return d_splice_alias(NULL, dentry);
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return ERR_PTR(-ENOMEM);
	err = get_info(pid, a);
	kfree(a);
	if (err)
		return d_splice_alias(NULL, dentry);
	inode = host_new_inode(dir->i_sb, S_IFDIR | 0555, pack(pid, 0));
	if (!inode)
		return ERR_PTR(-ENOMEM);
	inode->i_op = &pid_dir_iops;
	inode->i_fop = &pid_dir_fops;
	set_nlink(inode, 2);
	d_set_d_op(dentry, &host_dentry_ops);
	return d_splice_alias(inode, dentry);
}

#define LIST_WINDOW 128u

static int procdir_readdir(struct file *file, struct dir_context *ctx)
{
	if (!dir_emit_dots(file, ctx))
		return 0;
	for (;;) {
		struct lkl_ctl_host_proc_list_args a;
		u32 *pids = kmalloc_array(LIST_WINDOW, sizeof(u32), GFP_KERNEL);
		unsigned int i;
		int err;

		if (!pids)
			return -ENOMEM;
		ARGS_INIT(a);
		a.buf = (unsigned long)pids;
		a.max = LIST_WINDOW;
		a.skip = ctx->pos - 2;		/* the list is a fresh snapshot each call; a position is an index into it */
		err = host_call(LKL_CTL_HOST_PROC_LIST, &a);
		if (err) {
			kfree(pids);
			return err;
		}
		for (i = 0; i < a.count; i++) {
			char name[12];
			int len = scnprintf(name, sizeof(name), "%u", pids[i]);

			if (!dir_emit(ctx, name, len, 0x20000000 + pids[i] * 32, DT_DIR)) {
				kfree(pids);
				return 0;
			}
			ctx->pos++;
		}
		kfree(pids);
		if (a.count < LIST_WINDOW)
			return 0;
	}
}

static const struct inode_operations procdir_iops = {
	.lookup = procdir_lookup,
};

static const struct file_operations procdir_fops = {
	.read = generic_read_dir,
	.iterate_shared = procdir_readdir,
	.llseek = generic_file_llseek,
};

/* ---- setup ----------------------------------------------------------------------------------------------------------------------------------------------- */

static int __init host_view_init(void)
{
	struct proc_dir_entry *dir, *pde;
	struct lkl_ctl_host_phys_info_args pi;
	struct lkl_ctl_host_proc_list_args pl;
	struct lkl_ctl_host_active_args ac;
	struct lkl_ctl_host_mem_args *ma;
	int err;

	if (!lkl_ops->host_ctl) {
		pr_info("host_view: no host_ctl host op: no /proc/host\n");
		return 0;
	}
	dir = proc_mkdir("host", NULL);
	if (!dir)
		return 0;

	ma = kzalloc(sizeof(*ma), GFP_KERNEL);
	if (ma) {
		ma->size = sizeof(*ma);
		if (host_call(LKL_CTL_HOST_MEM, ma) != -ENOSYS)
			proc_create_single("mem", 0444, dir, mem_show);
		kfree(ma);
	}
	pr_info("host_view: /proc/host created\n");

	ARGS_INIT(pi);
	err = host_call(LKL_CTL_HOST_PHYS_INFO, &pi);
	if (!err) {
		phys_max = pi.phys_max;
		phys_alias_base = pi.alias_base;
		phys_alias_pfn = pi.alias_base >> PAGE_SHIFT;
		phys_alias_pages = pi.alias_len >> PAGE_SHIFT;
		phys_can_write = pi.caps & LKL_HOST_PHYS_C_WRITE;
		pde = proc_create("phys", 0600, dir, &phys_proc_ops);
		if (pde) {
			proc_set_size(pde, phys_max);
			phys_iops = *pde->proc_iops;	/* proc's setattr stays; only the reported mode changes */
			phys_iops.getattr = phys_getattr;
			pde->proc_iops = &phys_iops;
		}
	}

	ARGS_INIT(pl);
	err = host_call(LKL_CTL_HOST_PROC_LIST, &pl);	/* max 0: only the support probe */
	if (err != -ENOSYS) {
		pde = proc_mkdir("proc", dir);
		if (pde) {
			pde->proc_iops = &procdir_iops;
			pde->proc_dir_ops = &procdir_fops;
		}
	}

	ARGS_INIT(ac);
	err = host_call(LKL_CTL_HOST_ACTIVE_GET, &ac);
	if (err != -ENOSYS)
		proc_create("active", 0644, dir, &active_proc_ops);
	return 0;
}
late_initcall(host_view_init);
