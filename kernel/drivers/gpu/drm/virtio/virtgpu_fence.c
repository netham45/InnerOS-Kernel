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

#include <linux/sched/debug.h>
#include <linux/workqueue.h>
#include <trace/events/dma_fence.h>

#include "virtgpu_drv.h"
#include "virtgpu_pf.h"

static void diag_max64(atomic64_t *v, u64 x);

#define to_virtio_gpu_fence(x) \
	container_of(x, struct virtio_gpu_fence, f)

static const char *virtio_gpu_get_driver_name(struct dma_fence *f)
{
	return "virtio_gpu";
}

static const char *virtio_gpu_get_timeline_name(struct dma_fence *f)
{
	return "controlq";
}

static bool virtio_gpu_fence_signaled(struct dma_fence *f)
{
	/* leaked fence outside driver before completing
	 * initialization with virtio_gpu_fence_emit.
	 */
	WARN_ON_ONCE(f->seqno == 0);
	return false;
}

static void virtio_gpu_fence_value_str(struct dma_fence *f, char *str, int size)
{
	snprintf(str, size, "[%llu, %llu]", f->context, f->seqno);
}

static void virtio_gpu_timeline_value_str(struct dma_fence *f, char *str,
					  int size)
{
	struct virtio_gpu_fence *fence = to_virtio_gpu_fence(f);

	snprintf(str, size, "%llu",
		 (u64)atomic64_read(&fence->drv->last_fence_id));
}

static const struct dma_fence_ops virtio_gpu_fence_ops = {
	.get_driver_name     = virtio_gpu_get_driver_name,
	.get_timeline_name   = virtio_gpu_get_timeline_name,
	.signaled            = virtio_gpu_fence_signaled,
	.fence_value_str     = virtio_gpu_fence_value_str,
	.timeline_value_str  = virtio_gpu_timeline_value_str,
};

#if defined(LKL_PF) && LKL_PF && IS_BUILTIN(CONFIG_DRM_VIRTIO_GPU)
u64 virtio_gpu_pf_fence_id(const struct dma_fence *fence)
{
	return fence->ops == &virtio_gpu_fence_ops ?
		READ_ONCE(to_virtio_gpu_fence(fence)->fence_id) : 0;
}
#endif

struct virtio_gpu_fence *virtio_gpu_fence_alloc(struct virtio_gpu_device *vgdev,
						uint64_t base_fence_ctx,
						uint32_t ring_idx)
{
	uint64_t fence_context = base_fence_ctx + ring_idx;
	struct virtio_gpu_fence_driver *drv = &vgdev->fence_drv;
	struct virtio_gpu_fence *fence = kzalloc(sizeof(struct virtio_gpu_fence),
							GFP_KERNEL);

	if (!fence)
		return fence;

	fence->drv = drv;
	fence->ring_idx = ring_idx;
	fence->emit_fence_info = !(base_fence_ctx == drv->context);

	/* This only partially initializes the fence because the seqno is
	 * unknown yet.  The fence must not be used outside of the driver
	 * until virtio_gpu_fence_emit is called.
	 */

	dma_fence_init(&fence->f, &virtio_gpu_fence_ops, &drv->lock,
		       fence_context, 0);

	return fence;
}

/*
 * LKL: the dma-fence context of a DRM file's own fences on its context's ring 0, allocated on first use.  virtio_gpu_fence_event_process() signals every
 * older fence of the signalled fence's context, and this device answers the fences of different guest contexts in no common order (each in its context's
 * ring order): on the device-wide context a newer fence of one process would signal an older, still pending fence of another, and its waiter (a
 * glReadPixels after TRANSFER_FROM_HOST_3D, the compositor sampling a client's buffer) would read the buffer before the device wrote it.  A fence on this
 * context carries INFO_RING_IDX (ring 0) and the file's ctx_id, so the device answers it in order with the file's other fences.
 */
