/*
 * lkl_frame.h - FRAME_READ: the exported DRM scanout for the RFB presenter (plan 2.4, K5).
 *
 * Port of src/lkl/display.c: the active CRTC's framebuffer is found with DRM ioctls on /dev/dri/card0
 * (issued as Linux syscalls by a BOUND Linux task), its dumb-buffer GEM mmap offset is registered with
 * lkl_external_drm_mapping_create, and the pixels are read page by page under lkl_external_mapping_begin/end
 * leases.  In the kernel there is no native alias to mmap: a lease returns each page's offset into LKL RAM
 * and LKL RAM is directly addressable at lkl_host_ram_base() + offset, so the core copies it straight out.
 *
 * Binding.  Every Linux call needs a bound task.  cfg.run_bound(fn, arg) binds the core's launcher task
 * (core/proc lkl_proc_launcher_run), runs fn(arg) and unbinds; it returns fn's result or a negative errno.
 *
 * Sequence.  out_seq counts distinct frames: it advances when the scanout (framebuffer id, size) changes or
 * the pixel hash differs from the previous read.  A call whose last_seq equals the current sequence returns
 * out_len 0 ("nothing new").  The pixels are always read (hashing needs them); they are copied out as they
 * are read, so with out_len 0 the caller's buffer holds the (unchanged) frame anyway.
 *
 * Query.  buf == NULL (or buf_len == 0) fills out_width/height/stride/format and out_len = bytes needed,
 * without copying.  A buffer smaller than needed returns ENOSPC with the same out fields.
 *
 * Errors (FreeBSD errno of the ctl call): ENXIO core dead/not running or not initialised, ENODEV no DRM
 * device, EAGAIN no framebuffer is active yet, EOPNOTSUPP framebuffer not 32 bpp / depth 24, ENOSPC buffer
 * too small, EFAULT/EINVAL caller memory/args, EIO other Linux failures.
 */
#ifndef LKL_FRAME_H
#define LKL_FRAME_H

#include "lkl_core_abi.h"

#define LKL_FRAME_FORMAT_XRGB8888 0x34325258u       /* DRM fourcc 'XR24' */

struct lkl_frame_cfg {
    /* Bind the launcher task, call fn(arg), unbind.  Returns fn's result, or a negative errno if it could not run. */
    int (*run_bound)(int (*fn)(void *), void *arg);
    lkl_u32 flags;                                  /* 0 */
    lkl_u32 reserved0;
};

/* Needs lkl_host_init().  Sleepable.  0 or a FreeBSD errno. */
int  lkl_frame_init(const struct lkl_frame_cfg *cfg);
/* HALT/RESET/DEAD teardown: forgets the scanout state (Linux is gone or going; no Linux calls are made).  Idempotent.  Returns EBUSY (state intact, retryable) if a FRAME_READ is still running after ~10 s. */
int  lkl_frame_fini(void);

/* FRAME_READ.  `a` is the KERNEL copy of the arg struct (the dispatcher copies in/out); `callflags` = LKL_CALL_*
 * says whether a->buf is a user or kernel pointer.  Returns a FreeBSD errno of the ctl call. */
int  lkl_frame_read(lkl_u32 callflags, struct lkl_ctl_frame_read_args *a);

struct lkl_frame_stats {
    lkl_u64 reads, frames, flips;       /* calls, distinct frames returned, framebuffer changes */
    lkl_u64 bytes_copied;
    lkl_u64 errors;
    lkl_u32 width, height, stride, fb_id;
    lkl_u64 seq;
};
void lkl_frame_stats(struct lkl_frame_stats *out);

#endif
