// SPDX-License-Identifier: GPL-2.0
/*
 * Linux files over FreeBSD shared-memory objects (the bridge's window slots and the memfd objects, core/bridge/window.h).
 *
 * Two kinds of file share one implementation:
 *
 *   IMPORT  a FreeBSD server sent an shm object over the bridge.  The core mapped it whole (one slot); the file's pages are that window.  A bridge
 *           disconnect REVOKES it: every mapping is zapped and later faults SIGBUS.  Read-only objects stay read-only.
 *   MEMFD   memfd_create() with the bridge configured.  The core created an anonymous FreeBSD object; the file grows it (never shrinks it) and maps
 *           64 KiB chunks on first touch, so a sparse memfd wires only what is used.  Sealing, truncate, fallocate and read/write behave like a
 *           shmem memfd.  Nothing revokes it: a server disconnect does not affect it.  Sending it over the bridge exports the same FreeBSD object.
 *
 * The file is a pseudo-filesystem file with its own inode, so its address_space owns the VMAs and unmap_mapping_range() can revoke them without touching
 * any other file.  The inode owns the state (a /proc/self/fd reopen shares it) and releases every slot and the object when the inode is evicted, which is
 * after every file and VMA is gone.  mmap makes VM_PFNMAP|VM_IO mappings of window PFNs (the kernel addresses of the kernel mappings, LKL physical ==
 * kernel virtual; no struct page).  The arch has no pte_special: an import rewrites vm_pgoff to the first PFN (what remap_pfn_range does) and a memfd keeps
 * the file offset in vm_pgoff; both are never COW, so vm_normal_page() returns NULL for them.  Mappings of the object are never executable (VM_MAYEXEC cleared:
 * mprotect(+X) fails) and never private-writable; the anonymous private mapping of an untouched memfd range is not a mapping of the object (hostshm_policy.h).  read/write copy through the kernel address.
 */
#include <linux/types.h>
#include <linux/falloc.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/memfd.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/pseudo_fs.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uio.h>
#include <linux/wait.h>
#include <linux/xarray.h>
#include <uapi/linux/fcntl.h>
#include <asm/host_bridge.h>
#include <asm/hostshm.h>
#include <asm/page-mmu.h>
#include "hostshm_policy.h"

#define HOSTSHM_MAGIC 0x4c4b4c53
#define HS_CHUNK_SHIFT 16
#define HS_CHUNK_SIZE (1UL << HS_CHUNK_SHIFT)
#define HS_CHUNK_PAGES (HS_CHUNK_SIZE >> PAGE_SHIFT)

/* A run of consecutive window PFNs that belongs to one file. */
struct hs_area {
	struct rb_node node;
	unsigned long base_pfn;
	unsigned long npages;
	struct lkl_hostshm *hs;
	u64 slot;
};

struct lkl_hostshm {
	struct list_head link;		/* hostshm_files: import files only (revoke by owner) */
	struct hs_area import;		/* IMPORT: the whole object */
	bool memfd;
	bool ro;
	bool revoked;
	unsigned long owner;
	struct inode *inode;
	/* MEMFD */
	u64 obj;			/* the core's object handle */
	u64 obj_size;			/* grown size of the FreeBSD object (a chunk multiple), under lock */
	unsigned int seals;
	struct mutex lock;
	struct xarray chunks;		/* chunk index -> struct hs_area * */
	/* pin_lock is never nested inside lock by a copier; pin/unpin cannot sleep. */
	spinlock_t pin_lock;
	wait_queue_head_t pin_wait;
	unsigned int pins;
	bool pin_blocked;		/* shrink/eviction excludes new kernel copies */
};

static const struct vm_operations_struct hostshm_vm_ops;
static LIST_HEAD(hostshm_files);
static struct rb_root hostshm_areas = RB_ROOT;
static DEFINE_SPINLOCK(hostshm_lock);
static struct vfsmount *hostshm_mnt;
static const struct file_operations hostshm_fops;
static const struct inode_operations hostshm_iops;
static atomic_t hostshm_memfd_on = ATOMIC_INIT(0);

static int hostshm_call(int op, struct lkl_bridge_request *req)
{
	return lkl_bridge_window_call(op, req);
}

static int hostshm_slot_op(int op, u64 slot)
{
	struct lkl_bridge_request req = { .handle = (unsigned long)slot };

	return hostshm_call(op, &req);
}

