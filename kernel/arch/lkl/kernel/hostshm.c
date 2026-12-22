// SPDX-License-Identifier: GPL-2.0
/*
 * Linux files over FreeBSD shared-memory objects (the bridge's window slots and the memfd objects, core/bridge/window.h).
 *
 * Two kinds of file share one mapping implementation:
 *
 *   IMPORT  a FreeBSD server sent an shm object over the bridge.  The core mapped it whole (one slot); the file's pages are that window.  A bridge
 *           disconnect REVOKES it: every mapping is zapped and later faults SIGBUS.  Read-only objects stay read-only.
 *   MEMFD   a memfd_create() file that CROSSED the bridge.  Until then it is an ordinary shmem file in guest RAM and costs the host nothing: the host's
 *           pages for a shared-memory object are wired, from a small pool, and a guest makes far more memfds than it ever sends.  When its descriptor is
 *           first sent (lkl_hostshm_memfd_promote) the core creates an object, the populated pages are copied into it once, the shmem pages are dropped,
 *           and from then on every access to the SAME inode - mappings made before the crossing included, read/write, truncate, fallocate - goes to the
 *           object (mm/shmem.c calls in here).  Seals stay in the shmem inode, a shared futex keys by (inode, file page) before and after, so a waiter
 *           queued before the crossing is woken after it.  The object grows (never shrinks) and is mapped in 64 KiB chunks on first touch, so a sparse
 *           memfd wires only what is used.  Nothing revokes it: a server disconnect does not affect it.
 *
 * An import is a pseudo-filesystem file with its own inode, so its address_space owns the VMAs and unmap_mapping_range() can revoke them without touching
 * any other file.  The inode owns the state (a /proc/self/fd reopen shares it) and releases every slot and the object when the inode is evicted, which is
 * after every file and VMA is gone.  mmap makes VM_PFNMAP|VM_IO mappings of window PFNs (the kernel addresses of the kernel mappings, LKL physical ==
 * kernel virtual; no struct page).  The arch has no pte_special: an import rewrites vm_pgoff to the first PFN (what remap_pfn_range does) and a memfd keeps
 * the file offset in vm_pgoff; both are never COW, so vm_normal_page() returns NULL for them.  Mappings of the object are never executable (VM_MAYEXEC cleared:
 * mprotect(+X) fails) and never private-writable; the anonymous private mapping of an untouched memfd range is not a mapping of the object (hostshm_policy.h).
 * A memfd with an executable or private mapping does not cross (the bridge hands the server a copy instead).  read/write copy through the kernel address.
 *
 * The host call that maps a chunk never sleeps for host memory (-EAGAIN): the caller holds a CPU, and a host out of pages can take seconds to find one.
 * It waits in Linux, without the CPU (a fault also without mmap_lock: VM_FAULT_RETRY), and asks again.
 */
#include <linux/types.h>
#include <linux/falloc.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/memfd.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/pseudo_fs.h>
#include <linux/rbtree.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/uio.h>
#include <linux/userfaultfd_k.h>
#include <linux/wait.h>
#include <linux/xarray.h>
#include <linux/delay.h>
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
	struct inode *inode;		/* the file's: a pseudo inode (import) or the memfd's shmem inode */
	/* MEMFD */
	u64 obj;			/* the core's object handle */
	u64 obj_size;			/* grown size of the FreeBSD object (a chunk multiple), under lock */
	const unsigned int *seals;	/* the shmem inode's */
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

/* The state of a memfd that crossed, NULL for any other inode. */
static struct lkl_hostshm *hostshm_memfd_of(struct inode *inode)
{
	if (!shmem_mapping(inode->i_mapping))
		return NULL;
	return smp_load_acquire(&SHMEM_I(inode)->lkl_hostshm);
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
	 * dominate native faults; looking each one up in the shared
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
	return file && (file->f_op == &hostshm_fops || hostshm_memfd_of(file_inode(file)));
}

