/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VIRTGPU_EXPORT_H
#define _ASM_LKL_VIRTGPU_EXPORT_H

#include <linux/types.h>

struct dma_buf;

/*
 * S2 (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.11): a dma-buf that the virtio-gpu driver exported is the guest face of a host-3D blob whose pages are a FreeBSD shared-memory object
 * (the core keeps it, core/dev/dev_gpu.c lkl_gpu_blob_export).  The bridge uses this to send such a dma-buf to a Wayland server as that object.
 *
 * True iff `buf` is a dma-buf exported by virtio-gpu for a HOST-3D blob (not a dumb / 2D / guest blob: those have no host object); *hw_res_handle = its virtio resource id (the
 * id of every virtio command, which is what the core's blob table is keyed by).  The caller holds a reference on `buf`.
 */
struct vm_area_struct;

#if IS_ENABLED(CONFIG_DRM_VIRTIO_GPU)
bool lkl_virtgpu_dmabuf_resource(struct dma_buf *buf, u32 *hw_res_handle);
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
#endif

#endif /* _ASM_LKL_VIRTGPU_EXPORT_H */
