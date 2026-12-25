/*
 * Copyright (C) 2015 Red Hat, Inc.
 * All Rights Reserved.
 *
 * Authors:
 *    Dave Airlie
 *    Alon Levy
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_file.h>
#include <linux/hrtimer.h>
#include <linux/virtio_config.h>

#include "virtgpu_drv.h"
#include "virtgpu_pf.h"
#include "virtgpu_vblank_phase.h"

#if defined(LKL_PF) && LKL_PF
#include <linux/hash.h>
#endif

#define XRES_MIN    32
#define YRES_MIN    32

#define XRES_DEF  1024
#define YRES_DEF   768

#define XRES_MAX  8192
#define YRES_MAX  8192

#define drm_connector_to_virtio_gpu_output(x) \
	container_of(x, struct virtio_gpu_output, conn)

/* Software vblank follows the PS5 VideoOut CLOCK_MONOTONIC grid. The private
 * config ABI at offsets 16/24 carries its latest real flip-completion time
 * (translated to guest monotonic by the compositor). A flip's render fence
 * still releases KWin immediately, but its presentation timestamp is the
 * latest actual point on that grid rather than the flush-answer time. */

/* Bounded boot trace: distinguish an unarmed commit, a disabled vblank,
 * and an armed event whose timer never delivers. Console is network-forwarded. */
static atomic_t virtio_gpu_flip_trace = ATOMIC_INIT(0);
static atomic_t virtio_gpu_vblank_trace = ATOMIC_INIT(0);
static atomic_t virtio_gpu_vblank_state_trace = ATOMIC_INIT(0);

static enum hrtimer_restart virtio_gpu_vblank_simulate(struct hrtimer *timer)
{
	struct virtio_gpu_output *output = container_of(timer, struct virtio_gpu_output, vblank_timer);
	unsigned long flags;
	u64 first, latest, period;
	bool deliver, handled = false;

	spin_lock_irqsave(&output->vblank_delivery_lock, flags);
	spin_lock(&output->vblank_phase_lock);
	if (!READ_ONCE(output->vblank_timer_on)) {
		spin_unlock(&output->vblank_phase_lock);
		spin_unlock_irqrestore(&output->vblank_delivery_lock, flags);
		return HRTIMER_NORESTART;
	}
	period = ktime_to_ns(output->vblank_period);
	first = virtio_gpu_vblank_armed_phase(ktime_to_ns(hrtimer_get_expires(timer)),
					     ktime_get_ns(), period);
	hrtimer_forward_now(timer, output->vblank_period);
	latest = ktime_to_ns(hrtimer_get_expires(timer)) - period;
	/* No hardware counter: pinned drm_update_vblank_count() derives all
	 * elapsed slots from this precise time and framedur_ns in one IRQ. */
	deliver = first <= latest &&
		  virtio_gpu_vblank_should_count(latest, output->vblank_counted_ns,
						 period);
	if (deliver) {
		output->vblank_counted_ns = latest;
		WRITE_ONCE(output->vblank_irq_time, ns_to_ktime(latest));
	}
	spin_unlock(&output->vblank_phase_lock);
	if (deliver)
		handled = drm_crtc_handle_vblank(&output->crtc);
	if (atomic_inc_return(&virtio_gpu_vblank_trace) <= 32)
		pr_info("virtgpu-vblank irq crtc=%d deliver=%d handled=%d first=%llu latest=%llu counted=%llu period=%llu enabled=%d timer=%d\n",
			output->index, deliver, handled, first, latest,
			output->vblank_counted_ns, period,
			READ_ONCE(drm_crtc_vblank_crtc(&output->crtc)->enabled),
			READ_ONCE(output->vblank_timer_on));
	spin_unlock_irqrestore(&output->vblank_delivery_lock, flags);
	return READ_ONCE(output->vblank_timer_on) ? HRTIMER_RESTART : HRTIMER_NORESTART;
}

