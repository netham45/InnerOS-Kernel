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

#ifndef VIRTIO_DRV_H
#define VIRTIO_DRV_H

#include <linux/hrtimer.h>
#include <linux/dma-direction.h>
#include <linux/virtio.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_config.h>
#include <linux/virtio_gpu.h>

#include <drm/drm_atomic.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_probe_helper.h>
#include <drm/virtgpu_drm.h>
#include <linux/atomic.h>
#include <linux/bitops.h>

#include "virtgpu_gemkind.h"
#include "virtgpu_why.h"

#define DRIVER_NAME "virtio_gpu"
#define DRIVER_DESC "virtio GPU"
#define DRIVER_DATE "0"

#define DRIVER_MAJOR 0
#define DRIVER_MINOR 1
#define DRIVER_PATCHLEVEL 0

#define STATE_INITIALIZING 0
#define STATE_OK 1
#define STATE_ERR 2

#define MAX_CAPSET_ID 63
#define MAX_RINGS 64

/* See virtio_gpu_ctx_create. One additional character for NULL terminator. */
#define DEBUG_NAME_MAX_LEN 65

struct virtio_gpu_object_params {
	unsigned long size;
	bool dumb;
	/* 3d */
	bool virgl;
	bool blob;

	/* classic resources only */
	uint32_t format;
	uint32_t width;
	uint32_t height;
	uint32_t target;
	uint32_t bind;
	uint32_t depth;
	uint32_t array_size;
	uint32_t last_level;
	uint32_t nr_samples;
	uint32_t flags;
	uint32_t stride;	/* the row pitch user space laid the guest pages out with (drm_virtgpu_resource_create.stride); 0: not given */

	/* the creating context is a Venus context (virtgpu_gtt.c: game class) */
	bool venus;
	/* the creator is the display server, whose scanout buffers go before those of programs (virtgpu_contig.c) */
	bool display_server;

	/* blob resources only */
	uint32_t ctx_id;
	uint32_t blob_mem;
	uint32_t blob_flags;
	uint64_t blob_id;
};

struct virtio_gpu_gtt;

struct virtio_gpu_object {
	struct drm_gem_shmem_object base;
	uint32_t hw_res_handle;
	bool dumb;
	bool created;
	/* virtgpu_gtt.c: guest pages the host maps as this resource's GPU storage (a Venus guest-page blob, whose CPU view is the same pages, or a virgl resource created with
	 * LKL_CREATE_3D_STORAGE).  After UNREF it waits for its proof (LKL_PROOFS) before the pages are Linux's again. */
	struct virtio_gpu_gtt *gtt;
	bool id_reserved;		/* the device may still hold pages under hw_res_handle: the id comes back with the proof */
	/* A shared window texture gets its CPU backing (shmem pages + ATTACH_BACKING) on first use: mmap, a transfer ioctl, or the host's BACKING event. */
	bool backing_lazy;
	bool backing_attached;		/* read with smp_load_acquire: set once the device accepted the ATTACH_BACKING */
	struct mutex backing_lock;	/* one first use at a time, per object */
	bool host3d_blob, guest_blob;
	uint32_t blob_mem, blob_flags;
	/* LKL L3: a host-3D blob has two ids.  hw_res_handle (an ida entry, unique on the device) names it in every virtio command; srv_res_handle is the number the
	 * renderer behind the device gave it, which Venus command streams embed (vkCreateRingMESA, memory import) and user space must see as the resource id */
	uint32_t srv_res_handle;

	int uuid_state;
	unsigned long gk_flags;		/* virtgpu_gemkind.h: VGK_F_XFER */
	u8 gk_kind;			/* enum virtio_gpu_gem_kind, valid for shmem objects (set in virtio_gpu_object_create) */
	uuid_t uuid;
	/* virtgpu_prime.c: what the end of a CPU write through a mapped dma-buf (DMA_BUF_IOCTL_SYNC END|WRITE) pushes to the host: a plain SHARED 2-D virgl texture, whole,
	 * at the stride its guest pages have; cpu_w == 0: nothing is pushed.  cpu_ctx is the guest context that created it (the one the device has the resource attached to). */
	u32 cpu_ctx;
	u32 cpu_w, cpu_h, cpu_stride;
};
#define gem_to_virtio_gpu_obj(gobj) \
	container_of((gobj), struct virtio_gpu_object, base.base)

struct virtio_gpu_object_shmem {
	struct virtio_gpu_object base;
};

