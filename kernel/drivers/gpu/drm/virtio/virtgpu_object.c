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

void virtio_gpu_resource_id_put(struct virtio_gpu_device *vgdev, uint32_t id)
{
	if (!virtio_gpu_virglrenderer_workaround) {
		ida_free(&vgdev->resource_ida, id - 1);
	}
}

void virtio_gpu_cleanup_object(struct virtio_gpu_object *bo)
{
	struct virtio_gpu_device *vgdev = bo->base.base.dev->dev_private;

	/* guest-page storage waits for its proof, and its id with it */
	if (bo->gtt)
		virtio_gpu_gtt_release(bo);
	if (!bo->id_reserved)
		virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
	if (virtio_gpu_is_shmem(bo)) {
		atomic_dec(&virtio_gpu_diag.gem_live);
		atomic64_sub(bo->base.base.size, &virtio_gpu_diag.gem_bytes);
		atomic64_inc(&virtio_gpu_diag.gem_freed);
		virtio_gpu_gem_kind_remove(&virtio_gpu_diag.kinds, bo->gk_kind, bo->base.base.size, &bo->gk_flags);
		mutex_destroy(&bo->backing_lock);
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

	if (bo->backing_lazy)
		virtio_gpu_gtt_lazy_del(bo);
	if (bo->created) {
		virtio_gpu_cmd_unref_resource(vgdev, bo);
		virtio_gpu_notify(vgdev);
		/* completion handler calls virtio_gpu_cleanup_object() */
		return;
	}
	virtio_gpu_cleanup_object(bo);
}

/* A CPU mapping is a first use of a shared window texture's guest copy: it gets its pages and ATTACH_BACKING now. */
static int virtio_gpu_shmem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	int ret = virtio_gpu_object_ensure_backing(obj->dev->dev_private, gem_to_virtio_gpu_obj(obj));

	if (ret)
		return ret;
	return drm_gem_shmem_object_mmap(obj, vma);
}

static const struct drm_gem_object_funcs virtio_gpu_shmem_funcs = {
	.free = virtio_gpu_free_object,
	.open = virtio_gpu_gem_object_open,
	.close = virtio_gpu_gem_object_close,
	.print_info = drm_gem_shmem_object_print_info,
	.export = virtgpu_gem_prime_export,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = virtio_gpu_shmem_mmap,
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
	mutex_init(&shmem->base.backing_lock);
	return &dshmem->base;
}