static int virtio_gpu_enable_vblank(struct drm_crtc *crtc)
{
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	struct virtio_gpu_device *vgdev = crtc->dev->dev_private;
	unsigned long flags;
	u64 now_ns, period, phase;

	drm_calc_timestamping_constants(crtc, &crtc->mode);
	period = vblank->framedur_ns ? vblank->framedur_ns : 16666667;
	now_ns = ktime_get_ns();
	phase = virtio_gpu_vblank_last(atomic64_read(&vgdev->vblank_phase_ns), now_ns, period);
	spin_lock_irqsave(&output->vblank_phase_lock, flags);
	output->vblank_period = ns_to_ktime(period);
	output->vblank_counted_ns = phase ? phase : now_ns;
	output->vblank_irq_time = ns_to_ktime(phase ? phase : now_ns);
	/* Initialized once in output_init: disable may race a running callback. */
	WRITE_ONCE(output->vblank_timer_on, true);
	hrtimer_start(&output->vblank_timer, ns_to_ktime((phase ? phase : now_ns) + period), HRTIMER_MODE_ABS);
	spin_unlock_irqrestore(&output->vblank_phase_lock, flags);
	if (atomic_inc_return(&virtio_gpu_vblank_state_trace) <= 32)
		pr_info("virtgpu-vblank enable crtc=%d now=%llu period=%llu expiry=%llu\n",
			output->index, now_ns, period,
			(u64)ktime_to_ns(hrtimer_get_expires(&output->vblank_timer)));
	return 0;
}

static void virtio_gpu_disable_vblank(struct drm_crtc *crtc)
{
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	unsigned long flags;

	spin_lock_irqsave(&output->vblank_phase_lock, flags);
	WRITE_ONCE(output->vblank_timer_on, false);
	spin_unlock_irqrestore(&output->vblank_phase_lock, flags);
	/* DRM invokes this under event_lock, so cancellation cannot wait for
	 * drm_crtc_handle_vblank(). If a running callback has already chosen
	 * RESTART, its next invocation observes timer_on=false and stops
	 * without issuing a vblank; teardown cancels synchronously. */
	hrtimer_try_to_cancel(&output->vblank_timer);
	if (atomic_inc_return(&virtio_gpu_vblank_state_trace) <= 32)
		pr_info("virtgpu-vblank disable crtc=%d now=%llu\n",
			output->index, ktime_get_ns());
}

void virtio_gpu_vblank_phase_update(struct virtio_gpu_device *vgdev, u64 stamp, u32 display_period)
{
	u64 now_ns = ktime_get_ns();
	int i;

	atomic64_set(&vgdev->vblank_phase_ns, stamp);
	for (i = 0; i < vgdev->num_scanouts; i++) {
		struct virtio_gpu_output *output = &vgdev->outputs[i];
		unsigned long flags;
		u64 period, phase, anchor;

		spin_lock_irqsave(&output->vblank_phase_lock, flags);
		if (!READ_ONCE(output->vblank_timer_on)) {
			spin_unlock_irqrestore(&output->vblank_phase_lock, flags);
			continue;
		}
		period = ktime_to_ns(output->vblank_period);
		anchor = virtio_gpu_vblank_on_grid(stamp, output->vblank_counted_ns, period, display_period);
		if (anchor != stamp)
			atomic64_set(&vgdev->vblank_phase_ns, anchor);
		phase = virtio_gpu_vblank_last(anchor, now_ns, period);
		if (!phase) {
			spin_unlock_irqrestore(&output->vblank_phase_lock, flags);
			continue;
		}
#if defined(LKL_PF) && LKL_PF
		{
			u64 predicted = ktime_to_ns(hrtimer_get_expires(&output->vblank_timer));
			s64 error = predicted > period ? (s64)(predicted - period) - (s64)phase : 0;

			pf_drm_mark(LKL_PF_DRM_VBLANK_PHASE, (u64)error, stamp, phase);
		}
#endif
		{
			u64 armed = ktime_to_ns(hrtimer_get_expires(&output->vblank_timer));
			u64 next = virtio_gpu_vblank_rearm(phase, output->vblank_counted_ns, period);

			next = virtio_gpu_vblank_advance(armed, next, period);
			if (next != armed)
				hrtimer_start(&output->vblank_timer, ns_to_ktime(next), HRTIMER_MODE_ABS);
		}
		spin_unlock_irqrestore(&output->vblank_phase_lock, flags);
	}
}