/* ---- the PFN index: which non-RAM PFNs belong to a live file ------------------------------------------------------------------------------------- */

static void area_insert(struct hs_area *a)
{
	struct rb_node **p = &hostshm_areas.rb_node, *parent = NULL;
	unsigned long flags;

	spin_lock_irqsave(&hostshm_lock, flags);
	while (*p) {
		struct hs_area *o = rb_entry(*p, struct hs_area, node);

		parent = *p;
		p = a->base_pfn < o->base_pfn ? &(*p)->rb_left : &(*p)->rb_right;
	}
	rb_link_node(&a->node, parent, p);
	rb_insert_color(&a->node, &hostshm_areas);
	spin_unlock_irqrestore(&hostshm_lock, flags);
}

static void area_remove(struct hs_area *a)
{
	unsigned long flags;

	spin_lock_irqsave(&hostshm_lock, flags);
	rb_erase(&a->node, &hostshm_areas);
	spin_unlock_irqrestore(&hostshm_lock, flags);
}

/* hostshm_lock held */
static struct hs_area *area_find(unsigned long pfn)
{
	struct rb_node *n = hostshm_areas.rb_node;

	while (n) {
		struct hs_area *a = rb_entry(n, struct hs_area, node);

		if (pfn < a->base_pfn)
			n = n->rb_left;
		else if (pfn - a->base_pfn >= a->npages)
			n = n->rb_right;
		else
			return a;
	}
	return NULL;
}

int lkl_hostshm_window_kaddr(unsigned long pfn, bool write, void **kaddr)
{
	struct lkl_bridge_request req = {
		.offset = pfn << PAGE_SHIFT,
		.flags = write ? 2 : 1,		/* VM_PROT_WRITE / VM_PROT_READ */
	};

	if (pfn < (LKL_GPU_REGION_BASE >> PAGE_SHIFT) ||
	    pfn >= ((LKL_GPU_REGION_BASE + LKL_GPU_REGION_SPAN) >> PAGE_SHIFT))
		return -EFAULT;
	if (hostshm_call(LKL_BRIDGE_OP_WIN_KADDR, &req) || !req.address)
		return -EFAULT;
	*kaddr = (void *)req.address;
	return 0;
}

bool lkl_hostshm_pfn_window(unsigned long pfn)
{
	struct hs_area *a;
	unsigned long flags;
	bool found;

	if (pfn >= (LKL_GPU_REGION_BASE >> PAGE_SHIFT) && pfn < ((LKL_GPU_REGION_BASE + LKL_GPU_REGION_SPAN) >> PAGE_SHIFT))
		return true;		/* the virtio-gpu host-visible region: the core knows which of it is mapped */
	/*
	 * The indexed host windows are outside LKL RAM. Ordinary RAM pages
	 * dominate native quartet faults; looking each one up in the shared
	 * RB tree takes hostshm_lock under the PTE lock (once for each present
	 * granule slot) and serializes independent CPUs. GPU PFNs above retain
	 * their existing priority over the RAM check.
	 */
	if (pfn >= (memory_start >> PAGE_SHIFT) &&
	    pfn < (memory_end >> PAGE_SHIFT))
		return false;
	spin_lock_irqsave(&hostshm_lock, flags);
	a = area_find(pfn);
	found = a && !READ_ONCE(a->hs->revoked);
	spin_unlock_irqrestore(&hostshm_lock, flags);
	return found;
}

void *lkl_hostshm_pfn_kaddr(unsigned long pfn)
{
	return lkl_hostshm_pfn_window(pfn) ? (void *)(pfn << PAGE_SHIFT) : NULL;
}

bool lkl_hostshm_file_is(const struct file *file)
{
	return file && file->f_op == &hostshm_fops;
}

bool lkl_hostshm_file_right(const struct file *file, unsigned int *kind, u64 *handle)
{
	struct lkl_hostshm *hs = file->private_data;

	if (hs->memfd) {
		*kind = LKL_BRIDGE_RIGHT_OBJ;
		*handle = hs->obj;
	} else {
		*kind = LKL_BRIDGE_RIGHT_SHM;
		*handle = hs->import.slot;
	}
	return true;
}

unsigned int *lkl_hostshm_seals_ptr(struct file *file)
{
	struct lkl_hostshm *hs = file->private_data;

	return hs->memfd ? &hs->seals : NULL;
}

