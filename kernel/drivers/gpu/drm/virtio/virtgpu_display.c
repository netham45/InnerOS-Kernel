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
#include <linux/hrtimer.h>
#include <linux/moduleparam.h>

#include "virtgpu_drv.h"
#include "virtgpu_pf.h"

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

/*
 * LKL software vblank (boot parameter virtio_gpu.vblank=1, default OFF).  Stock virtio-gpu has no vblank: DRM_IOCTL_WAIT_VBLANK fails, so Xorg's Present, Mesa's swap interval
 * and KWin's frame clock have nothing to wait for and every client renders flat out (glxgears 220-450 FPS with vblank_mode=1).  With the parameter the crtc has a vblank
 * source: an hrtimer at the mode's refresh period (drm_calc_timestamping_constants), started only while somebody holds a vblank reference (the DRM core disables it again
 * after its idle delay) and re-phased by every page-flip completion (virtio_gpu_flip_done: a completed flip IS a vblank, and the flip completes when the outer compositor
 * showed the frame, i.e. on the presenter's timeline).  Page-flip events keep their fence-paced delivery; a commit without a fenced flush arms its event for the next vblank.
 */
static bool virtio_gpu_vblank;
module_param_named(vblank, virtio_gpu_vblank, bool, 0444);
MODULE_PARM_DESC(vblank, "software vblank paced by an hrtimer and by page-flip completions (default off)");

static enum hrtimer_restart virtio_gpu_vblank_simulate(struct hrtimer *timer)
{
	struct virtio_gpu_output *output = container_of(timer, struct virtio_gpu_output, vblank_timer);

	hrtimer_forward_now(timer, output->vblank_period);	/* before the vblank core reads the timestamp (see virtio_gpu_get_vblank_timestamp) */
	drm_crtc_handle_vblank(&output->crtc);
	return HRTIMER_RESTART;
}

static int virtio_gpu_enable_vblank(struct drm_crtc *crtc)
{
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);

	drm_calc_timestamping_constants(crtc, &crtc->mode);
	output->vblank_period = ns_to_ktime(vblank->framedur_ns ? vblank->framedur_ns : 16666667);
	hrtimer_init(&output->vblank_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	output->vblank_timer.function = virtio_gpu_vblank_simulate;
	WRITE_ONCE(output->vblank_timer_on, true);
	hrtimer_start(&output->vblank_timer, output->vblank_period, HRTIMER_MODE_REL);
	return 0;
}

static void virtio_gpu_disable_vblank(struct drm_crtc *crtc)
{
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);

	WRITE_ONCE(output->vblank_timer_on, false);
	hrtimer_cancel(&output->vblank_timer);
}

static bool virtio_gpu_get_vblank_timestamp(struct drm_crtc *crtc, int *max_error, ktime_t *vblank_time, bool in_vblank_irq)
{
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);

	if (!READ_ONCE(vblank->enabled)) {
		*vblank_time = ktime_get();
		return true;
	}
	/* the timer was rolled forward before this call (virtio_gpu_vblank_simulate / virtio_gpu_flip_done): this vblank happened one period before its expiry */
	*vblank_time = ktime_sub(READ_ONCE(output->vblank_timer.node.expires), output->vblank_period);
	return true;
}

static const struct drm_crtc_funcs virtio_gpu_crtc_funcs = {
	.set_config             = drm_atomic_helper_set_config,
	.destroy                = drm_crtc_cleanup,

	.page_flip              = drm_atomic_helper_page_flip,
	.reset                  = drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank          = virtio_gpu_enable_vblank,		/* only called when drm_vblank_init ran (virtio_gpu.vblank=1) */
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

static void virtio_gpu_crtc_mode_set_nofb(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct virtio_gpu_device *vgdev = dev->dev_private;
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);

	virtio_gpu_cmd_set_scanout(vgdev, output->index, 0,
				   crtc->mode.hdisplay,
				   crtc->mode.vdisplay, 0, 0);
	virtio_gpu_notify(vgdev);
}

static void virtio_gpu_crtc_atomic_enable(struct drm_crtc *crtc,
					  struct drm_atomic_state *state)
{
	if (virtio_gpu_vblank)
		drm_crtc_vblank_on(crtc);
}

static void virtio_gpu_crtc_atomic_disable(struct drm_crtc *crtc,
					   struct drm_atomic_state *state)
{
	struct drm_device *dev = crtc->dev;
	struct virtio_gpu_device *vgdev = dev->dev_private;
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);

	if (virtio_gpu_vblank)
		drm_crtc_vblank_off(crtc);
	virtio_gpu_cmd_set_scanout(vgdev, output->index, 0, 0, 0, 0, 0);
	virtio_gpu_notify(vgdev);
}

