/*
 * dev_gpu.h - the virtio-gpu device (dev_gpu.c) and its FreeBSD-side vtest-4 client (dev_gpu_vtest.c).  Internal to core/dev; the CONTRACTS written here are
 * what the Linux side (kernel patches L1/L2, the hostshm PFN window), the loader thunks (kq_op, shm_*) and BOOT (struct lkl_gpu_cfg) build on.
 * Plan: docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.6, 3.7, 3.9, 3.14, 3.16, 3.17.
 *
 * IDENTITY.  A modern virtio-PCI function 1af4:1050 (virtio device id 16, subsystem 1af4:1100, class 0x0380) on the dev_vpci.c transport, so libdrm reports
 * DRM_BUS_PCI (the kernel command line carries " lkl_pci=gpu"; blk/net/snd stay on virtio-mmio); queues controlq (0) and cursorq (1), 1024 entries each; features VERSION_1 | EVENT_IDX (transport)
 * | VIRGL (0) | RESOURCE_BLOB (3) | CONTEXT_INIT (4); config space {events_read, events_clear, num_scanouts = 0 (default) or 1, num_capsets = 1 by default or 3 with opt-in virgl and both server capsets}. No EDID, no resource UUIDs, no
 * indirect descriptors.  The transport hands over request chains of ANY length up to the queue size (dev->bufs_lazy), parsed here with scatter/gather over the
 * device-readable then device-writable descriptors; a response is written into the writable descriptors and the used length is the bytes written.
 *
 * SHARED MEMORY REGION 1 (the SHARED_MEMORY_CFG capability, id 1, in BAR2 = the region rounded up to a power of two, whose base resource_alloc() reports as the
 * LKL_GPU_REGION_BASE identity window; every other id: absent): the host-visible blob region
 * [LKL_GPU_REGION_BASE, + cfg.region_bytes).  Linux's virtio-gpu driver (drm_mm over it) picks an address inside it for every blob it maps and sends
 * MAP_BLOB.offset = address - base (4096 aligned).  The window code resolves the Linux-visible address of a blob slot (lkl_win_import_fd_at: wbase = base +
 * offset), so Linux's PFN is NOT the kernel address of the shm_map() mapping.
 *
 * TRANSLATION (each virtio context = one vtest-4 connection = one server context; Venus bytes are opaque and virgl streams are opaque except transfers):
 *   GET_DISPLAY_INFO            OK_DISPLAY_INFO: every scanout disabled without a scanout; with one (lkl_gpu_cfg.scanout_w/h) scanout 0 = {0, 0, w, h, enabled = presenter connected}
 *   GET_CAPSET_INFO             default: index 0 = Venus 4, max version 0; with LKL_GPU_F_VIRGL and both validated native capsets: indices 0/1/2 = Venus 4, VIRGL 1, VIRGL2 2 (max versions 0/1/2).
 *   GET_CAPSET                  cached Venus 4 version 0, and VIRGL 1 / VIRGL2 2 up to advertised versions when opt-in; all other ids/versions -> ERR_INVALID_PARAMETER.
 *                               Venus is the vtest GET_CAPSET(4,0) BOOT-time answer (or first-needed answer if the server was absent). Opted-in virgl capsets are
 *                               queried once on the same connection and validated for expected size; each new context compares its own capset byte for byte.
 *   CTX_CREATE(id, nlen, init)  capset id = init & 0xff: 4 for Venus, 1/2 for opted-in virgl -> connectat(dirfd, socket) -> CREATE_RENDERER -> PROTOCOL_VERSION(4) ->
 *                               GET_CAPSET (compare) -> GET_PARAM(MAX_TIMELINE_COUNT) -> CONTEXT_INIT(id) -> OK_NODATA. Virgl contexts use one ring; Venus
 *                               uses the server's bounded ring count. Connection loss, incompatible capset or max live contexts -> a LOST entry with failing
 *                               fences, until CTX_DESTROY. Duplicate id -> ERR_INVALID_CONTEXT_ID; a full context table -> ERR_OUT_OF_MEMORY.
 *   CTX_DESTROY                 answered at once, the id is free again; the connection closes when the server has answered the context's pending fences (their work still runs: the program that
 *                               asked for it is gone, its last frame is not); unknown id -> ERR_INVALID_CONTEXT_ID.
 *   SUBMIT_3D(size, bytes)      size a multiple of 4, <= 16 MiB, inside the request. Venus submits one opaque vtest SUBMIT_CMD2 batch on its selected ring.
 *                               Virgl splits command streams at TRANSFER3D (43) / COPY_TRANSFER3D (45), validates resource/backing geometry from the renderer,
 *                               mirrors guest bytes through bounded staging PUSH/PULL (0x106/0x107), and submits every other command byte unchanged.
 *                               A staged transfer stops its stream at its internal sync point (the doorbell on the pump resumes it; the worker serves the other
 *                               contexts meanwhile): FROM_HOST writes Linux RAM only after it. Guest fences use per-context sync points and doorbell descriptors.
 *   other fenced commands       FLAG_FENCE on any command: the response echoes flags, fence_id, ctx_id, ring_idx.  A fenced command that is not a SUBMIT_3D completes
 *                               at once unless earlier fences of ITS ring are still pending: then it completes together with the newest of them (fence ids of a ring
 *                               never complete out of order).
 *   RESOURCE_CREATE_BLOB        blob_mem HOST3D only (GUEST, HOST3D_GUEST and unknown -> ERR_UNSPEC); flags within MAPPABLE|SHAREABLE|CROSS_DEVICE; nr_entries > 0 on a Venus context = the guest's
 *                               own pages (docs/PS5_GPU_GUEST_MEMORY.md: RESOURCE_CREATE_BLOB_PAGES, no descriptor, never MAP_BLOB), otherwise nr_entries must be 0 and:
 *                               Venus size 1 .. 1 GiB; virgl size 1 .. 256 MiB and resource_id below 0x80000000; resource_id nonzero and new (else
 *                               ERR_INVALID_RESOURCE_ID), hdr.ctx_id a LIVE context (the owner). Venus vtest RESOURCE_CREATE_BLOB sends six words and accepts
 *                               a server-assigned id. Virgl sends a seventh word (the guest resource id), requiring that same id in the success reply and vrend
 *                               command stream; its server may refuse with [0, ENOMEM|EINVAL] without a descriptor and without losing the context.
 *                               Success includes ONE descriptor, which must be a FreeBSD shared-memory object (DTYPE_SHM, at least `size` bytes) or the
 *                               create fails (ERR_UNSPEC, the server resource is unref'ed). The descriptor stays in the kproc table until UNREF (never
 *                               visible to Linux). The blob is implicitly attached to its owner.
 *   RESOURCE_MAP_BLOB(off)      the resource must be MAPPABLE and unmapped; [off, off + roundup(size, 4096)) must be 4096 aligned, inside the region and disjoint from
 *                               every other mapped blob (else ERR_INVALID_PARAMETER); lkl_win_import_fd_at(fd, base + off, roundup(size)) (shm_map: wires the pages);
 *                               OK_MAP_INFO(CACHED).  ENOMEM/ENOSPC of the window -> ERR_OUT_OF_MEMORY.  Allowed after the server was lost (stale pages).
 *   RESOURCE_UNMAP_BLOB         lkl_win_release (pmap/shm_unmap/fdrop, the R-4 order: Linux has removed every PTE before it sends this); the range is free again.
 *   RESOURCE_UNREF              unmaps if still mapped, then vtest RESOURCE_UNREF (only while the owner context is LIVE), closes the descriptor, frees the slot;
 *                               3D resources are released from the independent device anchor, even if their creating virgl context was destroyed.
 *   CTX_ATTACH/DETACH_RESOURCE  blobs: owner-context bookkeeping. Virgl 3D: ATTACH_GLOBAL or UNREF on the context socket, preserving resource ids across contexts.
 *   RESOURCE_CREATE_3D          allocates a validated global vrend resource on the device anchor; ATTACH/DETACH_BACKING mirrors the guest's iov length, not its
 *                               addresses, in a renderer-owned staging allocation (0x104/0x105). TRANSFER_TO/FROM_HOST_3D checks renderer block layout and
 *                               byte bounds before copying between Linux RAM and vtest socket buffers. Linux remains owner of guest backing descriptors.
 *   2D / scanout / cursor       RESOURCE_CREATE_2D, 2D backing/transfers, SET_SCANOUT, RESOURCE_FLUSH and cursorq: dev_gpu_scanout.c. A 3D scanout reads back
 *                               damaged BGRA rectangles into the same presenter on flush; loss unbinds it and fails pending fences.
 *   everything else (EDID, UUID, unknown)  ERR_UNSPEC.
 *   config events               events_read bit 0 (DISPLAY) is raised by the presenter's connect / disconnect / mode change together with a config-change interrupt; the driver's write
 *                               of events_clear clears the bits (dev_vdev_ops.config_write).
 *
 * SERVER LOSS (plan 3.14).  EOF on a context's socket, EOF without data on one of its doorbells, an I/O error or a timeout loses the context: its socket and doorbells
 * are closed, every pending fence completes with ERR_UNSPEC (so Linux fences signal and nothing hangs), later commands fail at once.  Blob slots are NOT revoked (the
 * pages stay valid but stale) until Linux sends UNMAP_BLOB/UNREF; resources of a lost context are never reused.  A new server is used by the next CTX_CREATE.
 *
 * FENCES AND DOORBELLS.  One outstanding vtest SYNC_WAIT(sync[ring], seq of the OLDEST pending fence) per ring with pending fences; its reply carries a doorbell
 * descriptor (a pipe in ps5wl, an eventfd upstream) that is registered in the GPU kqueue (EVFILT_READ | EV_ONESHOT).  Readable -> every pending fence of the ring with
 * seq <= the waited value completes in order (OK_NODATA + fence echo), the doorbell is closed and, if fences remain, the next wait is issued.  Each fence therefore
 * completes as soon as ITS sync point is reached, never together with later work (waiting for the newest, as plan 3.9 words it, would delay an earlier fence until
 * later submitted work finished, a deadlock for guests that signal a CPU-side dependency of that later work after they saw the earlier fence); a backlog of already
 * signalled fences drains in a short chain of immediately readable doorbells, and the common case, one fence per frame, costs one wait.  The kqueue is watched by a pump thread
 * (lkl-gpu-bell) that only forwards events to the worker; nothing polls or spins.  Each context's socket is registered the same way while the worker is not inside
 * a transaction that expects a reply, so a dead server is noticed even when its doorbells never signal (eventfd).
 *
 * THREADS AND LOCKS.  lkl-gpu (worker): every vtest/kq/fd/window call, all state; takes work from the inbox (hlock) and the event queue (hlock); never takes the LKL CPU
 * lease; completes requests (the used ring under the transport's queue mutex + the device irq source).  lkl-gpu-bell: kq WAIT only.  The LKL CPU-lease holder (guest
 * QUEUE_NOTIFY) only appends to the inbox and wakes the worker (lkl_host_wake).  Under DEAD the worker takes no guest work and completes nothing.  Shutdown: the
 * worker closes every descriptor it owns (they live in the kproc table), releases every window slot, joins the pump and exits.
 *
 * LINUX SIDE (kernel patches, outside the core): L1 virtio-gpu context init waits for the fenced CTX_CREATE answer (-ENOSPC/-ENODEV on ERR_*); L2 refuses PROT_EXEC on
 * blob mappings; PFNs in the region 1 range must be treated as window PFNs by the projection (see LKL_GPU_REGION_BASE).
 */
#ifndef LKL_DEV_GPU_H
#define LKL_DEV_GPU_H
#include "lkl_target.h"     /* first: the build's trace options must be known before the defaults below */

/* -DLKL_GPU_FENCE_TRACE=1 (default off, needs the context trace): the fence trace of dev_gpu.c; here because struct gpu_job carries a receive stamp under it. */
#ifndef LKL_GPU_FENCE_TRACE
#define LKL_GPU_FENCE_TRACE 0
#endif
#if LKL_GPU_FENCE_TRACE && !LKL_TARGET_GPU_CTX_TRACE
#error "LKL_GPU_FENCE_TRACE needs LKL_TARGET_GPU_CTX_TRACE"
#endif
/* -DLKL_GPU_SLOW_JOB=1: a job that starts this long after it was queued is reported (dev_gpu.c); here because the host test delays the server past it. */
#ifndef LKL_GPU_SLOW_JOB_MS
#define LKL_GPU_SLOW_JOB_MS 2000u
#endif

#include "dev_internal.h"
#include "lkl_dev.h"
#include "dev_gpu_pipe.h"
#include "gpu_frame_gap.h"

#ifndef LKL_PF
#define LKL_PF 0
#endif

#if LKL_PF
#include "lkl_pf.h"

enum {
#define PF_KIND(name, value, fields) name = value,
#include "lkl_pf_kinds_gpu.h"
#undef PF_KIND
};

static inline u32 gpu_pf_tid(void)
{
    return lkl_pf_btid();
}

static inline u64 gpu_pf_pair(u32 hi, u32 lo) { return ((u64)hi << 32) | lo; }
static inline u64 gpu_pf_sample(u64 now) { return lkl_pf_on(now) ? now : 0; }
static inline u64 gpu_pf_stamp(void)
{
    return lkl_pf_active() ? gpu_pf_sample(lkl_pf_now_ns()) : 0;
}

static inline u64 gpu_pf_start(u64 start, u64 end)
{
    return start != 0 && start <= end && lkl_pf_window(start) == lkl_pf_window(end) ? start : end;
}

#define GPU_PF_REC(kind, t, a, b, c) \
    lkl_pf_rec((kind), gpu_pf_tid(), (t), (t), (a), (b), (c))
#define GPU_PF_POINT(kind, a, b, c) \
    do { u64 pf_t_ = gpu_pf_stamp(); if (pf_t_) GPU_PF_REC((kind), pf_t_, (a), (b), (c)); } while (0)
#define GPU_PF_SPAN(kind, start, a, b, c) \
    do { u64 pf_t_ = gpu_pf_stamp(); if (pf_t_) \
        lkl_pf_rec((kind), gpu_pf_tid(), gpu_pf_start((start), pf_t_), pf_t_, (a), (b), (c)); } while (0)
#define GPU_PF_VAR(v, x) u64 v = (x)
#define GPU_PF_DO(stmt) do { stmt; } while (0)
#else
#define GPU_PF_POINT(kind, a, b, c) ((void)0)
#define GPU_PF_SPAN(kind, start, a, b, c) ((void)0)
#define GPU_PF_VAR(v, x)
#define GPU_PF_DO(stmt) ((void)0)
#endif

enum {
    GPF_WAIT_BLOB = 1, GPF_WAIT_SYNC, GPF_WAIT_LIFETIME_ORDER, GPF_WAIT_LIFETIME_WRITER,
    GPF_WAIT_FLUSH_WRITER, GPF_WAIT_CTX_ORDER, GPF_WAIT_PEER_IMPORT, GPF_WAIT_CTX_STATUS,
    GPF_WAIT_PEER_STATUS, GPF_WAIT_RETIRE_BARRIER, GPF_WAIT_ANCHOR, GPF_WAIT_REPLAY,
    GPF_WAIT_GPU, GPF_WAIT_RING_ORDER, GPF_WAIT_TL0_ORDER, GPF_WAIT_SYNC_CREATE,
    GPF_WAIT_SUBMIT_STATUS, GPF_WAIT_BLOB_REPLY, GPF_WAIT_IMPORT_REPLY, GPF_WAIT_RETIRE_PROOF,
    GPF_WAIT_FRAME_QUEUE, GPF_WAIT_FRAME_RESULT, GPF_WAIT_RETIRE_RB, GPF_WAIT_RETIRE_RAMMAP,
    GPF_WAIT_CTX_IMPORT, GPF_WAIT_CTX_SYNC_CREATE,
};

enum {
    GPF_WORK_JOB = 1, GPF_WORK_EVENT, GPF_WORK_RB, GPF_WORK_TICK, GPF_WORK_IDLE,
    GPF_WORK_RETIRE, GPF_WORK_DEADLINE, GPF_WORK_RELEASE, GPF_WORK_CURSOR_IN_WAIT,
};

enum {
    GPF_FRAME_RB_BEGIN = 1, GPF_FRAME_RB_END, GPF_FRAME_PICKUP, GPF_FRAME_COPY_DONE,
    GPF_FRAME_PRESENT_BEGIN, GPF_FRAME_PRESENT_RETURN, GPF_FRAME_CALLBACK, GPF_FRAME_DROP,
    GPF_FRAME_TIMEOUT, GPF_FRAME_RB_FAIL, GPF_FRAME_COPY_BEGIN,
};

#if LKL_PF
u64 dev_virtio_pf_job(const struct dev_vreq *req, u64 *vq_key, u64 *metadata_window);
#endif

#define GPU_PF_WORK(what, key, stmt) do { \
    GPU_PF_VAR(pf_work_key_, (key)); \
    GPU_PF_VAR(pf_work_t_, gpu_pf_stamp()); \
    stmt; \
    GPU_PF_SPAN(GPU_WORKER, pf_work_t_, (what), pf_work_key_, 0); \
} while (0)

