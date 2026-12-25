/* Why a virtio-gpu command, or a whole context, failed.
 *
 * Linux prints only "response 0x1200 (command 0x207)" for every ERR_UNSPEC: a lost context, a context destroyed under a submit, a renderer that
 * quarantined a stream and a transport error all look alike.  The device therefore writes the reason into the two spare bytes of the response header
 * (struct virtio_gpu_ctrl_hdr.padding, zero in every response before this):
 *
 *   padding[0] = GW_*  why THIS command failed
 *   padding[1] = GL_*  why the context it belongs to is gone (0: not a lost context)
 *   padding[2] = 0
 *
 * The guest driver (kernel/drivers/gpu/drm/virtio/virtgpu_vq.c) prints both names with the pid and the command, so the cause of a burst of errors is in
 * the guest journal even when no host log was collected.  The host logs the same names (dev_gpu.c, one rate-limited line per lost context and one per
 * context for the first refused submit).  The values are a wire contract with that driver: append only, never renumber. */
#ifndef LKL_DEV_GPU_WHY_H
#define LKL_DEV_GPU_WHY_H

/* padding[0]: the command's own failure */
enum gpu_why {
    GW_NONE = 0,
    GW_BAD_SUBMIT = 1,          /* header, size or segment list of a SUBMIT_3D is invalid (INVALID_PARAMETER) */
    GW_CTX_UNKNOWN = 2,         /* no context with that id: never created, or already destroyed (INVALID_CONTEXT_ID) */
    GW_CTX_NOT_LIVE = 3,        /* the context was lost earlier; padding[1] says why (UNSPEC) */
    GW_BAD_RING = 4,            /* ring index beyond the context's rings (INVALID_PARAMETER) */
    GW_QUARANTINED = 5,         /* the virgl renderer context is in a sticky error state until CTX_DESTROY (INVALID_PARAMETER) */
    GW_NO_MEMORY = 6,           /* the segment list could not be allocated, or a transfer of the stream was left out for want of CPU backing (OUT_OF_MEMORY) */
    GW_STREAM_REJECTED = 7,     /* the renderer refused the command stream; the context lives (INVALID_PARAMETER) */
    GW_STREAM_INVALID = 8,      /* malformed virgl stream; the context lives (INVALID_PARAMETER) */
    GW_SYNC_CREATE = 9,         /* the fence sync of a Venus ring could not be created: the submit failed and the context is lost (UNSPEC) */
    GW_SUBMIT_FAILED = 10,      /* this submit's transport or fence wait failed and took the context with it (UNSPEC) */
    GW_PENDING_LOST = 11,       /* the command was waiting for the server when the context was lost or destroyed; padding[1] says which (UNSPEC) */
    GW_FENCE_LOST = 12          /* a pending fence completed with failure because the context was lost or destroyed (UNSPEC) */
};

/* padding[1]: the loss of the context */
enum gpu_lost {
    GL_NONE = 0,
    GL_SERVER_EOF = 1,          /* the server (gpud) closed the connection: it ended the context, died, or refused a command */
    GL_SERVER_TIMEOUT = 2,      /* the server did not answer in time */
    GL_PROTOCOL = 3,            /* the server broke the wire protocol, or sent bytes nobody asked for */
    GL_WIRE_IO = 4,             /* send or receive failed with another errno */
    GL_CANCELLED = 5,           /* the wait was cancelled (the device is stopping or the connection was torn down meanwhile) */
    GL_WATCH_ARM = 6,           /* the kqueue registration for the context's socket failed */
    GL_POLLER_BROKEN = 7,       /* the kqueue wait failed for good: no context can be watched any more */
    GL_DOORBELL_EOF = 8,        /* a Venus ring's doorbell closed with nothing to read */
    GL_SOCKET_EOF = 9,          /* the idle context socket reported EOF, or unexpected data arrived on it */
    GL_RENDERER_RESET = 10,     /* the virgl renderer connection was re-established: every virgl context of the old one is gone */
    GL_RETIRE_PROOF = 11,       /* the proof that a resource was released at the server could not be obtained */
    GL_BLOB = 12,               /* a blob create, import or unref failed at the server */
    GL_ATTACH = 13,             /* RESOURCE_ATTACH failed at the server */
    GL_TRANSFER = 14,           /* a TRANSFER_TO/FROM_HOST failed at the server, or its layout could not be read */
    GL_SCANOUT = 15,            /* a scanout export or release failed at the server */
    GL_SCANOUT_QUEUE = 16,      /* the scanout release queue is full: losing the context is the only way not to leak a pinned image */
    GL_DESTROYED = 17           /* CTX_DESTROY: not a failure, the guest asked for it (commands still waiting fail with it) */
};

static inline const char *
gpu_why_name(unsigned w)
{
    switch (w) {
    case GW_NONE: return "none";
    case GW_BAD_SUBMIT: return "bad-submit";
    case GW_CTX_UNKNOWN: return "ctx-unknown";
    case GW_CTX_NOT_LIVE: return "ctx-not-live";
    case GW_BAD_RING: return "bad-ring";
    case GW_QUARANTINED: return "renderer-quarantined";
    case GW_NO_MEMORY: return "no-memory";
    case GW_STREAM_REJECTED: return "stream-rejected";
    case GW_STREAM_INVALID: return "stream-invalid";
    case GW_SYNC_CREATE: return "sync-create";
    case GW_SUBMIT_FAILED: return "submit-failed";
    case GW_PENDING_LOST: return "pending-lost";
    case GW_FENCE_LOST: return "fence-lost";
    default: return "?";
    }
}

static inline const char *
gpu_lost_name(unsigned w)
{
    switch (w) {
    case GL_NONE: return "none";
    case GL_SERVER_EOF: return "server-eof";
    case GL_SERVER_TIMEOUT: return "server-timeout";
    case GL_PROTOCOL: return "protocol";
    case GL_WIRE_IO: return "wire-io";
    case GL_CANCELLED: return "cancelled";
    case GL_WATCH_ARM: return "watch-arm";
    case GL_POLLER_BROKEN: return "poller-broken";
    case GL_DOORBELL_EOF: return "doorbell-eof";
    case GL_SOCKET_EOF: return "socket-eof";
    case GL_RENDERER_RESET: return "renderer-reset";
    case GL_RETIRE_PROOF: return "retire-proof";
    case GL_BLOB: return "blob";
    case GL_ATTACH: return "attach";
    case GL_TRANSFER: return "transfer";
    case GL_SCANOUT: return "scanout";
    case GL_SCANOUT_QUEUE: return "scanout-queue-full";
    case GL_DESTROYED: return "destroyed";
    default: return "?";
    }
}

/* The loss kind of a failed server exchange: `e` is a GB_* errno from the vtest layer (0 when the caller has none). */
static inline unsigned
gpu_lost_from_errno(int e, unsigned otherwise)
{
    switch (e) {
    case 0: return otherwise;
    case 54: /* GB_ECONNRESET */
    case 32: /* GB_EPIPE */
        return GL_SERVER_EOF;
    case 60: /* GB_ETIMEDOUT */
        return GL_SERVER_TIMEOUT;
    case 92: /* GB_EPROTO */
    case 22: /* GB_EINVAL */
        return GL_PROTOCOL;
    case 85: /* GB_ECANCELED */
        return GL_CANCELLED;
    default:
        return GL_WIRE_IO;
    }
}

#endif