/* ---- memfd chunks --------------------------------------------------------------------------------------------------------------------------------- */

static int hostshm_grow_obj(struct lkl_hostshm *hs, u64 size)
{
	u64 want = round_up(size, HS_CHUNK_SIZE);
	struct lkl_bridge_request req = { .handle = (unsigned long)hs->obj, .length = want };
	int err;

	lockdep_assert_held(&hs->lock);
	if (want <= hs->obj_size)
		return 0;
	err = hostshm_call(LKL_BRIDGE_OP_OBJ_RESIZE, &req);
	if (!err)
		hs->obj_size = want;
	return err;
}

/* The chunk covering chunk index `idx`, mapped on first use.  The object is grown to cover every file size, so a chunk inside i_size always maps. */
static struct hs_area *hostshm_chunk(struct lkl_hostshm *hs, unsigned long idx)
{
	struct lkl_bridge_request req = { .handle = (unsigned long)hs->obj, .offset = idx << HS_CHUNK_SHIFT, .length = HS_CHUNK_SIZE };
	struct hs_area *a;
	int err;

	a = xa_load(&hs->chunks, idx);
	if (a)
		return a;
	mutex_lock(&hs->lock);
	a = xa_load(&hs->chunks, idx);
	if (a)
		goto out;
	err = hostshm_grow_obj(hs, (u64)(idx + 1) << HS_CHUNK_SHIFT);
	if (!err)
		err = hostshm_call(LKL_BRIDGE_OP_OBJ_MAP, &req);
	if (err) {
		a = ERR_PTR(err);
		goto out;
	}
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a) {
		(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_RELEASE, req.result_handle);
		a = ERR_PTR(-ENOMEM);
		goto out;
	}
	a->slot = req.result_handle;
	a->base_pfn = req.address >> PAGE_SHIFT;
	a->npages = HS_CHUNK_PAGES;
	a->hs = hs;
	if (xa_is_err(xa_store(&hs->chunks, idx, a, GFP_KERNEL))) {
		(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_RELEASE, a->slot);
		kfree(a);
		a = ERR_PTR(-ENOMEM);
		goto out;
	}
	area_insert(a);
out:
	mutex_unlock(&hs->lock);
	return a;
}

/*
 * Called under the PTE lock.  Verify the exact page: an arbitrary PFNMAP
 * mapping (or a revocable import) must never acquire a host window pointer.
 * The VMA keeps the inode alive; eviction also drains pins before freeing hs.
 */
int lkl_hostshm_user_pin(struct vm_area_struct *vma, unsigned long address,
			 unsigned long pfn, bool write, void **kaddr,
			 struct lkl_hostshm_pin *pin)
{
	struct lkl_hostshm *hs;
	struct hs_area *a;
	unsigned long pgoff, flags;
	int ret = -EFAULT;

	pin->owner = NULL;
	if (!(vma->vm_flags & VM_PFNMAP) || vma->vm_ops != &hostshm_vm_ops ||
	    !(hs = vma->vm_private_data) || !hs->memfd)
		return ret;		/* imports can be revoked independently of the copier */
	pgoff = vma->vm_pgoff + ((address - vma->vm_start) >> PAGE_SHIFT);
	if (pgoff < vma->vm_pgoff)	/* offset overflow must not alias chunk zero */
		return ret;
	spin_lock_irqsave(&hs->pin_lock, flags);
	if (hs->pin_blocked) {
		ret = -EAGAIN;
	} else if (!hs->revoked &&
		   (!write || !(READ_ONCE(hs->seals) & F_SEAL_WRITE)) &&
		   pgoff < (((unsigned long)i_size_read(hs->inode) + PAGE_SIZE - 1) >> PAGE_SHIFT)) {
		a = xa_load(&hs->chunks, pgoff >> (HS_CHUNK_SHIFT - PAGE_SHIFT));
		if (a && pfn == a->base_pfn + (pgoff & (HS_CHUNK_PAGES - 1))) {
			hs->pins++;
			pin->owner = hs;
			*kaddr = (void *)(pfn << PAGE_SHIFT);
			ret = 0;
		}
	}
	spin_unlock_irqrestore(&hs->pin_lock, flags);
	return ret;
}