#if LKL_PF && LKL_TARGET_GPU_PIPE
/* Both profilers use native nanouptime for worker wall occupancy. */
#define GPU_PF_GPIPE(what, key, aggregate, stmt) do { \
    u64 pt0_ = gpu_now_ns(), id_ = (key), pt1_; \
    stmt; \
    pt1_ = gpu_now_ns(); \
    aggregate; \
    if (lkl_pf_on(pt1_)) \
        lkl_pf_rec(GPU_WORKER, gpu_pf_tid(), gpu_pf_start(pt0_, pt1_), pt1_, (what), id_, 0); \
} while (0)
#define GPU_PF_BUSY(gp, what, key, stmt) \
    GPU_PF_GPIPE(what, key, gpu_pipe_busy((gp), pt1_ - pt0_), stmt)
#define GPU_PF_IDLE(stmt) \
    GPU_PF_GPIPE(GPF_WORK_IDLE, 0, gpu_pipe_idle(pt1_ - pt0_), stmt)
#else
#define GPU_PF_BUSY(gp, what, key, stmt) GPU_PF_WORK(what, key, GPIPE_BUSY(gp, stmt))
#define GPU_PF_IDLE(stmt) GPU_PF_WORK(GPF_WORK_IDLE, 0, GPIPE_IDLE(stmt))
#endif

/* ---- virtio-gpu wire format (virtio_gpu.h, little endian) ------------------------------------------------------------------------------------------ */
#define VGPU_F_VIRGL            0
#define VGPU_F_EDID             1
#define VGPU_F_RESOURCE_BLOB    3
#define VGPU_F_CONTEXT_INIT     4
#define VGPU_SHM_ID_HOST_VISIBLE 1

#define VGPU_CMD_GET_DISPLAY_INFO    0x0100u
#define VGPU_CMD_GET_EDID            0x010au
#define VGPU_CMD_RESOURCE_CREATE_2D  0x0101u
#define VGPU_CMD_RESOURCE_UNREF      0x0102u
#define VGPU_CMD_SET_SCANOUT         0x0103u
#define VGPU_CMD_RESOURCE_FLUSH      0x0104u
#define VGPU_CMD_SET_SCANOUT_BLOB    0x010du
#define VGPU_CMD_TRANSFER_TO_HOST_2D 0x0105u
#define VGPU_CMD_ATTACH_BACKING      0x0106u
#define VGPU_CMD_DETACH_BACKING      0x0107u
#define VGPU_CMD_GET_CAPSET_INFO     0x0108u
#define VGPU_CMD_GET_CAPSET          0x0109u
#define VGPU_CMD_RESOURCE_CREATE_BLOB 0x010cu
#define VGPU_CMD_RESOURCE_CREATE_3D 0x0204u
#define VGPU_CMD_TRANSFER_TO_HOST_3D 0x0205u
#define VGPU_CMD_TRANSFER_FROM_HOST_3D 0x0206u
#define VGPU_CMD_UPDATE_CURSOR       0x0300u
#define VGPU_CMD_MOVE_CURSOR         0x0301u
#define VGPU_CMD_CTX_CREATE          0x0200u
#define VGPU_CMD_CTX_DESTROY         0x0201u
#define VGPU_CMD_CTX_ATTACH_RESOURCE 0x0202u
#define VGPU_CMD_CTX_DETACH_RESOURCE 0x0203u
#define VGPU_CMD_SUBMIT_3D           0x0207u
#define VGPU_CMD_RESOURCE_MAP_BLOB   0x0208u
#define VGPU_CMD_RESOURCE_UNMAP_BLOB 0x0209u
#define VGPU_RESP_OK_NODATA          0x1100u
#define VGPU_RESP_OK_DISPLAY_INFO    0x1101u
#define VGPU_RESP_OK_EDID            0x1104u
#define VGPU_RESP_OK_CAPSET_INFO     0x1102u
#define VGPU_RESP_OK_CAPSET          0x1103u
#define VGPU_RESP_OK_MAP_INFO        0x1106u
#define VGPU_RESP_ERR_UNSPEC         0x1200u
#define VGPU_RESP_ERR_OUT_OF_MEMORY  0x1201u
#define VGPU_RESP_ERR_INVALID_SCANOUT_ID  0x1202u
#define VGPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203u
#define VGPU_RESP_ERR_INVALID_CONTEXT_ID  0x1204u
#define VGPU_RESP_ERR_INVALID_PARAMETER   0x1205u
#include "dev_gpu_why.h"      /* the reason an error answer carries in the response header's padding[0] / padding[1] */
#define VGPU_FLAG_FENCE              0x1u
#define VGPU_FLAG_INFO_RING_IDX      0x2u
#define VGPU_BLOB_MEM_GUEST          1u
#define VGPU_BLOB_MEM_HOST3D         2u
#define VGPU_BLOB_MEM_HOST3D_GUEST   3u
#define VGPU_BLOB_FLAG_MAPPABLE      1u
#define VGPU_BLOB_FLAG_SHAREABLE     2u
#define VGPU_BLOB_FLAG_CROSS_DEVICE  4u
#define VGPU_BLOB_FLAG_LKL_REPORT_ID 0x80000000u  /* LKL private (patch L3): the reply carries the server's resource id in the word after the header, a guest-page blob's also {tickets, first, units} */
#define VGPU_BLOB_FLAG_LKL_TICKET    0x40000000u  /* LKL private: hdr.fence_id (no VGPU_FLAG_FENCE) is the ticket this guest-page blob is made with: its id at the server */
#define VGPU_MAP_CACHE_CACHED        1u
#define VGPU_MAX_SCANOUTS            16
#define VGPU_FMT_B8G8R8A8_UNORM      1u
#define VGPU_FMT_B8G8R8X8_UNORM      2u
#define VGPU_FMT_A8R8G8B8_UNORM      3u
#define VGPU_FMT_X8R8G8B8_UNORM      4u
#define VGPU_FMT_R8G8B8A8_UNORM      67u
#define VGPU_FMT_X8B8G8R8_UNORM      68u
#define VGPU_FMT_A8B8G8R8_UNORM      121u
#define VGPU_FMT_R8G8B8X8_UNORM      134u
#define VGPU_EVENT_DISPLAY           1u
/* LKL private guest-memory commands (docs/PS5_GPU_GUEST_MEMORY.md; guest kernel and core ship together): every one is synchronous for the guest. */
#define VGPU_CMD_LKL_SET_LIMITS      0x0f00u   /* {hdr; u64 game_heap_bytes, gl_vram_bytes} -> OK_NODATA */
#define VGPU_CMD_LKL_SIZE_3D         0x0f01u   /* struct vgpu_res_create_3d (resource_id 0) -> VGPU_RESP_LKL_SIZE */
#define VGPU_CMD_LKL_CREATE_3D_STORAGE 0x0f02u /* struct vgpu_res_create_3d; u32 nr_entries, pad; entries -> OK_NODATA / ERR_OUT_OF_MEMORY */
#define VGPU_CMD_LKL_POOL_GIVE       0x0f03u   /* {hdr; u32 chunk_index, nr_entries; entries} -> OK_NODATA / ERR_* */
#define VGPU_CMD_LKL_POOL_TAKE       0x0f04u   /* {hdr; u32 chunk_index or GPU_POOL_ANY, spare} -> VGPU_RESP_LKL_POOL_CHUNK / ERR_UNSPEC (still in use); ANY: OK_NODATA = no more than `spare` are empty, which the server may keep from now on */
#define VGPU_CMD_LKL_BACKING_NONE    0x0f05u   /* {hdr; u32 resource_id, pad} -> OK_NODATA: no CPU backing will come for it; the held transfers of it are left out */
#define VGPU_CMD_LKL_PROOFS          0x0f06u   /* {hdr} -> VGPU_RESP_LKL_PROOFS: resource ids whose guest pages the server proved unmapped since the last read */
#define VGPU_CMD_LKL_CTX_CLOSING     0x0f07u   /* {hdr with ctx_id} -> OK_NODATA: the guest's DRM file is closing; the server drops that context's devices at once */
#define VGPU_CMD_LKL_MOVE            0x0f08u   /* {hdr; u32 0, nr_entries = 2n; n entries, pad = the guest-page blob they are part of; n entries} -> OK_NODATA: the server copied each of the first n to the one n later and maps that at the same address instead; ERR_OUT_OF_MEMORY: nothing moved; ERR_UNSPEC: either */
#define VGPU_RESP_LKL_SIZE           0x1180u   /* {hdr; u64 bytes; u32 alignment, pad} */
#define VGPU_RESP_LKL_PROOFS         0x1181u   /* {hdr; u32 count, pad; u32 resource_ids[count <= GPU_PROOFS_PER_READ]} */
#define VGPU_RESP_LKL_POOL_CHUNK     0x1182u   /* {hdr; u32 chunk_index, pad} */
#define GPU_PROOFS_PER_READ          64u
#define VGPU_EVENT_LKL_POOL          (1u << 8) /* config lkl_pool_chunks_wanted changed */
#define VGPU_EVENT_LKL_BACKING       (1u << 9) /* config lkl_backing_wanted_res names a resource an in-stream transfer needs CPU backing for */
#define VGPU_EVENT_LKL_PROOFS        (1u << 10) /* VGPU_CMD_LKL_PROOFS has ids to report */
#define GPU_CFG_POOL_WANTED          32u       /* config offsets: le32 lkl_pool_chunks_wanted, le32 lkl_backing_wanted_res */
#define GPU_CFG_DISPLAY_PERIOD       40u       /* le32 lkl_display_period_ns: the display's refresh period, 0 = unknown */
#define GPU_CFG_BACKING_WANTED       36u
#define GPU_POOL_CHUNK               (2ull << 20)
#define GPU_POOL_MAX                 4096u     /* chunks: 8 GiB of guest RAM */
#define GPU_POOL_ANY                 0xffffffffu
#define GPU_GUEST_UNIT               16384ull  /* guest pages reach the GPU server in multiples of this (the PS5 mapping unit) */
#define GPU_GUEST_ENTRIES_MAX        24576u    /* pieces of one storage (the guest's own cap is for all of them together) */

struct vgpu_hdr {
    u32 type, flags;
    u64 fence_id;
    u32 ctx_id;
    u8 ring_idx, pad[3];
} __attribute__((packed));
struct vgpu_get_capset_info { struct vgpu_hdr h; u32 capset_index, pad; } __attribute__((packed));
struct vgpu_resp_capset_info { struct vgpu_hdr h; u32 capset_id, capset_max_version, capset_max_size, pad; } __attribute__((packed));
struct vgpu_get_capset { struct vgpu_hdr h; u32 capset_id, capset_version; } __attribute__((packed));
struct vgpu_ctx_create { struct vgpu_hdr h; u32 nlen, context_init; char debug_name[64]; } __attribute__((packed));
struct vgpu_res_ref { struct vgpu_hdr h; u32 resource_id, pad; } __attribute__((packed));         /* UNREF, ATTACH/DETACH, UNMAP_BLOB */
struct vgpu_cmd_submit { struct vgpu_hdr h; u32 size, pad; } __attribute__((packed));
struct vgpu_res_create_blob { struct vgpu_hdr h; u32 resource_id, blob_mem, blob_flags, nr_entries; u64 blob_id, size; } __attribute__((packed));
struct vgpu_res_map_blob { struct vgpu_hdr h; u32 resource_id, pad; u64 offset; } __attribute__((packed));
struct vgpu_resp_map_info { struct vgpu_hdr h; u32 map_info, pad; } __attribute__((packed));
struct vgpu_display_one { u32 x, y, w, hgt, enabled, flags; } __attribute__((packed));
struct vgpu_resp_display_info { struct vgpu_hdr h; struct vgpu_display_one pmodes[VGPU_MAX_SCANOUTS]; } __attribute__((packed));
struct vgpu_rect { u32 x, y, w, h; } __attribute__((packed));
struct vgpu_res_create_2d { struct vgpu_hdr h; u32 resource_id, format, width, height; } __attribute__((packed));
struct vgpu_set_scanout { struct vgpu_hdr h; struct vgpu_rect r; u32 scanout_id, resource_id; } __attribute__((packed));
struct vgpu_res_flush { struct vgpu_hdr h; struct vgpu_rect r; u32 resource_id, pad; } __attribute__((packed));
struct vgpu_xfer_2d { struct vgpu_hdr h; struct vgpu_rect r; u64 offset; u32 resource_id, pad; } __attribute__((packed));
struct vgpu_attach_backing { struct vgpu_hdr h; u32 resource_id, nr_entries; } __attribute__((packed));
struct vgpu_mem_entry { u64 addr; u32 length, pad; } __attribute__((packed));
struct vgpu_set_scanout_blob { struct vgpu_hdr h; struct vgpu_rect r; u32 scanout_id, resource_id, width, height, format, pad, strides[4], offsets[4]; } __attribute__((packed));
struct vgpu_update_cursor { struct vgpu_hdr h; u32 scanout_id, x, y, pad; u32 resource_id, hot_x, hot_y, pad2; } __attribute__((packed));
struct vgpu_box { u32 x, y, z, w, h, d; } __attribute__((packed));
struct vgpu_res_create_3d { struct vgpu_hdr h; u32 resource_id, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, pad; } __attribute__((packed));
struct vgpu_xfer_3d { struct vgpu_hdr h; struct vgpu_box box; u64 offset; u32 resource_id, level, stride, layer_stride; } __attribute__((packed));
struct vgpu_lkl_set_limits { struct vgpu_hdr h; u64 game_heap, gl_vram; } __attribute__((packed));
struct vgpu_lkl_resp_size { struct vgpu_hdr h; u64 bytes; u32 alignment, pad; } __attribute__((packed));
struct vgpu_lkl_pool { struct vgpu_hdr h; u32 chunk, nr_entries; } __attribute__((packed));    /* GIVE (entries follow) and TAKE (nr_entries = spare) */
_Static_assert(sizeof(struct vgpu_hdr) == 24 && sizeof(struct vgpu_ctx_create) == 96 && sizeof(struct vgpu_res_create_blob) == 56 &&
               sizeof(struct vgpu_res_map_blob) == 40 && sizeof(struct vgpu_resp_display_info) == 408 && sizeof(struct vgpu_cmd_submit) == 32 &&
               sizeof(struct vgpu_res_create_3d) == 72 && sizeof(struct vgpu_lkl_set_limits) == 40 && sizeof(struct vgpu_lkl_resp_size) == 40 && sizeof(struct vgpu_lkl_pool) == 32,
               "virtio-gpu wire structs");

/* ---- vtest protocol 4 (virglrenderer 1.2.0 vtest/vtest_protocol.h; ps5wl accepts protocol 4 only) -------------------------------------------------- */
#define VT_VERSION                4
#define VT_CMD_CREATE_RENDERER    8u      /* length in BYTES (the NUL terminated name), no reply */
#define VT_CMD_RESOURCE_UNREF     3u      /* [id], no reply */
#define VT_CMD_PROTOCOL_VERSION   11u     /* [4] -> reply [version] */
#define VT_CMD_GET_PARAM          15u     /* [param] -> reply [valid, value] */
#define VT_CMD_GET_CAPSET         16u     /* [id, version] -> reply [valid, capset...] */
#define VT_CMD_CONTEXT_INIT       17u     /* [capset id], no reply; Venus, when GET_PARAM(0x10AB) = [1, 1]: [4, program lo, hi] */
/* The guest process a Venus context is for: a game's DXGI and its Direct3D 12 device are two contexts, and the memory one of them has counts in the other's memory budget. */
#define VT_PARAM_PROGRAM          0x10ABu
#define VT_CMD_RESOURCE_CREATE_BLOB 18u   /* Venus: [type, flags, size lo/hi, blob_id lo/hi]; virgl: same + guest resource id. Success [res id] + SHM fd; virgl refusal [0, errno] without fd. */
#define VT_CMD_SYNC_CREATE        19u     /* [value lo, hi] -> reply [sync id] */
#define VT_CMD_SYNC_READ          21u     /* [id] -> reply [value lo, hi] */
#define VT_CMD_SYNC_WAIT          23u     /* [flags, timeout ms, (id, lo, hi)...] -> reply (no data) then one descriptor message (the doorbell) */
#define VT_CMD_SUBMIT_CMD2        24u     /* [count, batches (8 words each), command words, sync triples]; no reply */
#define VT_CMD_TRANSFER_GET      4u
#define VT_CMD_TRANSFER_PUT      5u
#define VT_CMD_RESOURCE_ATTACH_GLOBAL 0x101u /* stand-in/gpud virgl extension: [resource id] -> [errno] */
#define VT_CMD_RESOURCE_CREATE_GLOBAL 0x102u /* [guest id, target, format, bind, width, height, depth, array, level, samples, flags] -> [errno] */
#define VT_CMD_RESOURCE_ATTACH_BACKING 0x104u /* [global id, bytes_lo, bytes_hi] -> [errno]; renderer-owned iov, no guest pointer/descriptor */
#define VT_CMD_RESOURCE_DETACH_BACKING 0x105u /* [global id] -> [errno] */
#define VT_CMD_STAGING_PUSH      0x106u /* [global id, offset lo, hi, bytes] + exactly bytes inline -> [errno] */
#define VT_CMD_STAGING_PULL      0x107u /* [global id, offset lo, hi, bytes] -> [errno] then exactly bytes inline on success */
#define VT_CMD_STAGING_RELEASE   0x108u /* [global id, offset lo, hi, bytes] -> [errno]; after TO_HOST sync wait */
#define VT_CMD_SUBMIT_STATUS     0x109u /* optional after virgl SUBMIT_CMD2: only on GET_PARAM(0x10A2) valid=1,value=1 */
#define VT_PARAM_SUBMIT_STATUS  0x10A2u /* GET_PARAM: valid=1,value=1 gates ordered SUBMIT_STATUS (0x109) */
#define VT_PARAM_TRANSFER_STATUS 0x10A6u /* GET_PARAM opts this connection into one status word after each GET/PUT; GET bytes follow only on success */
#define GPU_VIRGL_SUBMIT_REJECTED 0x10000 /* local per-command renderer error, never a wire errno */
#define GPU_VIRGL_SUBMIT_PENDING  0x10001 /* local: the stream is sent up to a point and waits for its SUBMIT_STATUS reply (async status); never a wire errno */
#define GPU_BACKING_HOLD_MS       5000u   /* a submit waits this long in all for the backings its transfers need; after that they are left out and the submit fails: a program never hangs longer */
#define GPU_BACKING_LATE_MS       100u    /* the same for a resource that ran out of that time before and still has no backing, and for a submit that used the time up behind another one's hold */
#define GPU_VIRGL_SUBMIT_HELD     0x10002 /* local: the stream waits for the guest's CPU backing of vs.hold_res (LKL_EVENT_BACKING); never a wire errno */
#define VT_PARAM_MAX_TIMELINE_COUNT 1u
/* S1 (dma-buf over SHM; ps5-wayland gpud, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.11), private numbers outside virglrenderer's vtest_protocol.h:
 * GET_PARAM(VT_PARAM_RESOURCE_IMPORT) -> reply [valid, value]: valid=1 and value=1 = the server supports RESOURCE_IMPORT (every other server answers valid=0).
 * RESOURCE_IMPORT [res id, size lo, size hi, 0] followed by ONE data byte, in its OWN message, carrying ONE SCM_RIGHTS descriptor (the exporter blob's shared-memory
 * object, at least `size` bytes) -> reply [errno] (0 = registered under that id in this connection's context; failure never drops the connection).  The server's resource ids
 * are unique across all its connections, so the id a context imports is the id the exporter's Venus embeds (L3). */
