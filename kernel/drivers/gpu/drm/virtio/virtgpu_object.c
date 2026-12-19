/*
 * Copyright (C) 2015 Red Hat, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE COPYRIGHT OWNER(S) AND/OR ITS SUPPLIERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include <linux/dma-mapping.h>
#include <linux/sizes.h>
#include <linux/moduleparam.h>

#include "virtgpu_drv.h"

static int virtio_gpu_virglrenderer_workaround = 1;
module_param_named(virglhack, virtio_gpu_virglrenderer_workaround, int, 0400);

int virtio_gpu_resource_id_get(struct virtio_gpu_device *vgdev, uint32_t *resid)
{
	if (virtio_gpu_virglrenderer_workaround) {
		/*
		 * Hack to avoid re-using resource IDs.
		 *
		 * virglrenderer versions up to (and including) 0.7.0
		 * can't deal with that.  virglrenderer commit
		 * "f91a9dd35715 Fix unlinking resources from hash
		 * table." (Feb 2019) fixes the bug.
		 */
		static atomic_t seqno = ATOMIC_INIT(0);
		int handle = atomic_inc_return(&seqno);
		*resid = handle + 1;
	} else {
		int handle = ida_alloc(&vgdev->resource_ida, GFP_KERNEL);
		if (handle < 0)
			return handle;
		*resid = handle + 1;
	}
	return 0;
}

static void virtio_gpu_resource_id_put(struct virtio_gpu_device *vgdev, uint32_t id)
{
	if (!virtio_gpu_virglrenderer_workaround) {
		ida_free(&vgdev->resource_ida, id - 1);
	}
}

void virtio_gpu_cleanup_object(struct virtio_gpu_object *bo)
{
	struct virtio_gpu_device *vgdev = bo->base.base.dev->dev_private;

	virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
	if (virtio_gpu_is_shmem(bo)) {
		atomic_dec(&virtio_gpu_diag.gem_live);
		atomic64_sub(bo->base.base.size, &virtio_gpu_diag.gem_bytes);
		atomic64_inc(&virtio_gpu_diag.gem_freed);
		virtio_gpu_gem_kind_remove(&virtio_gpu_diag.kinds, bo->gk_kind, bo->base.base.size, &bo->gk_flags);
		drm_gem_shmem_free(&bo->base);
	} else if (virtio_gpu_is_vram(bo)) {
		struct virtio_gpu_object_vram *vram = to_virtio_gpu_vram(bo);

		spin_lock(&vgdev->host_visible_lock);
		if (drm_mm_node_allocated(&vram->vram_node))
			drm_mm_remove_node(&vram->vram_node);

		spin_unlock(&vgdev->host_visible_lock);

		drm_gem_free_mmap_offset(&vram->base.base.base);
		drm_gem_object_release(&vram->base.base.base);
		kfree(vram);
	}
}

static void virtio_gpu_free_object(struct drm_gem_object *obj)
{
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
	struct virtio_gpu_device *vgdev = bo->base.base.dev->dev_private;

	if (bo->created) {
		virtio_gpu_cmd_unref_resource(vgdev, bo);
		virtio_gpu_notify(vgdev);
		/* completion handler calls virtio_gpu_cleanup_object() */
		return;
	}
	virtio_gpu_cleanup_object(bo);
}

/* The scatter list the device is told about (RESOURCE_ATTACH_BACKING): one entry per segment of the object's dma-mapped pages. */
static int virtio_gpu_object_ents(struct virtio_gpu_device *vgdev, struct sg_table *pages,
				  struct virtio_gpu_mem_entry **ents, unsigned int *nents)
{
	bool use_dma_api = !virtio_has_dma_quirk(vgdev->vdev);
	struct scatterlist *sg;
	int si;

	if (use_dma_api)
		*nents = pages->nents;
	else
		*nents = pages->orig_nents;

	*ents = kvmalloc_array(*nents,
			       sizeof(struct virtio_gpu_mem_entry),
			       GFP_KERNEL);
	if (!(*ents)) {
		DRM_ERROR("failed to allocate ent list\n");
		return -ENOMEM;
	}