void lkl_hostshm_user_unpin(struct lkl_hostshm_pin *pin)
{
	struct lkl_hostshm *hs = pin->owner;
	unsigned long flags;
	bool wake;

	spin_lock_irqsave(&hs->pin_lock, flags);
	wake = !--hs->pins;
	pin->owner = NULL;
	if (wake)
		wake_up_all(&hs->pin_wait);
	spin_unlock_irqrestore(&hs->pin_lock, flags);
}

void lkl_hostshm_user_wait(struct vm_area_struct *vma)
{
	struct lkl_hostshm *hs = vma->vm_private_data;

	wait_event(hs->pin_wait, !READ_ONCE(hs->pin_blocked));
}

/* Only the shrink path holds hs->lock; eviction owns the last inode reference. */
static void hostshm_pin_stop(struct lkl_hostshm *hs)
{
	unsigned long flags;

	spin_lock_irqsave(&hs->pin_lock, flags);
	hs->pin_blocked = true;
	spin_unlock_irqrestore(&hs->pin_lock, flags);
	wait_event(hs->pin_wait, !READ_ONCE(hs->pins));
	/* The last unpin's wake must finish before eviction frees this waitqueue. */
	spin_lock_irqsave(&hs->pin_lock, flags);
	spin_unlock_irqrestore(&hs->pin_lock, flags);
}

static void hostshm_pin_resume(struct lkl_hostshm *hs)
{
	unsigned long flags;

	spin_lock_irqsave(&hs->pin_lock, flags);
	hs->pin_blocked = false;
	spin_unlock_irqrestore(&hs->pin_lock, flags);
	wake_up_all(&hs->pin_wait);
}

/* ---- mappings ----------------------------------------------------------------------------------------------------------------------------------------------- */

static vm_fault_t hostshm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct lkl_hostshm *hs = vma->vm_private_data;
	unsigned long pfn;

	if (READ_ONCE(hs->revoked))
		return VM_FAULT_SIGBUS;		/* revoked: like a vanished file page */
	if (hs->memfd) {
		struct hs_area *a;

		if ((vmf->pgoff << PAGE_SHIFT) >= i_size_read(file_inode(vma->vm_file)))
			return VM_FAULT_SIGBUS;	/* beyond the file (it was shrunk) */
		a = hostshm_chunk(hs, vmf->pgoff >> (HS_CHUNK_SHIFT - PAGE_SHIFT));
		if (IS_ERR(a))
			return PTR_ERR(a) == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
		pfn = a->base_pfn + (vmf->pgoff & (HS_CHUNK_PAGES - 1));
	} else {
		pfn = vma->vm_pgoff + ((vmf->address - vma->vm_start) >> PAGE_SHIFT);
		if (pfn < hs->import.base_pfn || pfn - hs->import.base_pfn >= hs->import.npages)
			return VM_FAULT_SIGBUS;	/* beyond the object */
	}
	return vmf_insert_pfn(vma, vmf->address, pfn);
}

static const struct vm_operations_struct hostshm_vm_ops = {
	.fault = hostshm_fault,
};

/* mremap() may grow a mapping of a memfd (a wl_shm pool: the client ftruncates the file, the server mremaps its mapping); the pages beyond the file's size fault SIGBUS like any file's.
 * A window import is fixed-size and stays non-growable. */
bool lkl_hostshm_vma_growable(const struct vm_area_struct *vma)
{
	const struct lkl_hostshm *hs = vma->vm_private_data;

	return vma->vm_ops == &hostshm_vm_ops && hs && hs->memfd;
}

/* A memfd chunk is created when a page of it is first touched (read, write or fault): no chunk in [pgoff, pgoff + pages) means the content there is all zeros. */
static bool hostshm_range_touched(struct lkl_hostshm *hs, unsigned long pgoff, unsigned long pages)
{
	unsigned long first = pgoff >> (HS_CHUNK_SHIFT - PAGE_SHIFT), last = (pgoff + pages - 1) >> (HS_CHUNK_SHIFT - PAGE_SHIFT);
	unsigned long index = first;
	bool touched;

	mutex_lock(&hs->lock);
	touched = xa_find(&hs->chunks, &index, last, XA_PRESENT) != NULL;
	mutex_unlock(&hs->lock);
	return touched;
}

