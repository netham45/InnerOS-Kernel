/*
 * lkl_dev.h - public API of the in-kernel LKL device backends (core/dev/).
 *
 * virtio-mmio transport, virtio-blk over a kernel descriptor, virtio-net
 * "discard" device, virtio-gpu over a FreeBSD-side vtest-4 server (dev_gpu.h).  Freestanding: no libc, no BSD headers.  FreeBSD is
 * reached only through struct lkl_kimports (syscall-level I/O: kern_preadv,
 * kern_pwritev, kern_fsync, kern_close, fget, finstall; the GPU adds sockets, kqueue and the shared-memory window).
 *
 * Contexts.  Everything below may sleep, except lkl_dev_ioremap() and
 * lkl_dev_iomem_access() which run on the LKL CPU-lease holder (guest MMIO).
 * Nothing here prints.  I/O worker kthreads never take the CPU lease: they
 * publish the used ring and lkl_host_irq_raise() a source whose fn runs
 * lkl_trigger_irq() on the lkl-irq kthread.
 *
 * Errors: functions returning int return 0 or a FreeBSD errno (ctl
 * convention).  Linux errno values appear only in counters (last_errno).
 *
 * Lifecycle: lkl_dev_init() at BOOT (before lkl_start_kernel), then the
 * *_add calls, then lkl_start_kernel(); lkl_dev_fini() on HALT/RESET/failed
 * BOOT (idempotent, joins the workers, closes the descriptors, frees every
 * allocation: M_LKL returns to what it was before init).
 */
#ifndef LKL_DEV_H
#define LKL_DEV_H

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"

struct lkl_host_operations;

#define LKL_DEV_VIRTIO_DEVS_SIZE 4096
/* " virtio_mmio.device=SIZE@0xADDR:IRQ" per device, appended to the kernel
 * command line by lkl_start_kernel() through lkl_host_operations.virtio_devices
 * (lkl_dev_init() installs the pointer).  The GPU is the one exception: it is a virtio-PCI function (dev_vpci.c) named by " lkl_pci=gpu" on the same
 * line; lkl_dev_init() installs host_operations.pci_ops for it and lkl_dev_fini() clears it. */
extern char lkl_dev_virtio_devs[LKL_DEV_VIRTIO_DEVS_SIZE];

/* Stores the imports (they must outlive the devices) and the host operations
 * table (sem/mutex/thread/mem), and sets ops->ioremap, ops->iomem_access and
 * ops->virtio_devices.  Returns EINVAL for NULL/mismatched tables, EALREADY
 * if already initialised. */
int  lkl_dev_init(const struct lkl_kimports *ki, const struct lkl_kabi *kabi,
                  struct lkl_host_operations *ops);

/* Stop and free everything created since lkl_dev_init().  Callable in every
 * state; safe after lkl_dev_init() failure.  Idempotent. */
void lkl_dev_fini(void);

/* Disks.  `boot_td` is the BOOT caller's struct thread * (owner of disk->fd): the file is fget()ed from it on the
 * calling thread and finstall()ed, by an I/O worker kthread (a thread of the kproc "lkl": finstall/fdalloc require
 * td == curthread), into the kproc's table so the workers can address it; the BOOT caller's descriptor is left
 * untouched.  disk->size must be a nonzero multiple of 512.  Devices can only
 * be added before the kernel runs (EBUSY otherwise).  *id_out (optional) is
 * the virtio-mmio index (cmdline order). */
int  lkl_dev_blk_add_file(void *boot_td, const struct lkl_boot_disk *disk, int *id_out);

/* A virtio-net device whose TX path discards every frame (completing it) and
 * whose RX queue never delivers.  Counters in lkl_dev_stats. */
int  lkl_dev_net_add_discard(int *id_out);
/* The NAT variant (LKL_TARGET_NET_NAT, core/dev/dev_net_nic.c): a virtio-net device with a virtual router that answers ARP for the gateway, DHCP (lease of `guest_ipv4`, NULL or
 * 0.0.0.0 = 10.0.2.15; router 10.0.2.2; DNS 1.1.1.1 / 8.8.8.8) and ICMP echo to the gateway through the RX queue.  Guest sockets use host sockets (core/net/net_sock.c); the NIC
 * only has to make stock network management configure a link. */
int  lkl_dev_net_add_nat(const lkl_u8 *guest_ipv4, int *id_out);

/* ---- GPU: a stock virtio-gpu device over a FreeBSD-side vtest-4 server (core/dev/dev_gpu*.c; contracts in dev_gpu.h) --------------------------------------
 * Venus capset 4 by default; opt-in host virgl capsets 1/2 when the server supports both.  One device per core.  The Linux virtio-gpu driver talks to it as to any virtio-gpu; the core turns every virtio context into one
 * vtest-4 connection to a FreeBSD-side server (virglrenderer's vtest server, or ps5wl's) and waits for fence doorbells in the kernel (kqueue), never polling.
 * The server may come and go at any time: its contexts are LOST, their pending fences complete with an error, new contexts work after it is back. */
