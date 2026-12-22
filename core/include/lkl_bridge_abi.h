/*
 * lkl_bridge_abi.h - LKL_CTL_BRIDGE: socket bridges between Linux guest programs and FreeBSD-side servers (Wayland, PulseAudio, Venus).
 *
 * The controller names, per endpoint, a directory descriptor for the FreeBSD server's socket directory (the core addresses the server
 * with connectat(2) relative to it and never resolves an absolute FreeBSD path), the name of the server's socket in that directory, and
 * the Linux path of the listener the core creates inside the guest.  Endpoints may be added and removed at any time after BOOT; the
 * FreeBSD-side server may start, die and restart at any time: the core connects once per accepted guest connection.
 *
 * Frozen layout: new fields only at the end, `size` is the caller's sizeof().
 */
#ifndef LKL_BRIDGE_ABI_H
#define LKL_BRIDGE_ABI_H

#include "lkl_core_abi.h"

#define LKL_BRIDGE_ABI_NAME_MAX 108

#define LKL_BRIDGE_F_NO_MEMFD 1u  /* this endpoint does not turn memfds into FreeBSD shared-memory objects (memfd_shm=off); memfds are shared while any live endpoint lacks the bit */
#define LKL_BRIDGE_A_ADD     1u   /* add an endpoint: dirfd, host_name, guest_path, mode, gid, max_conn; out: id */
#define LKL_BRIDGE_A_REMOVE  2u   /* remove endpoint `id` (its live connections are closed) */
#define LKL_BRIDGE_A_STATS   3u   /* out: stats */
#define LKL_BRIDGE_A_DISPLAY 4u   /* the virtio-gpu scanout's headless display: display_connected (0 unplug / 1 plug), display_w/h (0 = keep the mode); lkl_dev_gpu_display */
#define LKL_BRIDGE_A_INPUT   5u   /* post input_n events (followed by one EV_SYN SYN_REPORT) to the virtio-input device input_kind: lkl_dev_input_post */
#define LKL_BRIDGE_A_PAD_PRESENT 6u /* set physical presence: input_kind = controller, input_n = 0 (unplug) or 1 (plug); on a plug, pad_name is the controller's model name ("" = unknown) */
#define LKL_BRIDGE_A_PAD_RUMBLE  7u /* out: rumble[0..3], in player order; disconnected controllers return zero */
#define LKL_BRIDGE_A_PAD_DS4_RUMBLE 8u /* input_kind = gamepad kind: that player's DualShock 4 on Bluetooth (ds4.addr_lo/hi, the address in the pad library's device record) gets ds4.strong/weak (0..255) through the Bluetooth stack's own DualShock 4 output, which Sony's pad driver leaves at zero for a PS5 app; ENXIO = not on this core or console, ENODEV = not a connected DualShock 4 the PS5 holds (a stop is always taken) */

#define LKL_BRIDGE_KIND_STREAM_ABI 1u

struct lkl_gpu_stats {
    lkl_u64 requests, cursor_requests;      /* controlq requests the worker took / cursorq requests (completed without effect) */
    lkl_u64 resp_ok, resp_err;              /* responses with an OK_* / ERR_* type */
    lkl_u64 malformed;                      /* requests too short / inconsistent (answered with an error or dropped) */
    lkl_u64 ctx_created, ctx_lost, ctx_destroyed, ctx_rejected;   /* rejected: over max_contexts or table full */
    lkl_u64 submits, submit_bytes;
    lkl_u64 fences_submitted, fences_completed, fences_failed;    /* failed = completed with ERR_UNSPEC (context lost / destroyed) */
    lkl_u64 waits_armed, doorbells_fired, doorbell_eof, socket_eof, stale_events;
    lkl_u64 connects, connect_failures, capset_mismatch;
    lkl_u64 io_errors, io_timeouts;
    lkl_u64 blobs_created, blobs_mapped, blobs_unmapped, blobs_unref, blob_errors;
    lkl_u64 blob_bytes_live;                /* sizes of the blob resources that exist (created, not yet unref'ed) */
    lkl_u32 ctx_live, ctx_lost_live;        /* contexts in state LIVE / LOST (until destroyed) */
    lkl_u32 blobs_live, blobs_mapped_live;
    lkl_u32 native_fds;                     /* descriptors the GPU holds in the kproc table: directory, kqueue, sockets, doorbells, blob objects */
    lkl_u32 fences_pending;
    lkl_u32 capset_size;                    /* cached capset bytes, 0 = not read yet */
    lkl_u32 nthreads;                       /* live GPU kthreads (worker + doorbell pump) */
    lkl_u64 imports, import_errors;         /* S1: CTX_ATTACH_RESOURCE of another context's blob answered with a server RESOURCE_IMPORT (ok / failed or refused by the server) */
    lkl_u64 import_unrefs;                  /* imports dropped again (detach, owner unref) */
    lkl_u64 imports_live;                   /* imports a live context holds */
    /* scanout (plan 3.20; zeros without one) */
    lkl_u32 sc_flushes, sc_frames;          /* RESOURCE_FLUSHes of the scanout resource / frames committed to the presenter (merged flushes share one) */
    lkl_u64 sc_copy_bytes;                  /* pixel bytes copied from the guest's backing into presenter buffers (damage tracking: a full frame is 4 * w * h) */
    lkl_u64 sc_crc;                         /* with LKL_GPU_F_SCANOUT_CRC: hash of the newest presented frame (64-bit words, h = (h ^ w) * 0x100000001b3, h ^= h >> 29, from 0xcbf29ce484222325) */
    lkl_u32 sc_cursor_updates;              /* UPDATE_CURSOR commands */
    lkl_u32 sc_cursor_hash;                 /* 32-bit FNV-1a of the last 64x64 ARGB cursor image, xored with 31 * hot_x + 131 * hot_y + 1 when visible */
    lkl_u64 sc_blob_binds;                  /* SET_SCANOUT_BLOB commands that bound a blob */
    lkl_u64 sc_last_flush, sc_last_copy, sc_last_xfer;   /* the last RESOURCE_FLUSH / TRANSFER_TO_HOST_2D rectangle as the guest sent it / the last rectangle copied into a presenter buffer: x | y << 16 | w << 32 | h << 48 (16 bits each) */
    lkl_u64 virgl_backing_bytes, virgl_backing_entries; /* staged bytes clear on anchor loss; guest iov descriptors live until UNREF */
    lkl_u64 backing_oom_alloc, backing_oom_quota, backing_oom_server, backing_invalid;
};