static int hostshm_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct lkl_hostshm *hs = file->private_data;
	unsigned long pages = (vma->vm_end - vma->vm_start) >> PAGE_SHIFT;
	bool private_anon;
	int err;

	if (READ_ONCE(hs->revoked))
		return -EIO;
	private_anon = hostshm_private_anon(vma->vm_flags, hs->memfd, hs->memfd && !hostshm_range_touched(hs, vma->vm_pgoff, pages));
	err = hostshm_exec_check(vma->vm_flags, private_anon);
	if (err)
		return err;			/* data only: the object is writable by a FreeBSD server (an anonymous private mapping is not that object: hostshm_policy.h) */
	if (!(vma->vm_flags & VM_SHARED)) {
		/*
		 * A private mapping of a pfn mapping would be copy-on-write, which vmf_insert_pfn() refuses (BUG): read-only private mappings (a keymap) are
		 * served as pfn mappings and can never become writable.  A private mapping of a memfd that is, or can become, WRITABLE (Qt 5's QML engine maps its
		 * JS stack and GC heap so: memfd_create + ftruncate + mmap(MAP_PRIVATE, PROT_READ|PROT_WRITE or PROT_NONE), later madvise(DONTNEED) / mprotect(RW)) is
		 * served like /dev/zero's (a read-only private mapping keeps its live view of the object): an anonymous private mapping, valid while no chunk of the range was ever touched (the object's content there is zero,
		 * the same as the anonymous pages); the private pages never reach the FreeBSD object, as for any private mapping, and may be executable
		 * (Qt's QML JIT code pages, hostshm_policy.h).  A range with content is refused when writable (a private snapshot of FreeBSD-written pages would need copy-on-write of pfn mappings).
		 */
		if (private_anon) {
			vma_set_anonymous(vma);	/* ordinary anonymous pages: VM_MAYEXEC stays, mprotect(+X) works as for any anonymous mapping */
			return 0;
		}
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;
		vm_flags_clear(vma, VM_MAYWRITE);
	} else if (hs->ro) {
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;		/* a read-only object cannot be mapped shared-writable ... */
		vm_flags_clear(vma, VM_MAYWRITE);	/* ... nor made so later by mprotect */
	}
	if (hs->memfd) {
		err = seal_check_write(hs->seals, vma);
		if (err)
			return err;
		if (hs->seals & F_SEAL_FUTURE_WRITE)
			vm_flags_clear(vma, VM_MAYWRITE);
	} else {
		if (vma->vm_pgoff > hs->import.npages || pages > hs->import.npages - vma->vm_pgoff)
			return -EINVAL;
		vma->vm_pgoff += hs->import.base_pfn;	/* window PFN of the first page: the vm_normal_page() rule for pfn mappings without pte_special */
	}
	vm_flags_set(vma, VM_PFNMAP | VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	vm_flags_clear(vma, VM_MAYEXEC);
	vma->vm_private_data = hs;
	vma->vm_ops = &hostshm_vm_ops;
	return 0;
}

/* ---- read / write / truncate ---------------------------------------------------------------------------------------------------------------------- */

static ssize_t hostshm_import_rw(struct kiocb *iocb, struct iov_iter *iter, bool write)
{
	struct lkl_hostshm *hs = iocb->ki_filp->private_data;
	loff_t pos = iocb->ki_pos;
	u64 size = (u64)hs->import.npages << PAGE_SHIFT;
	size_t n;

	if (READ_ONCE(hs->revoked))
		return -EIO;
	if (write && hs->ro)
		return -EBADF;
	if (pos < 0 || (u64)pos >= size)
		return write ? -ENOSPC : 0;
	n = min_t(u64, iov_iter_count(iter), size - pos);
	n = write ? copy_from_iter((void *)((hs->import.base_pfn << PAGE_SHIFT) + pos), n, iter) :
		    copy_to_iter((void *)((hs->import.base_pfn << PAGE_SHIFT) + pos), n, iter);
	iocb->ki_pos += n;
	return n;
}