static bool virtio_gpu_get_vblank_timestamp(struct drm_crtc *crtc, int *max_error, ktime_t *vblank_time, bool in_vblank_irq)
{
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);

	if (!READ_ONCE(vblank->enabled)) {
		*vblank_time = ktime_get();
		return true;
	}
	/* Stable across phase re-arms: only the timer callback publishes this
	 * timestamp before it advances the matching DRM vblank count. */
	*vblank_time = READ_ONCE(output->vblank_irq_time);
	return true;
}

static const struct drm_crtc_funcs virtio_gpu_crtc_funcs = {
	.set_config             = drm_atomic_helper_set_config,
	.destroy                = drm_crtc_cleanup,

	.page_flip              = drm_atomic_helper_page_flip,
	.reset                  = drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank          = virtio_gpu_enable_vblank,
	.disable_vblank         = virtio_gpu_disable_vblank,
	.get_vblank_timestamp   = virtio_gpu_get_vblank_timestamp,
};

#if defined(LKL_PF) && LKL_PF
static u32 pf_fb_resource(const struct drm_framebuffer *fb)
{
	return fb ? gem_to_virtio_gpu_obj(fb->obj[0])->hw_res_handle : 0;
}

static int virtio_gpu_pf_dirtyfb(struct drm_framebuffer *fb,
				 struct drm_file *file, unsigned int flags,
				 unsigned int color, struct drm_clip_rect *clips,
				 unsigned int num_clips)
{
	u64 start = pf_drm_start();
	int ret = drm_atomic_helper_dirtyfb(fb, file, flags, color, clips, num_clips);

	if (start)
		pf_drm_end(LKL_PF_DRM_FB_DIRTY, start, pf_fb_resource(fb),
			   fb->base.id, num_clips);
	return ret;
}
#endif

static const struct drm_framebuffer_funcs virtio_gpu_fb_funcs = {
	.create_handle = drm_gem_fb_create_handle,
	.destroy = drm_gem_fb_destroy,
#if defined(LKL_PF) && LKL_PF
	.dirty = virtio_gpu_pf_dirtyfb,
#else
	.dirty = drm_atomic_helper_dirtyfb,
#endif
};

static int
virtio_gpu_framebuffer_init(struct drm_device *dev,
			    struct virtio_gpu_framebuffer *vgfb,
			    const struct drm_mode_fb_cmd2 *mode_cmd,
			    struct drm_gem_object *obj)
{
	int ret;

	vgfb->base.obj[0] = obj;

	drm_helper_mode_fill_fb_struct(dev, &vgfb->base, mode_cmd);

	ret = drm_framebuffer_init(dev, &vgfb->base, &virtio_gpu_fb_funcs);
	if (ret) {
		vgfb->base.obj[0] = NULL;
		return ret;
	}
	return 0;
}

static void virtio_gpu_crtc_atomic_enable(struct drm_crtc *crtc,
					  struct drm_atomic_state *state)
{
	drm_crtc_vblank_on(crtc);
}

static void virtio_gpu_crtc_atomic_disable(struct drm_crtc *crtc,
					   struct drm_atomic_state *state)
{
	struct drm_device *dev = crtc->dev;
	struct virtio_gpu_device *vgdev = dev->dev_private;
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);

	drm_crtc_vblank_off(crtc);
	virtio_gpu_cmd_set_scanout(vgdev, output->index, 0, 0, 0, 0, 0);
	virtio_gpu_notify(vgdev);
}


/*
 * LKL L4: the device completed the flush of a commit: send its page-flip event.  Runs from the fence's signal path (virtio_gpu_fence_event_process, fence driver
 * lock held, interrupts off) or, for a fence that had completed already, from the crtc flush.
 */