#define VT_CMD_TRANSFER_LAYOUT 0x103u /* private virgl layout query: bounds independent of pixel format */
#define VT_CMD_RESOURCE_IMPORT    0x100u
#define VT_PARAM_RESOURCE_IMPORT  0x100u
/* In-place guest-RAM backing (docs/PS5_ZERO_STAGING_BACKING.md; the server maps ALL guest RAM once with LKL_CTL_RAMMAP, host VA = V + frame offset).
 * GET_PARAM(VT_PARAM_GUEST_RAM_RUNS) -> reply [valid, value]: valid=1 and value=1 = the server has guest RAM mapped (its start-up RAMMAP self-test passed) and implements
 * RESOURCE_ATTACH_RUNS; every other server answers valid=0 and keeps the staging path (ATTACH_BACKING + STAGING_PUSH/PULL).
 * RESOURCE_ATTACH_RUNS [global id, total runs, start index, n] followed by n runs of three words (frame offset lo, frame offset hi, length) -> [errno], one request per
 * chunk of at most VT_RUNS_CHUNK runs, chunks in index order starting at 0.  A frame offset is (guest address - lkl_host_ram_base()), the `physical_offset` space of
 * LKL_CTL_RAMMAP; the core has bounded every run against the guest RAM size before the first chunk is sent; the server must bound again against the size it mapped.  The
 * resource's backing is live after the chunk that completes `total`; a failing chunk leaves no backing.  The server's TRANSFER3D on that resource reads and writes the
 * guest pages directly: the core sends neither STAGING_PUSH nor STAGING_PULL for it.  DETACH_BACKING (0x105) ends it and must not return before no transfer of the
 * resource is in flight; the core detaches before the guest sees its DETACH/UNREF answered. */
#define VT_PARAM_GUEST_RAM_RUNS   0x10A1u
#define VT_CMD_RESOURCE_ATTACH_RUNS 0x10Au
#define VT_RUNS_CHUNK             128u
#define GPU_LAYOUT_CACHE          64u    /* entries of the transfer-layout cache (direct mapped) */
#define GPU_RETIRE_RETRY_MS 8u
/* Retirements that can never be proved (the importing context is quarantined or lost) must not pin a control-queue slot for ever: the guest's 1024-descriptor control queue holds 512 two-descriptor commands, so every unanswered
 * retirement is one of them.  At most GPU_RETIRE_HELD_MAX stay unanswered; the rest are answered and their host objects stay pinned in an orphan (GPU_RETIRE_ORPHAN_MAX of them, asked again every GPU_RETIRE_ORPHAN_RETRY_MS). */
#define GPU_RETIRE_HELD_MAX 32u
#define GPU_RETIRE_ORPHAN_MAX 1024u
#define GPU_RETIRE_ORPHAN_RETRY_MS 2000u
/* Why a retirement is answered before its proof (struct gpu_job.ret_abandon). */
enum { RET_ABANDON_NONE = 0, RET_ABANDON_QUARANTINED, RET_ABANDON_OWNER_LOST, RET_ABANDON_GEN_LOST, RET_ABANDON_OVERFLOW };
#define GPU_VIRGL_GATE_MS         10000u /* BOOT waits this long for a zero-copy server to become ready (its RAMMAP self-test needs the RAM this BOOT reserves) */
/* Zero-copy presentation (docs/PS5_ZERO_COPY_PRESENT.md): the guest's scanout image stays a GPU image of the server; the core never reads it back.
 * GET_PARAM(VT_PARAM_SCANOUT) -> [valid, value]: valid=1,value=1 = SCANOUT_EXPORT/RELEASE are implemented (and the server's native proof passed).
 * SCANOUT_EXPORT [global id] -> [errno, N, w0 .. wN-1] (N <= VT_SCANOUT_DESC_MAX; w0, w1 = the 64-bit handle (nonzero), the rest is an opaque image description the core forwards unchanged
 * to the presenter).  SCANOUT_RELEASE [handle lo, hi] -> [errno]: the core drops its reference (the server frees the image after the presenter's release too).  No fence command: the core
 * withholds a frame until the guest writers' fences retired (sc_wait_writers: the context's ring-0 timeline, i.e. GPU completion), not on the CPU-side SUBMIT_STATUS; 0x10D is reserved. */
#define VT_PARAM_SCANOUT          0x10A4u
#define VT_CMD_SCANOUT_EXPORT     0x10Bu
#define VT_CMD_SCANOUT_RELEASE    0x10Cu
#define VT_SCANOUT_DESC_MAX       64u
/* Zero-copy presentation of a 2D (dumb) scanout: its pixels are written by the guest CPU into guest RAM; the server imports those pages (RAMMAP windows) as a linear host-memory image, so nothing is copied.
 * SCANOUT_DUMB_BEGIN [width, height, stride bytes, virtio format, total runs] -> [errno, handle lo, hi].  SCANOUT_DUMB_RUNS [handle lo, hi, start index, n] + n runs (frame offset lo, hi, length) -> [errno],
 * chunks of at most VT_RUNS_CHUNK in index order; the chunk that completes `total` answers [errno, N, w0 .. wN-1] (w0, w1 = the handle, the rest = the opaque image description for the presenter).
 * SCANOUT_RELEASE frees it as for a 3D image.  Offered with GET_PARAM(VT_PARAM_SCANOUT) = 2 (3D + dumb); value 1 = 3D only. */
#define VT_CMD_SCANOUT_DUMB_BEGIN 0x10Eu
#define VT_CMD_SCANOUT_DUMB_RUNS  0x10Fu
/* Venus host-allocated SHM blobs export on the owning context socket, not
 * the VirGL anchor: [server id, full width/height, stride, offset, format,
 * crop x/y/w/h] -> [errno, N, handle lo/hi, 23 descriptor words]. */
#define VT_CMD_SCANOUT_BLOB_EXPORT 0x111u
/* Matched VirGL peers: GET_PARAM(0x10A5) must return [1, 3] (a proof waits for the renderer work the stream started before the request, not for work submitted after it;
 * OWNER of a texture on guest pages is DONE once the server's reference is gone, its pages have a proof of their own, PAGES: one that something still uses delays no other).
 * RESOURCE_RETIRE [kind, id, nonce_lo, nonce_hi] returns
 * [proof, kind, id, nonce_lo, nonce_hi]. PENDING is not an acknowledgment. */
#define VT_PARAM_RETIRE_PROOF 0x10A5u
#define VT_CMD_RESOURCE_RETIRE 0x110u
enum { VT_RET_REF = 1, VT_RET_BACKING, VT_RET_OWNER, VT_RET_CLOSE, VT_RET_DUMB, VT_RET_GUEST_BLOB, VT_RET_PAGES, VT_RET_LOST };   /* GUEST_BLOB [6, server blob id], PAGES [7, resource id, after its OWNER]: any
                                                                                                                      * connection, answered at once; DONE = every page of that Venus guest-page blob / texture unmapped */
enum { VT_PROOF_DONE = 0, VT_PROOF_PENDING, VT_PROOF_REFUSED };
/* Optional (GET_PARAM(0x10A8) = [1, 64]; without it every proof is a RESOURCE_RETIRE of its own, one at a time per connection): up to 64 proofs of one kind in one exchange,
 * RETIRE_LIST [n, frame, kind, (id, number, after) * n] -> [n, frame, done lo/hi, refused lo/hi], bit i for entry i, neither = pending.  REF and OWNER: the connection's stream; frames count from 1, a number
 * names one proof, rises and is never used again on the connection, and the proof waits for the work the stream had started when frame `after` arrived (the next frame when the proof was first wanted: one
 * that found no room in the lists since does not wait for the work started meanwhile).  GUEST_BLOB, PAGES and LOST: any connection, nothing is remembered between two frames, `after` is 0. */
#define VT_PARAM_RETIRE_LIST 0x10A8u
#define VT_CMD_RETIRE_LIST 0x129u
#define VT_RETIRE_LIST_MAX 64u
/* Optional (GET_PARAM(0x10A9) = [1, 1]): the kind LOST [8, resource id], as PAGES, also in a RETIRE_LIST, but for a 3D resource whose creating connection is gone without an OWNER: DONE = its last
 * reference is gone, and no page of its storage or of its backing is mapped.  Without it such storage never comes back. */
#define VT_PARAM_RETIRE_LOST 0x10A9u
#define VT_RUNS_RETAINED 4095u      /* failed attach may still own a native RAMMAP alias */
#define VT_BLOB_TYPE_HOST3D       2u
/* Guest memory (docs/PS5_GPU_GUEST_MEMORY.md).  Runs on the wire are three words [offset lo, offset hi, length] (gpu_guest_runs), at most VT_RUNS_CHUNK per request, chunks in index order.
 * GET_PARAM(VT_PARAM_GUEST_GPU) must answer [1, 2]: the core uses no server without it. */
#define VT_PARAM_GUEST_GPU        0x10A7u
#define VT_CMD_SET_LIMITS         0x120u  /* [heap lo, hi, gl vram lo, hi] -> [errno] */
#define VT_CMD_SIZE_3D            0x121u  /* the 11 words of RESOURCE_CREATE_GLOBAL with id 0 -> [errno, bytes lo, hi, alignment] */
#define VT_CMD_CREATE_GLOBAL_STORAGE 0x122u /* the 11 words of RESOURCE_CREATE_GLOBAL, total runs, start, n, runs -> [errno] per chunk */
#define VT_CMD_RESOURCE_CREATE_BLOB_PAGES 0x123u /* on the context's connection: [type, flags, size lo, hi, blob_id lo, hi, total runs, start, n, runs] -> [errno] per chunk, the last [errno, res id] */
/* Optional (GET_PARAM(0x10AA) = [1, 64]): the same request with a seventh head word, a ticket or 0; the last answer is then [errno, res id, n, first, units].  A ticket is the resource id of one blob to come
 * on this connection, and the server keeps room for it: n new ones from `first` on, for blobs of units * 64 KiB more in all.  The guest's program does not wait for the answer of a create with a ticket. */
#define VT_PARAM_BLOB_TICKETS     0x10AAu
#define VT_CMD_RESOURCE_CREATE_BLOB_TICKET 0x12Au
#define VT_BLOB_TICKETS_MAX       64u
#define VT_CMD_POOL_GIVE          0x124u  /* [index, total runs, start, n, runs] -> [errno] per chunk */
#define VT_CMD_POOL_TAKE          0x125u  /* [index or GPU_POOL_ANY, spare] -> [errno, index] (EBUSY: still in use; ANY: no more than `spare` chunks are empty, which the server may keep from now on) */
#define VT_CMD_POOL_SUBSCRIBE     0x126u  /* a connection of its own: [wanted chunks] now, then one unsolicited [wanted] reply per change */
#define VT_CMD_GUEST_PAGES_MOVE   0x12Bu  /* [0, total runs, start, n, runs] -> [errno] per chunk: the first half of the bytes, mapped parts of guest-page blobs, moves to the second half, the GPU standing still meanwhile (EIO: the server may have either) */
#define VT_CMD_CONTEXT_CLOSING 0x128u  /* [] on a Venus context's connection, no reply: the guest's file is closing, the server drops the context's devices now */
#define VT_CMD_GUEST_PAGES_RELEASE 0x127u /* [] -> [errno, bytes lo, hi]: destroys every global guest-storage resource, unmaps every guest page except pool chunks; bytes = guest RAM still mapped */
#define VT_IMPORT_GUEST_PAGES     1u      /* RESOURCE_IMPORT word 3: a guest-page blob, registered at the server under its id; no descriptor message */
#define VT_SUBMIT2_FLAG_RING_IDX  1u
#define VT_WAIT_INFINITE          0xffffffffu
#define VT_MAX_FDS                4

/* FreeBSD constants and errnos this layer uses (identical on 11.x/14.x). */
#define GB_EPERM         1
#define GB_ENOENT        2
#define GB_EINTR         4
#define GB_EIO           5           /* a guest-memory request: the server could not unmap pages it had placed: they are never the guest's again */
#define GB_E2BIG         0x7f01      /* not a kernel errno: a local argument error: nothing was sent, the connection is untouched (vt_send_cmd) */
#define GB_ENOMEM        12
#define GB_EACCES        13
#define GB_EBUSY         16
#define GB_EEXIST        17
#define GB_EINVAL        22
#define GB_ENOSPC        28
#define GB_EPIPE         32
#define GB_EAGAIN        35          /* == EWOULDBLOCK */
#define GB_EOPNOTSUPP    45          /* the renderer declined a request it does not support (an import of a format or layout it cannot sample): the context is intact */
#define GB_ECONNRESET    54
#define GB_ENOBUFS       55
#define GB_ETIMEDOUT     60
#define GB_ECONNREFUSED  61
#define GB_ECANCELED     85
#define GB_EPROTO        92
#define GB_ENOSYS        78
#define GB_AF_UNIX       1
#define GB_SOCK_STREAM   1
#define GB_SOL_SOCKET    0xffff
#define GB_SO_SNDBUF     0x1001
#define GB_SO_RCVBUF     0x1002
#define GB_SO_SNDTIMEO   0x1005
#define GB_SO_RCVTIMEO   0x1006
#define GB_SOL_LOCAL     0                  /* unix(4) socket options */
#define GB_LOCAL_PEERCRED 1                 /* struct xucred of the process that listened (cr_pid from FreeBSD 13) */
#define GB_MSG_DONTWAIT 0x00000080
#define GB_MSG_NOSIGNAL  0x00020000
#define GB_SCM_RIGHTS    1

struct gpu_dev;

/* ---- one vtest connection ------------------------------------------------------------------------------------------------------------------------ */
/* One ordered fixed-reply transaction per connection. Its continuation owns
 * the guest job and retains the expected context/resource generations. */
struct vt_fixed {
    u64 deadline_ms;
    u32 tx[5 + 3 * VT_RETIRE_LIST_MAX], rx[10];   /* the longest: RETIRE_LIST; blob receives header, id, kind record and fd byte */
    u16 len, sent, received, rx_len; /* byte cursors; len == 0 means idle */
    int fd1;                         /* a descriptor + 1 still to be sent behind the request bytes (SCM_RIGHTS), 0 = none */
#if LKL_TARGET_GPU_CTX_TRACE
    u32 stall_stage;
    u64 started_ms;
#endif
};