static ssize_t hostshm_memfd_rw(struct kiocb *iocb, struct iov_iter *iter, bool write)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct lkl_hostshm *hs = file->private_data;
	ssize_t done = 0;
	int err;

	if (write) {
		inode_lock(inode);
		if (hs->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
			err = -EPERM;
			goto unlock;
		}
		err = generic_write_checks(iocb, iter);
		if (err <= 0)
			goto unlock;
		if (iocb->ki_pos + iov_iter_count(iter) > i_size_read(inode)) {
			loff_t end = iocb->ki_pos + iov_iter_count(iter);

			if (hs->seals & F_SEAL_GROW) {
				err = -EPERM;
				goto unlock;
			}
			mutex_lock(&hs->lock);
			err = hostshm_grow_obj(hs, end);
			mutex_unlock(&hs->lock);
			if (err)
				goto unlock;
			i_size_write(inode, end);
		}
	}
	while (iov_iter_count(iter)) {
		loff_t pos = iocb->ki_pos;
		loff_t size = i_size_read(inode);
		struct hs_area *a;
		size_t n, off;
		void *kaddr;

		if (pos >= size)
			break;
		a = hostshm_chunk(hs, pos >> HS_CHUNK_SHIFT);
		if (IS_ERR(a)) {
			err = PTR_ERR(a);
			goto out;
		}
		off = pos & (HS_CHUNK_SIZE - 1);
		n = min_t(u64, min_t(u64, iov_iter_count(iter), size - pos), HS_CHUNK_SIZE - off);
		kaddr = (void *)((a->base_pfn << PAGE_SHIFT) + off);
		n = write ? copy_from_iter(kaddr, n, iter) : copy_to_iter(kaddr, n, iter);
		if (!n) {
			err = -EFAULT;
			goto out;
		}
		iocb->ki_pos += n;
		done += n;
	}
	err = 0;
out:
	if (write)
		inode_unlock(inode);
	return done ? done : err;
unlock:
	inode_unlock(inode);
	return err;
}

static ssize_t hostshm_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct lkl_hostshm *hs = iocb->ki_filp->private_data;

	return hs->memfd ? hostshm_memfd_rw(iocb, to, false) : hostshm_import_rw(iocb, to, false);
}

static ssize_t hostshm_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct lkl_hostshm *hs = iocb->ki_filp->private_data;

	return hs->memfd ? hostshm_memfd_rw(iocb, from, true) : hostshm_import_rw(iocb, from, true);
}

/* Zero [from, to) in the chunks that exist: the object never shrinks, so what a shrink hides must not reappear when the file grows again. */
static void hostshm_zero_tail(struct lkl_hostshm *hs, loff_t from, loff_t to)
{
	unsigned long idx;
	struct hs_area *a;

	xa_for_each_range(&hs->chunks, idx, a, from >> HS_CHUNK_SHIFT, (to - 1) >> HS_CHUNK_SHIFT) {
		loff_t cs = (loff_t)idx << HS_CHUNK_SHIFT;
		loff_t s = max(from, cs), e = min(to, cs + (loff_t)HS_CHUNK_SIZE);

		memset((void *)((a->base_pfn << PAGE_SHIFT) + (s - cs)), 0, e - s);
	}
}

static int hostshm_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct lkl_hostshm *hs = inode->i_private;
	int err;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;
	if (hs->memfd && (attr->ia_valid & ATTR_SIZE)) {
		loff_t old = i_size_read(inode), new = attr->ia_size;

		if (new != old) {
			if ((new < old && (hs->seals & F_SEAL_SHRINK)) || (new > old && (hs->seals & F_SEAL_GROW)))
				return -EPERM;
			if (new > old) {
				mutex_lock(&hs->lock);
				err = hostshm_grow_obj(hs, new);
				mutex_unlock(&hs->lock);
				if (err)
					return err;
			}
			if (new < old) {
				mutex_lock(&hs->lock);
				/* Block new pins before unmapping or zeroing old pages. */
				hostshm_pin_stop(hs);
			}
			truncate_setsize(inode, new);
			if (new < old) {
				hostshm_zero_tail(hs, new, old);
				hostshm_pin_resume(hs);
				mutex_unlock(&hs->lock);
			}
		}
	} else if (attr->ia_valid & ATTR_SIZE) {
		return -EPERM;			/* an imported object is the server's: its size is not ours to change */
	}
	setattr_copy(idmap, inode, attr);
	mark_inode_dirty(inode);
	return 0;
}