static void virtio_gpu_flip_done(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct virtio_gpu_fence *flip = container_of(cb, struct virtio_gpu_fence, flip_cb);
	struct drm_crtc *crtc = flip->flip_crtc;
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct drm_pending_vblank_event *event = flip->flip_event;
	u64 now_ns = ktime_get_ns();
	u64 period = ktime_to_ns(output->vblank_period);
	struct virtio_gpu_device *vgdev = crtc->dev->dev_private;
	u64 stamp = atomic64_read(&vgdev->vblank_phase_ns);
	u64 phase = virtio_gpu_vblank_last(stamp, now_ns, period);
	unsigned long flags;

	if (atomic_read(&virtio_gpu_flip_trace) <= 32)
		pr_info("virtgpu-flip fence crtc=%d event=%d now=%llu\n",
			output->index, !!event, now_ns);
	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	if (event) {
		ktime_t counted_time;
		u64 count = drm_crtc_vblank_count_and_time(crtc, &counted_time);

		phase = virtio_gpu_vblank_event_phase(phase,
				ktime_to_ns(counted_time) > 0 ?
				ktime_to_ns(counted_time) : 0, period);
		if (phase) {
			/* The sequence is always DRM's current count, so it never
			 * regresses. A stale counted time makes event_phase return
			 * the projected grid slot: only the timestamp moves forward;
			 * otherwise count and time share a grid slot, including
			 * when the fence beats the timer. */
			event->pipe = drm_crtc_index(crtc);
			if (event->event.base.type == DRM_EVENT_CRTC_SEQUENCE) {
				event->event.seq.sequence = count;
				event->event.seq.time_ns = phase;
			} else {
				event->event.vbl.sequence = count;
				event->event.vbl.tv_sec = phase / NSEC_PER_SEC;
				event->event.vbl.tv_usec = (phase % NSEC_PER_SEC) / NSEC_PER_USEC;
			}
			drm_send_event_timestamp_locked(crtc->dev, &event->base, ns_to_ktime(phase));
		} else {
			drm_crtc_send_vblank_event(crtc, event);
		}
	}
	if (flip->flip_vblank_ref) {
		flip->flip_vblank_ref = false;
		drm_crtc_vblank_put(crtc);
	}
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
#if defined(LKL_PF) && LKL_PF
	if (event && phase)
		pf_drm_mark(LKL_PF_DRM_FLIP_EVENT_LATENCY, ktime_get_ns() - phase,
			    virtio_gpu_pf_fence_id(fence), phase);
#endif
	dma_fence_put(fence);
}

static void virtio_gpu_crtc_atomic_flush(struct drm_crtc *crtc,
					 struct drm_atomic_state *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state,
									  crtc);
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct virtio_gpu_fence *fence = output->flip_fence;
	bool had_event = !!crtc_state->event;
	bool had_fence = !!fence;
	u64 fid = fence ? fence->fence_id : 0;	/* the frame's sequence id: the core's frame tracker and every DRM_* pf record carry it */
	char path = 'n';
	int trace = atomic_inc_return(&virtio_gpu_flip_trace);

	/*
	 * The primary plane issued a fenced flush for this commit. The event
	 * belongs to that fence, not to a shared output slot: even after a
	 * stalled commit, a later flip cannot steal or discard its event.
	 * A commit without a fence uses the software vblank below.
	 */
	output->flip_fence = NULL;
	if (fence) {
		if (crtc_state->event) {
			fence->flip_crtc = crtc;
			fence->flip_event = crtc_state->event;
			crtc_state->event = NULL;
			/* Keep the software vblank (and its counted time) running
			 * while the event is in flight; flip_done drops the ref. */
			fence->flip_vblank_ref = drm_crtc_vblank_get(crtc) == 0;
			path = 'f';
			if (dma_fence_add_callback(&fence->f, &fence->flip_cb,
						   virtio_gpu_flip_done))
				virtio_gpu_flip_done(&fence->f, &fence->flip_cb);
		} else {
			dma_fence_put(&fence->f);
		}
	}

	/*
	 * With the software vblank source, a commit without a fenced flush
	 * arms its event for the next timer vblank or sends it if unavailable.
	 */
	if (crtc_state->event) {
		path = 'a';
		spin_lock_irq(&crtc->dev->event_lock);
		if (drm_crtc_vblank_get(crtc) != 0) {
			drm_crtc_send_vblank_event(crtc, crtc_state->event);
			path = 'i';
		} else {
			drm_crtc_arm_vblank_event(crtc, crtc_state->event);
			path = 'v';
		}
		crtc_state->event = NULL;
		spin_unlock_irq(&crtc->dev->event_lock);
	}
	if (trace <= 32)
		pr_info("virtgpu-flip commit=%d fid=%llu crtc=%d active=%d fence=%d event=%d path=%c enabled=%d timer=%d expiry=%llu now=%llu vblank_irqs=%d\n",
			trace, fid, output->index, crtc_state->active, had_fence, had_event,
			path, READ_ONCE(drm_crtc_vblank_crtc(crtc)->enabled),
			READ_ONCE(output->vblank_timer_on),
			(u64)ktime_to_ns(hrtimer_get_expires(&output->vblank_timer)),
			ktime_get_ns(), atomic_read(&virtio_gpu_vblank_trace));
}