struct vt_conn {
    int fd;                         /* socket, in the kproc table; -1 = none */
    void *fp, *so;                  /* fget() reference and the socket behind it */
    int fds[VT_MAX_FDS];            /* descriptors received with data (SCM_RIGHTS), not yet consumed */
    u32 nfds;
    int violation;                  /* more descriptors than the protocol allows arrived: the connection must be dropped */
    u64 probe_deadline_ms;           /* absolute capset 1/2 BOOT probe cutoff; zero on normal connections */
    u64 up_ms;                      /* GP1: gpu_now_ms() when the connection was established (0 = not stamped); the age gauge reports the oldest live one */
    int established;                /* set once CONTEXT_INIT went out: from then on a step has no deadline while the connection is alive (EOF / error / stop / DEAD still end it) */
    int teardown;                   /* the device's teardown asks the server to release guest pages through it: stop / DEAD do not end its steps, its deadline does */
    int submit_status_supported;    /* opt-in 0x109: probed once after handshake on a virgl connection */
    int transfer_status_supported;  /* per-connection GET/PUT status, required for virgl sockets */
    struct vt_fixed fixed;
    struct gpu_hold *hold;          /* a region in which this connection's calls hand the device to another thread instead of waiting for the server (gpu_hold_begin) */
    u8 held;                        /* such a call did: the connection is owned by that thread until its region ends */
    int (*settle)(struct gpu_dev *g, struct vt_conn *c);     /* legacy synchronous caller: finish the ordered transaction before touching its wire */
#if LKL_PF
    u32 pf_conn, pf_ctx, pf_op, pf_ordinal;
    u64 pf_job, pf_context_window;
#endif
#if LKL_TARGET_GPU_CTX_TRACE
    u32 trace_cmd;                  /* current vtest opcode, including direct-send commands */
    int trace_error;                /* first transport/protocol failure on this transaction */
    const char *trace_phase;        /* send, receive, EOF, timeout or reply validation */
    u64 tx_bytes, rx_bytes;         /* what the core wrote to / read from this socket since it was opened (compare with the server's own per-connection `recv_bytes` / `commands` at the same close) */
    u32 tx_cmds, stall_logged;      /* vtest messages sent; stall lines printed for this connection (`gpu vtest stall`) */
#endif
};
static inline int vt_fixed_active(const struct vt_conn *c) { return c->fixed.len != 0; }
/* The wire is taken: a fixed exchange is in flight, or a thread that gave up the device is in a call on it. */
static inline int vt_busy(const struct vt_conn *c) { return c->fixed.len != 0 || c->held; }
static inline int vt_fixed_retire_list(const struct vt_conn *c) { return c->fixed.len != 0 && c->fixed.tx[1] == VT_CMD_RETIRE_LIST; }
/* The ordered exchange in flight is a RESOURCE_RETIRE or RETIRE_LIST frame (a proof poll), not a submit status, sync wait or blob reply.  A pending proof between two polls owns nothing of the wire. */
static inline int vt_fixed_retire(const struct vt_conn *c) { return c->fixed.len != 0 && (c->fixed.tx[1] == VT_CMD_RESOURCE_RETIRE || c->fixed.tx[1] == VT_CMD_RETIRE_LIST); }
static inline int vt_fixed_writing(const struct vt_conn *c) { return c->fixed.len != 0 && (c->fixed.sent < c->fixed.len || c->fixed.fd1 != 0); }
#if LKL_TARGET_GPU_CTX_TRACE
#define VT_CTX_TRACE_CMD(c, op) do { (c)->trace_cmd = (op); (c)->trace_error = 0; (c)->trace_phase = NULL; (c)->tx_cmds++; } while (0)
#define VT_TRACE_FAIL(c, phase, err) do { if ((c)->trace_error == 0) { (c)->trace_error = (err); (c)->trace_phase = (phase); } } while (0)
#else
#define VT_CTX_TRACE_CMD(c, op) ((void)0)
#define VT_TRACE_FAIL(c, phase, err) ((void)0)
#endif
#define VT_TRACE_CMD(c, op) do { \
    VT_CTX_TRACE_CMD(c, op); \
    GPU_PF_DO(vt_pf_cmd(g, (c), (op))); \
} while (0)



struct gpu_res;

/* The vtest layer normally runs on lkl-gpu; a readback executor may call
 * vt_virgl_xfer only on its separately prepared connection.  Returns zero or
 * a FreeBSD errno: GB_ETIMEDOUT = a step exceeded cfg.io_timeout_ms,
 * GB_ECANCELED = stopping/DEAD, GB_EPROTO = invalid wire data.  After any
 * nonzero return the connection is unusable and must be closed (vt_close). */
int  vt_connect(struct gpu_dev *g, struct vt_conn *c);
int  vt_connect_at(struct gpu_dev *g, struct vt_conn *c, int dirfd, const char *name);   /* the same for another socket: connectat(dirfd, name), `dirfd` in the kproc table */
int  vt_send(struct gpu_dev *g, struct vt_conn *c, const void *buf, u64 len);           /* all bytes, within cfg.io_timeout_ms */
int  vt_recv_some(struct gpu_dev *g, struct vt_conn *c, void *buf, u32 want, u32 *got); /* one soreceive (blocks up to a slice); 0 with *got > 0, GB_EAGAIN, GB_ECONNRESET on EOF; descriptors land in c->fds */
void vt_close(struct gpu_dev *g, struct vt_conn *c);                        /* close the socket, drop the file reference and any unconsumed descriptors; idempotent */
int  vt_handshake(struct gpu_dev *g, struct vt_conn *c);                    /* CREATE_RENDERER, PROTOCOL_VERSION(4) */
int  vt_get_capset(struct gpu_dev *g, struct vt_conn *c, u8 *buf, u32 max, u32 *len);   /* GET_CAPSET(4, 0): the bytes after the valid word; EPROTO when invalid or > max */
int  vt_get_capset_id(struct gpu_dev *g, struct vt_conn *c, u32 id, u8 *buf, u32 max, u32 *len); /* GB_ENOENT when unsupported; virgl only */
int  vt_get_timelines(struct gpu_dev *g, struct vt_conn *c, u32 *count);   /* GET_PARAM(MAX_TIMELINE_COUNT): 0 when the parameter is not valid */
int  vt_context_init(struct gpu_dev *g, struct vt_conn *c);                /* CONTEXT_INIT(4) */
int  vt_context_init_id(struct gpu_dev *g, struct vt_conn *c, u32 id);
int  vt_context_init_program(struct gpu_dev *g, struct vt_conn *c, u64 program);   /* CONTEXT_INIT(4, program) */
int  vt_sync_create(struct gpu_dev *g, struct vt_conn *c, u32 *id);
int  vt_sync_create_start(struct gpu_dev *g, struct vt_conn *c);
int  vt_sync_create_step(struct gpu_dev *g, struct vt_conn *c, u32 *id);
struct vt_seg_cursor { u32 seg, off; };
/* SUBMIT_CMD2: one batch, ring, `nseg` segments of guest memory holding `cmd_bytes` (a multiple of 4) of command bytes, optional sync point (sync_id != 0). */
int  vt_submit(struct gpu_dev *g, struct vt_conn *c, u32 ring, const struct dev_iovec *seg, u32 nseg, u32 cmd_bytes, u32 sync_id, u64 sync_value);
int  vt_submit_next(struct gpu_dev *g, struct vt_conn *c, u32 ring, const struct dev_iovec *seg, u32 nseg, struct vt_seg_cursor *cur, u32 cmd_bytes, u32 sync_id, u64 sync_value);
int  vt_server_gone(struct gpu_dev *g);    /* 1 = every server process that was ever connected has exited (their mappings went with them) or is the exiting donor (lkl_host_donor_exiting), 0 = alive or unknown */
int  vt_sync_wait_start(struct gpu_dev *g, struct vt_conn *c, u32 sync_id, u64 value);
int  vt_sync_wait_step(struct gpu_dev *g, struct vt_conn *c, int *fd);
int  vt_sync_read_start(struct gpu_dev *g, struct vt_conn *c, u32 sync_id);
int  vt_sync_read_step(struct gpu_dev *g, struct vt_conn *c, u64 *value);
int  vt_blob_start(struct gpu_dev *g, struct vt_conn *c, u32 flags, u64 size, u64 blob_id, u32 virgl_res_id);
struct vt_blob_reply {
    u32 res_id, peer_errno;
    int fd;                         /* kproc descriptor, or -1 for a refusal */
};
int  vt_blob_step(struct gpu_dev *g, struct vt_conn *c, struct vt_blob_reply *out);
u64 vt_fixed_next_check(struct gpu_dev *g, struct vt_conn *c);
int  vt_res_unref(struct gpu_dev *g, struct vt_conn *c, u32 res_id);
int  vt_ping(struct gpu_dev *g, struct vt_conn *c);
int  vt_probe_import(struct gpu_dev *g, struct vt_conn *c, int *supported);  /* GET_PARAM(RESOURCE_IMPORT); *supported = 1 only when the server says so AND the m_get2 import exists */
int  vt_probe_submit_status(struct gpu_dev *g, struct vt_conn *c); /* old-server EOF/timeout reconnects without querying 0x109 */
int  vt_probe_transfer_status(struct gpu_dev *g, struct vt_conn *c);
/* RESOURCE_IMPORT as a fixed transaction (the server answers only after the producer's submitted GPU work finished): sends `fd` (a descriptor of the kproc table; it stays ours) with the command, or
 * no descriptor for a guest-page blob (fd < 0: VT_IMPORT_GUEST_PAGES); the answer's status = the server's errno (0 = imported) (vt_fixed_step). */
int  vt_import_start(struct gpu_dev *g, struct vt_conn *c, u32 res_id, u64 size, int fd);
/* Guest memory (docs/PS5_GPU_GUEST_MEMORY.md); `runs` are wire runs (gpu_guest_runs).  A nonzero return means the connection broke; *status = the server's errno. */
int  vt_probe_guest_gpu(struct gpu_dev *g, struct vt_conn *c);              /* GET_PARAM(VT_PARAM_GUEST_GPU): 0 only for [1, 1], else GB_EPROTO (or the wire error) */
int  vt_set_limits(struct gpu_dev *g, struct vt_conn *c, u64 heap, u64 gl_vram, u32 *status);
/* One chunk of a runs request (runs [start, start + VT_RUNS_CHUNK) of n after the nhead head words): sent at once, its answer then awaited with vt_fixed_step (status = its errno; the final chunk answers
 * final_words words: RESOURCE_CREATE_BLOB_PAGES' resource id, and a ticket create's new tickets, in c->fixed.rx[3..]).  Returns the first run of the next chunk through *next (n after the final one). */
int  vt_runs_chunk_start(struct gpu_dev *g, struct vt_conn *c, u32 cmd, const u32 *head, u32 nhead, const struct vgpu_mem_entry *runs, u32 n, u32 start, u32 *next, u32 final_words);
/* SIZE_3D as a fixed transaction: its answer [errno, bytes lo, bytes hi, alignment] then in c->fixed.rx[2..5] (vt_fixed_step). */
int  vt_size_3d_start(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_res_create_3d *cmd);
/* The 11 words of RESOURCE_CREATE_GLOBAL from a 3D create. */
void vt_global_words(u32 *w, const struct vgpu_res_create_3d *cmd);
int  vt_pool_take(struct gpu_dev *g, struct vt_conn *c, u32 *index, u32 spare, u32 *status);
int  vt_pool_subscribe(struct gpu_dev *g, struct vt_conn *c, u32 *wanted);   /* sends POOL_SUBSCRIBE and reads the first answer */
int  vt_pool_read(struct gpu_dev *g, struct vt_conn *c, u32 *wanted);       /* the subscription is readable: every complete change message, *wanted = the newest (unchanged when none was complete) */
int  vt_guest_pages_release(struct gpu_dev *g, struct vt_conn *c, u32 *status, u64 *bytes);
int  vt_pages_proof(struct gpu_dev *g, struct vt_conn *c, u32 kind, u32 id, u64 nonce, u32 *status);   /* VT_RET_GUEST_BLOB, VT_RET_PAGES or VT_RET_LOST */
int  vt_context_closing(struct gpu_dev *g, struct vt_conn *c);
struct vt_virgl_layout {
    u32 status, bytes, row_bytes, rows, stride, layer_stride;
};
int vt_virgl_layout(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_xfer_3d *cmd, struct vt_virgl_layout *out);
int  vt_virgl_create(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_res_create_3d *cmd, u32 *status);
int  vt_virgl_attach(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 *status);
int  vt_virgl_backing(struct gpu_dev *g, struct vt_conn *c, u32 id, u64 bytes, u32 *status);
int  vt_virgl_xfer(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_xfer_3d *cmd, u32 srv_id, void *data, u32 bytes, int readback); /* own connection: worker or readback executor */
int  vt_probe_runs(struct gpu_dev *g, struct vt_conn *c, int *supported);   /* GET_PARAM(GUEST_RAM_RUNS): *supported = 1 only when the server says valid=1 value=1 */
int  vt_probe_scanout(struct gpu_dev *g, struct vt_conn *c, int *supported);    /* *supported = the GET_PARAM value (0 none, 1 = 3D, 2 = 3D + dumb) */                     /* GET_PARAM(VT_PARAM_SCANOUT) */
int  vt_scanout_export(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 *desc, u32 *ndesc, u32 *status);   /* *desc = VT_SCANOUT_DESC_MAX words, *ndesc = N; *status = the server's errno */
int  vt_scanout_blob_export(struct gpu_dev *g, struct vt_conn *c, const u32 req[10], u32 *desc, u32 *ndesc, u32 *status);
int  vt_scanout_dumb(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 w, u32 h, u32 stride, u32 fmt, const struct vgpu_mem_entry *runs, u32 n, u32 *desc, u32 *ndesc, u32 *status);
int  vt_scanout_release(struct gpu_dev *g, struct vt_conn *c, u64 handle, u32 *status);
int  vt_virgl_backing_runs(struct gpu_dev *g, struct vt_conn *c, u32 id, const struct vgpu_mem_entry *runs, u32 n, u32 *status);
int  vt_virgl_stage_push(struct gpu_dev *g, struct vt_conn *c, const struct gpu_res *r, u64 off, u32 bytes, u32 *status);
int  vt_virgl_stage_pull(struct gpu_dev *g, struct vt_conn *c, u32 id, u64 off, void *data, u32 bytes, u32 *status);
int  vt_virgl_stage_release(struct gpu_dev *g, struct vt_conn *c, u32 id, u64 off, u32 bytes, u32 *status);
int  vt_virgl_submit_status(struct gpu_dev *g, struct vt_conn *c, u32 *status);
int  vt_fixed_start(struct gpu_dev *g, struct vt_conn *c, u32 op, const u32 *arg);
int  vt_probe_retirement(struct gpu_dev *g, struct vt_conn *c);
struct gpu_retire_list;
int  vt_probe_retire_list(struct gpu_dev *g, struct vt_conn *c, int *ok);
int  vt_probe_retire_lost(struct gpu_dev *g, struct vt_conn *c, int *ok);
int  vt_probe_blob_tickets(struct gpu_dev *g, struct vt_conn *c, int *ok);
int  vt_probe_program(struct gpu_dev *g, struct vt_conn *c, int *ok);
int  vt_retire_list_start(struct gpu_dev *g, struct vt_conn *c, u32 kind, const struct gpu_retire_list *d);
int  vt_pages_list(struct gpu_dev *g, struct vt_conn *c, u32 kind, u32 frame, const u32 *ids, u32 n, u64 *done, u64 *refused);   /* the same as vt_pages_proof for up to VT_RETIRE_LIST_MAX ids */
int  vt_retire_start(struct gpu_dev *g, struct vt_conn *c, u32 kind, u32 id, u64 nonce, u64 deadline_ms);
int  vt_fixed_send_step(struct gpu_dev *g, struct vt_conn *c, int block);
int  vt_fixed_step(struct gpu_dev *g, struct vt_conn *c, int block, u32 *status);
void vt_fd_close(struct gpu_dev *g, int fd);                                /* kern_close on the worker thread */

/* ---- device state ------------------------------------------------------------------------------------------------------------------------------- */
#define GPU_QUEUE_NUM    1024u      /* a program that loads has up to 64 buffers on their way (tickets), 8 descriptors each with their attach and notify: that leaves half to the others */
#define GPU_CTX_TABLE    128u       /* LIVE + LOST contexts together; failed creates retain their ids until DESTROY */
#define GPU_RING_MAX     64u        /* ps5wl serves 64 timelines; a server's MAX_TIMELINE_COUNT is clamped to this */
#define GPU_RES_MAX      32768u     /* live resources (blobs + 2D): every VkDeviceMemory a Venus client makes is one blob (a D3D12 title through vkd3d-proton makes thousands) */
#define GPU_RES_HASH     65536u     /* buckets of the id -> resource index (a power of two > GPU_RES_MAX) */
#define GPU_CAPSET_ID    4u
#define GPU_VIRGL_CAPSET_MAX 4096u
#define GPU_VIRGL_PROBE_MS 800u  /* optional capset 1/2 probe: one total budget, below Linux's five-second wait */
#define GPU_VIRGL_XFER_MAX (64u << 20)
#define GPU_XFER_PIECE LKL_HOST_GPU_XFER_BYTES   /* a guest transfer goes through the device's one transfer buffer (lkl_host_gpu_xferbuf) in pieces of at most this */
#ifdef LKL_DEV_TEST
#define GPU_VIRGL_STAGE_CHUNK_MAX (8u << 20) /* native-only: exercise multi-chunk staging without changing VM wire */
#else
#define GPU_VIRGL_STAGE_CHUNK_MAX GPU_VIRGL_XFER_MAX /* current FreeBSD and gpud 0x106/0x107 limit: 64 MiB, exact bytes */
#endif
#define GPU_VIRGL_RESOURCE_MAX (1u << 30) /* one virgl allocation, like GPU_BLOB_MAX; independent of total backing */
#define GPU_VIRGL_HOST3D_BLOB_MAX (256u << 20) /* unchanged host3D import cap; independent of backing */
#define GPU_VIRGL_BACKING_MAX (4ull << 30) /* virtual staging VA and descriptor quota, never resident RAM */
#define GPU_VIRGL_BACKING_ENTRIES_MAX 1048576u /* <= 16 MiB of validated iov descriptors */
#define GPU_CAPSET_MAX   4096u
#define GPU_SUBMIT_MAX   (16u << 20)
#define GPU_BLOB_MAX     (1ull << 30)
#define GPU_RECV_SLICE_MS 5u        /* the receive slice of a vtest socket: the worker looks at the cursorq this often while a server reply is pending (gpu_wait_service); sends keep GPU_SLICE_MS */
#define GPU_SLICE_MS     100u       /* socket timeouts: the granularity at which a blocked transaction notices stop/DEAD */
#define GPU_IDLE_MS      10000u
#define GPU_PAGE         4096ull
#define GPU_EVQ          (LKL_GPU_MAX_CONTEXTS * (GPU_RING_MAX + 1u) + 64u)   /* at most one armed doorbell per ring and one socket watch per context */