u64 virtio_gpu_file_fence_ctx(struct virtio_gpu_fpriv *vfpriv)
{
	if (unlikely(!READ_ONCE(vfpriv->exec_fence_ctx)))
		cmpxchg64(&vfpriv->exec_fence_ctx, 0, dma_fence_context_alloc(1));
	return READ_ONCE(vfpriv->exec_fence_ctx);
}

void virtio_gpu_fence_emit(struct virtio_gpu_device *vgdev,
			  struct virtio_gpu_ctrl_hdr *cmd_hdr,
			  struct virtio_gpu_fence *fence)
{
	struct virtio_gpu_fence_driver *drv = &vgdev->fence_drv;
	unsigned long irq_flags;

	spin_lock_irqsave(&drv->lock, irq_flags);
	fence->fence_id = fence->f.seqno = ++drv->current_fence_id;
	dma_fence_get(&fence->f);
	list_add_tail(&fence->node, &drv->fences);
	fence->emit_ns = ktime_get_ns();
	atomic64_inc(&virtio_gpu_diag.fences_emitted);
	/* under drv->lock: teardown clears fence_wd_ready under the same lock before cancel_delayed_work_sync, so no enqueue can follow the cancel */
	if (READ_ONCE(vgdev->fence_wd_ready))
		queue_delayed_work(system_unbound_wq, &vgdev->fence_wd, msecs_to_jiffies(100));
	spin_unlock_irqrestore(&drv->lock, irq_flags);

	trace_dma_fence_emit(&fence->f);

	cmd_hdr->flags |= cpu_to_le32(VIRTIO_GPU_FLAG_FENCE);
	cmd_hdr->fence_id = cpu_to_le64(fence->fence_id);

	/* Only currently defined fence param. */
	if (fence->emit_fence_info) {
		cmd_hdr->flags |=
			cpu_to_le32(VIRTIO_GPU_FLAG_INFO_RING_IDX);
		cmd_hdr->ring_idx = (u8)fence->ring_idx;
	}
}

void virtio_gpu_fence_event_process(struct virtio_gpu_device *vgdev,
				    u64 fence_id)
{
	struct virtio_gpu_fence_driver *drv = &vgdev->fence_drv;
	struct virtio_gpu_fence *signaled, *curr, *tmp;
	unsigned long irq_flags;

	spin_lock_irqsave(&drv->lock, irq_flags);
	atomic64_set(&vgdev->fence_drv.last_fence_id, fence_id);
	list_for_each_entry_safe(curr, tmp, &drv->fences, node) {
		if (fence_id != curr->fence_id)
			continue;

		signaled = curr;
		diag_max64(&virtio_gpu_diag.fence_age_max_ns, ktime_get_ns() - signaled->emit_ns);

		/*
		 * Signal any fences with a strictly smaller sequence number
		 * than the current signaled fence.
		 */
		list_for_each_entry_safe(curr, tmp, &drv->fences, node) {
			/* dma-fence contexts must match */
			if (signaled->f.context != curr->f.context)
				continue;

			if (!dma_fence_is_later(&signaled->f, &curr->f))
				continue;

			dma_fence_signal_locked(&curr->f);
			if (curr->e) {
				drm_send_event(vgdev->ddev, &curr->e->base);
				curr->e = NULL;
			}

			list_del(&curr->node);
			dma_fence_put(&curr->f);
		}

		dma_fence_signal_locked(&signaled->f);
		if (signaled->e) {
			drm_send_event(vgdev->ddev, &signaled->e->base);
			signaled->e = NULL;
		}

		list_del(&signaled->node);
		dma_fence_put(&signaled->f);
		break;
	}
	spin_unlock_irqrestore(&drv->lock, irq_flags);
}

#define VIRTIO_GPU_FENCE_STALL_NS	(100ULL * NSEC_PER_MSEC)