	if (use_dma_api) {
		for_each_sgtable_dma_sg(pages, sg, si) {
			(*ents)[si].addr = cpu_to_le64(sg_dma_address(sg));
			(*ents)[si].length = cpu_to_le32(sg_dma_len(sg));
			(*ents)[si].padding = 0;
		}
	} else {
		for_each_sgtable_sg(pages, sg, si) {
			(*ents)[si].addr = cpu_to_le64(sg_phys(sg));
			(*ents)[si].length = cpu_to_le32(sg->length);
			(*ents)[si].padding = 0;
		}
	}

	return 0;
}

/*
 * Give a lazily created object its pages (dma_resv held): what virtio_gpu_object_shmem_init + virtio_gpu_object_attach do at creation for every other object, done at the first use.  The
 * shmem pages are allocated (pages_use_count 1: the object's own reference, dropped by drm_gem_shmem_free like the eager object's), dma-mapped, kept in shmem->sgt, and ATTACH_BACKING is queued;
 * VGK_F_LAZY is cleared only after that, so a caller that sees the flag clear queues its own command behind the attach on the same controlq.  Kicked here: an mmap has no command after it.
 */
int virtio_gpu_object_backing_locked(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *bo)
{
	struct drm_gem_shmem_object *shmem = &bo->base;
	struct virtio_gpu_mem_entry *ents;
	unsigned int nents;
	struct sg_table *sgt;
	int ret;

	dma_resv_assert_held(shmem->base.resv);
	if (!virtio_gpu_gem_kind_is_lazy(&bo->gk_flags))
		return 0;

	ret = drm_gem_shmem_pin_locked(shmem);
	if (ret)
		return ret;
	sgt = drm_gem_shmem_get_sg_table(shmem);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto err_unpin;
	}
	ret = dma_map_sgtable(shmem->base.dev->dev, sgt, DMA_BIDIRECTIONAL, 0);
	if (ret)
		goto err_free_sgt;
	ret = virtio_gpu_object_ents(vgdev, sgt, &ents, &nents);
	if (ret)
		goto err_unmap;
	shmem->sgt = sgt;
	virtio_gpu_object_attach(vgdev, bo, ents, nents);
	virtio_gpu_gem_kind_backed(&virtio_gpu_diag.kinds, bo->gk_kind, shmem->base.size, &bo->gk_flags);
	virtio_gpu_notify(vgdev);
	return 0;

err_unmap:
	dma_unmap_sgtable(shmem->base.dev->dev, sgt, DMA_BIDIRECTIONAL, 0);
err_free_sgt:
	sg_free_table(sgt);
	kfree(sgt);
err_unpin:
	drm_gem_shmem_unpin_locked(shmem);
	return ret;
}

/* The same without the caller holding dma_resv. */
int virtio_gpu_object_backing(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *bo)
{
	struct dma_resv *resv = bo->base.base.resv;
	int ret;

	ret = dma_resv_lock_interruptible(resv, NULL);
	if (ret)
		return ret;
	ret = virtio_gpu_object_backing_locked(vgdev, bo);
	dma_resv_unlock(resv);
	return ret;
}

/*
 * The shmem helpers' entry points that hand out the object's pages, with the pages given first.  pin (a dma-buf attach, the scanout pin) and vmap are called with dma_resv held, mmap without
 * it.  get_sg_table is only reached through a dma-buf map, which the attach's pin has backed: an object that is still lazy there is a bug, answered with an error instead of a NULL page array.
 */
static int virtio_gpu_shmem_object_pin(struct drm_gem_object *obj)
{
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
	int ret = virtio_gpu_object_backing_locked(obj->dev->dev_private, bo);

	return ret ? ret : drm_gem_shmem_object_pin(obj);
}

static int virtio_gpu_shmem_object_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
	int ret = virtio_gpu_object_backing_locked(obj->dev->dev_private, bo);

	return ret ? ret : drm_gem_shmem_object_vmap(obj, map);
}

static int virtio_gpu_shmem_object_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
	int ret = virtio_gpu_object_ensure_backing(obj->dev->dev_private, bo);

	return ret ? ret : drm_gem_shmem_object_mmap(obj, vma);
}

static struct sg_table *virtio_gpu_shmem_object_get_sg_table(struct drm_gem_object *obj)
{
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);

	if (WARN_ON_ONCE(virtio_gpu_gem_kind_is_lazy(&bo->gk_flags)))
		return ERR_PTR(-ENODEV);
	return drm_gem_shmem_object_get_sg_table(obj);
}