/* Event cookies (kq udata): kind | ctx slot | ring | generation.  A cookie whose generation no longer matches is stale and ignored. */
#define GPU_CK_BELL  1u
#define GPU_CK_SOCK  2u
#define GPU_CK_WL    4u             /* the Wayland presenter's socket is readable / at EOF (dev_gpu_wl.c) */
#define GPU_CK_ANCHOR 5u
#define GPU_CK_POOL  6u             /* the pool subscription's connection is readable / at EOF */
#define GPU_CK_MEM   7u             /* the server-global guest-memory connection answered (an asynchronous SIZE_3D / POOL_GIVE) or hit EOF */
#define GPU_CK_STAGE 8u             /* a staged transfer's fence doorbell (gpu_vsub.stage): the server ran the transfer, the stream goes on */
#define GPU_CK_DISPLAY 3u           /* the presenter's display appeared / vanished (flags = connected, data = w | h << 32): lkl_dev_gpu_display, later the Wayland client */
#define GPU_CK_PUMP  0xffu          /* synthetic event: the pump's kqueue wait failed for good */
#define GPU_CK_MAKE(kind, ctx, ring, gen) (((u64)(gen) << 32) | ((u64)(kind) << 24) | ((u64)(ctx) << 8) | (u64)(ring))
#define GPU_CK_KIND(ck) ((u32)(((ck) >> 24) & 0xffu))
#define GPU_CK_CTX(ck)  ((u32)(((ck) >> 8) & 0xffffu))
#define GPU_CK_RING(ck) ((u32)((ck) & 0xffu))
#define GPU_CK_GEN(ck)  ((u32)((ck) >> 32))

struct gpu_evt {
    u64 cookie;
    lkl_s64 data;
    u32 flags;
#if LKL_PF
    u64 pf_observed;                /* sampled host time of kqueue observation */
#endif
#if LKL_TARGET_GPU_PIPE
    u64 bell_tsc;                   /* kqueue observed this renderer fence */
#endif
};

/* One virtio request being handled: from the inbox until its response is written (a fenced SUBMIT_3D lives in its ring until the doorbell). */
struct gpu_job {
    struct gpu_job *next;           /* inbox / free list / ring FIFO */
    u64 order;                      /* control queue order across deferred FIFOs */
    struct dev_vreq *req;
#if LKL_CORE_TEST
    u8 completed;                   /* host-test builds: dev_virtio_req_complete() was called for req */
#endif
    struct vgpu_hdr hdr;            /* the request header (zero when it was too short to read) */
    struct dev_iovec *iov;          /* the whole chain in order: req->buf when it fits, else a heap copy (heap != 0) */
    u8 *wr;                         /* wr[i] = descriptor i is device-writable */
    u32 niov, out_bytes, in_bytes;  /* descriptors; readable / writable bytes */
    int heap;
    u64 seq;                        /* fence sequence on its ring (pending fences) */
    u32 ring;
    u32 resp_type;                  /* the response a PENDING fence completes with (and its payload, at most 16 bytes) */
    u32 plen;
    u8 payload[16];
    u8 why, why_lost;               /* GW_* / GL_* of an error answer: written to the response header's padding[0] / padding[1] */
    /* scanout pipeline (dev_gpu_scanout.c) */
    int cursor;                     /* a cursorq request: no response, used length 0 */
    struct gpu_job *snext;          /* the flush pipeline FIFO (waiting / in flight) */
    struct gpu_job *tnext;          /* the timeline-0 completion order list */
    int tl0_ready;                  /* tl0 list: may complete once everything before it did */
    int tl0_in;                     /* a flush without ring info is already in the tl0 list (entered when it was parked behind its writers, before do_flush ran) */
    u64 ft_enq;                     /* TSC when the lease holder queued it (function timers, docs/PS5_FN_TIMERS.md) */
    u64 enq_ms;                     /* gpu_now_ms() when it was queued */
    u64 fence_ms;                   /* GP1: gpu_now_ms() when it was appended to its ring's fence FIFO (age of the oldest pending fence) */
#if LKL_GPU_FENCE_TRACE
    u64 rx_ns;                      /* LKL_GPU_FENCE_TRACE: gpu_now_ns() when the core received it (the fence latency histogram, receive -> answered) */
#endif
    int deferred;                   /* it waited in its context's dq for a pending SUBMIT_STATUS and is handled again: its chain and header are already read, it is not counted twice */
    struct gpu_job *ret_next, *ret_head, *ret_tail;
    struct gpu_res *ret_res;
    u64 ret_deadline;               /* never expires (~0): a proof waits while its connection lives; EOF / error / stop / DEAD end it */
    u64 ret_since, ret_logged;      /* gpu_now_ms() when queued / of the last progress line (one per 5 s) */
    u64 ret_lane_ms;                /* gpu_now_ms() of the first proof frame sent for it (0: none yet): retire stage timers, see retire_stat_done */
    u32 ret_sends, ret_pends;       /* proof frames sent / PENDING replies for it */
    u64 park_ms;                    /* gpu_now_ms() when it was first parked behind a retirement (0: never, or already accounted) */
    u32 park_kind;                  /* ret_kind of the retirement it first parked behind */
    u32 ret_kind, ret_slot, ret_gen, ret_ops;
    int ret_failed, ret_done;
    int ret_abandon;                /* RET_ABANDON_*: the proof cannot come (quarantined / lost context): answer the guest, keep the host object pinned */
    int ret_orphan;                 /* a pinned resource's own proof job: heap allocated, no guest request, never returned to the job pool */
    int ret_ask;                    /* GUEST_BLOB / PAGES / LOST is to be asked (retire_proofs_ask) */
    int ret_lost;                   /* a 3D resource whose creating connection is gone: LOST proves its pages */
    u32 ret_after;                  /* the RETIRE_LIST frame its own proof counts from, 0 = not wanted yet */
    int ret_dropped;                /* (with ret_guest) a texture's OWNER proof is done: only its pages are waited for (PAGES) */
    int ret_answered;               /* a detach's proof (VT_RET_REF) on a heap job of its own: the guest was answered at once */
    int ret_guest;                  /* (with ret_orphan) a guest-page resource's proof: its UNREF was answered at once, the proved id goes to LKL_PROOFS; no deadline */
    int ret_refused;                /* the server refused the guest-page proof for good: the pages stay in the record, the id never comes back */
    u64 ret_retry_at;               /* orphan: gpu_now_ms() of the next proof attempt */
#if LKL_PF
    u64 pf_id, pf_vq, pf_inbox_at, pf_wait_at, pf_wait_key, pf_frame;
    u64 pf_take_at, pf_metadata_window;
    u32 pf_wait;
    u8 pf_result, pf_answered;
#endif
#if LKL_TARGET_GPU_PIPE
    u64 pp_enq, pp_take, pp_park;   /* LKL_GPU_PIPE: gpu_now_ns() when the lease holder queued it / the worker took it / the flush was parked for the next frame */
    u64 pp_enq_tsc, pp_start, pp_done, pp_fence;
    u32 pp_fid;                     /* LKL_GPU_PIPE: the frame id a parked flush belongs to once its frame launched (0 = none) */
#endif
};

#if LKL_PF
static inline void gpu_pf_wait_end(struct gpu_job *j, u64 now)
{
    if (j->pf_wait == 0)
        return;
    if (now)
        lkl_pf_rec(GPU_JOB_WAIT, gpu_pf_tid(), gpu_pf_start(j->pf_wait_at, now), now,
                   j->pf_id, j->pf_wait, j->pf_wait_key);
    j->pf_wait = 0;
}

static inline void gpu_pf_wait_begin(struct gpu_job *j, u32 why, u64 key, u64 now)
{
    gpu_pf_wait_end(j, now);
    j->pf_wait = why;
    j->pf_wait_key = key;
    j->pf_wait_at = now;
    if (now)
        GPU_PF_REC(GPU_JOB_WAIT_BEGIN, now, j->pf_id, why, key);
}

static inline void gpu_pf_result(struct gpu_job *j, u32 resp, u64 now)
{
    gpu_pf_wait_end(j, now);
    if (!j->pf_result && now)
        GPU_PF_REC(GPU_JOB_RESULT, now, j->pf_id, resp, j->seq);
    j->pf_result = 1;
}
#endif

#define GPU_PF_WAIT(j, why, key) GPU_PF_DO(gpu_pf_wait_begin((j), (why), (key), gpu_pf_stamp()))
#define GPU_PF_UNWAIT(j) GPU_PF_DO(gpu_pf_wait_end((j), gpu_pf_stamp()))
#define GPU_PF_RESULT(j, resp) GPU_PF_DO(if (!(j)->pf_result || (j)->pf_wait) \
    gpu_pf_result((j), (resp), gpu_pf_stamp()))

struct gpu_ring {
    u32 sync_id;                    /* vtest sync object of this ring, 0 = not created yet */
    u64 seq_sub;                    /* newest sequence handed to the server on this ring */
    struct gpu_job *head, *tail;    /* pending fences, ascending seq */
    int bell_fd;                    /* the doorbell of the outstanding SYNC_WAIT, -1 = none */
    u64 bell_seq;                   /* the value that wait asks for */
#if LKL_PF
    u64 pf_observed, pf_wait_at, pf_rewait_at;
#endif
    u32 bell_gen;                   /* generation of the armed doorbell (cookie) */
};

/* The default of the asynchronous SUBMIT_STATUS (docs/PS5_GPU_ASYNC_STATUS.md): a virgl submit sends its stream and the ordered 0x109 query and returns to the worker's loop; the reply's readable event completes it.
 * 0 = the legacy behaviour (the worker blocks in the reply: every other context's jobs wait for the server to finish the stream).  A variable so the host tests can run both. */
#ifndef LKL_GPU_ZC_PRESENT
#define LKL_GPU_ZC_PRESENT LKL_TARGET_GPU_ZC_PRESENT
#endif
#ifdef LKL_DEV_TEST
extern u32 gpu_test_img_refuse;                  /* host tests: the test presenter refuses the next image imports */
#endif
/* Every io_errors increment names its source (bounded ring lines, PS5 trace builds): "ps5: gpu io_error #n at file:line" so a counter without a ctx_lost can be attributed (g43 io_err=4). */
#if LKL_TARGET_GPU_CTX_TRACE
void gpu_io_err_note(struct gpu_dev *g, const char *file, unsigned line);
#define GPU_IO_ERR(g) do { __atomic_add_fetch(&gpu_st.io_errors, 1, __ATOMIC_RELAXED); gpu_io_err_note((g), __FILE__, __LINE__); } while (0)
#else
#define GPU_IO_ERR(g) GST_ADD(g, io_errors, 1)
#endif
extern u32 gpu_zc_cache_max;
extern u32 gpu_sync_read;                        /* 1 (default): a doorbell is followed by one SYNC_READ that completes every fence the sync already covers; 0: the wait goes on one fence at a time (bell_seq only) */
u32 gpu_wl_scale_abs(u32 fixed, u32 extent);   /* pointer position (24.8) -> guest tablet absolute 0..32767, rounded up (dev_gpu_wl.c) */                      /* 1..GPU_ZC_CACHE: how many scanout images stay alive across rebinds (1 = the old drop-on-rebind behaviour) */
extern u32 gpu_virgl_gate_ms;                    /* BOOT gate wait for a zero-copy server (GPU_VIRGL_GATE_MS; a variable so the host test can shorten it) */
extern u32 gpu_zc_present;                       /* 1: a virgl scanout resource is presented as the server's GPU image (SCANOUT_EXPORT), never read back */
#ifndef LKL_GPU_STAGING
#define LKL_GPU_STAGING LKL_TARGET_GPU_STAGING
#endif
extern u32 gpu_staging;                          /* 0: a virgl resource's backing is only ever used in place (ATTACH_RUNS); no staging fallback, a server without ATTACH_RUNS is refused */
#ifndef LKL_GPU_ASYNC_STATUS
#define LKL_GPU_ASYNC_STATUS LKL_TARGET_GPU_ASYNC_STATUS
#endif
extern u32 gpu_async_status;
/* docs/PS5_GPU_LANES.md: variables so the host tests can run both. */
#ifndef LKL_GPU_COALESCE
#define LKL_GPU_COALESCE LKL_TARGET_GPU_COALESCE
#endif
extern u32 gpu_coalesce_max;                     /* streams per coalesced virgl submit (docs/PS5_GPU_COALESCE.md); <= GPU_COALESCE_CAP; 0 / 1 = off */
#define GPU_COALESCE_CAP 8u
#ifndef LKL_GPU_SETTLE_TARGETED
#define LKL_GPU_SETTLE_TARGETED LKL_TARGET_GPU_SETTLE_TARGETED
#endif
#ifndef LKL_GPU_CURSOR_LANE
#define LKL_GPU_CURSOR_LANE LKL_TARGET_GPU_CURSOR_LANE
#endif
extern u32 gpu_settle_targeted;                  /* 1: the lifetime-ending jobs settle only the streams that can read what they end */
extern u32 gpu_cursor_lane;                      /* 1: cursorq requests are served before the queued control jobs (bounded) */
#define GPU_LANE_SCAN 64u                        /* how deep inbox_pop looks for a cursor request */
#define GPU_LANE_MAX_SKIP 16u                    /* cursor requests served in a row before the head job goes */

/* VIRTIO_GPU_F_EDID (docs/PS5_GPU_EDID.md): with a scanout configured the device offers the feature and answers GET_EDID with a generated EDID of the scanout's current mode.  0 = the legacy device (no feature, GET_EDID is
 * ERR_UNSPEC).  A variable so the host tests can run both. */
#ifndef LKL_GPU_EDID
#define LKL_GPU_EDID LKL_TARGET_GPU_EDID
#endif
extern u32 gpu_edid_enable;

/* A virgl SUBMIT_3D in progress (one per context: the context's later jobs wait in `dq`): the split stream's cursor state plus everything the submit's tail needs, so the stream can stop at a pending status and
 * go on (or finish) when the reply arrives. */
enum { VSR_NONE = 0, VSR_AFTER_FINAL = 2, VSR_HOLD = 3, VSR_AFTER_SKIP = 4, VSR_AFTER_STAGE = 5 };
/* A staged transfer (LKL_GPU_STAGING) waits for the renderer to run it without holding the worker: the SYNC_WAIT reply, then its doorbell, then the release / pull. */
enum { VS_STAGE_NONE = 0, VS_STAGE_REPLY = 1, VS_STAGE_BELL = 2, VS_STAGE_FIRED = 3 };
struct gpu_vsub {
    struct gpu_job *job;            /* the guest's SUBMIT_3D while it is in progress (NULL = idle) */
    struct gpu_job *more[7];        /* the queued SUBMIT_3D jobs of the same context that went out in the SAME SUBMIT_CMD2 behind `job`, in arrival order (GPU_COALESCE_CAP - 1) */
    u32 nmore;                      /* how many of more[] */
    u32 nfence;                     /* how many of the jobs (job + more[]) carry a fence: the wire sync value is the context's seq_sub + nfence, job k gets seq_sub + k */
    struct dev_iovec *seg;          /* the stream's descriptors: seg_small or a heap array (heap) */
    struct dev_iovec seg_small[18]; /* DEV_VIRTIO_REQ_MAX_BUFS */
    u32 nseg;
    int heap;
    u32 cmd_bytes, ring, fenced, sync_id;
    u64 sync_value, seq;
    struct vt_seg_cursor parse, sent;
    u32 pos, sent_bytes;
    u32 resume;                     /* VSR_*: where the stream goes on after the pending status */
    u32 hold_res;                   /* the stream is held: a transfer at `pos` needs CPU backing of this resource first (LKL_EVENT_BACKING), 0 = not held */
    u64 hold_until;                 /* gpu_now_ms() after which the held transfer is left out: a stream never waits for ever */
    u64 hold_end;                   /* the same for all holds of this submit (GPU_BACKING_HOLD_MS from the first one), 0 = none yet */
    u32 hold_over;                  /* hold_end has passed: the submit's other transfers without backing are left out at once */
    u32 hold_skip;                  /* the next transfer (the held one) is left out: no backing will come (BACKING_NONE, its UNREF, the hold's time limit) */
    u32 left_out;                   /* bit k: a transfer of the submit's k-th job was left out: that job is answered OUT_OF_MEMORY, not OK */
    u32 skip_bytes;                 /* VSR_AFTER_SKIP: the left-out transfer's bytes, stepped over once the bytes before it went out */
    u32 stage;                      /* VS_STAGE_*: where the staged transfer's fence wait is (not NONE = the context is busy; counted in gpu_dev.vs_staged) */
    u32 stage_gen, stage_res, stage_dir;    /* the doorbell's cookie generation; the transfer's resource (the guest side) and direction */
    int stage_fd;                   /* VS_STAGE_BELL: the doorbell descriptor */
    struct vgpu_xfer_3d stage_x;    /* VSR_AFTER_STAGE: what the release / pull covers */
    struct vt_virgl_layout stage_l;
    u8 why;                         /* GW_*: the reason a failed submit reports when it is not the generic GW_SUBMIT_FAILED (0 = generic) */
#if LKL_TARGET_GPU_PIPE
    u64 pp_sent;                    /* LKL_GPU_PIPE: gpu_now_ns() when the stream's last send went out and its status became pending (0 = none) */
#endif
    u64 started_ms;
};