/*
 * Frame-chain stall watchdog.  A scanout flip fence (the guest's commit sequence: fence_id is the id the core tracks per frame) that is unsignalled for 100 ms is reported once, with the
 * state of the ctrlq dequeue work that would signal it: "pending, not running" = the work was queued and no worker ran it (a lost wake in the workqueue / scheduler / IRQ chain),
 * "running" = it is blocked somewhere (its stack follows), "idle" = the used ring was never drained (the interrupt never reached the driver).  Runs on system_unbound_wq so a stuck
 * per-CPU worker pool cannot hide it.
 */
void virtio_gpu_fence_wd_func(struct work_struct *work)
{
	struct virtio_gpu_device *vgdev =
		container_of(to_delayed_work(work), struct virtio_gpu_device, fence_wd);
	struct virtio_gpu_fence_driver *drv = &vgdev->fence_drv;
	struct { u64 id, ctx, age; } hit[4];
	struct virtio_gpu_fence *f;
	struct task_struct *task;
	unsigned long flags;
	unsigned int nhit = 0, i;
	u64 now = ktime_get_ns();
	bool live = false;

	spin_lock_irqsave(&drv->lock, flags);
	list_for_each_entry(f, &drv->fences, node) {
		u64 age = now - f->emit_ns;

		live = true;
		if (!f->is_flip || f->stall_reported || age < VIRTIO_GPU_FENCE_STALL_NS || nhit == ARRAY_SIZE(hit))
			continue;
		f->stall_reported = true;
		hit[nhit].id = f->fence_id;
		hit[nhit].ctx = f->f.context;
		hit[nhit].age = age;
		nhit++;
	}
	spin_unlock_irqrestore(&drv->lock, flags);

	if (nhit) {
		unsigned int busy = work_busy(&vgdev->ctrlq.dequeue_work);
		u64 run_ns = READ_ONCE(vgdev->ctrlq_run_ns);

		for (i = 0; i < nhit; i++)
			pr_warn("virtgpu-fence-stall fence=%llu ctx=%llu age_ms=%llu ctrlq_work=%s ctrlq_run_ms=%llu\n",
				hit[i].id, hit[i].ctx, hit[i].age / NSEC_PER_MSEC,
				(busy & WORK_BUSY_RUNNING) ? "running" : (busy & WORK_BUSY_PENDING) ? "pending-not-running" : "idle",
				(busy & WORK_BUSY_RUNNING) && run_ns && now > run_ns ? (now - run_ns) / NSEC_PER_MSEC : 0);
		rcu_read_lock();
		task = READ_ONCE(vgdev->ctrlq_task);
		if (task) {
			pr_warn("virtgpu-fence-stall ctrlq dequeue worker %s/%d state=%u stack (running or blocked: read the top frame):\n", task->comm, task_pid_nr(task), READ_ONCE(task->__state));
			sched_show_task(task);
		}
		rcu_read_unlock();
	}
	virtio_gpu_diag_line(vgdev, false);
	if (live && READ_ONCE(vgdev->fence_wd_ready))
		queue_delayed_work(system_unbound_wq, &vgdev->fence_wd, msecs_to_jiffies(50));
}

struct virtio_gpu_diag virtio_gpu_diag;

#define VIRTIO_GPU_DIAG_PERIOD_NS	(15ULL * NSEC_PER_SEC)

static void diag_max64(atomic64_t *v, u64 x)
{
	s64 old = atomic64_read(v);

	while (old < (s64)x && !atomic64_try_cmpxchg_relaxed(v, &old, x))
		;
}

u64 virtio_gpu_diag_ring_wait_begin(atomic_t *waiters, atomic64_t *waits)
{
	atomic_inc(waiters);
	atomic64_inc(waits);
	return ktime_get_ns();
}

void virtio_gpu_diag_ring_wait_end(atomic_t *waiters, u64 start_ns)
{
	atomic_dec(waiters);
	diag_max64(&virtio_gpu_diag.ring_wait_max_ns, ktime_get_ns() - start_ns);
}