/* The virtio-snd device (core/dev/dev_snd*.c, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.12); zeros without one. */
struct lkl_snd_stats {
    lkl_u64 ctl_requests, ctl_errors;       /* controlq requests / answered with an error status */
    lkl_u64 malformed;                      /* requests too short / inconsistent (answered with BAD_MSG or dropped) */
    lkl_u64 pcm_info, set_params, prepares, starts, stops, releases;
    lkl_u64 tx_buffers, tx_bytes;           /* period buffers taken from the txq / their payload bytes */
    lkl_u64 tx_ok, tx_io_err;               /* buffers completed OK / with VIRTIO_SND_S_IO_ERR (server gone, stream failed) */
    lkl_u64 pa_connects, pa_connect_failures;
    lkl_u64 pa_streams_created, pa_streams_lost;
    lkl_u64 pa_requests;                    /* REQUEST messages of the server (flow control) */
    lkl_u64 pa_bytes_out;                   /* PCM bytes written to the server */
    lkl_u64 pa_underflows;                  /* server UNDERFLOW events */
    lkl_u64 io_errors, io_timeouts;
    lkl_u32 streams_live;                   /* streams with a live server stream */
    lkl_u32 native_fds;                     /* descriptors the device holds in the kproc table */
    lkl_u32 nthreads;                       /* live device kthreads */
    lkl_u32 pad;
    lkl_u64 reserved[4];
};

struct lkl_bridge_stats {
    lkl_u64 opened, closed;                 /* native connections made / released */
    lkl_u64 open_failed;                    /* connect to the FreeBSD-side server failed (absent, refused) */
    lkl_u64 bytes_to_server, bytes_from_server;
    lkl_u64 send_again, recv_again;         /* nonblocking calls that found the native socket full / empty */
    lkl_u64 rights_rejected;                /* connections aborted because a descriptor could not be bridged */
    lkl_u64 rights_in, rights_out;          /* descriptors (shared memory, inert, relay) delivered to / taken from Linux */
    lkl_u64 rights_inert;                   /* empty descriptors (/dev/null) the server sent, delivered to Linux as an inert /dev/null of its own */
    lkl_u64 relays_opened, relays_closed;   /* pipe relays made / closed (live = opened - closed); a relay closes at most once: RELAY_CLOSE, or with its parent connection */
    lkl_u64 relay_bytes_to_guest, relay_bytes_to_server;   /* bytes the relays moved server -> guest (RELAY_READ) / guest -> server (RELAY_WRITE) */
    lkl_u64 relays_rejected;                /* relay refused: per-connection (8) or global (32) limit, a relay right the guest sent that does not name this connection's relay */
    lkl_u64 irq_raises;                     /* native readiness upcalls that raised the data irq */
    lkl_u64 calls, errors;
    lkl_u64 window_bytes;                   /* shared-memory objects currently mapped in the window */
    lkl_u32 conns_live, eps_live;
    lkl_u32 window_slots;
    lkl_u32 window_objs;                    /* memfd objects alive (a FreeBSD shared-memory object per memfd) */
    lkl_u32 upcalls_armed;                  /* soupcall_set minus soupcall_clear */
    lkl_u32 version;                        /* endpoint table generation */
    struct lkl_gpu_stats gpu;               /* the virtio-gpu device (zeros without one): filled by the BOOT-side handler, not by the bridge */
    struct lkl_snd_stats snd;               /* the virtio-snd device (zeros without one): likewise */
    lkl_u64 dmabuf_rights_out;              /* S2: LKL_BRIDGE_RIGHT_GPU rights sent: Linux dma-bufs of host-3D blobs delivered to the server as their shared-memory objects (also counted in rights_out) */
    lkl_u64 pool_opened, pool_released;     /* regular-file pools (a shadow hostshm memfd over a regular file the guest sent) made / dropped (live = opened - released); fed by the guest through LKL_BRIDGE_OP_POOL_STAT */
    lkl_u64 pool_refused;                   /* regular files and other descriptors the pool right refused (limit, not regular, not readable, shadow failure; the connection is reset), pools that outgrew a limit (no reset) and failed refreshes (reset): also counted in rights_rejected */
    lkl_u64 pool_bytes_copied;              /* bytes copied from source files into shadows */
    lkl_u64 pool_syncs, pool_syncs_skipped; /* pre-send syncs that copied / were skipped (no writable shared mapping, size/mtime/ctime unchanged) */
};