#define LKL_GPU_F_REQUIRE_SERVER   0x1u   /* lkl_dev_gpu_add fails when the server cannot be reached to read its capset (default: add succeeds and the capset is read when
                                           * the guest first asks, or by the first context; a server that is up but speaks another protocol always fails the add) */
#define LKL_GPU_F_SCANOUT_CRC      0x2u   /* with a scanout: crc64 every presented frame (lkl_gpu_stats.sc_crc; tests; costs a pass over the frame) */
#define LKL_GPU_F_VIRGL            0x4u   /* explicitly enable host vrend GL; no virgl capset probing/advertising when unset */
#define LKL_GPU_MAX_CONTEXTS       64u    /* upper bound of cfg.max_contexts; one vtest connection per live GL/Vulkan context */
#define LKL_GPU_DEFAULT_CONTEXTS   32u    /* a complete graphical login plus concurrently running clients */
#define LKL_GPU_DEFAULT_REGION     (1ull << 30)      /* = the window's default wired-byte budget; BOOT raises the window's budget to an explicit cfg.region_bytes (lkl_win_budget_raise, at most 8 GiB) */
#define LKL_GPU_DEFAULT_IO_MS      10000u
/* Where the Linux-visible host-visible blob region (virtio shared memory region id 1) lives: a window outside LKL RAM and outside the FreeBSD kernel address
 * range (every window address of the bridge is a kernel address, >= 0xfff0...), so the two never collide.  Linux's virtio-gpu driver reads it with
 * the SHM_SEL/SHM_LEN/SHM_BASE registers (region 1 = VIRTIO_GPU_SHM_ID_HOST_VISIBLE), picks a guest-physical address inside it for every mapped blob and maps
 * (base + offset) >> PAGE_SHIFT with io_remap_pfn_range.  Linux PFN = address >> 12 (35 bits, fits every pfn type).  The kernel must treat PFNs in
 * [LKL_GPU_REGION_BASE >> 12, (LKL_GPU_REGION_BASE + region) >> 12) like hostshm window PFNs (no struct page; mm_proj resolves them through lkl_win_page()). */
#ifndef LKL_GPU_REGION_BASE
#define LKL_GPU_REGION_BASE 0x0000700000000000ULL   /* the same value as kernel/arch/lkl/include/uapi/asm/host_bridge.h (Linux side) */
#endif

struct lkl_gpu_cfg {
    lkl_u32 size;                   /* sizeof(struct lkl_gpu_cfg) */
    lkl_u32 flags;                  /* LKL_GPU_F_* (others must be 0) */
    lkl_s32 dirfd;                  /* directory descriptor in the CALLING thread's table (fget()ed by lkl_dev_gpu_add, which keeps its own reference and installs it into
                                     * the kproc "lkl" table through the worker): the vtest server's socket is connected with connectat(dirfd, socket_name).  The caller
                                     * keeps (and closes) its descriptor. */
    lkl_u32 max_contexts;           /* simultaneous LIVE contexts; 0 = LKL_GPU_DEFAULT_CONTEXTS, at most LKL_GPU_MAX_CONTEXTS */
    lkl_u64 region_bytes;           /* size of the host-visible region (shared memory region 1): a multiple of 4096, 0 = LKL_GPU_DEFAULT_REGION */
    lkl_u32 io_timeout_ms;          /* bound of one vtest step (connect, a reply, a send): 0 = LKL_GPU_DEFAULT_IO_MS; an expired step loses the context */
    lkl_u32 scanout_w;              /* one KMS scanout (plan 3.20, dev_gpu_scanout.c): width/height of its mode, both 0 = num_scanouts 0 (no KMS, the default); 32 .. 8192, at most 3840x2160 pixels */
    char socket_name[104];          /* NUL terminated, relative to dirfd, not starting with '/', shorter than 104 (FreeBSD sun_path) */
    lkl_u32 scanout_h;
    lkl_u32 scanout_hz;             /* the headless presenter's frame rate (frame callbacks): 0 = 60, at most 240 */
    lkl_u64 reserved;
    /* The outer compositor (plan 3.20, dev_gpu_wl.c): wl_name[0] != 0 selects the Wayland surface presenter instead of the headless one (needs a scanout): the Wayland socket is connected with
     * connectat(wl_dirfd, wl_name) -- wl_dirfd as dirfd above (a descriptor of the CALLER's table, the core keeps its own reference), wl_name NUL terminated, relative, shorter than 104 bytes.
     * The compositor may be absent at BOOT and come and go: the display is "disconnected" (DISPLAY info enabled = 0) until a connection is up. */
    lkl_s32 wl_dirfd;
    lkl_u32 wl_pad;
    char wl_name[104];
};