struct virtio_gpu_object_vram {
	struct virtio_gpu_object base;
	uint32_t map_state;
	uint32_t map_info;
	struct drm_mm_node vram_node;
};

#define to_virtio_gpu_shmem(virtio_gpu_object) \
	container_of((virtio_gpu_object), struct virtio_gpu_object_shmem, base)

#define to_virtio_gpu_vram(virtio_gpu_object) \
	container_of((virtio_gpu_object), struct virtio_gpu_object_vram, base)

struct virtio_gpu_object_array {
	struct ww_acquire_ctx ticket;
	struct list_head next;
	u32 nents, total;
	struct drm_gem_object *objs[] __counted_by(total);
};

struct virtio_gpu_vbuffer;
struct virtio_gpu_device;

typedef void (*virtio_gpu_resp_cb)(struct virtio_gpu_device *vgdev,
				   struct virtio_gpu_vbuffer *vbuf);

struct virtio_gpu_fence_driver {
	atomic64_t       last_fence_id;
	uint64_t         current_fence_id;
	uint64_t         context;
	struct list_head fences;
	spinlock_t       lock;
};

struct virtio_gpu_fence_event {
	struct drm_pending_event base;
	struct drm_event event;
};

struct virtio_gpu_fence {
	struct dma_fence f;
	uint32_t ring_idx;
	uint64_t fence_id;
	bool emit_fence_info;
	struct virtio_gpu_fence_event *e;
	struct virtio_gpu_fence_driver *drv;
	struct list_head node;
	/* Each scanout fence owns its event and callback. A stalled flip must
	 * never let a later fence complete (or lose) the wrong commit. */
	struct drm_crtc *flip_crtc;
	struct drm_pending_vblank_event *flip_event;
	bool flip_vblank_ref;	/* drm_crtc_vblank_get() taken for flip_event */
	struct dma_fence_cb flip_cb;
	/* Stall watchdog: when the flush went out and whether it is a scanout flip (the frame chain); the watchdog reports a flip fence unsignalled for 100 ms once. */
	u64 emit_ns;
	bool is_flip;
	bool stall_reported;
};

struct virtio_gpu_vbuffer {
	char *buf;
	int size;

	void *data_buf;
	uint32_t data_size;

	char *resp_buf;
	int resp_size;
	virtio_gpu_resp_cb resp_cb;
	void *resp_cb_data;

	struct virtio_gpu_object_array *objs;
	struct list_head list;

	uint32_t seqno;

	/* The task that built the command (ioctl and fault paths run in the caller's context): named in the error report, so a client that
	 * keeps issuing a command the host refuses (0x1205 on TRANSFER_FROM_HOST_3D at 15,600/s after a game exited) is identified. */
	pid_t pid;
	char comm[TASK_COMM_LEN];
};

struct virtio_gpu_output {
	int index;
	struct drm_crtc crtc;
	struct drm_connector conn;
	struct drm_encoder enc;
	struct virtio_gpu_display_one info;
	struct virtio_gpu_update_cursor cursor;
	const struct drm_edid *drm_edid;
	int cur_x;
	int cur_y;
	/* The current plane update's flush fence; atomic_flush transfers the
	 * commit's event to that fence until the core answers the flush. */
	struct virtio_gpu_fence *flip_fence;
	/* LKL: the dma-fence context of this output's flush (flip) fences, separate from the device-wide context every render / transfer / create fence uses (virtgpu_plane.c, docs/PS5_FENCE_TIMELINES.md) */
	uint64_t flip_fence_ctx;
	/* VideoOut phase supplied through private virtio config ABI v1; the timer
	 * counts real-grid vblanks independently of render/flush completion. */
	struct hrtimer vblank_timer;
	ktime_t vblank_period;
	spinlock_t vblank_phase_lock; /* serialize timer rephase with disable/cancel */
	spinlock_t vblank_delivery_lock; /* serialize timer callbacks through DRM */
	u64 vblank_counted_ns; /* under vblank_phase_lock: deduplicate rephased timer IRQs */
	ktime_t vblank_irq_time; /* time of the vblank currently being delivered */
	bool vblank_timer_on;
};
#define drm_crtc_to_virtio_gpu_output(x) \
	container_of(x, struct virtio_gpu_output, crtc)

struct virtio_gpu_framebuffer {
	struct drm_framebuffer base;
	struct virtio_gpu_fence *fence;
};
#define to_virtio_gpu_framebuffer(x) \
	container_of(x, struct virtio_gpu_framebuffer, base)

