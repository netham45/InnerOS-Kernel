/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VIRTGPU_WHY_H
#define VIRTGPU_WHY_H

/*
 * Why the device failed a command.  The core (core/dev/dev_gpu_why.h) writes a reason into the two spare bytes of the response header of every error answer
 * (struct virtio_gpu_ctrl_hdr.padding[0] = why this command failed, padding[1] = why the context it belongs to is gone); stock Linux prints only "response 0x1200".  The names
 * here are a wire contract with that header: tests/virtgpu_why_host.c compiles both and checks every value.  This header only names and counts (relaxed atomics, slow paths); the
 * kernel includes it from virtgpu_drv.h after linux/atomic.h.
 */

#define VGW_MAX		12	/* highest padding[0] value */
#define VGL_MAX		17	/* highest padding[1] value */

static inline const char *virtio_gpu_why_name(unsigned int v)
{
	static const char * const n[VGW_MAX + 1] = {
		"none", "bad-submit", "ctx-unknown", "ctx-not-live", "bad-ring", "renderer-quarantined", "no-memory", "stream-rejected",
		"stream-invalid", "sync-create", "submit-failed", "pending-lost", "fence-lost",
	};

	return v <= VGW_MAX ? n[v] : "?";
}

static inline const char *virtio_gpu_lost_name(unsigned int v)
{
	static const char * const n[VGL_MAX + 1] = {
		"none", "server-eof", "server-timeout", "protocol", "wire-io", "cancelled", "watch-arm", "poller-broken", "doorbell-eof",
		"socket-eof", "renderer-reset", "retire-proof", "blob", "attach", "transfer", "scanout", "scanout-queue-full", "destroyed",
	};

	return v <= VGL_MAX ? n[v] : "?";
}

/* The error answers seen since boot, and the last one: the periodic "ps5: vgpu resp-err" line keeps the cause in the journal after the rate-limited DRM_ERROR lines are gone. */
struct virtio_gpu_resp_errs {
	atomic64_t total;	/* responses >= 0x1200 */
	atomic64_t lost;	/* of them: the context was lost or destroyed (padding[1] != 0) */
	atomic64_t printed;	/* total at the last line */
	atomic64_t last;	/* resp 16 | cmd 16 | why 8 | lost 8 */
	atomic_t last_pid;
};

static inline void virtio_gpu_resp_err_note(struct virtio_gpu_resp_errs *e, unsigned int resp, unsigned int cmd,
					    unsigned int why, unsigned int lost, int pid)
{
	atomic64_inc(&e->total);
	if (lost)
		atomic64_inc(&e->lost);
	atomic64_set(&e->last, ((u64)(resp & 0xffff) << 32) | ((u64)(cmd & 0xffff) << 16) | ((u64)(why & 0xff) << 8) | (lost & 0xff));
	atomic_set(&e->last_pid, pid);
}

/* The line when something new arrived since the last one; 0 (nothing written) otherwise.  About 150 bytes. */
static inline int virtio_gpu_resp_err_line(struct virtio_gpu_resp_errs *e, char *buf, size_t len)
{
	s64 total = atomic64_read(&e->total);
	u64 last = atomic64_read(&e->last);

	if (total == atomic64_read(&e->printed))
		return 0;
	atomic64_set(&e->printed, total);
	return snprintf(buf, len, "ps5: vgpu resp-err n=%lld lost_ctx=%lld last resp=0x%x cmd=0x%x why=%s lost=%s pid=%d",
			total, atomic64_read(&e->lost), (unsigned int)(last >> 32) & 0xffff, (unsigned int)(last >> 16) & 0xffff,
			virtio_gpu_why_name((unsigned int)(last >> 8) & 0xff), virtio_gpu_lost_name((unsigned int)last & 0xff),
			atomic_read(&e->last_pid));
}

#endif