/* Adds the virtio-gpu device (virtio-PCI id 16, controlq + cursorq, VERSION_1 | VIRGL | RESOURCE_BLOB | CONTEXT_INIT, num_scanouts 0 or 1 (cfg.scanout_w/h), num_capsets 1, shared
 * memory region 1).  Like the other devices: BOOT only (EBUSY once the kernel runs).  Returns 0 or a FreeBSD errno (EINVAL bad cfg, ENOSYS a needed import
 * or kabi field is missing -- kq_op, shm_*, m_freem, shm_file_info ... --, EBUSY a GPU exists already, ENOMEM, errors of fget(dirfd), ECONNREFUSED/ENOENT/...
 * with LKL_GPU_F_REQUIRE_SERVER, EPROTO a server that is up but incompatible).  *id_out (optional) = the virtio-mmio index. */
/* Server-accepted GPU context sockets closed during negotiation (resource refusals). */
lkl_u64 lkl_dev_gpu_handshake_refused(void);
int  lkl_dev_gpu_add(const struct lkl_gpu_cfg *cfg, int *id_out);

/* S2: the FreeBSD shared-memory object of the virtio-gpu blob whose GUEST resource id (hw_res_handle) is `res_id`, as a NEW descriptor of the kproc table (the caller sends it with
 * SCM_RIGHTS and closes it; the device keeps its own reference until the guest's RESOURCE_UNREF).  Thread-safe: called from the bridge thread.  0, or a FreeBSD errno: ENOENT (no such
 * live blob), ENOSYS (no GPU device, or no finstall import), errors of finstall. */
int  lkl_gpu_blob_export(lkl_u32 res_id, int *kfd);

/* struct lkl_gpu_stats lives in lkl_bridge_abi.h (it is also what `lklctl bridge stats` returns). */
void lkl_dev_gpu_stats(struct lkl_gpu_stats *out);
void lkl_dev_gpu_wl_cursor_counts(lkl_u64 out[9]);      /* core/dev/dev_gpu_wl.c: UPDATE_CURSORs seen, set_cursor sent (image, hide), skipped (not ready, outside, no serial, no image), MOVE_CURSOR positions sent / not sent (no virtual pointer) */
void lkl_dev_gpu_pipe_dump(void);                       /* core/dev/dev_gpu_pipe.inc (-DLKL_GPU_PIPE=1 only): the display-pipeline window lines `ps5: gpipe ...`, the deltas since the previous call; called by the profile dump */

/* The headless presenter's display (plan 3.20 hot-plug: what the Wayland client does when the outer compositor appears or goes): connected = 0 unplugs the connector (GET_DISPLAY_INFO
 * reports enabled = 0, the DISPLAY event is raised, held flushes complete), 1 replugs it, with the new mode when w and h are nonzero.  Needs a device with a scanout: 0, or a FreeBSD
 * errno (ENXIO no GPU, EINVAL no scanout / a bad mode).  The change happens on the GPU worker, asynchronously. */
int  lkl_dev_gpu_display(int connected, lkl_u32 w, lkl_u32 h);

/* ---- virtio-input (dev_input.c; plan 3.20): a keyboard and an absolute-pointer tablet, virtio-mmio devices (the PCI layer has one function: the GPU's).  BOOT only (like every
 * device): lkl_dev_input_add(LKL_INPUT_*, &id) once per kind; returns 0 or a FreeBSD errno (EINVAL bad kind, EBUSY exists already / the kernel runs, ENOMEM).  Events flow
 * host -> guest only: lkl_dev_input_post() queues struct virtio_input_event triples (type, code, value) for the guest's evdev node, in order, as a batch that is never split
 * (the caller ends it with EV_SYN / SYN_REPORT).  It may be called from any thread that is NOT the LKL CPU-lease holder, never sleeps for long, and completes guest buffers
 * itself; a batch that does not fit the queue (512 events: a guest that does not read) is dropped whole and the next batch starts with SYN_DROPPED.  Returns 0, ENXIO (no such
 * device) or EINVAL.  Tablet coordinates are 0 .. LKL_INPUT_ABS_MAX on both axes. */
#define LKL_INPUT_ABS_MAX 32767
#define LKL_INPUT_TOUCHPAD_RES 30  /* touchpad ABS_X/Y/MT_POSITION_X/Y resolution, units per mm (the same on both axes: the pad is ~64 mm wide for 1920 units) */
int  lkl_dev_input_add(lkl_u32 kind, int *id_out);
int  lkl_dev_input_post(lkl_u32 kind, const struct lkl_input_event *ev, lkl_u32 n);

#define LKL_SND_F_REQUIRE_SERVER 0x1u   /* lkl_dev_snd_add fails when the PulseAudio server cannot be reached (default: add succeeds, the connection is made at the first PCM prepare) */