struct virtio_gpu_queue {
	struct virtqueue *vq;
	spinlock_t qlock;
	wait_queue_head_t ack_queue;
	struct work_struct dequeue_work;
	uint32_t seqno;
};

struct virtio_gpu_drv_capset {
	uint32_t id;
	uint32_t max_version;
	uint32_t max_size;
};

struct virtio_gpu_drv_cap_cache {
	struct list_head head;
	void *caps_cache;
	uint32_t id;
	uint32_t version;
	uint32_t size;
	atomic_t is_valid;
};

struct virtio_gpu_device {
	struct drm_device *ddev;

	struct virtio_device *vdev;

	struct virtio_gpu_output outputs[VIRTIO_GPU_MAX_SCANOUTS];
	uint32_t num_scanouts;

	struct virtio_gpu_queue ctrlq;
	struct virtio_gpu_queue cursorq;
	struct kmem_cache *vbufs;

	atomic_t pending_commands;

	struct ida	resource_ida;

	wait_queue_head_t resp_wq;
	/* current display info */
	spinlock_t display_info_lock;
	bool display_info_pending;

	struct virtio_gpu_fence_driver fence_drv;

	struct ida	ctx_id_ida;

	bool has_virgl_3d;
	bool has_edid;
	bool has_indirect;
	bool has_resource_assign_uuid;
	bool has_resource_blob;
	bool has_host_visible;
	bool has_context_init;
	struct virtio_shm_region host_visible_region;
	struct drm_mm host_visible_mm;

	struct work_struct config_changed_work;
	/* Private config ABI v1: refreshed in process context on each VideoOut
	 * config-change notification; fence callbacks consume only the cache. */
	struct work_struct vblank_phase_work;
	atomic64_t vblank_phase_ns;
	spinlock_t vblank_phase_work_lock; /* serialize config IRQ enqueue with stop */
	bool vblank_phase_work_ready;
	/* A display-info response must not run the hotplug helpers inside the ctrlq dequeue work: the client hotplug takes clientlist_mutex, which the
	 * fbdev's blocking commit holds while it waits for a flush fence that only this very dequeue work can signal. */
	struct work_struct hotplug_work;
	bool hotplug_work_ready;
	bool hotplug_work_stopped;	/* teardown: drop display-info hotplug events (never fall back to the inline path) */
	spinlock_t hotplug_work_lock;	/* serializes the stopped check + schedule_work with teardown */
	/* Fence stall watchdog (virtgpu_fence.c): a flip fence unsignalled for 100 ms is reported once with the state of the ctrlq dequeue work (pending but never
	 * started = a lost wake; running = where it is blocked, with its stack). Runs on system_unbound_wq, independent of the per-CPU pool the dequeue work uses. */
	struct delayed_work fence_wd;
	bool fence_wd_ready;
	struct task_struct *ctrlq_task;	/* the task running virtio_gpu_dequeue_ctrl_func, NULL between runs */
	u64 ctrlq_run_ns;		/* when that run started */

	struct work_struct obj_free_work;
	spinlock_t obj_free_lock;
	struct list_head obj_free_list;

	struct virtio_gpu_drv_capset *capsets;
	uint32_t num_capsets;
	uint64_t capset_id_mask;
	struct list_head cap_cache;

	/* protects uuid state when exporting */
	spinlock_t resource_export_lock;
	/* protects map state and host_visible_mm */
	spinlock_t host_visible_lock;
};

struct virtio_gpu_fpriv {
	uint32_t ctx_id;
	uint32_t context_init;
	bool context_created;
	bool guest_vram;	/* asked GET_CAPS for a Venus capset that covers use_guest_vram: its HOST3D blobs get guest pages (virtgpu_gtt.c) */
	struct vgtt_owner *gtt_owner;	/* a Venus context's: the process, for as long as what it was told holds (virtgpu_gtt.c) */
	uint32_t num_rings;
	uint64_t base_fence_ctx;
	uint64_t exec_fence_ctx;	/* LKL: the dma-fence context of this file's fences without a ring (execbuffer, 3D transfers): virtio_gpu_file_fence_ctx (docs/PS5_FENCE_TIMELINES.md "Per-file render timelines") */
	uint64_t ring_idx_mask;
	struct mutex context_lock;
	char debug_name[DEBUG_NAME_MAX_LEN];
	bool explicit_debug_name;
	struct virtio_gpu_tickets *tickets;	/* a Venus context's, from its first guest-page blob on (under context_lock; virtgpu_tickets.c) */
};