/* One bounded retirement exchange on a context or the anchor. A PENDING
 * reply retains the logical owner but releases the stream between retries. */
struct gpu_retire_lane {
    struct gpu_job *job;
    u32 pending_replies;
    u64 nonce, retry;
    u32 kind, id;
};

/* The proofs a connection is asked for together (RETIRE_LIST), each independent of the others: a context's REFs, the anchor's OWNERs.  An entry counts in its job's ret_ops until it is answered. */
struct gpu_retire_list {
    u32 n;                          /* entries in use */
    u32 sent;                       /* the first `sent` are in the frame in flight; 0 = none is */
    u32 polled;                     /* the first `polled` were pending in the last answer; the rest have not been asked for yet */
    u32 frame, number;              /* the newest frame's and entry's number */
    u32 pending_replies;            /* answers in a row that proved nothing */
    u64 retry;                      /* gpu_now_ms() of the next poll when no new entry waits */
    struct {
        struct gpu_job *job;
        u32 id, number, after;
    } e[VT_RETIRE_LIST_MAX];
};

enum { GC_FREE = 0, GC_LIVE = 1, GC_LOST = 2, GC_CREATING = 3 };
struct gpu_ctx {
    u32 state, id, gen;             /* generation of this context slot */
    u32 capset_id;                  /* 1/2 = virgl, 4 = Venus */
    struct vt_conn c;
    u32 max_rings;
    struct gpu_ring *rings;
    int can_import;
    u32 renderer_status_failures;   /* consecutive nonzero 0x109 replies; reset by a good submit */
    u32 renderer_declines;          /* nonzero 0x109 replies of GB_EOPNOTSUPP: the renderer declined an import it cannot serve; they never count toward the quarantine */
    u32 renderer_error_replies;     /* rate-limit quarantine logs, not the guest error replies */
    int renderer_error;             /* vrend's sticky in_error: no more streams until CTX_DESTROY */
    int watch_armed;                 /* zero, LKL_KQ_ADD_READ_ONESHOT, or LKL_KQ_ADD_WRITE_ONESHOT */
    u32 watch_gen;
    struct gpu_retire_lane retire;
    struct gpu_retire_list *rlist;     /* made with the first detach, goes with the connection */
    struct gpu_vsub vs;             /* the virgl SUBMIT_3D whose status is pending (vs.job != NULL), see above */
    u32 pending_wait_ring;          /* ring + 1 while SYNC_WAIT's doorbell descriptor is pending */
    struct {
        struct gpu_job *job;
        struct gpu_res *res;        /* reserved, not visible in the resource hash until a complete reply */
        u32 report;
        /* RESOURCE_CREATE_BLOB_PAGES (a guest-page blob, runs != NULL): the chunked request in flight, one chunk answered at a time, the context parked meanwhile */
        struct vgpu_mem_entry *ents, *runs;
        u32 nents, nruns, next;     /* next = the first run of the chunk whose answer is awaited */
        u64 gbytes;
        u32 head[7];                /* the request's head words (type, flags, size, blob id, and with nhead 7 the ticket) */
        u32 nhead;
    } blob;
    u32 tickets;                    /* blobs the guest may still make without waiting for the answer: each has a slot of g->res (res_promised) */
    u32 *unref_ids;                 /* server ids of its guest-page blobs the guest unreffed while this connection owed a reply: their RESOURCE_UNREF goes out once it is free (ctx_unref_flush; 0 = CONTEXT_CLOSING) */
    u32 nunref, unref_cap;
    struct gpu_job *attach_job;      /* outstanding RESOURCE_ATTACH_GLOBAL reply */
    u32 attach_id, attach_vseq;
    u32 attach_import;              /* the pending attach is a RESOURCE_IMPORT of this server id (0 = RESOURCE_ATTACH_GLOBAL) */
    struct gpu_job *dq_head, *dq_tail;  /* jobs of this context that arrived while its status was pending, in arrival order (and, behind them, the jobs of contexts that SHARE a resource with it: see `share`) */
    u64 share[GPU_CTX_TABLE / 64u];     /* the context slots that have imported a resource this context has imported too (symmetric, kept until either context is released): a job of one of them must not run before this context's pending stream executed */
    u64 rewait_rings;               /* rings whose next SYNC_WAIT was due while the status was pending (their doorbell fired) */
#if LKL_TARGET_GPU_CTX_TRACE
    u32 trace_stream_invalid;
#endif
    u8 dq_rest;                     /* a Venus context's queue still holds what comes behind the blob create that is about to run (ctx_replay) */
    u8 renders;                     /* it sent a command stream: its attaches of dumb resources get the renderer texture at once */
    u8 wants2d;                     /* before that: dumb resources are attached whose texture is not made yet (gpu_res.wants) */
    u8 lose_later;                  /* GL_* + 1: a loss that arrived while another thread held the connection; applied once it let go */
    u8 lost_why;                    /* GL_*: why the context is not LIVE (GC_LOST), or GL_DESTROYED while it is being destroyed */
    u8 ending;                      /* CTX_DESTROY was answered, fences are still pending: no command finds it any more (ctx_find), ctx_endings frees it */
    u32 lost_line;                  /* the ctx_lose() call site that took it (with lost_func): the cause the GL_* class does not tell */
    const char *lost_func;
    u32 refused;                    /* SUBMIT_3D refused because the context is not live */
    unsigned gap_epoch, gap_submits; /* gpu_frame_gap.h: SUBMIT_3Ds since the last presented frame */
    unsigned anim_frames, late_frames; /* animating and late frames it submitted in, since the last frame-late line */
};
enum { GR_FREE = 0, GR_CREATED = 1, GR_MAPPED = 2 };
enum { GRK_BLOB = 0, GRK_2D = 1, GRK_3D = 2 };
struct gpu_res {
    u32 state;
    u32 kind;
    u32 fmt, w, h;
    u32 depth, array_size, target, last_level;
    u32 nents;
    struct vgpu_mem_entry *ents;
    u64 backing_bytes;
    u32 inplace;                    /* the server's backing is the guest pages themselves (ATTACH_RUNS): no staging copies */
    u32 backing_refused;            /* the guest's last ATTACH_BACKING was refused: a transfer of it fails (no BACKING hold: the guest has its answer) */
    u32 backing_busy;               /* its ATTACH_BACKING is at the server: transfers of it wait for the answer */
    u64 backing_late;               /* order of the last submit whose hold for this backing ran out of time (GPU_BACKING_LATE_MS), 0 = none */
    u32 id, srv_id, flags;
    u32 hnext;
    u32 ctx_slot, ctx_gen;          /* 3D owner or 2D host-mirror generation on the device anchor */
    u32 vseq;                       /* serial of this resource's creation at the server (the transfer-layout cache is keyed by it: an id reused after UNREF never meets the old entry) */
    u32 attached;
    struct gpu_job *retiring;       /* keeps the hash entry and backing reserved until the positive proof */
    u32 orphan;                     /* the guest was answered before the proof: the id stays reserved (no new resource may take it) but no guest command can find this entry */
    u32 alias_gen;                  /* generation of the anchor with a possibly referenced scanout alias */
    u64 alias_bytes;                /* 2D: guest bytes the server maps for its scanout window (in the guest-page record while nonzero; proved gone by the DUMB proof) */
    u64 imports[GPU_CTX_TABLE / 64u]; /* one bit per context slot, including LOST ids; tests assert the table is a multiple of 64 */
    u64 wants[GPU_CTX_TABLE / 64u]; /* 2D: context slots that attached it before they sent a command stream */
    u32 mirror_stale;               /* 2D: the guest changed the pages while no context had the renderer texture attached */
    int virgl_blob, owner_closed;  /* HOST3D blob in the VirGL namespace; a CLOSE proof may drop the original owner */
    u64 size, offset, win_id;
    int fd;                         /* the blob's shared-memory descriptor, or -1 for a guest-page blob (gents != NULL) */
    /* Guest-page storage (CREATE_3D_STORAGE, a Venus blob with entries): the guest's validated entries, in the GPU record (gpu_guest_record) until the server proved it unmapped them; NULL = none. */
    struct vgpu_mem_entry *gents;
    u32 ngents;
    u64 gbytes;
};

/* ---- scanout (dev_gpu_scanout.c; plan 3.20) ----------------------------------------------------------------------------------------------------------- */
#define GPU_SC_NBUF       3u
#define GPU_ZC_CACHE      32u      /* maximum distinct scanout images retained; active rotation grows from eight */
#define GPU_SC_MAX_PIXELS (3840ull * 2160ull)
#define GPU_SC_CURSOR_DIM 64u
#define GPU_BACKING_MAX   (GPU_VIRGL_RESOURCE_MAX / 4096u) /* descriptors of one max-sized, 4 KiB-fragmented resource */

struct gpu_scanout;
/* A presenter shows frames of the scanout.  Every call runs on the lkl-gpu worker.  The presenter owns the buffers (the core copies pixels into them) and tells the core
 * asynchronously, by calling the gpu_sc_* functions below on the worker, when a frame was shown (the frame callback) and when a buffer is free again. */
struct gpu_pres_ops {
    int  (*resize)(struct gpu_scanout *sc, u32 w, u32 h);                     /* (re)create the buffers: 0 or a FreeBSD errno; all earlier buffers are gone */
    u8  *(*buf)(struct gpu_scanout *sc, u32 idx);                             /* buffer idx, w * 4 bytes per row */
    int  (*present)(struct gpu_scanout *sc, u32 idx, const struct vgpu_rect *damage);   /* commit buffer idx; 0 or a FreeBSD errno (the frame is dropped) */
    void (*cursor)(struct gpu_scanout *sc, const u32 *argb, u32 hot_x, u32 hot_y, int visible);   /* the pointer image (64 x 64 ARGB) or hidden */
    void (*cursor_move)(struct gpu_scanout *sc, int x, int y);              /* NULL when the presenter has no use for it (a real pointer follows the compositor's) */
    u64  (*deadline_ms)(struct gpu_scanout *sc);                              /* absolute uptime ms the worker must call tick() at, 0 = none */
    void (*tick)(struct gpu_scanout *sc, u64 now_ms);
    void (*close)(struct gpu_scanout *sc);
    /* zero-copy route (gpu_zc_present; NULL = this presenter cannot show a server image: the scanout bind then fails, there is no readback fallback) */
    int  (*img_import)(struct gpu_scanout *sc, u64 handle, const u32 *desc, u32 n, u32 w, u32 h);   /* register the exported image (desc = the server's opaque words); 0 or a FreeBSD errno */
    int  (*img_ready)(struct gpu_scanout *sc, u64 handle, u32 seq, const struct vgpu_rect *damage); /* the image holds the final frame `seq`: show it; the presenter answers gpu_sc_img_done(handle, seq) when the flip completed */
    void (*img_release)(struct gpu_scanout *sc, u64 handle);                  /* forget the image (the core has released it at the server) */
    int img_only; /* this presenter has no SHM scanout buffers or upload route */
};

/* What a scanout image shows of a resource: the rectangle, and for a blob the guest's plane layout. */
struct gpu_sc_view { u32 src_w, src_h, stride, off, fmt; struct vgpu_rect r; };

struct gpu_scanout {
    struct gpu_dev *g;
    u32 cfg_w, cfg_h, pace_ms;      /* the advertised mode (num_scanouts == 1 iff cfg_w != 0) and the test presenter's frame interval */
    u32 cfg_mhz;                    /* the display's refresh rate in mHz as the presenter reports it, 0 = unknown (60 Hz) */
    u32 crc_on;                     /* LKL_GPU_F_SCANOUT_CRC: crc the presented frames */
    int connected;                  /* DISPLAY_INFO enabled */
    char monitor[32];               /* the real display's EDID identity "PPP:XXXX:name" (dev_gpu_edid.inc), "" = unknown; set by the presenter before it connects */
    u32 bound;                      /* resource id bound by SET_SCANOUT, 0 = none */
    struct vgpu_rect r;             /* its rect inside the resource */
    u32 w, h;                       /* the buffers' size (== r.w, r.h while bound) */
    u32 last_src;                   /* the newest frame's source (a change forces full damage) */
    int src_blob;                   /* bound Venus blob: exported SHM image only; never CPU-mapped */
    u32 src_w, src_h;               /* framebuffer dimensions */
    u32 blob_stride, blob_off, blob_fmt; /* validated plane 0 layout */
    u8 *virgl_tmp;                  /* reusable damaged-rectangle readback buffer */
    u8 *upload_tmp;                 /* mirror upload rows (under gpu_xfer_lock: a send may give the device away) */
    u32 upload_tmp_bytes;
    u32 virgl_tmp_bytes;
    int zc;                         /* the bound resource is presented as the server's image (zero-copy route) */
    u64 img_handle;                 /* the CURRENT scanout image's handle (0 = none): a mirror of zc_ent[img_cur] */
    u32 img_res, img_seq, img_n;
#if LKL_PF
    u64 pf_next_frame, pf_frame, pf_rb_frame, pf_gate_job;
    u64 pf_gate_at[5];
    u32 pf_gates, pf_gate_resource;
#endif
    int img_cur;                    /* index into zc_ent of the bound resource's image, -1 none */
    /* Exported/imported scanout images stay alive across SET_SCANOUT rebinds. The
     * cache grows with distinct images in the guest's rotation, at least eight;
     * UNREF/DETACH, anchor loss and LRU eviction release stale entries. */
    struct gpu_zc_ent { u32 res, w, h, n, stamp; int used, imported; u64 handle; u32 desc[VT_SCANOUT_DESC_MAX];
        u32 ctx_slot, ctx_gen, blob_stride, blob_off, blob_fmt, src_w, src_h;
        struct vgpu_rect crop;
    } zc_ent[GPU_ZC_CACHE];
    struct {                        /* an image exported ahead of its bind (sc_export_ahead) */
        u32 res, n;
        int err;
        u8 valid;
        u32 desc[VT_SCANOUT_DESC_MAX];
    } ahead;
    u32 zc_limit;                   /* adaptive cache occupancy target, initially eight */
    u32 zc_clock;
    const struct gpu_pres_ops *pres;
    void *pres_ctx;
    int pres_up;                    /* buffers exist for w x h */
    u8 busy[GPU_SC_NBUF];           /* committed and not released */
    u8 rel_early[GPU_SC_NBUF];      /* wl_buffer.release of the frame IN FLIGHT arrived before its frame callback (a compositor that consumes the buffer at commit): applied when the frame completes */
    u8 owed_full[GPU_SC_NBUF];      /* the buffer's content is unknown/older than anything: copy everything */
    struct vgpu_rect owed[GPU_SC_NBUF];     /* damage of frames this buffer missed (bounding box; w == 0 && h == 0: none) */
    int shown;                      /* buffer the compositor shows now, -1 none */
    struct gpu_job *infl_head, *infl_tail;  /* flushes committed, waiting for their frame callback */
    int infl_idx;
    struct gpu_job *wait_head, *wait_tail;  /* flushes merged into the next frame */
    struct gpu_frame_gap gap;       /* pauses between presented frames (gpu_frame_gap.h) */
    struct vgpu_rect wait_dmg;
    u64 wait_writer_seq[GPU_CTX_TABLE]; /* ring-0 fence submitted BEFORE each merged flush, never later work */
    u32 wait_writer_gen[GPU_CTX_TABLE]; /* a reused context slot cannot hold or release an old frame */
    int wait_writers;
    int guest_fallback;             /* one merged 2D flush: writer died before its fence */
    /* Exactly one detached readback.  Only rb_state and rb_kick cross threads:
     * worker publishes the snapshot with release, executor finishes with
     * release, worker consumes with acquire.  No presenter/resource pointers
     * or guest jobs are touched by the executor. */
    lkl_thread_t rb_thread;
    int rb_thread_up;
    u32 rb_kick, rb_state, rb_stop;
    struct vt_conn rb_conn;         /* worker sets up and closes; executor uses while rb_state == 1 */
    int rb_keep;                    /* rb_conn is the live readback connection + virgl context, kept across frames (worker only) */
    int rb_connect;                 /* the readback thread makes the connection for this frame */
    u32 rb_keep_gen;                /* the anchor generation it was made under */
    int rb_close_after;             /* retire requested while a frame was in flight: sc_readback_done closes the connection after its GET + UNREF (worker only) */
    struct vgpu_xfer_3d rb_cmd;
    u8 *rb_pixels;                  /* private staging, never a presenter/guest allocation */
    u32 rb_capacity, rb_res, rb_gen, rb_fmt, rb_epoch, rb_frame_epoch;
    u32 rb_width;
    int rb_flip, rb_kind, rb_error;
#if LKL_TARGET_GPU_CTX_TRACE
    u64 rb_started_ms;
#endif
    struct vgpu_rect rb_copy, rb_damage;
    struct gpu_job *rb_head, *rb_tail; /* frozen flush batch: later flushes must not join the already-snapshotted image */
    int rb_idx;
    struct gpu_job *tl0_head, *tl0_tail;    /* fenced commands without ring info complete in order (the driver signals every smaller fence of the timeline) */
    int headless;                   /* the headless presenter (lkl_dev_gpu_display works only there) */
    u32 reject_log_count;          /* first 32 consecutive SET_SCANOUT refusals; reset on successful modeset */
    u32 boot_fences_logged;        /* bounded boot diagnostics even before PF sampling starts */
    int started;                    /* sc_start ran (the worker finished its open): presenter timers run only then */
    /* test presenter */
    struct { u8 *buf[GPU_SC_NBUF]; u64 due_ms; int pending; u32 size; u64 img[GPU_ZC_CACHE]; u32 img_seq[GPU_ZC_CACHE], img_pending[GPU_ZC_CACHE]; u64 img_due[GPU_ZC_CACHE]; u32 img_imports, img_releases; } tp;   /* img*: the zero-copy route of the test presenter */
};