struct lkl_snd_cfg {
    lkl_u32 size;                   /* sizeof(struct lkl_snd_cfg) */
    lkl_u32 flags;                  /* LKL_SND_F_* (others must be 0) */
    lkl_s32 dirfd;                  /* directory descriptor in the CALLING thread's table (same contract as lkl_gpu_cfg.dirfd): the server socket is connected with connectat(dirfd, socket_name) */
    lkl_u32 io_timeout_ms;          /* bound of one protocol step (connect, a reply, a send): 0 = default (5000) */
    char socket_name[104];          /* NUL terminated, relative to dirfd, not starting with '/', e.g. "pulse/native" */
    lkl_u64 reserved[2];
};

/* Adds the virtio-snd device (virtio-mmio, one output PCM stream S16LE 48000 Hz stereo, controlq/eventq/txq/rxq).  BOOT only (EBUSY once the kernel runs).  Returns 0 or a FreeBSD errno
 * (EINVAL bad cfg, ENOSYS a needed import is missing, EBUSY a sound device exists already, ENOMEM, errors of fget(dirfd), the connect error with LKL_SND_F_REQUIRE_SERVER).
 * *id_out (optional) = the virtio-mmio index. */
int  lkl_dev_snd_add(const struct lkl_snd_cfg *cfg, int *id_out);
void lkl_dev_snd_stats(struct lkl_snd_stats *out);

/* ---- virtio-balloon (dev_balloon.c; docs/PS5_GPU_BALLOON.md): the guest lends 2 MiB windows of its RAM to the controller.  BOOT only (like every device): lkl_dev_balloon_add(ram_bytes) once, when
 * LKL_CTL_BALLOON CONFIG enabled it (lkl_dev_balloon_enabled()).  Returns 0 or a FreeBSD errno (EINVAL, EBUSY exists already / the kernel runs, ENOMEM).  lkl_dev_balloon_ctl serves
 * LKL_CTL_BALLOON (any command, any state; ENXIO without a device); it may sleep (GET waits for the guest). */
int  lkl_dev_balloon_add(lkl_u64 ram_bytes);
int  lkl_dev_balloon_enabled(void);
int  lkl_dev_balloon_ctl(struct lkl_ctl_balloon_args *a);
/* Targets with LKL_TARGET_DMEM_POOL (core/target/ps5/ps5_ram.c): the balloon registers `pin` / `unpin` (guest RAM byte offsets, 4 KiB multiples) at BOOT and clears them at HALT; a pool export over donated RAM pins the lent
 * windows it maps (refused unless every covering window is lent) and PUT of a pinned window is EBUSY until the pool is released. */
void lkl_target_balloon_bind(int (*pin)(lkl_u64 off, lkl_u64 len), void (*unpin)(lkl_u64 off, lkl_u64 len));
int  lkl_dev_balloon_pin(lkl_u64 off, lkl_u64 len);      /* what the pool export calls (host tests too): 0, ENOENT (a covering window is not lent), EINVAL, ENXIO */
void lkl_dev_balloon_unpin(lkl_u64 off, lkl_u64 len);
#if LKL_CORE_TEST
struct lkl_ctl_test_balloon_args;
int  lkl_dev_balloon_test(struct lkl_ctl_test_balloon_args *a);   /* LKL_CTL_TEST_BALLOON (lkl_core_test_abi.h): fill / check / hash lent windows */
#endif

/* Host operations (ioremap/iomem_access of lkl_host_operations). */
void *lkl_dev_ioremap(long addr, int size);
int   lkl_dev_iomem_access(const volatile void *addr, void *val, int size, int write);

struct lkl_dev_stats {
    lkl_u64 blk_read_ops, blk_read_bytes;
    lkl_u64 blk_write_ops, blk_write_bytes;
    lkl_u64 blk_flush_ops;
    lkl_u64 blk_errors;             /* requests completed with IOERR or UNSUP */
    lkl_u64 blk_partial;            /* extra backend calls needed by short transfers */
    lkl_u32 blk_last_errno;         /* Linux errno of the last failed request, 0 if none */
    lkl_u32 ndevices;
    lkl_u32 nworkers;               /* live I/O worker kthreads */
    lkl_u32 nirq_src;               /* live irq sources */
    lkl_u64 net_tx_packets, net_tx_bytes;
    lkl_u64 reserved[4];
};
void lkl_dev_stats(struct lkl_dev_stats *out);

/* FreeBSD errno -> Linux errno (positive); unknown values map to EIO(5).
 * ERESTART/EJUSTRETURN (negative in FreeBSD) map to EINTR(4). */
int  lkl_dev_errno_bsd_to_linux(int bsd_errno);

#endif /* LKL_DEV_H */