static const struct drm_gem_object_funcs virtio_gpu_shmem_funcs = {
	.free = virtio_gpu_free_object,
	.open = virtio_gpu_gem_object_open,
	.close = virtio_gpu_gem_object_close,
	.print_info = drm_gem_shmem_object_print_info,
	.export = virtgpu_gem_prime_export,
	.pin = virtio_gpu_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = virtio_gpu_shmem_object_get_sg_table,
	.vmap = virtio_gpu_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = virtio_gpu_shmem_object_mmap,
	.vm_ops = &drm_gem_shmem_vm_ops,
};

bool virtio_gpu_is_shmem(struct virtio_gpu_object *bo)
{
	return bo->base.base.funcs == &virtio_gpu_shmem_funcs;
}

struct drm_gem_object *virtio_gpu_create_object(struct drm_device *dev,
						size_t size)
{
	struct virtio_gpu_object_shmem *shmem;
	struct drm_gem_shmem_object *dshmem;

	shmem = kzalloc(sizeof(*shmem), GFP_KERNEL);
	if (!shmem)
		return ERR_PTR(-ENOMEM);

	dshmem = &shmem->base.base;
	dshmem->base.funcs = &virtio_gpu_shmem_funcs;
	return &dshmem->base;
}

static int virtio_gpu_object_shmem_init(struct virtio_gpu_device *vgdev,
					struct virtio_gpu_object *bo,
					struct virtio_gpu_mem_entry **ents,
					unsigned int *nents)
{
	struct sg_table *pages;

	pages = drm_gem_shmem_get_pages_sgt(&bo->base);
	if (IS_ERR(pages))
		return PTR_ERR(pages);

	return virtio_gpu_object_ents(vgdev, pages, ents, nents);
}

#ifdef CONFIG_LKL_PS5_SCANOUT_CONTIG
/*
 * PS5 zero-copy scanout (docs/PS5_ZERO_COPY_PRESENT.md): the host shows a dumb (2D) scanout BO IN PLACE, by mapping the guest's physical pages back to back in 16 KiB groups, so the backing
 * must be physically contiguous 16 KiB-aligned runs instead of scattered shmem pages.  The BO's backing is allocated here as the fewest contiguous chunks the buddy allocator can give
 * (alloc_pages_exact: a naturally aligned block, split into order-0 pages), and handed to the shmem helper as its page array (pages_use_count = 1) so mmap / vmap / the sg table / the
 * final put_pages (which frees order-0 pages) work unchanged.  No fallback to scattered pages: a failure is -ENOMEM and the mode set fails (an honest "no output" instead of a copy).
 */