static const struct drm_crtc_helper_funcs virtio_gpu_crtc_helper_funcs = {
	.atomic_flush  = virtio_gpu_crtc_atomic_flush,
	.atomic_enable = virtio_gpu_crtc_atomic_enable,
	.atomic_disable = virtio_gpu_crtc_atomic_disable,
};

static void virtio_gpu_enc_mode_set(struct drm_encoder *encoder,
				    struct drm_display_mode *mode,
				    struct drm_display_mode *adjusted_mode)
{
}

static void virtio_gpu_enc_enable(struct drm_encoder *encoder)
{
}

static void virtio_gpu_enc_disable(struct drm_encoder *encoder)
{
}

static int virtio_gpu_conn_get_modes(struct drm_connector *connector)
{
	struct virtio_gpu_output *output =
		drm_connector_to_virtio_gpu_output(connector);
	struct drm_display_mode *mode = NULL;
	int count, width, height;

	count = drm_edid_connector_add_modes(connector);
	if (count)
		return count;

	width  = le32_to_cpu(output->info.r.width);
	height = le32_to_cpu(output->info.r.height);
	count = drm_add_modes_noedid(connector, XRES_MAX, YRES_MAX);

	if (width == 0 || height == 0) {
		drm_set_preferred_mode(connector, XRES_DEF, YRES_DEF);
	} else {
		DRM_DEBUG("add mode: %dx%d\n", width, height);
		mode = drm_cvt_mode(connector->dev, width, height, 60,
				    false, false, false);
		if (!mode)
			return count;
		mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static enum drm_mode_status virtio_gpu_conn_mode_valid(struct drm_connector *connector,
				      struct drm_display_mode *mode)
{
	struct virtio_gpu_output *output =
		drm_connector_to_virtio_gpu_output(connector);
	int width, height;

	width  = le32_to_cpu(output->info.r.width);
	height = le32_to_cpu(output->info.r.height);

	if (!(mode->type & DRM_MODE_TYPE_PREFERRED))
		return MODE_OK;
	if (mode->hdisplay == XRES_DEF && mode->vdisplay == YRES_DEF)
		return MODE_OK;
	if (mode->hdisplay <= width  && mode->hdisplay >= width - 16 &&
	    mode->vdisplay <= height && mode->vdisplay >= height - 16)
		return MODE_OK;

	DRM_DEBUG("del mode: %dx%d\n", mode->hdisplay, mode->vdisplay);
	return MODE_BAD;
}

static const struct drm_encoder_helper_funcs virtio_gpu_enc_helper_funcs = {
	.mode_set   = virtio_gpu_enc_mode_set,
	.enable     = virtio_gpu_enc_enable,
	.disable    = virtio_gpu_enc_disable,
};

static const struct drm_connector_helper_funcs virtio_gpu_conn_helper_funcs = {
	.get_modes    = virtio_gpu_conn_get_modes,
	.mode_valid   = virtio_gpu_conn_mode_valid,
};

static enum drm_connector_status virtio_gpu_conn_detect(
			struct drm_connector *connector,
			bool force)
{
	struct virtio_gpu_output *output =
		drm_connector_to_virtio_gpu_output(connector);

	if (output->info.enabled)
		return connector_status_connected;
	else
		return connector_status_disconnected;
}

static void virtio_gpu_conn_destroy(struct drm_connector *connector)
{
	drm_connector_unregister(connector);
	drm_connector_cleanup(connector);
}

static const struct drm_connector_funcs virtio_gpu_connector_funcs = {
	.detect = virtio_gpu_conn_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = virtio_gpu_conn_destroy,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static int vgdev_output_init(struct virtio_gpu_device *vgdev, int index)
{
	struct drm_device *dev = vgdev->ddev;
	struct virtio_gpu_output *output = vgdev->outputs + index;
	struct drm_connector *connector = &output->conn;
	struct drm_encoder *encoder = &output->enc;
	struct drm_crtc *crtc = &output->crtc;
	struct drm_plane *primary, *cursor;

	output->index = index;
	output->flip_fence_ctx = dma_fence_context_alloc(1);
	spin_lock_init(&output->vblank_phase_lock);
	spin_lock_init(&output->vblank_delivery_lock);
	output->vblank_period = ns_to_ktime(16666667);
	hrtimer_init(&output->vblank_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	output->vblank_timer.function = virtio_gpu_vblank_simulate;
	if (index == 0) {
		output->info.enabled = cpu_to_le32(true);
		output->info.r.width = cpu_to_le32(XRES_DEF);
		output->info.r.height = cpu_to_le32(YRES_DEF);
	}

	primary = virtio_gpu_plane_init(vgdev, DRM_PLANE_TYPE_PRIMARY, index);
	if (IS_ERR(primary))
		return PTR_ERR(primary);
	cursor = virtio_gpu_plane_init(vgdev, DRM_PLANE_TYPE_CURSOR, index);
	if (IS_ERR(cursor))
		return PTR_ERR(cursor);
	drm_crtc_init_with_planes(dev, crtc, primary, cursor,
				  &virtio_gpu_crtc_funcs, NULL);
	drm_crtc_helper_add(crtc, &virtio_gpu_crtc_helper_funcs);

	drm_connector_init(dev, connector, &virtio_gpu_connector_funcs,
			   DRM_MODE_CONNECTOR_VIRTUAL);
	drm_connector_helper_add(connector, &virtio_gpu_conn_helper_funcs);
	if (vgdev->has_edid)
		drm_connector_attach_edid_property(connector);

	drm_simple_encoder_init(dev, encoder, DRM_MODE_ENCODER_VIRTUAL);
	drm_encoder_helper_add(encoder, &virtio_gpu_enc_helper_funcs);
	encoder->possible_crtcs = 1 << index;

	drm_connector_attach_encoder(connector, encoder);
	drm_connector_register(connector);
	return 0;
}

static struct drm_framebuffer *
virtio_gpu_user_framebuffer_create(struct drm_device *dev,
				   struct drm_file *file_priv,
				   const struct drm_mode_fb_cmd2 *mode_cmd)
{
	struct drm_gem_object *obj = NULL;
	struct virtio_gpu_framebuffer *virtio_gpu_fb;
	int ret;

	if (mode_cmd->pixel_format != DRM_FORMAT_HOST_XRGB8888 &&
	    mode_cmd->pixel_format != DRM_FORMAT_HOST_ARGB8888)
		return ERR_PTR(-ENOENT);

	/* lookup object associated with res handle */
	obj = drm_gem_object_lookup(file_priv, mode_cmd->handles[0]);
	if (!obj)
		return ERR_PTR(-EINVAL);

	virtio_gpu_fb = kzalloc(sizeof(*virtio_gpu_fb), GFP_KERNEL);
	if (virtio_gpu_fb == NULL) {
		drm_gem_object_put(obj);
		return ERR_PTR(-ENOMEM);
	}

	ret = virtio_gpu_framebuffer_init(dev, virtio_gpu_fb, mode_cmd, obj);
	if (ret) {
		kfree(virtio_gpu_fb);
		drm_gem_object_put(obj);
		return NULL;
	}

	return &virtio_gpu_fb->base;
}

/*
 * LKL L4: the stock commit tail without the wait for vblanks, plus a wait for the commit's flip_done: the page-flip event is now sent when the device completes the
 * flush (virtio_gpu_flip_done), i.e. when the outer compositor showed the frame.  A blocking commit (legacy SETCRTC, a blocking atomic ioctl) therefore returns once its frame
 * was shown, like a commit on hardware that waits for a vblank, and a following non-blocking flip is not refused with EBUSY because the previous event is still due.  A
 * non-blocking commit waits in its work item.  The core completes every flush, at the latest when its presenter disconnects; the core's own timeout bounds a presenter that never
 * answers, and drm_atomic_helper_wait_for_flip_done gives up (with an error message) after 10 s.
 */
static void virtio_gpu_commit_tail(struct drm_atomic_state *state)
{
	struct drm_device *dev = state->dev;
#if defined(LKL_PF) && LKL_PF
	u64 start = pf_drm_start();
#endif

	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, state);
	drm_atomic_helper_fake_vblank(state);
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_wait_for_flip_done(dev, state);
	drm_atomic_helper_cleanup_planes(dev, state);
#if defined(LKL_PF) && LKL_PF
	if (start)
		pf_drm_end(LKL_PF_DRM_ATOMIC_TAIL, start, hash_ptr(state, 32), 0, 0);
#endif
}

#if defined(LKL_PF) && LKL_PF
static int virtio_gpu_pf_commit(struct drm_device *dev, struct drm_atomic_state *state,
				bool nonblock)
{
	u64 start = pf_drm_start();
	u32 cookie = 0;
	int ret;

	if (start) {
		struct drm_plane_state *old, *new;
		struct drm_plane *plane;
		u32 tid = lkl_pf_gtid();
		int i;

		cookie = hash_ptr(state, 32);
		for_each_oldnew_plane_in_state(state, plane, old, new, i)
			lkl_pf_rec(LKL_PF_DRM_ATOMIC_PLANE, tid, start, start,
				   cookie, plane->base.id,
				   ((u64)pf_fb_resource(old->fb) << 32) |
				   pf_fb_resource(new->fb));
	}

	ret = drm_atomic_helper_commit(dev, state, nonblock);
	if (start)
		pf_drm_end(LKL_PF_DRM_ATOMIC, start, cookie, nonblock, ret);
	return ret;
}
#endif

static const struct drm_mode_config_helper_funcs virtio_gpu_mode_config_helpers = {
	.atomic_commit_tail = virtio_gpu_commit_tail,
};

static int virtio_gpu_atomic_check(struct drm_device *dev,
				   struct drm_atomic_state *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *old_state, *new_state;
	int i, ret;

	/* Add unchanged primary planes before the helper checks plane
	 * visibility and source/destination rectangles. The disable unbound
	 * the scanout, so an off/on transition needs a full plane replay. */
	for_each_oldnew_crtc_in_state(state, crtc, old_state, new_state, i) {
		if (!new_state->active ||
		    (old_state->active && !drm_atomic_crtc_needs_modeset(new_state)))
			continue;
		ret = drm_atomic_add_affected_planes(state, crtc);
		if (ret)
			return ret;
	}

	return drm_atomic_helper_check(dev, state);
}

static const struct drm_mode_config_funcs virtio_gpu_mode_funcs = {
	.fb_create = virtio_gpu_user_framebuffer_create,
	.atomic_check = virtio_gpu_atomic_check,
#if defined(LKL_PF) && LKL_PF
	.atomic_commit = virtio_gpu_pf_commit,
#else
	.atomic_commit = drm_atomic_helper_commit,
#endif
};

int virtio_gpu_modeset_init(struct virtio_gpu_device *vgdev)
{
	int i, ret;

	if (!vgdev->num_scanouts)
		return 0;

	ret = drmm_mode_config_init(vgdev->ddev);
	if (ret)
		return ret;

	vgdev->ddev->mode_config.quirk_addfb_prefer_host_byte_order = true;
	vgdev->ddev->mode_config.funcs = &virtio_gpu_mode_funcs;
	vgdev->ddev->mode_config.helper_private = &virtio_gpu_mode_config_helpers;

	/* modes will be validated against the framebuffer size */
	vgdev->ddev->mode_config.min_width = XRES_MIN;
	vgdev->ddev->mode_config.min_height = YRES_MIN;
	vgdev->ddev->mode_config.max_width = XRES_MAX;
	vgdev->ddev->mode_config.max_height = YRES_MAX;

	/* fb_modifiers_not_supported stays false: the planes advertise LINEAR (virtgpu_plane.c) */

	for (i = 0 ; i < vgdev->num_scanouts; ++i)
		vgdev_output_init(vgdev, i);

	drm_mode_config_reset(vgdev->ddev);
	ret = drm_vblank_init(vgdev->ddev, vgdev->num_scanouts);
	if (ret)
		return ret;
	return 0;
}

void virtio_gpu_modeset_fini(struct virtio_gpu_device *vgdev)
{
	int i;

	if (!vgdev->num_scanouts)
		return;

	for (i = 0 ; i < vgdev->num_scanouts; ++i) {
		/* Teardown runs after DRM shutdown, outside event_lock. */
		hrtimer_cancel(&vgdev->outputs[i].vblank_timer);
		drm_edid_free(vgdev->outputs[i].drm_edid);
	}
}
