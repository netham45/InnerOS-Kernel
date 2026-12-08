/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VIRTGPU_PF_H
#define VIRTGPU_PF_H

#if defined(LKL_PF) && LKL_PF
#include <asm/lkl_pf.h>
#include <linux/dma-fence-array.h>
#include <linux/dma-fence-chain.h>
#include <linux/pid.h>
#include <linux/sched.h>

#define PF_KIND(name, id, fields) LKL_PF_##name = id,
enum {
#include <lkl_pf_kinds_drm.h>
};
#undef PF_KIND

#if IS_BUILTIN(CONFIG_DRM_VIRTIO_GPU)
u64 virtio_gpu_pf_fence_id(const struct dma_fence *fence);
#else
static inline u64 virtio_gpu_pf_fence_id(const struct dma_fence *fence)
{
	return 0;
}
#endif

#if IS_BUILTIN(CONFIG_SYNC_FILE)
struct file;
void lkl_pf_sync_file_poll_wake(struct file *file, struct task_struct *task);
#endif

static inline u64 pf_drm_start(void)
{
	u64 now = lkl_pf_now_ns();

	return lkl_pf_on(now) ? now : 0;
}

static inline void pf_drm_mark(u32 kind, u64 a, u64 b, u64 c)
{
	u64 now = pf_drm_start();

	if (now)
		lkl_pf_rec(kind, lkl_pf_gtid(), now, now, a, b, c);
}

static inline void pf_drm_end(u32 kind, u64 start, u64 a, u64 b, u64 c)
{
	lkl_pf_rec(kind, lkl_pf_gtid(), start, lkl_pf_now_ns(), a, b, c);
}

static inline void pf_drm_fence_at(u32 kind, u32 tid, u64 now,
				   const struct dma_fence *fence)
{
	lkl_pf_rec(kind, tid, now, now, virtio_gpu_pf_fence_id(fence),
		   fence->context, READ_ONCE(fence->seqno));
}

static inline void pf_drm_fence_mark(u32 kind, const struct dma_fence *fence,
				     struct task_struct *task)
{
	u64 now = pf_drm_start();

	if (now)
		pf_drm_fence_at(kind, task ? task_pid_nr(task) : lkl_pf_gtid(),
				now, fence);
}

static inline void pf_drm_fence_result(u32 kind, u64 result,
				       const struct dma_fence *fence)
{
	u64 now = pf_drm_start();

	if (now)
		lkl_pf_rec(kind, lkl_pf_gtid(), now, now, result,
			   fence->context, READ_ONCE(fence->seqno));
}

/* Link a directly observed fence wrapper to the virtio fence(s) at its
 * selected point without waiting on, walking back, or modifying the chain.
 * The caller holds a reference on the wrapper.
 */
static inline void pf_drm_fence_members(u32 tid, u64 now, struct dma_fence *fence)
{
	struct dma_fence *contained = dma_fence_chain_contained(fence);
	struct dma_fence_array *array = to_dma_fence_array(contained);
	unsigned int i, count = array ? array->num_fences : 1;

	if (!array && contained == fence)
		return;

	for (i = 0; i < count; i++) {
		struct dma_fence *member = array ?
			dma_fence_chain_contained(array->fences[i]) : contained;
		u64 id = virtio_gpu_pf_fence_id(member);

		if (id)
			lkl_pf_rec(LKL_PF_DRM_FENCE_MEMBER, tid, now, now,
				   fence->context, READ_ONCE(fence->seqno), id);
	}
}
#endif
#endif