static int virtio_gpu_contig_backing(struct drm_gem_shmem_object *shmem)
{
	const size_t chunk_max = (size_t)PAGE_SIZE << MAX_PAGE_ORDER;
	unsigned long npages = shmem->base.size >> PAGE_SHIFT, i = 0, j;
	size_t left = shmem->base.size;
	struct page **pages;

	pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;
	while (left) {
		size_t n = min(left, chunk_max);
		void *va;

		/* A failed chunk retries at half the size (16 KiB floor): the guest offsets of dumb scanout BOs must stay 16 KiB-aligned, which every chunk size here keeps. */
		for (;;) {
			va = alloc_pages_exact(n, GFP_KERNEL | __GFP_ZERO | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
			if (va || n <= SZ_16K)
				break;
			n = max_t(size_t, SZ_16K, round_down(n / 2, SZ_16K));
		}
		if (!va)
			goto err;
		for (j = 0; j < n >> PAGE_SHIFT; j++)
			pages[i++] = virt_to_page(va + (j << PAGE_SHIFT));
		left -= n;
	}
	shmem->pages = pages;
	shmem->pages_use_count = 1;
	return 0;
err:
	while (i)
		__free_page(pages[--i]);
	kvfree(pages);
	return -ENOMEM;
}
#endif

int virtio_gpu_object_create(struct virtio_gpu_device *vgdev,
			     struct virtio_gpu_object_params *params,
			     struct virtio_gpu_object **bo_ptr,
			     struct virtio_gpu_fence *fence)
{
	struct virtio_gpu_object_array *objs = NULL;
	struct drm_gem_shmem_object *shmem_obj;
	struct virtio_gpu_object *bo;
	struct virtio_gpu_mem_entry *ents = NULL;
	unsigned int nents;
	int ret;
	bool lazy;

	*bo_ptr = NULL;

	params->size = roundup(params->size, PAGE_SIZE);
#ifdef CONFIG_LKL_PS5_SCANOUT_CONTIG
	if (params->dumb && !params->blob && !params->virgl)
		params->size = roundup(params->size, SZ_16K);
#endif
	shmem_obj = drm_gem_shmem_create(vgdev->ddev, params->size);
	if (IS_ERR(shmem_obj))
		return PTR_ERR(shmem_obj);
	bo = gem_to_virtio_gpu_obj(&shmem_obj->base);
#ifdef CONFIG_LKL_PS5_SCANOUT_CONTIG
	if (params->dumb && !params->blob && !params->virgl) {
		ret = virtio_gpu_contig_backing(shmem_obj);
		if (ret)
			goto err_free_gem;
	}
#endif

	ret = virtio_gpu_resource_id_get(vgdev, &bo->hw_res_handle);
	if (ret < 0)
		goto err_free_gem;

	bo->dumb = params->dumb;
	/* Only a GPU-filled texture gets no guest pages and no ATTACH_BACKING until something needs them (virtio_gpu_object_ensure_backing); see virtio_gpu_gem_kind_may_be_lazy for why buffers never do. */
	lazy = virtio_gpu_gem_kind_may_be_lazy(params->virgl, params->blob, params->dumb, params->target, params->bind);

	if (!lazy) {
		ret = virtio_gpu_object_shmem_init(vgdev, bo, &ents, &nents);
		if (ret != 0)
			goto err_put_id;
	}
#ifdef CONFIG_LKL_PS5_SCANOUT_CONTIG
	if (params->dumb && !params->blob && !params->virgl) {
		/*
		 * The contiguous backing preset pages_use_count to 1 (so get_pages does not allocate shmem pages) and the sg table
		 * just took a second reference.  drm_gem_shmem_free puts only one: the count stayed at 1, drm_gem_shmem_free warned
		 * (drm_WARN_ON pages_use_count) and the contiguous pages of every freed dumb BO leaked (8 MB per 1080p buffer).
		 * Drop the creator's reference here; the final free then brings the count to zero and frees the pages.
		 */
		dma_resv_lock(shmem_obj->base.resv, NULL);
		drm_gem_shmem_put_pages(shmem_obj);
		dma_resv_unlock(shmem_obj->base.resv);
	}
#endif

	if (fence) {
		ret = -ENOMEM;
		objs = virtio_gpu_array_alloc(1);
		if (!objs)
			goto err_free_entry;
		virtio_gpu_array_add_obj(objs, &bo->base.base);

		ret = virtio_gpu_array_lock_resv(objs);
		if (ret != 0)
			goto err_put_objs;
	}

	if (params->blob) {
		if (params->blob_mem == VIRTGPU_BLOB_MEM_GUEST)
			bo->guest_blob = true;

		virtio_gpu_cmd_resource_create_blob(vgdev, bo, params,
						    ents, nents);
	} else if (params->virgl) {
		virtio_gpu_cmd_resource_create_3d(vgdev, bo, params,
						  objs, fence);
		if (!lazy)
			virtio_gpu_object_attach(vgdev, bo, ents, nents);
	} else {
		virtio_gpu_cmd_create_resource(vgdev, bo, params,
					       objs, fence);
		virtio_gpu_object_attach(vgdev, bo, ents, nents);
	}

	atomic_inc(&virtio_gpu_diag.gem_live);
	atomic64_add(params->size, &virtio_gpu_diag.gem_bytes);
	atomic64_inc(&virtio_gpu_diag.gem_created);
	bo->gk_kind = virtio_gpu_gem_kind_of(params->blob, params->dumb, params->virgl);
	virtio_gpu_gem_kind_add(&virtio_gpu_diag.kinds, bo->gk_kind, params->size, &bo->gk_flags);
	if (lazy)
		virtio_gpu_gem_kind_lazy(&virtio_gpu_diag.kinds, bo->gk_kind, params->size, &bo->gk_flags);
	virtio_gpu_diag_line(vgdev, false);
	*bo_ptr = bo;
	return 0;

err_put_objs:
	virtio_gpu_array_put_free(objs);
err_free_entry:
	kvfree(ents);
err_put_id:
	virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
err_free_gem:
	drm_gem_shmem_free(shmem_obj);
	return ret;
}