static int virtio_gpu_object_shmem_init(struct virtio_gpu_device *vgdev,
					struct virtio_gpu_object *bo,
					struct virtio_gpu_mem_entry **ents,
					unsigned int *nents)
{
	bool use_dma_api = !virtio_has_dma_quirk(vgdev->vdev);
	struct scatterlist *sg;
	struct sg_table *pages;
	int si;

	pages = drm_gem_shmem_get_pages_sgt(&bo->base);
	if (IS_ERR(pages))
		return PTR_ERR(pages);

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
 * The CPU backing of a lazy (shared window) texture: its shmem pages and the ATTACH_BACKING, waiting for the device's answer; attached only when it accepted.
 * A refusal or no memory is the caller's error, and the next first use tries again.  Called from mmap, the transfer ioctls, the dma-buf CPU-write push and the
 * host's BACKING event; one at a time per object, so one program's reclaim never delays another's window.
 */
int virtio_gpu_object_ensure_backing(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *bo)
{
	struct virtio_gpu_mem_entry *ents;
	unsigned int nents;
	int ret = 0;

	if (!bo->backing_lazy || smp_load_acquire(&bo->backing_attached))
		return 0;
	mutex_lock(&bo->backing_lock);
	if (!bo->backing_attached) {
		ret = virtio_gpu_object_shmem_init(vgdev, bo, &ents, &nents);
		if (!ret)
			ret = virtio_gpu_object_attach_sync(vgdev, bo, ents, nents);
		/* a waiter that left (killed, or no answer in time) still sent the ATTACH, ahead of every later use: it counts as attached until its answer says otherwise */
		if (!ret || virtio_gpu_sync_left(ret))
			smp_store_release(&bo->backing_attached, true);
	}
	mutex_unlock(&bo->backing_lock);
	return ret;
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
	struct virtio_gpu_gtt *gtt = NULL;
	unsigned int nents = 0;
	int ret;
	unsigned long raw_size;
	/* A shared (VIRGL_BIND_SHARED) virgl texture, which is every window buffer: its guest copy is used only when a program writes or reads the window with the CPU. */
	bool lazy = params->virgl && !params->blob && params->target != 0 && (params->bind & (1u << 20));

	*bo_ptr = NULL;

	raw_size = params->size;
	params->size = roundup(params->size, PAGE_SIZE);
#ifdef CONFIG_LKL_PS5_SCANOUT_CONTIG
	if (params->dumb && !params->blob && !params->virgl)
		params->size = roundup(params->size, SZ_16K);
#endif
	/* virgl textures and buffers of 64 KiB or more: GPU storage in guest pages (LKL_SIZE_3D, then LKL_CREATE_3D_STORAGE) */
	if (params->virgl && !params->blob) {
		ret = virtio_gpu_gtt_storage_3d(vgdev, params, &gtt);
		if (ret)
			return ret;
	}
	shmem_obj = drm_gem_shmem_create(vgdev->ddev, params->size);
	if (IS_ERR(shmem_obj)) {
		if (gtt)
			virtio_gpu_gtt_free(gtt);
		return PTR_ERR(shmem_obj);
	}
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

	if (lazy) {
		bo->backing_lazy = true;
		ret = virtio_gpu_gtt_lazy_add(bo);
		if (ret)
			goto err_free_entry;
	}

	/* a creation with guest storage is synchronous: no fence */
	if (fence && !gtt) {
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
		/* A plain SHARED (VIRGL_BIND_SHARED, 1 << 20) PIPE_TEXTURE_2D, one level and layer: the video frames and the buffers that user space fills through mmap(dma-buf) and that the GPU
		 * then samples.  The rows of its guest pages are params->stride bytes apart.  Mesa (virgl_drm_winsys_resource_create: createcmd.stride = width * bytes per texel) lays the
		 * texture out TIGHT and hands GBM, and so Chromium, that same pitch (virgl_resource_layout: util_format_get_stride); the SIZE it asks for is only an estimate for a pitch aligned to
		 * 256 (virgl_resource_shared_tex_size: 737280 = 2048 * 360 for 1920-byte rows).  A pitch derived from size / height (2048) is therefore 128 bytes too wide per row for 480x360
		 * and shears the picture row by row; it is the fallback only when user space gives none.  virtgpu_dmabuf_end_cpu_access sends it as the transfer's stride. */
		if (params->target == 2 && (params->bind & (1u << 20)) && params->height && params->depth <= 1 && params->array_size <= 1 && params->last_level == 0 &&
		    params->nr_samples <= 1) {
			u32 stride = params->stride ? params->stride : (raw_size % params->height == 0 ? raw_size / params->height : 0);
			static atomic_t shared_logged = ATOMIC_INIT(0);
			int n = atomic_inc_return(&shared_logged);

			if (n <= 32 || !(n & (n - 1)))
				pr_info("ps5: virtio-gpu shared texture: %ux%u bind=0x%x fmt=%u size=%lu stride(user space)=%u stride(used)=%u ctx=%u (#%d)\n", params->width, params->height,
					params->bind, params->format, raw_size, params->stride, stride, params->ctx_id, n);
			if (stride >= params->width && !(stride & 3) && (u64)stride * (params->height - 1) + params->width * 4ull <= raw_size) {
				bo->cpu_ctx = params->ctx_id;
				bo->cpu_w = params->width;
				bo->cpu_h = params->height;
				bo->cpu_stride = stride;
			}
		}
		if (gtt) {
			/* consumes the storage: attached to bo on success, freed or (no answer) never reused otherwise */
			ret = virtio_gpu_gtt_create_3d_storage(vgdev, bo, params, gtt);
			gtt = NULL;
			if (ret)
				goto err_free_entry;
		} else {
			virtio_gpu_cmd_resource_create_3d(vgdev, bo, params,
							  objs, fence);
		}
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
	virtio_gpu_diag_line(vgdev, false);
	*bo_ptr = bo;
	return 0;

err_put_objs:
	virtio_gpu_array_put_free(objs);
err_free_entry:
	kvfree(ents);
	if (bo->backing_lazy)
		virtio_gpu_gtt_lazy_del(bo);
err_put_id:
	if (!bo->id_reserved)
		virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
err_free_gem:
	if (gtt)
		virtio_gpu_gtt_free(gtt);
	drm_gem_shmem_free(shmem_obj);
	return ret;
}