/*
 * One line of guest-side virtio-gpu state, at most every 15 s (or when forced): unsignalled fences and their ages, GEM objects against the core's blobs_live, and the ring-space
 * waiters.  Called from the fence watchdog (runs every 50 ms while any fence is live, so a stuck fence keeps the line flowing) and from object creation (so it also prints
 * while no fence is outstanding).  Slow paths only; the list walk is under the same lock the watchdog already takes.
 *   ps5: vgpu fences live=N oldest_ms=M flip_live=N flip_oldest_ms=M emitted=N age_max_ms=M gem live=N mib=M created=N freed=N ctrlq free=F/NUM waiters=W waits=N cursorq waiters=W waits=N wait_max_ms=M
 * followed by the same-period line of the pinned guest memory by object kind (virtgpu_gemkind.h; the sum of the non-dumb kinds is the guest's Unevictable and the host's backing_live):
 *   ps5: vgpu kinds n/KiB/bigKiB blob=n/K/K virgl=n/K/K res2d=n/K/K dumb=n/K/K cold virgl=n/K/K res2d=n/K/K   (cold = never the target of a TRANSFER_TO_HOST / FROM_HOST)
 * and, when the device failed a command since the last line, the error ledger with the reason the core wrote into the response header (virtgpu_why.h):
 *   ps5: vgpu resp-err n=N lost_ctx=M last resp=0x1200 cmd=0x207 why=ctx-not-live lost=server-eof pid=P
 */
void virtio_gpu_diag_line(struct virtio_gpu_device *vgdev, bool force)
{
	struct virtio_gpu_diag *d = &virtio_gpu_diag;
	struct virtio_gpu_fence_driver *drv = &vgdev->fence_drv;
	u64 now = ktime_get_ns(), last = atomic64_read(&d->last_line_ns), oldest = 0, flip_oldest = 0;
	unsigned int live = 0, flip_live = 0;
	struct virtio_gpu_fence *f;
	unsigned long flags;

	if (!force && (now - last < VIRTIO_GPU_DIAG_PERIOD_NS || atomic64_cmpxchg(&d->last_line_ns, last, now) != last))
		return;
	if (force)
		atomic64_set(&d->last_line_ns, now);

	spin_lock_irqsave(&drv->lock, flags);
	list_for_each_entry(f, &drv->fences, node) {
		u64 age = now - f->emit_ns;

		live++;
		oldest = max(oldest, age);
		if (f->is_flip) {
			flip_live++;
			flip_oldest = max(flip_oldest, age);
		}
	}
	spin_unlock_irqrestore(&drv->lock, flags);
	diag_max64(&d->fence_age_max_ns, oldest);

	pr_info("ps5: vgpu fences live=%u oldest_ms=%llu flip_live=%u flip_oldest_ms=%llu emitted=%lld age_max_ms=%lld gem live=%d mib=%lld created=%lld freed=%lld ctrlq free=%u/%u waiters=%d waits=%lld cursorq waiters=%d waits=%lld wait_max_ms=%lld\n",
		live, oldest / NSEC_PER_MSEC, flip_live, flip_oldest / NSEC_PER_MSEC, atomic64_read(&d->fences_emitted),
		atomic64_read(&d->fence_age_max_ns) / NSEC_PER_MSEC,
		atomic_read(&d->gem_live), atomic64_read(&d->gem_bytes) >> 20, atomic64_read(&d->gem_created), atomic64_read(&d->gem_freed),
		READ_ONCE(vgdev->ctrlq.vq->num_free), virtqueue_get_vring_size(vgdev->ctrlq.vq),
		atomic_read(&d->ctrlq_waiters), atomic64_read(&d->ctrlq_waits),
		atomic_read(&d->cursorq_waiters), atomic64_read(&d->cursorq_waits),
		atomic64_read(&d->ring_wait_max_ns) / NSEC_PER_MSEC);

	{
		char kinds[256], errs[192];

		virtio_gpu_gem_kinds_line(&d->kinds, kinds, sizeof(kinds));
		pr_info("%s\n", kinds);
		if (virtio_gpu_resp_err_line(&d->resp_errs, errs, sizeof(errs)))
			pr_info("%s\n", errs);
	}
}