/* virtgpu_ioctl.c */
#define DRM_VIRTIO_NUM_IOCTLS 12
extern struct drm_ioctl_desc virtio_gpu_ioctls[DRM_VIRTIO_NUM_IOCTLS];
void virtio_gpu_create_context(struct drm_device *dev, struct drm_file *file);
void virtio_gpu_ctx_closing(struct drm_device *dev, struct drm_file *file);

/* virtgpu_kms.c */
int virtio_gpu_init(struct virtio_device *vdev, struct drm_device *dev);
void virtio_gpu_deinit(struct drm_device *dev);
void virtio_gpu_release(struct drm_device *dev);
int virtio_gpu_driver_open(struct drm_device *dev, struct drm_file *file);
void virtio_gpu_driver_postclose(struct drm_device *dev, struct drm_file *file);

/* virtgpu_gem.c */
int virtio_gpu_gem_object_open(struct drm_gem_object *obj,
			       struct drm_file *file);
void virtio_gpu_gem_object_close(struct drm_gem_object *obj,
				 struct drm_file *file);
int virtio_gpu_mode_dumb_create(struct drm_file *file_priv,
				struct drm_device *dev,
				struct drm_mode_create_dumb *args);
int virtio_gpu_mode_dumb_mmap(struct drm_file *file_priv,
			      struct drm_device *dev,
			      uint32_t handle, uint64_t *offset_p);

struct virtio_gpu_object_array *virtio_gpu_array_alloc(u32 nents);
struct virtio_gpu_object_array*
virtio_gpu_array_from_handles(struct drm_file *drm_file, u32 *handles, u32 nents);
void virtio_gpu_array_add_obj(struct virtio_gpu_object_array *objs,
			      struct drm_gem_object *obj);
int virtio_gpu_array_lock_resv(struct virtio_gpu_object_array *objs);
void virtio_gpu_array_unlock_resv(struct virtio_gpu_object_array *objs);
void virtio_gpu_array_add_fence(struct virtio_gpu_object_array *objs,
				struct dma_fence *fence);
void virtio_gpu_array_put_free(struct virtio_gpu_object_array *objs);
void virtio_gpu_array_put_free_delayed(struct virtio_gpu_device *vgdev,
				       struct virtio_gpu_object_array *objs);
void virtio_gpu_array_put_free_work(struct work_struct *work);

/* virtgpu_vq.c */
int virtio_gpu_alloc_vbufs(struct virtio_gpu_device *vgdev);
void virtio_gpu_free_vbufs(struct virtio_gpu_device *vgdev);
void virtio_gpu_cmd_create_resource(struct virtio_gpu_device *vgdev,
				    struct virtio_gpu_object *bo,
				    struct virtio_gpu_object_params *params,
				    struct virtio_gpu_object_array *objs,
				    struct virtio_gpu_fence *fence);
void virtio_gpu_cmd_unref_resource(struct virtio_gpu_device *vgdev,
				   struct virtio_gpu_object *bo);
void virtio_gpu_cmd_transfer_to_host_2d(struct virtio_gpu_device *vgdev,
					uint64_t offset,
					uint32_t width, uint32_t height,
					uint32_t x, uint32_t y,
					struct virtio_gpu_object_array *objs,
					struct virtio_gpu_fence *fence);
void virtio_gpu_cmd_resource_flush(struct virtio_gpu_device *vgdev,
				   uint32_t resource_id,
				   uint32_t x, uint32_t y,
				   uint32_t width, uint32_t height,
				   struct virtio_gpu_object_array *objs,
				   struct virtio_gpu_fence *fence);
void virtio_gpu_cmd_set_scanout(struct virtio_gpu_device *vgdev,
				uint32_t scanout_id, uint32_t resource_id,
				uint32_t width, uint32_t height,
				uint32_t x, uint32_t y);
void virtio_gpu_object_attach(struct virtio_gpu_device *vgdev,
			      struct virtio_gpu_object *obj,
			      struct virtio_gpu_mem_entry *ents,
			      unsigned int nents);
/* ATTACH_BACKING, waiting for the answer: 0 = attached; @ents is owned by the command.  -EINTR / -ETIMEDOUT (virtio_gpu_sync_left): the waiter left, the
 * answer comes later (a refusal then clears obj->backing_attached) */
