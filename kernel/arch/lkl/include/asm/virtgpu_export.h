/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VIRTGPU_EXPORT_H
#define _ASM_LKL_VIRTGPU_EXPORT_H

#include <linux/types.h>

struct dma_buf;

/*
 * S2 (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.11): a dma-buf that the virtio-gpu driver exported is the guest face of a host-3D blob: host memory, or guest pages the driver gave the
 * device (a Venus guest-page blob, virtgpu_gtt.c).  The bridge sends such a dma-buf to a Wayland server as that object.  Only host memory has a descriptor behind it for that:
 * the core refuses (ENOENT) a blob that is guest pages, which reaches the screen through KMS or the guest's own compositor instead.
 *
 * True iff `buf` is a dma-buf exported by virtio-gpu for a HOST-3D blob (not a dumb / 2D / guest blob: those have no host object); *hw_res_handle = its virtio resource id (the
 * id of every virtio command, which is what the core's blob table is keyed by).  The caller holds a reference on `buf`.
 */
struct vm_area_struct;
struct task_struct;

/* Free pages of swap devices that keep what they hold in memory, compressed (mm/swapfile.c): for what GPU buffers could get. */
unsigned long lkl_swap_free_in_ram(void);
/* Frees @nr pages if there are any to free, page cache nobody uses before programs' pages (mm/vmscan.c). */
unsigned long lkl_reclaim_pages(unsigned long nr);
/*
 * How much of its program pages [0] and page cache [1] a memory cgroup gives when memory is short, by its id (mm/vmscan.c): LKL_COLD_EVEN as much as their number says,
 * less if they are used more recently than all others, more if they are not.  Place 0 is for groups without a place of their own; 0 there: nobody measures.  Written
 * four times a second by virtgpu_gtt_idle.c, which looks at when pages were used.
 */
#define LKL_COLD_GROUPS	1024
#define LKL_COLD_EVEN	256
extern u16 lkl_cold_weight[2][LKL_COLD_GROUPS];
/* How much page cache gives compared to program pages, over all groups, by which of the two is missed more: LKL_COLD_EVEN as much, a 16th to 16 times that. */
extern unsigned int lkl_file_share;

#if IS_ENABLED(CONFIG_DRM_VIRTIO_GPU)
/* Boot: the CMA area for the screen's buffers, at the start of the movable zone (virtgpu_contig.c). */
void virtio_gpu_contig_reserve(void);
bool lkl_virtgpu_dmabuf_resource(struct dma_buf *buf, u32 *hw_res_handle);
/* The guest pages a task's process holds as GPU memory (virtgpu_gtt.c): counted in its OOM badness (mm/oom_kill.c). */
unsigned long lkl_virtgpu_task_gpu_pages(struct task_struct *p);
/* True while an OOM victim's process still holds GPU pages, for a bounded time: the OOM killer picks no second victim meanwhile (mm/oom_kill.c). */
bool lkl_virtgpu_oom_victim_holds(struct task_struct *p);
/* True iff `vma` maps a virtio-gpu host-visible blob (the driver's io_remap_pfn_range VMA, its vm_ops): the one non-hostshm VM_PFNMAP the external-user copy path may reach. */
bool lkl_virtgpu_blob_vma(const struct vm_area_struct *vma);
#else
static inline bool lkl_virtgpu_dmabuf_resource(struct dma_buf *buf, u32 *hw_res_handle)
{
	return false;
}
static inline bool lkl_virtgpu_blob_vma(const struct vm_area_struct *vma)
{
	return false;
}
static inline unsigned long lkl_virtgpu_task_gpu_pages(struct task_struct *p)
{
	return 0;
}
static inline bool lkl_virtgpu_oom_victim_holds(struct task_struct *p)
{
	return false;
}
#endif

#endif /* _ASM_LKL_VIRTGPU_EXPORT_H */