/* virtio-input: keyboard/tablet accompany a scanout; touchpad/gamepad/mouse require LKL_BOOT_F_PAD_INPUT.
 * INPUT posts 1..8 events in FIFO order and appends one EV_SYN/SYN_REPORT per batch. */
#define LKL_INPUT_KEYBOARD 0u
#define LKL_INPUT_TABLET   1u
#define LKL_INPUT_TOUCHPAD 2u
#define LKL_INPUT_GAMEPAD  3u    /* player 1; later players are appended after MOUSE */
#define LKL_INPUT_MOUSE    4u    /* relative mouse (REL_X/Y/WHEEL/HWHEEL + hi-res, BTN_LEFT..BTN_EXTRA): raw deltas for the guest's libinput; like the touchpad/gamepad it needs LKL_BOOT_F_PAD_INPUT */
#define LKL_INPUT_GAMEPAD_2 5u
#define LKL_INPUT_GAMEPAD_3 6u
#define LKL_INPUT_GAMEPAD_4 7u
#define LKL_INPUT_GAMEPADS  4u

/* Caller supplies a zero-based slot < LKL_INPUT_GAMEPADS. */
static inline lkl_u32 lkl_input_gamepad_kind(lkl_u32 slot)
{
    return slot ? LKL_INPUT_GAMEPAD_2 + slot - 1 : LKL_INPUT_GAMEPAD;
}

static inline int lkl_input_is_gamepad(lkl_u32 kind)
{
    return kind == LKL_INPUT_GAMEPAD || (kind >= LKL_INPUT_GAMEPAD_2 && kind <= LKL_INPUT_GAMEPAD_4);
}

#define LKL_INPUT_BATCH_MAX 8
#define LKL_INPUT_PAD_NAME_MAX 64       /* including the NUL */
struct lkl_input_event {
    lkl_u16 type, code;
    lkl_s32 value;
};

struct lkl_input_rumble {
    lkl_u16 strong, weak;                  /* FF_RUMBLE magnitudes, 0..65535 */
};

struct lkl_ctl_bridge_args {
    lkl_u32 size;                           /* sizeof(*this) of the caller */
    lkl_u32 action;                         /* LKL_BRIDGE_A_* */
    lkl_s32 dirfd;                          /* ADD: controller descriptor of the server's socket directory (installed into the core's table) */
    lkl_u32 kind;                           /* ADD: LKL_BRIDGE_KIND_STREAM_ABI */
    lkl_u32 mode;                           /* ADD: permission bits of the guest socket file (0 = 0660) */
    lkl_u32 gid;                            /* ADD: group of the guest socket file */
    lkl_u32 uid;                            /* ADD: owner of the guest socket file */
    lkl_u32 max_conn;                       /* ADD: simultaneous connections (0 = 16) */
    lkl_u32 flags;                          /* ADD: LKL_BRIDGE_F_* */
    lkl_u32 id;                             /* ADD out / REMOVE in */
    char guest_path[LKL_BRIDGE_ABI_NAME_MAX];   /* ADD: absolute Linux path of the listener */
    char host_name[LKL_BRIDGE_ABI_NAME_MAX];    /* ADD: socket name relative to dirfd (e.g. "wayland-0", "pulse/native") */
    struct lkl_bridge_stats stats;          /* STATS out (valid for every action) */
    lkl_u32 display_connected, display_w, display_h;    /* DISPLAY */
    lkl_u32 input_kind, input_n;            /* INPUT: device kind and 1..8 events; PAD_PRESENT: gamepad kind and presence */
    union {
        struct lkl_input_event input[LKL_INPUT_BATCH_MAX];
        struct lkl_input_rumble rumble[LKL_INPUT_GAMEPADS];
        char pad_name[LKL_INPUT_PAD_NAME_MAX];  /* PAD_PRESENT: the guest's device name; shares the event storage, so the struct's size is unchanged */
        struct lkl_input_ds4_rumble { lkl_u32 addr_lo, addr_hi; lkl_u8 strong, weak; } ds4;   /* PAD_DS4_RUMBLE; likewise (32-bit halves: the union keeps its alignment) */
    };
    lkl_u64 gpu_handshake_refused;           /* server accepted then closed a GPU context's handshake; distinguish resource refusal from absent device */
};

#endif