int virtio_gpu_object_attach_sync(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj,
				  struct virtio_gpu_mem_entry *ents, unsigned int nents);
void virtio_gpu_cmd_unref_id(struct virtio_gpu_device *vgdev, u32 id, bool put_id);
void virtio_gpu_cursor_ping(struct virtio_gpu_device *vgdev,
			    struct virtio_gpu_output *output);
int virtio_gpu_cmd_get_display_info(struct virtio_gpu_device *vgdev);
int virtio_gpu_cmd_get_capset_info(struct virtio_gpu_device *vgdev, int idx);
int virtio_gpu_cmd_get_capset(struct virtio_gpu_device *vgdev,
			      int idx, int version,
			      struct virtio_gpu_drv_cap_cache **cache_p);
int virtio_gpu_cmd_get_edids(struct virtio_gpu_device *vgdev);
void virtio_gpu_cmd_context_create(struct virtio_gpu_device *vgdev, uint32_t id,
				   uint32_t context_init, uint32_t nlen,
				   const char *name);
int virtio_gpu_cmd_context_create_wait(struct virtio_gpu_device *vgdev, uint32_t id, uint32_t context_init, uint32_t nlen, const char *name);
void virtio_gpu_cmd_context_destroy(struct virtio_gpu_device *vgdev,
				    uint32_t id);
void virtio_gpu_cmd_context_attach_resource(struct virtio_gpu_device *vgdev,
					    uint32_t ctx_id,
					    struct virtio_gpu_object_array *objs);
void virtio_gpu_cmd_context_detach_resource(struct virtio_gpu_device *vgdev,
					    uint32_t ctx_id,
					    struct virtio_gpu_object_array *objs);
void virtio_gpu_cmd_submit(struct virtio_gpu_device *vgdev,
			   void *data, uint32_t data_size,
			   uint32_t ctx_id,
			   struct virtio_gpu_object_array *objs,
			   struct virtio_gpu_fence *fence);
void virtio_gpu_cmd_transfer_from_host_3d(struct virtio_gpu_device *vgdev,
					  uint32_t ctx_id,
					  uint64_t offset, uint32_t level,
					  uint32_t stride,
					  uint32_t layer_stride,
					  struct drm_virtgpu_3d_box *box,
					  struct virtio_gpu_object_array *objs,
					  struct virtio_gpu_fence *fence);
void virtio_gpu_cmd_transfer_to_host_3d(struct virtio_gpu_device *vgdev,
					uint32_t ctx_id,
					uint64_t offset, uint32_t level,
					uint32_t stride,
					uint32_t layer_stride,
					struct drm_virtgpu_3d_box *box,
					struct virtio_gpu_object_array *objs,
					struct virtio_gpu_fence *fence);
void
virtio_gpu_cmd_resource_create_3d(struct virtio_gpu_device *vgdev,
				  struct virtio_gpu_object *bo,
				  struct virtio_gpu_object_params *params,
				  struct virtio_gpu_object_array *objs,
				  struct virtio_gpu_fence *fence);
void virtio_gpu_ctrl_ack(struct virtqueue *vq);
void virtio_gpu_cursor_ack(struct virtqueue *vq);
void virtio_gpu_dequeue_ctrl_func(struct work_struct *work);
void virtio_gpu_dequeue_cursor_func(struct work_struct *work);
void virtio_gpu_notify(struct virtio_gpu_device *vgdev);
void virtio_gpu_hotplug_work(struct work_struct *work);
void virtio_gpu_fence_wd_func(struct work_struct *work);

/* Guest-side counters for the "ps5: vgpu" line (virtio_gpu_diag_line, virtgpu_fence.c).  Relaxed atomics, bumped on slow paths only; one GPU device per guest. */
struct virtio_gpu_diag {
	atomic_t gem_live;		/* shmem GEM objects created and not yet cleaned up (vram objects are created in virtgpu_vram.c and not counted here) */
	atomic64_t gem_bytes;		/* their total size */
	atomic64_t gem_created, gem_freed;
	atomic64_t fences_emitted;
	atomic64_t fence_age_max_ns;	/* longest emit -> signal latency seen */
	atomic_t ctrlq_waiters, cursorq_waiters;	/* tasks blocked in wait_event for ring space right now */
	atomic64_t ctrlq_waits, cursorq_waits;	/* times a submit had to wait for ring space */
	atomic64_t ring_wait_max_ns;	/* longest such wait */
	atomic64_t last_line_ns;	/* rate limit of the stats line */
	struct virtio_gpu_gem_kinds kinds;	/* the live shmem objects by kind, and how much of the 3D / 2D ones was never transferred (virtgpu_gemkind.h) */
	struct virtio_gpu_resp_errs resp_errs;	/* the error answers of the device and why (virtgpu_why.h) */
};
extern struct virtio_gpu_diag virtio_gpu_diag;
void virtio_gpu_diag_line(struct virtio_gpu_device *vgdev, bool force);
u64 virtio_gpu_diag_ring_wait_begin(atomic_t *waiters, atomic64_t *waits);
void virtio_gpu_diag_ring_wait_end(atomic_t *waiters, u64 start_ns);