static long hostshm_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct lkl_hostshm *hs = file->private_data;
	loff_t end = offset + len;
	long err = 0;

	if (!hs->memfd)
		return -EOPNOTSUPP;
	if (mode & ~FALLOC_FL_KEEP_SIZE)
		return -EOPNOTSUPP;		/* no hole punching: the object is a FreeBSD object, sparse by construction only */
	if (offset < 0 || len <= 0)
		return -EINVAL;
	if (end < offset)
		return -EFBIG;
	inode_lock(inode);
	if (hs->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
		err = -EPERM;
	} else if (end > i_size_read(inode)) {
		if (hs->seals & F_SEAL_GROW) {
			err = -EPERM;
		} else {
			mutex_lock(&hs->lock);
			err = hostshm_grow_obj(hs, end);
			mutex_unlock(&hs->lock);
			if (!err && !(mode & FALLOC_FL_KEEP_SIZE))
				i_size_write(inode, end);
		}
	}
	inode_unlock(inode);
	return err;
}

/* ---- teardown ----------------------------------------------------------------------------------------------------------------------------------- */

static void hostshm_free(struct lkl_hostshm *hs)
{
	unsigned long flags, idx;
	struct hs_area *a;

	spin_lock_irqsave(&hostshm_lock, flags);
	if (!hs->memfd)
		list_del(&hs->link);
	spin_unlock_irqrestore(&hostshm_lock, flags);
	if (hs->memfd) {
		/* No VMA is left; drain even lockless atomic copiers before slot release. */
		hostshm_pin_stop(hs);
		xa_for_each(&hs->chunks, idx, a) {
			area_remove(a);
			(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_RELEASE, a->slot);
			kfree(a);
		}
		xa_destroy(&hs->chunks);
		(void)hostshm_slot_op(LKL_BRIDGE_OP_OBJ_RELEASE, hs->obj);
	} else {
		area_remove(&hs->import);
		(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_RELEASE, hs->import.slot);
	}
	kfree(hs);
}

static void hostshm_evict_inode(struct inode *inode)
{
	struct lkl_hostshm *hs = inode->i_private;

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	if (hs) {
		inode->i_private = NULL;
		hostshm_free(hs);
	}
}

static int hostshm_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;	/* a /proc/self/fd reopen */
	return 0;
}

static const struct inode_operations hostshm_iops = {
	.setattr = hostshm_setattr,
};

static const struct file_operations hostshm_fops = {
	.owner = THIS_MODULE,
	.open = hostshm_open,
	.llseek = generic_file_llseek,
	.mmap = hostshm_mmap,
	.read_iter = hostshm_read_iter,
	.write_iter = hostshm_write_iter,
	.fsync = noop_fsync,
	.fallocate = hostshm_fallocate,
};

/* ---- creation and revocation ---------------------------------------------------------------------------------------------------------------------- */

static struct file *hostshm_make_file(struct lkl_hostshm *hs, const char *name, int oflags, loff_t size)
{
	struct inode *inode;
	struct file *file;

	inode = alloc_anon_inode(hostshm_mnt->mnt_sb);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	inode->i_op = &hostshm_iops;
	inode->i_fop = &hostshm_fops;		/* a /proc/self/fd reopen goes through the inode */
	inode->i_mode = S_IFREG | (hs->memfd ? S_IRWXUGO : (S_IRUSR | S_IWUSR));	/* alloc_anon_inode() leaves no file type: ftruncate() wants a regular file */
	inode->i_private = hs;
	i_size_write(inode, size);
	hs->inode = inode;
	file = alloc_file_pseudo(inode, hostshm_mnt, name, oflags, &hostshm_fops);
	if (IS_ERR(file)) {
		inode->i_private = NULL;		/* the caller still owns hs */
		iput(inode);
		return file;
	}
	file->f_mode |= FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;	/* alloc_file_pseudo() leaves them to the opener: pread() on a received fd needs them */
	file->private_data = hs;
	return file;
}

struct file *lkl_hostshm_file_create(u64 slot, u64 kva, u64 len, u32 flags, unsigned long owner)
{
	struct lkl_hostshm *hs;
	struct file *file;
	unsigned long irq;