bool lkl_hostshm_file_right(const struct file *file, unsigned int *kind, u64 *handle)
{
	struct lkl_hostshm *hs = file->f_op == &hostshm_fops ? file->private_data : hostshm_memfd_of(file_inode(file));

	if (hs->memfd) {
		*kind = LKL_BRIDGE_RIGHT_OBJ;
		*handle = hs->obj;
	} else {
		*kind = LKL_BRIDGE_RIGHT_SHM;
		*handle = hs->import.slot;
	}
	return true;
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

/*
 * The chunk covering chunk index `idx`, mapped on first use.  The object is grown to cover every file size, so a chunk inside i_size always maps.
 * ERR_PTR(-EAGAIN): the host has no page right now (the map does not sleep for one): wait without the CPU and ask again.
 */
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

/* For a caller that may sleep where it is (read, write, the crossing): wait for the host's pages without the CPU. */
static struct hs_area *hostshm_chunk_wait(struct lkl_hostshm *hs, unsigned long idx)
{
	struct hs_area *a;

	while ((a = hostshm_chunk(hs, idx)) == ERR_PTR(-EAGAIN)) {
		if (fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		schedule_timeout_killable(msecs_to_jiffies(10));
	}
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
		   (!write || !(READ_ONCE(*hs->seals) & F_SEAL_WRITE)) &&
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

/* The host is out of pages for the chunk: wait without the CPU and without mmap_lock, then fault again. */
static vm_fault_t hostshm_fault_wait(struct vm_fault *vmf)
{
	long delay = vmf->flags & FAULT_FLAG_TRIED ? msecs_to_jiffies(20) : 1;

	if (!(vmf->flags & FAULT_FLAG_ALLOW_RETRY) || (vmf->flags & FAULT_FLAG_RETRY_NOWAIT)) {
		schedule_timeout_killable(delay);	/* a caller that cannot drop the lock: it repeats the access */
		return VM_FAULT_NOPAGE;
	}
	release_fault_lock(vmf);
	schedule_timeout_killable(delay);
	return VM_FAULT_RETRY;
}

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
		if (a == ERR_PTR(-EAGAIN))
			return hostshm_fault_wait(vmf);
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

/* A memfd chunk is created when a page of it is first touched (read, write, fault or the crossing's copy): no chunk in [pgoff, pgoff + pages) means the content there is all zeros. */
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

static void hostshm_bind_vma(struct vm_area_struct *vma, struct lkl_hostshm *hs)
{
	vm_flags_mod(vma, VM_PFNMAP | VM_IO | VM_DONTEXPAND | VM_DONTDUMP, VM_MAYEXEC);
	vma->vm_private_data = hs;
	vma->vm_ops = &hostshm_vm_ops;
}

/* mmap of a memfd that crossed (shmem_mmap, after the seal checks). */
int lkl_hostshm_memfd_mmap(struct lkl_hostshm *hs, struct vm_area_struct *vma)
{
	unsigned long pages = vma_pages(vma);
	bool private_anon;
	int err;

	private_anon = hostshm_private_anon(vma->vm_flags, true, !hostshm_range_touched(hs, vma->vm_pgoff, pages));
	err = hostshm_exec_check(vma->vm_flags, private_anon);
	if (err)
		return err;			/* data only: the object is writable by a FreeBSD server (an anonymous private mapping is not that object: hostshm_policy.h) */
	if (!(vma->vm_flags & VM_SHARED)) {
		/*
		 * A private mapping of a pfn mapping would be copy-on-write, which vmf_insert_pfn() refuses (BUG): read-only private mappings are served as
		 * pfn mappings and can never become writable.  A private mapping that is, or can become, WRITABLE (Qt 5's QML engine maps its JS stack and GC
		 * heap so: memfd_create + ftruncate + mmap(MAP_PRIVATE, PROT_READ|PROT_WRITE or PROT_NONE), later madvise(DONTNEED) / mprotect(RW)) is served
		 * like /dev/zero's: an anonymous private mapping, valid while no chunk of the range was ever touched (the object's content there is zero, the
		 * same as the anonymous pages); the private pages never reach the FreeBSD object, as for any private mapping, and may be executable (Qt's QML
		 * JIT code pages, hostshm_policy.h).  A range with content is refused when writable (a private snapshot would need copy-on-write of pfn mappings).
		 */
		if (private_anon) {
			vma_set_anonymous(vma);	/* ordinary anonymous pages: VM_MAYEXEC stays, mprotect(+X) works as for any anonymous mapping */
			return 0;
		}
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;
		vm_flags_clear(vma, VM_MAYWRITE);
	}
	hostshm_bind_vma(vma, hs);
	return 0;
}

/* A mapping made before the memfd crossed: still shmem's, with no page in it since. */
static bool hostshm_vma_stale(const struct vm_area_struct *vma)
{
	return (vma->vm_flags & VM_MAYSHARE) && vma->vm_ops != &hostshm_vm_ops;
}

/* mmap_lock held for writing. */
static void hostshm_adopt(struct vm_area_struct *vma, struct lkl_hostshm *hs)
{
	vma_start_write(vma);
	if (vma->vm_flags & VM_LOCKED) {	/* the object's mapped pages are wired on the host: they stay resident */
		vma->vm_mm->locked_vm -= vma_pages(vma);
		vm_flags_clear(vma, VM_LOCKED_MASK);
	}
	hostshm_bind_vma(vma, hs);
}

static void hostshm_adopt_all(struct address_space *mapping, struct lkl_hostshm *hs)
{
	struct vm_area_struct *vma;
	struct mm_struct *mm;

	for (;;) {
		mm = NULL;
		i_mmap_lock_read(mapping);
		vma_interval_tree_foreach(vma, &mapping->i_mmap, 0, ULONG_MAX) {
			if (hostshm_vma_stale(vma) && mmget_not_zero(vma->vm_mm)) {
				mm = vma->vm_mm;
				break;
			}
		}
		i_mmap_unlock_read(mapping);
		if (!mm)
			return;
		mmap_write_lock(mm);
		{
			VMA_ITERATOR(vmi, mm, 0);

			for_each_vma(vmi, vma)
				if (vma->vm_file && vma->vm_file->f_mapping == mapping && hostshm_vma_stale(vma))
					hostshm_adopt(vma, hs);
		}
		mmap_write_unlock(mm);
		mmput(mm);
	}
}

/*
 * shmem_fault on a mapping that hostshm_adopt_all() has not reached yet (or that was mapped while the memfd was crossing): adopt it here and fault again.
 */
vm_fault_t lkl_hostshm_memfd_adopt_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	unsigned long address = vmf->address;

	/* A private mapping made while the memfd was crossing has no view of the object; a caller that cannot retry cannot have the VMA changed under it. */
	if (!(vma->vm_flags & VM_MAYSHARE) || !(vmf->flags & FAULT_FLAG_ALLOW_RETRY) || (vmf->flags & FAULT_FLAG_RETRY_NOWAIT))
		return VM_FAULT_SIGBUS;
	release_fault_lock(vmf);
	if (mmap_write_lock_killable(mm))
		return VM_FAULT_RETRY;
	vma = vma_lookup(mm, address);
	if (vma && vma->vm_file && hostshm_vma_stale(vma)) {
		struct lkl_hostshm *hs = hostshm_memfd_of(file_inode(vma->vm_file));

		if (hs)
			hostshm_adopt(vma, hs);
	}
	mmap_write_unlock(mm);
	return VM_FAULT_RETRY;
}

/* ---- memfd read / write / truncate (mm/shmem.c, once the memfd crossed) ----------------------------------------------------------------------------- */

static ssize_t hostshm_memfd_copy_iter(struct lkl_hostshm *hs, struct kiocb *iocb, struct iov_iter *iter, bool write)
{
	struct inode *inode = hs->inode;
	ssize_t done = 0;
	int err = 0;

	while (iov_iter_count(iter)) {
		loff_t pos = iocb->ki_pos;
		loff_t size = i_size_read(inode);
		struct hs_area *a;
		size_t n, off;
		void *kaddr;

		if (pos >= size)
			break;
		a = hostshm_chunk_wait(hs, pos >> HS_CHUNK_SHIFT);
		if (IS_ERR(a)) {
			err = PTR_ERR(a);
			break;
		}
		off = pos & (HS_CHUNK_SIZE - 1);
		n = min_t(u64, min_t(u64, iov_iter_count(iter), size - pos), HS_CHUNK_SIZE - off);
		kaddr = (void *)((a->base_pfn << PAGE_SHIFT) + off);
		n = write ? copy_from_iter(kaddr, n, iter) : copy_to_iter(kaddr, n, iter);
		if (!n) {
			err = -EFAULT;
			break;
		}
		iocb->ki_pos += n;
		done += n;
	}
	return done ? done : err;
}

ssize_t lkl_hostshm_memfd_read(struct lkl_hostshm *hs, struct kiocb *iocb, struct iov_iter *to)
{
	return hostshm_memfd_copy_iter(hs, iocb, to, false);
}

/* The inode lock is held and generic_write_checks() passed. */
ssize_t lkl_hostshm_memfd_write(struct lkl_hostshm *hs, struct kiocb *iocb, struct iov_iter *from)
{
	loff_t end = iocb->ki_pos + iov_iter_count(from);

	if (*hs->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
		return -EPERM;
	if (end > i_size_read(hs->inode)) {
		int err;

		if (*hs->seals & F_SEAL_GROW)
			return -EPERM;
		mutex_lock(&hs->lock);
		err = hostshm_grow_obj(hs, end);
		mutex_unlock(&hs->lock);
		if (err)
			return err;
		i_size_write(hs->inode, end);
	}
	return hostshm_memfd_copy_iter(hs, iocb, from, true);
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

/* A size change; the inode lock is held and the seals allowed it (shmem_setattr). */
int lkl_hostshm_memfd_truncate(struct lkl_hostshm *hs, loff_t new)
{
	struct inode *inode = hs->inode;
	loff_t old = i_size_read(inode);
	int err = 0;

	mutex_lock(&hs->lock);
	if (new > old)
		err = hostshm_grow_obj(hs, new);
	if (!err) {
		if (new < old)
			hostshm_pin_stop(hs);	/* block new pins before unmapping or zeroing old pages */
		truncate_setsize(inode, new);
		if (new < old) {
			hostshm_zero_tail(hs, new, old);
			hostshm_pin_resume(hs);
		}
	}
	mutex_unlock(&hs->lock);
	return err;
}

/* The inode lock is held (shmem_fallocate). */
long lkl_hostshm_memfd_fallocate(struct lkl_hostshm *hs, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = hs->inode;
	loff_t end = offset + len;
	long err = 0;

	if (mode & ~FALLOC_FL_KEEP_SIZE)
		return -EOPNOTSUPP;		/* no hole punching: the object is a FreeBSD object, sparse by construction only */
	if (offset < 0 || len <= 0)
		return -EINVAL;
	if (end < offset)
		return -EFBIG;
	if (*hs->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
		return -EPERM;
	if (end > i_size_read(inode)) {
		if (*hs->seals & F_SEAL_GROW)
			return -EPERM;
		mutex_lock(&hs->lock);
		err = hostshm_grow_obj(hs, end);
		mutex_unlock(&hs->lock);
		if (!err && !(mode & FALLOC_FL_KEEP_SIZE))
			i_size_write(inode, end);
	}
	return err;
}

/* No VMA is left (eviction), or nothing ever saw the object (a failed crossing). */
void lkl_hostshm_memfd_free(struct lkl_hostshm *hs)
{
	unsigned long idx;
	struct hs_area *a;

	/* Drain even lockless atomic copiers before slot release. */
	hostshm_pin_stop(hs);
	xa_for_each(&hs->chunks, idx, a) {
		area_remove(a);
		(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_RELEASE, a->slot);
		kfree(a);
	}
	xa_destroy(&hs->chunks);
	(void)hostshm_slot_op(LKL_BRIDGE_OP_OBJ_RELEASE, hs->obj);
	kfree(hs);
}

/* ---- the crossing --------------------------------------------------------------------------------------------------------------------------------- */

static struct lkl_hostshm *hostshm_memfd_new(struct inode *inode)
{
	struct lkl_bridge_request req = { };
	struct lkl_hostshm *hs;
	int err;

	hs = kzalloc(sizeof(*hs), GFP_KERNEL);
	if (!hs)
		return ERR_PTR(-ENOMEM);
	err = hostshm_call(LKL_BRIDGE_OP_OBJ_CREATE, &req);
	if (err) {
		kfree(hs);
		return ERR_PTR(err);
	}
	hs->memfd = true;
	hs->obj = req.result_handle;
	hs->inode = inode;
	hs->seals = &SHMEM_I(inode)->seals;
	mutex_init(&hs->lock);
	spin_lock_init(&hs->pin_lock);
	init_waitqueue_head(&hs->pin_wait);
	xa_init(&hs->chunks);
	mutex_lock(&hs->lock);
	err = hostshm_grow_obj(hs, i_size_read(inode));
	mutex_unlock(&hs->lock);
	if (err) {
		lkl_hostshm_memfd_free(hs);
		return ERR_PTR(err);
	}
	return hs;
}

/* A private mapping would need copy-on-write of pfn pages, an executable one code the server can rewrite: such a memfd stays where it is. */
static int hostshm_memfd_movable(struct address_space *mapping)
{
	struct vm_area_struct *vma;
	int err = 0;

	i_mmap_lock_read(mapping);
	vma_interval_tree_foreach(vma, &mapping->i_mmap, 0, ULONG_MAX) {
		if (!(vma->vm_flags & VM_MAYSHARE) || (vma->vm_flags & VM_EXEC) || userfaultfd_armed(vma)) {
			err = -EBUSY;
			break;
		}
	}
	i_mmap_unlock_read(mapping);
	return err;
}

/*
 * Copy the populated pages into the object.  The caller froze the content: no mapping of the pages, no writer.  A page somebody else still holds
 * (get_user_pages, splice) may yet change or be read: -EBUSY after a short wait for transient holders.
 */
static int hostshm_memfd_copy(struct lkl_hostshm *hs)
{
	struct inode *inode = hs->inode;
	loff_t size = i_size_read(inode);
	pgoff_t index = 0, last = (size - 1) >> PAGE_SHIFT;
	unsigned int busy = 0;

	if (!size)
		return 0;
	lru_add_drain_all();
	while (index <= last && xa_find(&inode->i_mapping->i_pages, &index, last, XA_PRESENT)) {
		struct folio *folio = NULL;
		pgoff_t pg, end;
		int err;

		err = shmem_get_folio(inode, index, 0, &folio, SGP_READ);	/* reads a swapped page back */
		if (err)
			return err;
		if (!folio) {
			index++;
			continue;
		}
		if (folio_ref_count(folio) != folio_nr_pages(folio) + 1) {	/* the page cache and ours */
			folio_unlock(folio);
			folio_put(folio);
			if (++busy > 100)
				return -EBUSY;
			msleep(1);
			lru_add_drain_all();
			continue;
		}
		end = min(folio_next_index(folio), last + 1);
		for (pg = index; pg < end && !err; pg++) {
			struct hs_area *a = hostshm_chunk_wait(hs, pg >> (HS_CHUNK_SHIFT - PAGE_SHIFT));

			if (IS_ERR(a))
				err = PTR_ERR(a);
			else
				memcpy_from_page((void *)((a->base_pfn + (pg & (HS_CHUNK_PAGES - 1))) << PAGE_SHIFT),
						 folio_file_page(folio, pg), 0, min_t(loff_t, PAGE_SIZE, size - ((loff_t)pg << PAGE_SHIFT)));
		}
		index = folio_next_index(folio);
		folio_unlock(folio);
		folio_put(folio);
		if (err)
			return err;
		cond_resched();
	}
	return 0;
}

/*
 * A shareable memfd is about to cross the bridge: move its content into a FreeBSD object.  0 (moved now or before), or an errno with the memfd left
 * exactly as it was (the bridge then hands the server a copy).
 */
int lkl_hostshm_memfd_promote(struct file *file)
{
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	struct shmem_inode_info *info;
	struct lkl_hostshm *hs;
	int err = 0;

	if (!shmem_mapping(mapping) || !SHMEM_I(inode)->lkl_share)
		return -EINVAL;
	info = SHMEM_I(inode);
	inode_lock(inode);			/* no write, truncate, fallocate or new seal */
	if (info->lkl_hostshm)
		goto unlock;
	if (!atomic_read(&hostshm_memfd_on)) {
		err = -ENOSYS;
		goto unlock;
	}
	hs = hostshm_memfd_new(inode);
	if (IS_ERR(hs)) {
		err = PTR_ERR(hs);
		goto unlock;
	}
	filemap_invalidate_lock(mapping);	/* no fault (shmem_fault) */
	err = hostshm_memfd_movable(mapping);
	if (!err) {
		WRITE_ONCE(info->lkl_promoting, true);	/* no fault-around ... */
		synchronize_rcu();			/* ... including one already running */
		unmap_mapping_range(mapping, 0, 0, 0);
		err = hostshm_memfd_copy(hs);
	}
	if (!err) {
		smp_store_release(&info->lkl_hostshm, hs);
		shmem_truncate_range(inode, 0, (loff_t)-1);
	} else {
		WRITE_ONCE(info->lkl_promoting, false);
	}
	filemap_invalidate_unlock(mapping);
	inode_unlock(inode);
	if (err)
		lkl_hostshm_memfd_free(hs);
	else
		hostshm_adopt_all(mapping, hs);
	return err;
unlock:
	inode_unlock(inode);
	return err;
}

/* ---- imports ---------------------------------------------------------------------------------------------------------------------------------------- */

static int hostshm_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct lkl_hostshm *hs = file->private_data;
	unsigned long pages = vma_pages(vma);
	int err;

	if (READ_ONCE(hs->revoked))
		return -EIO;
	err = hostshm_exec_check(vma->vm_flags, false);
	if (err)
		return err;			/* data only: the object is writable by a FreeBSD server */
	if (!(vma->vm_flags & VM_SHARED)) {
		/* a private pfn mapping would be copy-on-write, which vmf_insert_pfn() refuses: read-only private mappings (a keymap) never become writable */
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;
		vm_flags_clear(vma, VM_MAYWRITE);
	} else if (hs->ro) {
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;		/* a read-only object cannot be mapped shared-writable ... */
		vm_flags_clear(vma, VM_MAYWRITE);	/* ... nor made so later by mprotect */
	}
	if (vma->vm_pgoff > hs->import.npages || pages > hs->import.npages - vma->vm_pgoff)
		return -EINVAL;
	vma->vm_pgoff += hs->import.base_pfn;	/* window PFN of the first page: the vm_normal_page() rule for pfn mappings without pte_special */
	hostshm_bind_vma(vma, hs);
	return 0;
}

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

static ssize_t hostshm_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	return hostshm_import_rw(iocb, to, false);
}

static ssize_t hostshm_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	return hostshm_import_rw(iocb, from, true);
}

static int hostshm_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;
	if (attr->ia_valid & ATTR_SIZE)
		return -EPERM;			/* an imported object is the server's: its size is not ours to change */
	setattr_copy(idmap, inode, attr);
	mark_inode_dirty(inode);
	return 0;
}

static void hostshm_evict_inode(struct inode *inode)
{
	struct lkl_hostshm *hs = inode->i_private;

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	if (hs) {
		unsigned long flags;

		inode->i_private = NULL;
		spin_lock_irqsave(&hostshm_lock, flags);
		list_del(&hs->link);
		spin_unlock_irqrestore(&hostshm_lock, flags);
		area_remove(&hs->import);
		(void)hostshm_slot_op(LKL_BRIDGE_OP_WIN_RELEASE, hs->import.slot);
		kfree(hs);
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
};

/* ---- creation and revocation ---------------------------------------------------------------------------------------------------------------------- */

struct file *lkl_hostshm_file_create(u64 slot, u64 kva, u64 len, u32 flags, unsigned long owner)
{
	struct lkl_hostshm *hs;
	struct inode *inode;
	struct file *file;
	unsigned long irq;
	int oflags;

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
	oflags = hs->ro ? O_RDONLY : O_RDWR;
	inode = alloc_anon_inode(hostshm_mnt->mnt_sb);
	if (IS_ERR(inode)) {
		kfree(hs);
		return ERR_CAST(inode);
	}
	inode->i_op = &hostshm_iops;
	inode->i_fop = &hostshm_fops;		/* a /proc/self/fd reopen goes through the inode */
	inode->i_mode = S_IFREG | S_IRUSR | S_IWUSR;	/* alloc_anon_inode() leaves no file type: ftruncate() wants a regular file */
	i_size_write(inode, len);
	hs->inode = inode;
	file = alloc_file_pseudo(inode, hostshm_mnt, "inneros-hostshm", oflags, &hostshm_fops);
	if (IS_ERR(file)) {
		iput(inode);
		kfree(hs);
		return file;
	}
	inode->i_private = hs;
	file->f_mode |= FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;	/* alloc_file_pseudo() leaves them to the opener: pread() on a received fd needs them */
	file->private_data = hs;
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

/* memfd_create(): this memfd may cross the bridge later (memfd sharing is on).  It stays an ordinary shmem file until it does. */
void lkl_hostshm_memfd_share(struct file *file)
{
	if (atomic_read(&hostshm_memfd_on) && shmem_file(file))
		SHMEM_I(file_inode(file))->lkl_share = true;
}

/* A FreeBSD-backed memfd for the kernel's own use (the bridge's pool shadows): it crosses as soon as it is made. */
struct file *lkl_hostshm_memfd_create(const char *name)
{
	struct file *file;
	int err;

	if (!atomic_read(&hostshm_memfd_on))
		return ERR_PTR(-ENOSYS);
	file = shmem_file_setup(name, 0, VM_NORESERVE);
	if (IS_ERR(file))
		return file;
	file->f_mode |= FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;
	lkl_hostshm_memfd_share(file);
	err = lkl_hostshm_memfd_promote(file);
	if (err) {
		fput(file);
		return ERR_PTR(err);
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
		/* hs dies with its inode (eviction takes the lock to unlink it, so it is alive until we unlock): keep what we need beyond the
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
	.name = "inneros-hostshm",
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