int
virtio_gpu_cmd_resource_assign_uuid(struct virtio_gpu_device *vgdev,
				    struct virtio_gpu_object_array *objs);

int virtio_gpu_cmd_map(struct virtio_gpu_device *vgdev,
		       struct virtio_gpu_object_array *objs, uint64_t offset);

void virtio_gpu_cmd_unmap(struct virtio_gpu_device *vgdev,
			  struct virtio_gpu_object *bo);

/*
 * What finishes a synchronous command whose waiter left before the answer: @fn runs from a work item with the answer (never if the device never answers) and
 * owns whatever the caller handed it in @ptr / @id from the moment the waiter returned -EINTR or -ETIMEDOUT.
 */
struct virtio_gpu_sync_late {
	void (*fn)(struct virtio_gpu_device *vgdev, const struct virtio_gpu_ctrl_hdr *resp, void *ptr, u32 id);
	void *ptr;
	u32 id;
};

/* Synchronous control command: @ents (kvmalloc'd, may be NULL) is owned by the command from here on; the response is copied to @resp.
 * 0 = answered; -EINTR (fatal signal) / -ETIMEDOUT (no answer in time) = the waiter left: the device may still act on the command, and with @late its answer
 * goes to @late->fn; other errors = never sent. */
int virtio_gpu_cmd_sync(struct virtio_gpu_device *vgdev, const void *cmd, int cmd_size,
			struct virtio_gpu_mem_entry *ents, u32 nents, void *resp, int resp_size,
			const struct virtio_gpu_sync_late *late);
static inline bool virtio_gpu_sync_left(int ret)
{
	return ret == -EINTR || ret == -ETIMEDOUT;
}
/* The answer to a create with VIRTIO_GPU_BLOB_FLAG_LKL_REPORT_ID.  With guest pages it brings @tickets new tickets, from @first on, for blobs of @units * 64 KiB more. */
struct virtio_gpu_resp_blob_id {
	struct virtio_gpu_ctrl_hdr hdr;
	__le32 resource_id;
	__le32 tickets;
	__le32 first;
	__le32 units;
};
/* -EINTR / -ETIMEDOUT = no answer yet (with @late: @late owns the id and pages); -EIO = the device may have created it (ERR_UNSPEC); -ENOMEM = the host could not
 * map / no memory; other errors = refused or never sent */
int virtio_gpu_cmd_resource_create_blob_sync(struct virtio_gpu_device *vgdev,
					     struct virtio_gpu_object *bo,
					     struct virtio_gpu_object_params *params,
					     struct virtio_gpu_mem_entry *ents, u32 nents,
					     const struct virtio_gpu_sync_late *late,
					     struct virtio_gpu_tickets *tickets);
/*
 * The same without waiting: the blob gets @ticket as its id at the server.  @cb runs with the answer (struct virtio_gpu_resp_blob_id), @cb_data in
 * resp_cb_data and @bo in objs, which holds a reference until then.  An error: never sent, @cb does not run; @ents is freed either way.
 */
int virtio_gpu_cmd_resource_create_blob_ticket(struct virtio_gpu_device *vgdev,
					       struct virtio_gpu_object *bo,
					       struct virtio_gpu_object_params *params,
					       struct virtio_gpu_mem_entry *ents, u32 nents,
					       u32 ticket, virtio_gpu_resp_cb cb, void *cb_data);
static inline uint32_t virtio_gpu_user_res_handle(const struct virtio_gpu_object *bo)
{
	return bo->srv_res_handle ? bo->srv_res_handle : bo->hw_res_handle;
}
void
virtio_gpu_cmd_resource_create_blob(struct virtio_gpu_device *vgdev,
				    struct virtio_gpu_object *bo,
				    struct virtio_gpu_object_params *params,
				    struct virtio_gpu_mem_entry *ents,
				    uint32_t nents);
