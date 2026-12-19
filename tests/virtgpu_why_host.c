/* Host-only test of the reason an error answer carries from the core to the guest driver: the core's names (core/dev/dev_gpu_why.h) and the guest's
 * (kernel/drivers/gpu/drm/virtio/virtgpu_why.h) are one wire contract, and the guest's error ledger prints the last error with its names once.
 * cc -std=c11 -Wall -Wextra -Werror tests/virtgpu_why_host.c -o virtgpu-why && ./virtgpu-why */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef long long s64;
typedef struct { int v; } atomic_t;
typedef struct { long long v; } atomic64_t;
static inline void atomic_set(atomic_t *a, int n) { a->v = n; }
static inline int atomic_read(const atomic_t *a) { return a->v; }
static inline void atomic64_inc(atomic64_t *a) { a->v++; }
static inline void atomic64_set(atomic64_t *a, long long n) { a->v = n; }
static inline long long atomic64_read(const atomic64_t *a) { return a->v; }

#include "../kernel/drivers/gpu/drm/virtio/virtgpu_why.h"
#include "../core/dev/dev_gpu_why.h"

int main(void)
{
	struct virtio_gpu_resp_errs e;
	char line[256];
	unsigned int v;

	/* the two tables agree, value by value, and end where the enums end */
	assert(VGW_MAX == GW_FENCE_LOST);
	assert(VGL_MAX == GL_DESTROYED);
	for (v = 0; v <= VGW_MAX; v++) {
		assert(strcmp(virtio_gpu_why_name(v), gpu_why_name(v)) == 0);
		assert(strcmp(gpu_why_name(v), "?") != 0);
	}
	for (v = 0; v <= VGL_MAX; v++) {
		assert(strcmp(virtio_gpu_lost_name(v), gpu_lost_name(v)) == 0);
		assert(strcmp(gpu_lost_name(v), "?") != 0);
	}
	assert(strcmp(virtio_gpu_why_name(VGW_MAX + 1), "?") == 0 && strcmp(gpu_why_name(VGW_MAX + 1), "?") == 0);
	assert(strcmp(virtio_gpu_lost_name(VGL_MAX + 1), "?") == 0 && strcmp(gpu_lost_name(VGL_MAX + 1), "?") == 0);
	assert(strcmp(virtio_gpu_why_name(255), "?") == 0 && strcmp(virtio_gpu_lost_name(255), "?") == 0);

	/* the wire values themselves: a change here breaks every console image that has the other side */
	assert(GW_NONE == 0 && GW_BAD_SUBMIT == 1 && GW_CTX_UNKNOWN == 2 && GW_CTX_NOT_LIVE == 3 && GW_BAD_RING == 4 && GW_QUARANTINED == 5 && GW_NO_MEMORY == 6 &&
	       GW_STREAM_REJECTED == 7 && GW_STREAM_INVALID == 8 && GW_SYNC_CREATE == 9 && GW_SUBMIT_FAILED == 10 && GW_PENDING_LOST == 11 && GW_FENCE_LOST == 12);
	assert(GL_NONE == 0 && GL_SERVER_EOF == 1 && GL_SERVER_TIMEOUT == 2 && GL_PROTOCOL == 3 && GL_WIRE_IO == 4 && GL_CANCELLED == 5 && GL_WATCH_ARM == 6 &&
	       GL_POLLER_BROKEN == 7 && GL_DOORBELL_EOF == 8 && GL_SOCKET_EOF == 9 && GL_RENDERER_RESET == 10 && GL_RETIRE_PROOF == 11 && GL_BLOB == 12 && GL_ATTACH == 13 &&
	       GL_TRANSFER == 14 && GL_SCANOUT == 15 && GL_SCANOUT_QUEUE == 16 && GL_DESTROYED == 17);

	/* errno -> loss kind (the vtest layer's GB_* numbers: 54 ECONNRESET, 32 EPIPE, 60 ETIMEDOUT, 92 EPROTO, 22 EINVAL, 85 ECANCELED) */
	assert(gpu_lost_from_errno(0, GL_WATCH_ARM) == GL_WATCH_ARM);
	assert(gpu_lost_from_errno(54, GL_WATCH_ARM) == GL_SERVER_EOF && gpu_lost_from_errno(32, GL_WATCH_ARM) == GL_SERVER_EOF);
	assert(gpu_lost_from_errno(60, GL_WATCH_ARM) == GL_SERVER_TIMEOUT);
	assert(gpu_lost_from_errno(92, GL_WATCH_ARM) == GL_PROTOCOL && gpu_lost_from_errno(22, GL_WATCH_ARM) == GL_PROTOCOL);
	assert(gpu_lost_from_errno(85, GL_WATCH_ARM) == GL_CANCELLED);
	assert(gpu_lost_from_errno(12, GL_WATCH_ARM) == GL_WIRE_IO && gpu_lost_from_errno(0x7f01, GL_WATCH_ARM) == GL_WIRE_IO);

	/* the guest's ledger: nothing to say until an error arrives, then one line with the last error, then nothing until the next */
	memset(&e, 0, sizeof(e));
	assert(virtio_gpu_resp_err_line(&e, line, sizeof(line)) == 0);
	virtio_gpu_resp_err_note(&e, 0x1200, 0x207, GW_CTX_NOT_LIVE, GL_SERVER_EOF, 3738);
	virtio_gpu_resp_err_note(&e, 0x1200, 0x207, GW_PENDING_LOST, GL_DESTROYED, 3747);
	virtio_gpu_resp_err_note(&e, 0x1204, 0x201, GW_CTX_UNKNOWN, GL_NONE, 91);
	assert(virtio_gpu_resp_err_line(&e, line, sizeof(line)) > 0);
	assert(strcmp(line, "ps5: vgpu resp-err n=3 lost_ctx=2 last resp=0x1204 cmd=0x201 why=ctx-unknown lost=none pid=91") == 0);
	assert(virtio_gpu_resp_err_line(&e, line, sizeof(line)) == 0);
	virtio_gpu_resp_err_note(&e, 0x1200, 0x209, GW_FENCE_LOST, GL_DOORBELL_EOF, 5);
	assert(virtio_gpu_resp_err_line(&e, line, sizeof(line)) > 0);
	assert(strcmp(line, "ps5: vgpu resp-err n=4 lost_ctx=3 last resp=0x1200 cmd=0x209 why=fence-lost lost=doorbell-eof pid=5") == 0);
	/* a value outside the tables (a newer core) prints as ?, never garbage or an overrun */
	virtio_gpu_resp_err_note(&e, 0x1200, 0x207, 200, 201, 1);
	assert(virtio_gpu_resp_err_line(&e, line, sizeof(line)) > 0);
	assert(strstr(line, "why=? lost=?") != NULL);
	/* the line never overruns a short buffer */
	virtio_gpu_resp_err_note(&e, 0x1200, 0x207, 1, 1, 1);
	assert(virtio_gpu_resp_err_line(&e, line, 16) > 0 && strlen(line) == 15);

	puts("virtgpu_why_host: ok");
	return 0;
}