static int virtio_gpu_crtc_atomic_check(struct drm_crtc *crtc,
					struct drm_atomic_state *state)
{
	return 0;
}

/*
 * LKL L4: the device completed the flush of a commit: send its page-flip event.  Runs from the fence's signal path (virtio_gpu_fence_event_process, fence driver
 * lock held, interrupts off) or, for a fence that had completed already, from the crtc flush.
 */
static void virtio_gpu_flip_done(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct virtio_gpu_output *output = container_of(cb, struct virtio_gpu_output, flip_cb);
	struct drm_crtc *crtc = &output->crtc;
	struct drm_pending_vblank_event *event;
	unsigned long flags;

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	event = output->flip_event;
	output->flip_event = NULL;
	if (event)
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
	/* a completed flip is a vblank: re-phase the software vblank timer to it and count it (event_lock is not held: drm_crtc_handle_vblank takes it) */
	if (READ_ONCE(output->vblank_timer_on)) {
		hrtimer_start(&output->vblank_timer, output->vblank_period, HRTIMER_MODE_REL);
		drm_crtc_handle_vblank(crtc);
	}
	dma_fence_put(fence);
}

static void virtio_gpu_crtc_atomic_flush(struct drm_crtc *crtc,
					 struct drm_atomic_state *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state,
									  crtc);
	struct virtio_gpu_output *output = drm_crtc_to_virtio_gpu_output(crtc);
	struct virtio_gpu_fence *fence = output->flip_fence;

	/*
	 * The primary plane issued a fenced flush for this commit (virtgpu_plane.c): take over the page-flip event.  The atomic core requires the driver to
	 * have consumed crtc_state->event by hw_done, which this does; the commit's flip_done completes when the event is sent, so the next commit on this
	 * crtc waits for the frame: that is the pacing.  One commit per crtc is in flight, so one event slot is enough.
	 */
	output->flip_fence = NULL;
	if (fence) {
		if (crtc_state->event && !WARN_ON(output->flip_event)) {
			output->flip_event = crtc_state->event;
			crtc_state->event = NULL;
			if (dma_fence_add_callback(&fence->f, &output->flip_cb,
						   virtio_gpu_flip_done))
				virtio_gpu_flip_done(&fence->f, &output->flip_cb);
		} else {
			dma_fence_put(&fence->f);
		}
	}

	/*
	 * virtio-gpu can't do modeset and plane update operations
	 * independent from each other.  So the actual modeset happens
	 * in the plane update callback, and here we just check
	 * whenever we must force the modeset.
	 */
	if (drm_atomic_crtc_needs_modeset(crtc_state)) {
		output->needs_modeset = true;
	}

	/*
	 * With a vblank source (virtio_gpu.vblank=1) the atomic helper no longer sends the event of a commit that issued no fenced flush at commit time (no_vblank is
	 * false): arm it for the next vblank (the software timer), or send it at once when no vblank reference can be taken.
	 */
	if (virtio_gpu_vblank && crtc_state->event) {
		spin_lock_irq(&crtc->dev->event_lock);
		if (drm_crtc_vblank_get(crtc) != 0)
			drm_crtc_send_vblank_event(crtc, crtc_state->event);
		else
			drm_crtc_arm_vblank_event(crtc, crtc_state->event);
		crtc_state->event = NULL;
		spin_unlock_irq(&crtc->dev->event_lock);
	}
}

static const struct drm_crtc_helper_funcs virtio_gpu_crtc_helper_funcs = {
	.mode_set_nofb = virtio_gpu_crtc_mode_set_nofb,
	.atomic_check  = virtio_gpu_crtc_atomic_check,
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

static const struct drm_mode_config_funcs virtio_gpu_mode_funcs = {
	.fb_create = virtio_gpu_user_framebuffer_create,
	.atomic_check = drm_atomic_helper_check,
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
	if (virtio_gpu_vblank) {
		ret = drm_vblank_init(vgdev->ddev, vgdev->num_scanouts);
		if (ret)
			return ret;
	}
	return 0;
}

void virtio_gpu_modeset_fini(struct virtio_gpu_device *vgdev)
{
	int i;

	if (!vgdev->num_scanouts)
		return;

	for (i = 0 ; i < vgdev->num_scanouts; ++i)
		drm_edid_free(vgdev->outputs[i].drm_edid);
}