/* Scanout-kind diagnostics are compiled out unless the context trace target
 * flag is set.  Only the worker touches the bounded window counters. */
#define GPU_SC_KIND_NONE 0u
#define GPU_SC_KIND_2D   1u
#define GPU_SC_KIND_BLOB 2u
#define GPU_SC_KIND_3D   3u
#define GPU_SC_KIND_REJECTED 4u
#define GPU_SC_BIND_OK 0u
#define GPU_SC_BIND_SCANOUT 1u
#define GPU_SC_BIND_RESOURCE 2u
#define GPU_SC_BIND_FORMAT 3u
#define GPU_SC_BIND_RECT 4u
#define GPU_SC_BIND_MEMORY 5u
#define GPU_SC_BIND_IO 6u

/* Per-frame stages (a guest flush fence is the sequence id: the guest's commit -> this core -> presenter -> compositor -> flip -> guest event). */
enum { GFT_RECV = 1, GFT_PRESENT = 2, GFT_DONE = 3, GFT_ANSWER = 4, GFT_FIN = 5, GFT_NSTAGE = 6 };
#define GFT_SLOTS 64u
#define GFT_STALL_NS 100000000ull
struct gpu_ftrack {
    u64 fence;                      /* 0 = free; stored last (release) */
    u64 seen_recv;                  /* the watchdog's own: the frame (its t_ns[GFT_RECV]) that `reported` is about */
    u32 img_seq;                    /* the presenter's present(seq) this frame rode on (the compositor's COMP_ZC_RECV a=seq) */
    u32 stage;
    u32 reported;                   /* the watchdog's own: stage bits it already reported, GFT_FIN once the guest is done with the frame */
    u32 used_idx;                   /* ctrlq used index right after the answer */
    u64 t_ns[GFT_NSTAGE];           /* lkl_mw_now() on entry to each stage */
};

/* What a stall report says about the device: copied while no thread has it (dev_gpu.c gft_state), printed after. */
struct gpu_wl_stall {
    u32 up;                         /* 0 = the presenter is not the Wayland one */
    u32 state, rxlen, id_zc_mgr, n;
    int fd;
    u64 since_ms;
    struct { u64 handle, sent_ns, deadline; u32 seq, id, tries; } p[GPU_ZC_CACHE];     /* the presents without an answer */
};
struct gpu_stall_state {
    int connected, pending_flush, writers, infl_idx;
    u32 bound;
    u64 tl0_fence;
    struct gpu_wl_stall wl;
};

/* ---- blocking waits (dev_gpu.c "the device and its threads") ------------------------------------------------------------------------------------------- */
#define GPU_SPARES (LKL_GPU_MAX_CONTEXTS + 4u)  /* threads that can sit in a wait while another one serves the device: one per connection (contexts, anchor, mem), made as needed */

/* A region of a job whose server calls may wait (on the waiting thread's stack).  At the first call that would block, the thread gives the device to another one; the jobs that would touch what the
 * region holds wait in hq_head until it ends. */
struct gpu_hold {
    struct gpu_hold *next;
    struct vt_conn *vc;             /* the connection whose calls may wait; NULL = a nested region (does nothing) */
    struct gpu_ctx *c;              /* a context region, NULL = a region of the anchor */
    u32 ctx_id, rid;                /* the job's context and resource (0 = none) */
    u8 anchor, sc, yielded;         /* uses the anchor / works on the scanout / this thread gave the device away */
    u8 mem, limits;                 /* uses mem_conn / changes the limits and capsets */
};

struct gpu_dev {
    struct dev_vdev dev;            /* first member: dev_virtio's release frees the container */
    u8 config[48] __attribute__((aligned(8)));   /* virtio_gpu_config (16), private ABI v1 at 16, phase sequence at 20, vblank ns at 24, lkl_pool_chunks_wanted at 32, lkl_backing_wanted_res at 36, lkl_display_period_ns at 40 */
    struct lkl_gpu_cfg cfg;         /* validated copy: max_contexts, region_bytes and io_timeout_ms filled in */
    void *lock;                     /* lkl_host_hlock: inbox, free list, event queue and the flags below; every section is a few instructions */
    u32 kick, done;                 /* bumped (then lkl_host_wake) for every change the worker must look at / when the open request finished */
    struct gpu_ftrack ft[GFT_SLOTS];    /* per-frame tracking records, slot = fence id % GFT_SLOTS */
    struct gpu_stall_state stall;   /* the stall watchdog's own */
    u64 hb_ns;                      /* lkl_mw_now() at the top of every worker pass: how long ago the worker last ran */
    u32 worker_wait;                /* 1 while the worker sits in its timed wait on the kick word (host_wait), 0 while it runs */
    int open_req;                   /* 0 none, 1 requested, 2 running, 3 done (BOOT waits for it) */
    int open_err;
    int stopping;
    void *dir_fp;                   /* fget() of cfg.dirfd taken at add, dropped by the worker after finstall */
    int dir_fd;                     /* the same directory in the kproc table, -1 = none */
    void *wl_dir_fp;                /* the same for cfg.wl_dirfd (the outer compositor's socket directory), only with cfg.wl_name */
    int wl_dir_fd;
    lkl_thread_t worker, bell;
    void *worker_td;                /* the lkl-gpu worker's kernel thread (set by the worker itself, NULL outside its run): gpu_wait_service runs only there */
    int in_service;                 /* worker only: gpu_wait_service is running (no re-entry) */
    int worker_up, bell_up;
    int kq;                         /* kqueue descriptor in the kproc table, -1 = none */
    u32 bell_stop;                  /* set before the pump is woken for good */
    u32 kq_broken;                  /* the pump died: no doorbell can be delivered, new contexts are refused */
    u32 evq_dropped;                /* events that did not fit the queue (cannot happen by construction) */
    u32 cookie_seq;                 /* worker-only: generation source of the cookies */
    struct gpu_job *in_head, *in_tail, *free_jobs, *jobs;
    u32 hold;                       /* LKL_GPU_*: lkl_dev_gpu_hold (under lock; the worker reads it without) */
    struct gpu_job *held_head, *held_tail;  /* the requests that came during a hold, in their order */
    u32 njobs, nheld;               /* requests that are not answered yet / those of them in the held list */
    u64 parked_at;                  /* gpu_now_ms() when the worker was told to stand still */
    u64 parked_ms;                  /* it stood still this long: its deadlines are later by that (parked_shift) */
    u64 next_order;                 /* assigned under lock at enqueue */
#if LKL_PF
    u32 pf_inbox_depth;             /* g->lock */
    u64 pf_worker_job;              /* only the GPU worker reads or writes this */
#endif
    u32 lane_skips;                 /* worker only: cursor requests served in a row before the head job (GPU_LANE_MAX_SKIP) */
    u32 vs_pending;                 /* contexts with pending VirGL replies (worker deadline scan and idle cap) */
    u32 vs_held;                    /* contexts whose stream is held for CPU backing (gpu_vsub.hold_res) */
    u64 hold_late_order;            /* the newest job when a submit last ran out of time for its backings: the jobs up to it may have waited behind that one */
    u32 vs_staged;                  /* contexts whose stream waits for a staged transfer to run (gpu_vsub.stage) */
    u64 vs_deadline_ms;              /* earliest pending fixed transaction deadline; removal can leave an earlier wake */
    int no_write_watch;              /* old loader/adapter rejected the additive write-watch opcode */
    struct gpu_job *retire_head;
    struct gpu_job **retire_tail;
    struct gpu_job *anchor_head, *anchor_tail;  /* jobs waiting for the in-flight fixed anchor wire slot */
    u64 retire_due, retire_nonce;
    struct gpu_retire_lane anchor_retire;
    int retire_lists;               /* the server takes RETIRE_LIST */
    int retire_lost;                /* ... and answers LOST */
    int blob_tickets;               /* the server gives tickets for guest-page blobs */
    int programs;                   /* the server takes the program of a Venus context */
    u64 retire_list_ctx[GPU_CTX_TABLE / 64u];   /* the contexts whose list has entries */
    struct gpu_retire_list *anchor_rlist;
    struct { u64 handle; u32 slot, gen; } scanout_releases[2u * GPU_ZC_CACHE]; /* sent by the worker loop when the owning wire is idle */
    u32 nscanout_releases;
    struct gpu_evt *evq;
    u32 evq_head, evq_tail, evq_cap;    /* indices count up; entries = tail - head */
    /* worker-only state from here on */
    u32 parked_lifetimes;           /* lifetime barriers currently in context FIFOs */
    u32 parked_binds;               /* SET_SCANOUT_BLOBs in them (scanout_blob_dependency) */
    u32 parked_creates;             /* RESOURCE_CREATE_BLOBs in them (parked_create_dependency) */
    u32 dq_rests;                   /* contexts with dq_rest */
    u32 pending_attaches;           /* worker-owned count of outstanding attach replies */
    u32 pending_blobs;              /* skip resource-order scans when no blob replies are pending */
    u32 pending_sync_waits;         /* outstanding doorbell-descriptor replies */
    /* The device runs on one thread at a time (run_word).  The one that runs the worker loop gives that role to a spare thread when a server call of a job would block (gpu_yield). */
    u32 run_word, run_seq;          /* g->lock; run_seq is bumped (then woken) at every change a waiting thread looks at */
    u32 lead, resume_wait, threads_exit;    /* g->lock: a thread has the worker role / threads waiting to take the device back / the teardown is done */
    u32 nidle;                      /* spare threads waiting for the worker role */
    u32 posts;                      /* some context has unref_ids to send */
    void *lead_td;                  /* the thread with the worker role */
    u32 lead_gen;                   /* bumped when the role is given away */
    u32 nspare;
    lkl_thread_t spare[GPU_SPARES];
    struct gpu_hold *holds;
    struct gpu_job *hq_head, *hq_tail;  /* jobs waiting for a region to end, in arrival order */
    struct gpu_hold *xfer_owner;    /* the region using lkl_host_gpu_xferbuf() */
    u32 ctx_creating;
    u32 ctx_ending;                 /* contexts with `ending` */
    u8 lose_pending, anchor_lose;   /* losses deferred by a held connection */
    u8 capset[GPU_CAPSET_MAX];
    u32 capset_len;                 /* 0 = not read yet (atomic: the stats reader looks at it) */
    struct gpu_ctx ctx[GPU_CTX_TABLE];
    u8 virgl_capset[2][GPU_VIRGL_CAPSET_MAX];
    u32 virgl_capset_len[2];        /* id 1/2, zero when server does not offer virgl */
    struct vt_conn virgl_anchor;    /* device-owned resource namespace, not a guest context */
    struct vt_conn mem_conn;        /* the server-global guest-memory requests (SET_LIMITS, SIZE_3D, POOL_GIVE/TAKE, GUEST_PAGES_RELEASE): opened on first use, closed on any wire error */
    /* The one asynchronous request on mem_conn (SIZE_3D, POOL_GIVE, MOVE): the worker goes on with other work while the server answers; the jobs that need mem_conn meanwhile wait in mem_head. */
    struct {
        struct gpu_job *job;        /* NULL = mem_conn is free */
        struct vgpu_mem_entry *ents, *runs;   /* POOL_GIVE, MOVE */
        u32 nents, nruns, next, chunk;
        u64 bytes;
    } mq;
    struct gpu_job *mem_head, *mem_tail;
    u32 mem_watch_gen;
    int mem_armed;
    /* The one asynchronous CREATE_GLOBAL_STORAGE on the anchor (LKL_CREATE_3D_STORAGE): chunk by chunk, the jobs that need the anchor meanwhile wait in anchor_head. */
    struct {
        struct gpu_job *job;        /* NULL = none */
        struct gpu_res *res;        /* reserved, published on the final answer */
        struct vgpu_res_create_3d cmd;
        struct vgpu_mem_entry *ents, *runs;
        u32 nents, nruns, next;
        u64 bytes;
        u32 head[11];
    } stg;
    struct vt_conn pool_sub;        /* the POOL_SUBSCRIBE connection (opened with the capsets, watched in the kqueue) */
    u32 pool_rx[3];                 /* the change message being received */
    u32 pool_got;
    u32 pool_sub_gen;
    int pool_sub_armed;
    struct gpu_pool_chunk { struct vgpu_mem_entry *ents; u32 n; u64 bytes; } pool[GPU_POOL_MAX];   /* chunks the guest gave (ents != NULL) */
    /* The server processes at the other end of the connections (LOCAL_PEERCRED of each new one; 0 = free slot, atomics): teardown takes the server's pages as unmapped once every one of
     * them has exited (a process's mappings go with it).  Unknown (no peer pid, more processes than fit) = never taken so. */
#define GPU_SRV_PIDS 4u
    int srv_pid[GPU_SRV_PIDS];
    int srv_pid_unknown;
    u64 game_heap, gl_vram;         /* the guest's last SET_LIMITS (0 = none yet) */
    u32 backing_want;               /* the resource lkl_backing_wanted_res names now (0 = none) */
    u32 *proved;                    /* [GPU_RES_MAX]: ids proved since the guest's last LKL_PROOFS read (FIFO) */
    u32 nproved;
    u32 virgl_anchor_gen;
    u32 virgl_anchor_watch_gen;
    int virgl_anchor_armed;
    struct gpu_res *res;            /* [GPU_RES_MAX] */
    u32 *res_head;                  /* [GPU_RES_HASH]: index + 1 of the first resource of the bucket, 0 = empty (worker-only, like res) */
    u32 virgl_backing_entries;      /* total wired guest-RAM iov descriptors of virgl resources */
    u32 virgl_vseq;                 /* creation serial counter (gpu_res.vseq) */
    struct gpu_layout_ent {         /* the transfer-layout answers of the server: a function of (resource, level, box, strides), asked once (docs/PS5_GPU_ASYNC_STATUS.md) */
        u32 id, gen, vseq, key[9];
        struct vt_virgl_layout l;
    } layout_cache[GPU_LAYOUT_CACHE];
    u64 virgl_backing_bytes;        /* renderer-owned staging backing quota, distinct from Linux RAM */
    u64 virgl_inplace_bytes;        /* guest bytes the server uses in place (ATTACH_RUNS): the server holds no memory for them, so they are NOT part of the staging quota */
    int virgl_scanout;              /* the anchor's server implements SCANOUT_EXPORT/RELEASE (GET_PARAM VT_PARAM_SCANOUT: 1 = 3D images, 2 = 3D + dumb 2D pages) */
    int virgl_runs;                 /* the anchor's server takes guest RAM runs in place (GET_PARAM GUEST_RAM_RUNS) */
    u64 virgl_mirror_fallbacks;     /* virgl-only 2D ATTACH without a usable server mirror */
    u32 *res_free;                  /* [GPU_RES_MAX]: stack of free resource indices */
    u32 res_nfree, res_promised;    /* free ones; as many of them are kept for blobs the guest announced (gpu_ctx.tickets) */
    u32 trace_wlines, trace_xlines; /* K3: window-class and exempt-class (ctx LOST / destroy / refuse) line budgets; trace_lines is the general class */
    u64 why_win_ms;                 /* the context-loss / refused-submit log budget: 8 lines per 10 s window, the rest counted into why_supp and printed with the next line */
    u32 why_win_n, why_supp;
#if LKL_TARGET_GPU_CTX_TRACE
    u32 trace_lines;
    u64 trace_window_ms;
    struct { u32 id, count; } trace_invalid[GPU_CTX_TABLE];
    struct { u32 cmd, count; } trace_errors[16];
    u32 trace_sc_kind, trace_sc_reason, trace_sc_seen;
    u32 trace_sc_flush[5];
    u64 trace_sc_readback_bytes, trace_sc_readback_ms;
    u32 trace_sc_readback_count, trace_sc_readback_errors;
#endif
    struct gpu_scanout sc;
};
#if LKL_TARGET_GPU_CTX_TRACE
void gpu_trace_sc_bind(struct gpu_dev *g, u32 kind, u32 res, u32 fmt, u32 w, u32 h, u32 reason);
void gpu_trace_sc_flush(struct gpu_dev *g, u32 kind);
void gpu_trace_sc_readback(struct gpu_dev *g, u32 bytes, u64 ms, int error);
#else
#define gpu_trace_sc_bind(g, kind, res, fmt, w, h, reason) ((void)0)
#define gpu_trace_sc_flush(g, kind) ((void)0)
#define gpu_trace_sc_readback(g, bytes, ms, error) ((void)0)
#endif
int gpu_virgl_mirror_create(struct gpu_dev *g, struct gpu_res *r); /* lazy 2D host-texture mirror; 0 on success */
int gpu_virgl_mirror_upload(struct gpu_dev *g, struct gpu_res *r, const struct vgpu_rect *rect);
/* GP1: `gpu live ...` gauge line (body only, <= 199 characters, no "ps5: stats: ", no newline); 0 when no GPU device was ever added.  Lock-free: reads atomics and the worker's last sample, so any thread (the trail) may call it. */
int lkl_dev_gpu_line(char *buf, unsigned long n);
int gpu_virgl_scanout_fmt(u32 fmt);                           /* one of the eight 32-bit virtio GPU formats */