	if (!hostshm_mnt || (kva & ~PAGE_MASK) || !len || (len & ~PAGE_MASK))
		return ERR_PTR(-EINVAL);
	hs = kzalloc(sizeof(*hs), GFP_KERNEL);
	if (!hs)
		return ERR_PTR(-ENOMEM);
	hs->import.slot = slot;
	hs->import.base_pfn = kva >> PAGE_SHIFT;
	hs->import.npages = len >> PAGE_SHIFT;
	hs->import.hs = hs;
	hs->ro = flags & 1;
	hs->owner = owner;
	file = hostshm_make_file(hs, "lkl-hostshm", hs->ro ? O_RDONLY : O_RDWR, len);
	if (IS_ERR(file)) {
		kfree(hs);
		return file;
	}
	area_insert(&hs->import);
	spin_lock_irqsave(&hostshm_lock, irq);
	list_add(&hs->link, &hostshm_files);
	spin_unlock_irqrestore(&hostshm_lock, irq);
	return file;
}

void lkl_hostshm_memfd_enable(bool on)
{
	atomic_set(&hostshm_memfd_on, on);
}

/* A memfd over a new FreeBSD object, or ERR_PTR(-ENOSYS) when memfds are not to be shared (no endpoint, or the core cannot create objects): the caller then
 * makes the ordinary Linux memfd. */
struct file *lkl_hostshm_memfd_create(const char *name)
{
	struct lkl_bridge_request req = { };
	struct lkl_hostshm *hs;
	struct file *file;
	int err;

	if (!hostshm_mnt || !atomic_read(&hostshm_memfd_on))
		return ERR_PTR(-ENOSYS);
	err = hostshm_call(LKL_BRIDGE_OP_OBJ_CREATE, &req);
	if (err)
		return ERR_PTR(err);
	hs = kzalloc(sizeof(*hs), GFP_KERNEL);
	if (!hs) {
		(void)hostshm_slot_op(LKL_BRIDGE_OP_OBJ_RELEASE, req.result_handle);
		return ERR_PTR(-ENOMEM);
	}
	hs->memfd = true;
	hs->obj = req.result_handle;
	hs->seals = F_SEAL_SEAL;		/* memfd_create() clears it for MFD_ALLOW_SEALING */
	mutex_init(&hs->lock);
	spin_lock_init(&hs->pin_lock);
	init_waitqueue_head(&hs->pin_wait);
	xa_init(&hs->chunks);
	file = hostshm_make_file(hs, name, O_RDWR, 0);
	if (IS_ERR(file)) {
		(void)hostshm_slot_op(LKL_BRIDGE_OP_OBJ_RELEASE, hs->obj);
		kfree(hs);
	}
	return file;
}

void lkl_hostshm_revoke_owner(unsigned long owner)
{
	struct lkl_hostshm *hs;
	unsigned long flags;

restart:
	spin_lock_irqsave(&hostshm_lock, flags);
	list_for_each_entry(hs, &hostshm_files, link) {
		struct inode *inode;
		u64 slot;

		if (hs->owner != owner || hs->revoked)
			continue;
		hs->revoked = true;
		/* hs dies with its inode (hostshm_free takes the lock to unlink it, so it is alive until we unlock): keep what we need beyond the
		 * lock in locals, and pin the inode, whose address_space the VMAs hang off. */
		inode = hs->inode;
		slot = hs->import.slot;
		ihold(inode);
		spin_unlock_irqrestore(&hostshm_lock, flags);
		unmap_mapping_range(inode->i_mapping, 0, 0, 1);
		(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_REVOKE, slot);	/* ENOENT when the file went away meanwhile: harmless */
		iput(inode);
		goto restart;
	}
	spin_unlock_irqrestore(&hostshm_lock, flags);
}

static const struct super_operations hostshm_sops = {
	.statfs = simple_statfs,
	.drop_inode = generic_delete_inode,
	.evict_inode = hostshm_evict_inode,
};

static int hostshm_init_fs_context(struct fs_context *fc)
{
	struct pseudo_fs_context *ctx = init_pseudo(fc, HOSTSHM_MAGIC);

	if (!ctx)
		return -ENOMEM;
	ctx->ops = &hostshm_sops;
	return 0;
}

static struct file_system_type hostshm_fs_type = {
	.name = "lkl-hostshm",
	.init_fs_context = hostshm_init_fs_context,
	.kill_sb = kill_anon_super,
};

static int __init hostshm_initialize(void)
{
	hostshm_mnt = kern_mount(&hostshm_fs_type);
	if (IS_ERR(hostshm_mnt)) {
		int err = PTR_ERR(hostshm_mnt);

		hostshm_mnt = NULL;
		return err;
	}
	return 0;
}
late_initcall(hostshm_initialize);
