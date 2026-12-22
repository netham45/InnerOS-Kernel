/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_HOSTSHM_H
#define _ASM_LKL_HOSTSHM_H

#include <linux/types.h>
#include <linux/mm_types.h>

struct file;
struct inode;
struct kiocb;
struct iov_iter;
struct vm_area_struct;
struct vm_fault;
struct lkl_bridge_request;
struct lkl_hostshm;

/* arch/lkl/kernel/bridge.c: the bridge op table, for the window ops (slot release / revoke). */
int lkl_bridge_window_call(int operation, struct lkl_bridge_request *request);

/*
 * Linux files whose pages are FreeBSD shared-memory objects (see core/bridge/window.h): the objects a FreeBSD server sent, and the memfds that crossed
 * the bridge to one.  Their pages are the object's window pages, mapped into VM_PFNMAP VMAs; the PFNs are the kernel addresses of the object's kernel
 * mapping (LKL physical == kernel virtual) and have no struct page.  Mappings are never executable.  The inode owns the core's window slots and releases
 * them when the last reference goes.
 */

/* True iff `pfn` lies in a live hostshm file's window range (the only non-RAM PFNs the projection and uaccess accept). */
bool lkl_hostshm_pfn_window(unsigned long pfn);
bool lkl_host_phys_pfn(unsigned long pfn);	/* host_view.c: a pfn of the /proc/host/phys alias of host physical memory */
/* The kernel address of the window page behind `pfn`, or NULL (not a live window PFN). */
void *lkl_hostshm_pfn_kaddr(unsigned long pfn);
/*
 * Only hostshm MEMFD PFNMAP pages are copyable.  The caller holds a valid VMA
 * and supplies the present PTE's PFN while holding its page-table lock.
 * No sleeping in pin/unpin (including pagefault-disabled callers).
 * -EAGAIN means a truncate is draining pins: a sleeping caller may wait and
 * rewalk the PTE; an atomic caller must fail without waiting.
 * Imports are revocable and deliberately remain non-copyable.
 */
struct lkl_hostshm_pin {
	struct lkl_hostshm *owner;
};
int lkl_hostshm_user_pin(struct vm_area_struct *vma, unsigned long address,
			 unsigned long pfn, bool write, void **kaddr,
			 struct lkl_hostshm_pin *pin);
void lkl_hostshm_user_unpin(struct lkl_hostshm_pin *pin);
void lkl_hostshm_user_wait(struct vm_area_struct *vma);

/*
 * A syscall buffer that lives in a virtio-gpu host-visible-region (blob) mapping: VM_IO|VM_PFNMAP|VM_MIXEDMAP, PFNs outside RAM, no struct page.  Linux copies through such a
 * mapping with the CPU, so the external-user copy path must too.  Sleeps (a core call under the window lock): never from an atomic access, only with the VMA's mmap_lock held
 * (the VMA's GEM reference keeps the blob mapped until the lock is dropped and the VMA unmapped).  `pfn` is the PTE's PFN; on 0 *kaddr is the page's kernel address (core:
 * LKL_BRIDGE_OP_WIN_KADDR).  -EFAULT: not in the region, not a live slot, revoked, read-only object written, or no bridge.
 */
int lkl_hostshm_window_kaddr(unsigned long pfn, bool write, void **kaddr);

/* Bridge side: create a file over core slot `slot` (window kernel address `kva`, `len` bytes, flags bit0 = read-only).  `owner` ties the file to the bridge
 * connection that delivered it, so a disconnect can revoke it.  Returns the file (one reference) or an ERR_PTR. */
struct file *lkl_hostshm_file_create(u64 slot, u64 kva, u64 len, u32 flags, unsigned long owner);
bool lkl_hostshm_file_is(const struct file *file);
/* A VM_PFNMAP|VM_DONTEXPAND mapping that mremap() may nevertheless grow: a memfd's (mm/mremap.c). */
bool lkl_hostshm_vma_growable(const struct vm_area_struct *vma);
/* The right to send for this file over the bridge: kind (LKL_BRIDGE_RIGHT_*) and the core handle (window slot of an import, object of a memfd). */
bool lkl_hostshm_file_right(const struct file *file, unsigned int *kind, u64 *handle);
/* Memfd sharing on/off (the bridge: any live endpoint that did not opt out). */
void lkl_hostshm_memfd_enable(bool on);
/* memfd_create(): while sharing is on, the memfd may cross later.  It is an ordinary shmem file until then. */
void lkl_hostshm_memfd_share(struct file *file);
/* The memfd's descriptor is crossing the bridge: move its content into a FreeBSD object.  0 (now or before), else it is unchanged: -EINVAL not a shareable
 * memfd, -ENOSYS sharing off, -EBUSY (private, executable or pinned), an error of the object calls. */
int lkl_hostshm_memfd_promote(struct file *file);
/* A new memfd that is a FreeBSD object from the start, for the kernel's own use.  ERR_PTR(-ENOSYS): not sharing. */
struct file *lkl_hostshm_memfd_create(const char *name);
/* mm/shmem.c, for a memfd that crossed (SHMEM_I(inode)->lkl_hostshm).  write, truncate and fallocate run under the inode lock. */
int lkl_hostshm_memfd_mmap(struct lkl_hostshm *hs, struct vm_area_struct *vma);
vm_fault_t lkl_hostshm_memfd_adopt_fault(struct vm_fault *vmf);
ssize_t lkl_hostshm_memfd_read(struct lkl_hostshm *hs, struct kiocb *iocb, struct iov_iter *to);
ssize_t lkl_hostshm_memfd_write(struct lkl_hostshm *hs, struct kiocb *iocb, struct iov_iter *from);
int lkl_hostshm_memfd_truncate(struct lkl_hostshm *hs, loff_t size);
long lkl_hostshm_memfd_fallocate(struct lkl_hostshm *hs, int mode, loff_t offset, loff_t len);
void lkl_hostshm_memfd_free(struct lkl_hostshm *hs);
/* Revoke every hostshm file of `owner`: their mappings are zapped (synchronously unmapped natively) and later faults raise SIGBUS.  The files and slots live on
 * until closed. */
void lkl_hostshm_revoke_owner(unsigned long owner);

#endif