void
virtio_gpu_cmd_set_scanout_blob(struct virtio_gpu_device *vgdev,
				uint32_t scanout_id,
				struct virtio_gpu_object *bo,
				struct drm_framebuffer *fb,
				uint32_t width, uint32_t height,
				uint32_t x, uint32_t y);

/* virtgpu_display.c */
int virtio_gpu_modeset_init(struct virtio_gpu_device *vgdev);
void virtio_gpu_modeset_fini(struct virtio_gpu_device *vgdev);
void virtio_gpu_vblank_phase_update(struct virtio_gpu_device *vgdev, u64 stamp, u32 display_period);

/* virtgpu_plane.c */
uint32_t virtio_gpu_translate_format(uint32_t drm_fourcc);
struct drm_plane *virtio_gpu_plane_init(struct virtio_gpu_device *vgdev,
					enum drm_plane_type type,
					int index);

/* virtgpu_fence.c */
struct virtio_gpu_fence *virtio_gpu_fence_alloc(struct virtio_gpu_device *vgdev,
						uint64_t base_fence_ctx,
						uint32_t ring_idx);
u64 virtio_gpu_file_fence_ctx(struct virtio_gpu_fpriv *vfpriv);
void virtio_gpu_fence_emit(struct virtio_gpu_device *vgdev,
			  struct virtio_gpu_ctrl_hdr *cmd_hdr,
			  struct virtio_gpu_fence *fence);
void virtio_gpu_fence_event_process(struct virtio_gpu_device *vdev,
				    u64 fence_id);

/* virtgpu_object.c */
void virtio_gpu_cleanup_object(struct virtio_gpu_object *bo);
struct drm_gem_object *virtio_gpu_create_object(struct drm_device *dev,
						size_t size);
int virtio_gpu_object_create(struct virtio_gpu_device *vgdev,
			     struct virtio_gpu_object_params *params,
			     struct virtio_gpu_object **bo_ptr,
			     struct virtio_gpu_fence *fence);

bool virtio_gpu_is_shmem(struct virtio_gpu_object *bo);
int virtio_gpu_object_ensure_backing(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *bo);

/* The object's guest pages were the source or target of a transfer command (virtgpu_gemkind.h): it is no longer "cold" in the "ps5: vgpu kinds" line. */
static inline void virtio_gpu_diag_xfer(struct virtio_gpu_object *bo)
{
	if (virtio_gpu_is_shmem(bo))
		virtio_gpu_gem_kind_xfer(&virtio_gpu_diag.kinds, bo->gk_kind, bo->base.base.size, &bo->gk_flags);
}

int virtio_gpu_resource_id_get(struct virtio_gpu_device *vgdev,
			       uint32_t *resid);
void virtio_gpu_resource_id_put(struct virtio_gpu_device *vgdev, uint32_t id);
/* virtgpu_prime.c */
int virtio_gpu_resource_assign_uuid(struct virtio_gpu_device *vgdev,
				    struct virtio_gpu_object *bo);
struct dma_buf *virtgpu_gem_prime_export(struct drm_gem_object *obj,
					 int flags);
struct drm_gem_object *virtgpu_gem_prime_import(struct drm_device *dev,
						struct dma_buf *buf);
struct drm_gem_object *virtgpu_gem_prime_import_sg_table(
	struct drm_device *dev, struct dma_buf_attachment *attach,
	struct sg_table *sgt);

/* virtgpu_debugfs.c */
void virtio_gpu_debugfs_init(struct drm_minor *minor);

/* virtgpu_vram.c */
bool virtio_gpu_is_vram(struct virtio_gpu_object *bo);
int virtio_gpu_vram_create(struct virtio_gpu_device *vgdev,
			   struct virtio_gpu_object_params *params,
			   struct virtio_gpu_object **bo_ptr);
struct sg_table *virtio_gpu_vram_map_dma_buf(struct virtio_gpu_object *bo,
					     struct device *dev,
					     enum dma_data_direction dir);
void virtio_gpu_vram_unmap_dma_buf(struct device *dev,
				   struct sg_table *sgt,
				   enum dma_data_direction dir);