/* The statistics are static (like dev_stats): readable at any time, also while the device is being torn down, and they keep their last values after it
 * (reset by the next lkl_dev_gpu_add).  Every field is accessed with these macros (several threads); `g` only documents whose counter it is. */
extern struct lkl_gpu_stats gpu_st;
/* Renderer-error counters of the optional SUBMIT_STATUS (0x109): core-internal, deliberately NOT in struct lkl_gpu_stats (lkl_bridge_abi.h stays sealed); read by the ring lines and the host tests. */
struct gpu_ss_counters {
    lkl_u64 submit_status_errors, ctx_renderer_error;
    lkl_u64 retire_held;            /* gauge: retirements the guest is still owed an answer for, held for good */
    lkl_u64 retire_held_total, retire_abandoned, retire_abandon_refused, retire_overflow;
    lkl_u64 retire_orphans;         /* gauge: pinned resources whose guest was answered */
    lkl_u64 retire_id_refused;      /* creates refused because the id is still pinned by an orphan */
};
extern struct gpu_ss_counters gpu_ss;
#if LKL_CORE_TEST
extern unsigned long gpu_job_leaks;         /* host-test builds: jobs recycled with a request that was never completed while the device was running */
u64 gpu_retire_stat(u32 kind, u32 field);                       /* the retire stage counters of the current window (dev_gpu_virgl.inc) */
u64 gpu_retire_park_stat(u32 victim, u32 kind, u32 field);
void gpu_retire_stat_reset(void);
/* Host tests: a hook the worker calls at the points where a race with the wire or the retirement lane could hide (the test sleeps a random time in it). */
extern void (*gpu_test_hook)(unsigned point);
enum { GTH_DISPATCH = 1, GTH_RETIRE_SEND, GTH_RETIRE_IO, GTH_RESUMED };
#define GPU_TEST_HOOK(p) do { void (*h_)(unsigned) = __atomic_load_n(&gpu_test_hook, __ATOMIC_RELAXED); if (h_) h_(p); } while (0)
#else
#define GPU_TEST_HOOK(p) ((void)0)
#endif
#define GSS_ADD(f, n) __atomic_add_fetch(&gpu_ss.f, (n), __ATOMIC_RELAXED)
/* The asynchronous SUBMIT_STATUS counters (core-internal like gpu_ss; the host tests read them): submits started pending / completed / pending again (a stream with several in-place transfers) / settled by a send on the connection
 * (the safety net) / jobs deferred behind a pending status / pending statuses that gave up. */
struct gpu_as_counters { lkl_u64 started, completed, pend_again, drained, deferred, failed, peer_deferred, flush_deferred, settle_skipped, cursor_first, coalesced, coalesce_batches, fence_legacy, fence_ringinfo, fence_inv, fifo_followed, cursor_in_wait; };
extern struct gpu_as_counters gpu_as;
#define GPU_AS_NOTE(g, f) ((void)(g), __atomic_add_fetch(&gpu_as.f, 1, __ATOMIC_RELAXED))
#define GSS_GET(f)    __atomic_load_n(&gpu_ss.f, __ATOMIC_RELAXED)
#define GST_ADD(g, f, n) ((void)(g), __atomic_add_fetch(&gpu_st.f, (n), __ATOMIC_RELAXED))
#define GST_SUB(g, f, n) ((void)(g), __atomic_sub_fetch(&gpu_st.f, (n), __ATOMIC_RELAXED))
#define GST_GET(g, f)    ((void)(g), __atomic_load_n(&gpu_st.f, __ATOMIC_RELAXED))

/* ---- dev_gpu_scanout.c: called by the worker (dev_gpu.c) -------------------------------------------------------------------------------------------- */
void sc_init(struct gpu_dev *g);                                    /* before the worker starts: configure from cfg, select the presenter */
int  sc_start(struct gpu_dev *g);                                   /* on the worker (open): 0 or a FreeBSD errno */
int  sc_rb_thread_start(struct gpu_dev *g);                         /* on the worker: the 3D readback executor once virgl exists (SET_LIMITS); 0 or a FreeBSD errno */
void sc_rb_retire(struct gpu_dev *g);                               /* worker: the scanout is disabled / the renderer anchor is gone: close the persistent readback connection (idle now, or after the frame in flight) */
void sc_stop(struct gpu_dev *g);                                    /* on the worker (teardown): completes every held flush, frees the presenter */
int  sc_handle(struct gpu_dev *g, struct gpu_job *j);               /* a 2D / scanout / cursor command: 1 = handled (the job is consumed), 0 = not ours */
int  sc_defer_fenced(struct gpu_dev *g, struct gpu_job *j, u32 type, const void *payload, u32 plen);   /* 1: j was queued behind earlier fenced flushes */
struct gpu_ctx *sc_blob_exporter(struct gpu_dev *g, struct gpu_job *j);  /* the context whose connection must export the image this SET_SCANOUT_BLOB shows; NULL: exported already, or refused anyway */
void sc_flush_enter_tl0(struct gpu_dev *g, struct gpu_job *j);   /* a flush that is parked behind its writers takes its place in the device-wide fence order NOW (later fenced answers wait for it) */
void sc_tl0_forget(struct gpu_dev *g, struct gpu_job *j);          /* a job dropped without an answer (the device stops) leaves the fence-order list */
void gpu_sc_fence_done(struct gpu_dev *g);                     /* a writer fence retired or its context went away */
void gpu_sc_writer_done(struct gpu_dev *g, u32 slot, u32 gen); /* a context goes with every fence answered: no flush waits for it any more */
void sc_free_res(struct gpu_dev *g, struct gpu_res *r);             /* a GRK_2D resource goes (unbinds the scanout when bound) */
void sc_res_gone(struct gpu_dev *g, struct gpu_res *r);             /* a blob resource goes: unbind the scanout when it is the bound one and drop its mapping (before the descriptor is closed) */
/* Sequential guest-RAM backing cursor, shared by 2D scanout and virgl GET.
 * An entire row sequence advances through each descriptor at most once. */
struct bk_cur {
    const struct gpu_res *r;
    u32 i;
    u64 start;
};
void bk_init(struct bk_cur *c, const struct gpu_res *r);
int bk_write(struct bk_cur *c, u64 off, const u8 *src, u64 len);
int sc_backing_copy(const struct gpu_res *r, u64 off, void *data, u32 bytes, int write_guest);
int gpu_virgl_scanout_export_dumb(struct gpu_dev *g, struct gpu_res *r, u32 *desc, u32 *n);   /* zero-copy: the 2D resource's backing pages exported as an image (SCANOUT_DUMB_BEGIN/RUNS) */
int gpu_virgl_scanout_export(struct gpu_dev *g, struct gpu_res *r, u32 *desc, u32 *n);          /* zero-copy: SCANOUT_EXPORT of the resource on the anchor (0 or a FreeBSD errno) */
int gpu_virgl_scanout_export_blob(struct gpu_dev *g, struct gpu_res *r, const struct gpu_sc_view *v, u32 *desc, u32 *n);
void gpu_virgl_scanout_release_blob(struct gpu_dev *g, u32 slot, u32 gen, u64 handle);
void gpu_virgl_scanout_release(struct gpu_dev *g, u64 handle);                                  /* zero-copy: SCANOUT_RELEASE (a lost anchor needs none) */
int gpu_virgl_readback_check(struct gpu_dev *g, const struct gpu_res *r);                        /* anchor generation + readable format */
int gpu_virgl_readback_connect(struct gpu_dev *g, struct vt_conn *c);                            /* connect + handshake + capset check + CONTEXT_INIT */
int gpu_virgl_readback_attach(struct gpu_dev *g, u32 res_id, struct vt_conn *c);            /* ATTACH_GLOBAL of the resource */
u64  sc_deadline_ms(struct gpu_dev *g);                             /* the worker's next timer deadline (0 = none) */
void sc_readback_done(struct gpu_dev *g);                       /* worker consumes a completed executor transfer before other events */
void sc_tick(struct gpu_dev *g);                                    /* run due timers */
/* presenter -> core (worker thread only) */
void gpu_sc_img_done(struct gpu_dev *g, u64 handle, u32 seq);        /* zero-copy: the flip of frame `seq` of image `handle` completed on the display */
int  gpu_sc_img_inflight(const struct gpu_dev *g, u64 handle, u32 seq);  /* frame `seq` of image `handle` is the one the guest's flush waits for (no other image has replaced it) */
void gpu_sc_img_idle(struct gpu_dev *g);                             /* zero-copy: an image's pending present was answered / retried: a held flush may be presented now */
void gpu_sc_zc_presenter_reset(struct gpu_dev *g);                   /* the presenter's connection was re-made: every cached image must be imported again (lazily; the bound one now) */
int  gpu_sc_zc_desc(struct gpu_dev *g, u64 handle, const u32 **desc, u32 *n, u32 *w, u32 *h);   /* the cached image's description (the presenter's retry of a transient import refusal) */
void gpu_sc_zc_anchor_lost(struct gpu_dev *g);                       /* the server connection is gone: its images are gone (nothing to release at it) */
void gpu_sc_img_lost(struct gpu_dev *g, u64 handle);                 /* zero-copy: the presenter lost/refused the image: the scanout is unbound, its flushes fail */
void gpu_sc_frame_done(struct gpu_dev *g);                          /* the frame callback of the newest committed frame */
void gpu_sc_buf_release(struct gpu_dev *g, u32 idx);                /* the compositor no longer reads buffer idx */
void gpu_sc_connection(struct gpu_dev *g, int connected, u32 w, u32 h);   /* the outer display appeared / disappeared; raises the DISPLAY event */
void gpu_sc_refresh(struct gpu_dev *g, u32 mhz);   /* the outer display's refresh rate; a change raises the DISPLAY event */
/* per-frame tracking (dev_gpu.c): one record per guest flush fence, lossless, carried through every core stage; the stall watchdog is lkl_gpu_frame_watch() */
int  lkl_gpu_frame_watch(u64 now_ns);                               /* the lease sampler's host thread calls it every tick; nonzero: a stall sits in the guest-side stage (print the guest CPU state) */
void gpu_ft_recv(struct gpu_dev *g, const struct gpu_job *j);
void gpu_ft_job(struct gpu_dev *g, const struct gpu_job *j, u32 stage, u32 seq);
void gpu_ft_list(struct gpu_dev *g, const struct gpu_job *head, u32 stage, u32 seq);
void gpu_wl_stall_state(struct gpu_dev *g, struct gpu_wl_stall *s); /* dev_gpu_wl.c: the Wayland presenter's unanswered presents and connection state (g->lock held, no thread has the device) */
void gpu_wl_stall_print(const struct gpu_wl_stall *s, u64 now_ns);
/* the Wayland presenter (dev_gpu_wl.c) */
extern const struct gpu_pres_ops wl_pres_ops;
int  wl_attach(struct gpu_dev *g);                                  /* sc_init: allocate; the first tick connects */
void wl_on_event(struct gpu_dev *g, const struct gpu_evt *ev);      /* handle_event: GPU_CK_WL */
int  gpu_kq_watch(struct gpu_dev *g, int fd, u64 cookie);           /* one-shot read registration in the GPU kqueue; 0 or a FreeBSD errno */
void gpu_kq_unwatch(struct gpu_dev *g, int fd);
u64  gpu_now_ms(void);
u64  gpu_now_ns(void);
#if LKL_GPU_FENCE_TRACE
void gpu_fl_note(u64 ns, u32 type, u32 ctx);       /* one answered fence: receive -> answered */
void gpu_fl_print_reset(struct gpu_dev *g);        /* the window line (ring), then the histogram starts over */
#endif
#if LKL_TARGET_GPU_TIMELINE
/* PS5 scanout frame timeline (core/target/ps5/ps5_gtl.c): GTL(event, arg) stamps the stage with the console's monotonic microseconds. */
enum { GTL_ARRIVE = 1, GTL_BLOCK, GTL_START, GTL_RB_BEGIN, GTL_RB_END, GTL_PICK, GTL_COPY_DONE, GTL_PR0, GTL_PR1, GTL_FRAME_DONE };
u64  gpu_now_us(void);
void ps5_gtl_event(unsigned ev, lkl_u64 now_us, lkl_u64 arg);
#define GTL(ev, arg) ps5_gtl_event((ev), gpu_now_us(), (lkl_u64)(arg))
#else
#define GTL(ev, arg) ((void)0)
#endif
void gpu_cfg_event(struct gpu_dev *g, u32 events);                  /* events_read |= events; config change interrupt */
void job_resp(struct gpu_dev *g, struct gpu_job *j, u32 type, const void *payload, u32 plen);
void job_finish(struct gpu_dev *g, struct gpu_job *j, u32 used);
u32  jr(const struct gpu_job *j, u64 off, void *dst, u32 n);

/* The resource table (dev_gpu.c; worker only).  A resource is allocated, given its id (gpu_res_publish) and later released (gpu_res_put) by exactly these functions: the id index
 * and the free stack stay consistent.  gpu_res_find returns the live resource with that id (any kind) or NULL. */
struct gpu_res *gpu_res_get(struct gpu_dev *g);                  /* a zeroed free entry (fd = -1, state FREE) or NULL when the table is full */
void gpu_res_publish(struct gpu_dev *g, struct gpu_res *r);      /* r->id is set: make it findable */
struct gpu_res *gpu_res_find(struct gpu_dev *g, u32 id);
int gpu_res_id_taken(struct gpu_dev *g, u32 id);                 /* a CREATE of this id must be refused: a live resource or a pinned orphan has it */
int res_has_import(const struct gpu_res *r, u32 slot);          /* a virgl writer in this context can render into the resource */
void gpu_res_put(struct gpu_dev *g, struct gpu_res *r);          /* unlink and return the entry to the free stack: the caller has released everything it held and then clears it */

/* The one lookup of guest pages for the GPU server (docs/PS5_GPU_GUEST_MEMORY.md): every entry nonzero, inside guest RAM, address and length multiples of `unit`; translated into wire runs: the
 * offset into guest RAM where guest RAM is one donation (PS5: the server maps its direct memory), the PHYSICAL address of each physically contiguous piece where it is not (FreeBSD: guest frames are
 * pages of the page allocator).  *runs is dev_alloc'ed (dev_free it); *bytes = the entries' total.  0, GB_EINVAL (an entry is not guest RAM / not aligned), GB_ENOMEM. */
int gpu_guest_runs(const struct vgpu_mem_entry *ents, u32 n, u64 unit, struct vgpu_mem_entry **runs, u32 *nruns, u64 *bytes);

/* True when a blocked vtest step must give up: the device is stopping or the core is DEAD (never completes guest requests then). */
int gpu_should_abort(struct gpu_dev *g);

/* Called by a blocked vtest receive of the lkl-gpu worker once per slice (GPU_RECV_SLICE_MS): serves the cursorq requests that queued meanwhile, so the pointer never waits behind a
 * blocked server step (context create, ping barrier, blob create, layout query ...).  Only cursor requests: they touch the presenter and read a cursor image from guest memory, nothing a
 * blocked outer job is in the middle of changing (no vtest wait sits between a resource's backing being freed and its owner being told).  A no-op on any other thread (the readback executor). */
void gpu_wait_service(struct gpu_dev *g);
int  gpu_yield(struct gpu_dev *g, struct gpu_hold *h);     /* before a call that would block: 1 = the device was given up (gpu_resume after the call) */
void gpu_resume(struct gpu_dev *g);
void gpu_xfer_lock(struct gpu_dev *g, struct gpu_hold *h); /* the one transfer buffer */
void gpu_xfer_unlock(struct gpu_dev *g, const struct gpu_hold *h);
void gpu_hold_begin(struct gpu_dev *g, struct gpu_hold *h, struct vt_conn *vc, struct gpu_ctx *c, const struct gpu_job *j);   /* calls on `vc` may give the device away until gpu_hold_end */
void gpu_hold_end(struct gpu_dev *g, struct gpu_hold *h);
void scanout_releases_send(struct gpu_dev *g, const struct vt_conn *only);                        /* the queued releases whose wire is idle */
void gpu_ctx_resumed(struct gpu_dev *g, struct gpu_ctx *c);    /* after a context region that gave the device away, once nothing of the job is left to send */
#ifdef LKL_DEV_TEST
extern u32 gpu_hold_off;                         /* host tests: 1 = gpu_yield never gives the device away */
extern u32 gpu_wait_service_off;                 /* host tests: 1 = gpu_wait_service does nothing */
#endif

#endif /* LKL_DEV_GPU_H */