/* virtgpu_tickets.c */
#define VIRTIO_GPU_TICKETS_MAX		64	/* of a context, at the server (gpud BLOB_TICKETS) */
#define VIRTIO_GPU_TICKET_UNITS_MAX	4096	/* no blob over 256 MiB gets one */
struct virtio_gpu_tickets *virtio_gpu_tickets_alloc(void);
void virtio_gpu_tickets_put(struct virtio_gpu_tickets *t);
int virtio_gpu_ticket_take(struct virtio_gpu_tickets *t, u64 units, u32 *id);
void virtio_gpu_tickets_add(struct virtio_gpu_tickets *t, u32 n, u32 first, u32 units);
void virtio_gpu_tickets_void(struct virtio_gpu_tickets *t);
void virtio_gpu_ticket_done(struct virtio_gpu_tickets *t);

/* virtgpu_gtt.c: GPU memory is guest Linux pages (docs: the memory contract, section A) */
#define VIRTIO_GPU_CMD_LKL_SET_LIMITS		0x0f00
#define VIRTIO_GPU_CMD_LKL_SIZE_3D		0x0f01
#define VIRTIO_GPU_CMD_LKL_CREATE_3D_STORAGE	0x0f02
#define VIRTIO_GPU_CMD_LKL_POOL_GIVE		0x0f03
#define VIRTIO_GPU_CMD_LKL_POOL_TAKE		0x0f04
#define VIRTIO_GPU_CMD_LKL_BACKING_NONE		0x0f05
#define VIRTIO_GPU_CMD_LKL_PROOFS		0x0f06
#define VIRTIO_GPU_CMD_LKL_CTX_CLOSING		0x0f07
#define VIRTIO_GPU_CMD_LKL_MOVE			0x0f08
#define VIRTIO_GPU_RESP_LKL_SIZE		0x1180
#define VIRTIO_GPU_RESP_LKL_PROOFS		0x1181
#define VIRTIO_GPU_RESP_LKL_POOL_CHUNK		0x1182
#define VIRTIO_GPU_EVENT_LKL_POOL		(1u << 8)
#define VIRTIO_GPU_EVENT_LKL_BACKING		(1u << 9)
#define VIRTIO_GPU_EVENT_LKL_PROOFS		(1u << 10)
#define VIRTIO_GPU_EVENT_LKL			(VIRTIO_GPU_EVENT_LKL_POOL | VIRTIO_GPU_EVENT_LKL_BACKING | VIRTIO_GPU_EVENT_LKL_PROOFS)

/* The device's config space: the stock fields, the VideoOut phase (private ABI v1) and the guest-memory words. */
struct virtio_gpu_lkl_config {
	struct virtio_gpu_config gpu;
	__le32 abi;
	__le32 sequence;
	__le64 timestamp_ns;
	__le32 lkl_pool_chunks_wanted;
	__le32 lkl_backing_wanted_res;
	__le32 lkl_display_period_ns;
};

int virtio_gpu_gtt_init(struct virtio_gpu_device *vgdev);
void virtio_gpu_gtt_fini(struct virtio_gpu_device *vgdev);
void virtio_gpu_gtt_event(struct virtio_gpu_device *vgdev, u32 events);
void virtio_gpu_gtt_caps_asked(struct virtio_gpu_fpriv *vfpriv, u32 cap_set_id, u32 size);
bool virtio_gpu_gtt_venus_allowed(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv);
void virtio_gpu_gtt_postclose(struct virtio_gpu_fpriv *vfpriv);
bool virtio_gpu_gtt_blob_wanted(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv,
				const struct virtio_gpu_object_params *params);
int virtio_gpu_gtt_blob_create(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv,
			       struct virtio_gpu_object_params *params, struct virtio_gpu_object **bo_ptr);
int virtio_gpu_gtt_storage_3d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object_params *params,
			      struct virtio_gpu_gtt **gtt_ptr);
int virtio_gpu_gtt_create_3d_storage(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *bo,
				     struct virtio_gpu_object_params *params, struct virtio_gpu_gtt *gtt);
void virtio_gpu_gtt_release(struct virtio_gpu_object *bo);
void virtio_gpu_gtt_free(struct virtio_gpu_gtt *gtt);
int virtio_gpu_gtt_lazy_add(struct virtio_gpu_object *bo);
void virtio_gpu_gtt_lazy_del(struct virtio_gpu_object *bo);

/* virtgpu_submit.c */
int virtio_gpu_execbuffer_ioctl(struct drm_device *dev, void *data,
				struct drm_file *file);

#endif
