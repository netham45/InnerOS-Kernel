/*
 * dev_internal.h - shared internals of core/dev (all .c files).  Not a contract.
 * Freestanding.  With -DLKL_DEV_TEST the same sources run in the user-space
 * harness core/dev/test/ against mock imports.
 */
#ifndef LKL_DEV_INTERNAL_H
#define LKL_DEV_INTERNAL_H

#include <stddef.h>
#include "lkl_dev.h"
#include "lkl_host.h"      /* lkl_host_irq_src_*, lkl_host_ram_* */

typedef lkl_u8  u8;
typedef lkl_u16 u16;
typedef lkl_u32 u32;
typedef lkl_u64 u64;

#define DEV_PTR_TO_U64(p) ((u64)(unsigned long)(p))
#define DEV_UNUSED __attribute__((unused))

/* malloc(9)/uio constants identical on 11.4 and 14.4 are NOT needed here: the
 * core allocates through host_ops->mem_alloc. */

/* Linux errno values (asm-generic/errno-base.h). */
#define DEV_L_EPERM   1
#define DEV_L_EINTR   4
#define DEV_L_EIO     5
#define DEV_L_ENXIO   6
#define DEV_L_EBADF   9
#define DEV_L_EAGAIN  11
#define DEV_L_ENOMEM  12
#define DEV_L_EACCES  13
#define DEV_L_EFAULT  14
#define DEV_L_EBUSY   16
#define DEV_L_ENODEV  19
#define DEV_L_EINVAL  22
#define DEV_L_EFBIG   27
#define DEV_L_ENOSPC  28
#define DEV_L_ESPIPE  29
#define DEV_L_EROFS   30
#define DEV_L_EOPNOTSUPP 95
#define DEV_L_ENOSYS  38

/* FreeBSD errno values this layer tests for. */
#define DEV_B_EINTR       4
#define DEV_B_ENOMEM      12
#define DEV_B_EINVAL      22
#define DEV_B_ENOSYS      78
#define DEV_B_EOPNOTSUPP  45
#define DEV_B_ERESTART    (-1)

/* ---- environment (dev_env.c) ----------------------------------------------- */
extern const struct lkl_kimports *dev_ki;
extern const struct lkl_kabi *dev_kabi;
extern struct lkl_host_operations *dev_ops;
lkl_thread_t dev_thread_create(void (*f)(void *), void *arg);   /* a device model's worker (lkl_dev_set_worker_create) */
#define DK(f) (dev_ki->f)

void *dev_alloc(unsigned long size);          /* zeroed host mem_alloc; NULL on failure */
void  dev_free(void *p);
void  dev_memset(void *p, int c, unsigned long n);
void  dev_memcpy(void *d, const void *s, unsigned long n);
void *dev_curthread(void);
/* Config-space read: byte-wise relaxed atomic loads, because a device thread may update the config bytes (dev_virtio_config_changed users) while the driver reads them. */
void  dev_cfg_read(void *d, const void *s, unsigned long n);

/* uio field access through the kabi table. */
#define DEV_KABI_OFF_OK(o) ((o) != LKL_KABI_ABSENT)

#define DEV_ATOMIC_LOAD(p)      __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define DEV_ATOMIC_STORE(p, v)  __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define DEV_ATOMIC_ADD(p, v)    __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define DEV_ATOMIC_SUB(p, v)    __atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)

/* statistics, defined in dev_env.c */
extern struct lkl_dev_stats dev_stats;

/* ---- iomem registry (dev_iomem.c) ------------------------------------------- */
struct dev_iomem_ops {
    int (*read)(void *data, int offset, void *res, int size);
    int (*write)(void *data, int offset, void *value, int size);
};
void *dev_iomem_register(void *data, int size, const struct dev_iomem_ops *ops);
void  dev_iomem_unregister(void *base);
void  dev_iomem_reset(void);

/* ---- virtio transport (dev_virtio.c) ------------------------------------------ */
#define DEV_VIRTIO_ID_NET    1
#define DEV_VIRTIO_ID_BLOCK  2
#define DEV_VIRTIO_ID_GPU    16
#define DEV_VIRTIO_ID_INPUT  18
#define DEV_VIRTIO_ID_RAWHID 0x4c4b4801u   /* private: "LKH" 1, dev_rawhid.c <-> kernel/drivers/virtio/virtio_rawhid.c */

struct dev_iovec { void *iov_base; unsigned long iov_len; };   /* struct iovec layout */

#define DEV_VIRTIO_REQ_MAX_BUFS 18     /* MAX_SKB_FRAGS(17) + 2, as in LKL's virtio.c */
#define DEV_VIRTIO_F_INDIRECT_DESC 28

struct dev_vreq {
    u16 buf_count;                      /* descriptors in the chain.  A device that sets dev->bufs_lazy gets the TOTAL here, which may exceed
                                         * DEV_VIRTIO_REQ_MAX_BUFS: buf[]/buf_write[] then hold only the first DEV_VIRTIO_REQ_MAX_BUFS, the rest
                                         * is read with dev_virtio_req_chain().  Every other device gets at most DEV_VIRTIO_REQ_MAX_BUFS (more is a panic). */
    struct dev_iovec buf[DEV_VIRTIO_REQ_MAX_BUFS];
    u8 buf_write[DEV_VIRTIO_REQ_MAX_BUFS];   /* 1 = device-writable descriptor (VRING_DESC_F_WRITE), 0 = device-readable */
    u32 total_len;
    struct dev_vreq *next;              /* device-private (the transport never touches them) */
    void *priv;
};

struct dev_vdev;
struct dev_vdev_ops {
    int  (*check_features)(struct dev_vdev *dev);
    /* Queue a request.  Block: the device owns the request until it calls
     * dev_virtio_req_complete() exactly once (possibly from a worker).  Others
     * complete before returning.  < 0: not queued (the queue stalls). */
    int  (*enqueue)(struct dev_vdev *dev, int q, struct dev_vreq *req);
    void (*shutdown)(struct dev_vdev *dev);   /* before queue teardown; may sleep */
    /* virtio-mmio shared memory region `id` (the SHM_SEL/SHM_LEN/SHM_BASE registers; NULL = the device has none).  0 with the base and the length filled in when the
     * region exists, nonzero when it does not (the register read then returns len = ~0).  Guest register accesses are serialized on SMP; never sleeps. */
    int  (*shm_region)(struct dev_vdev *dev, u32 id, u64 *base, u64 *len);
    /* Optional: the driver wrote [offset, offset + size) of the device config space (after the bytes were stored).  Serialized per device on SMP; never sleeps. */
    void (*config_write)(struct dev_vdev *dev, int offset, int size);
    /* Optional: the driver reset the device (status = 0): requests the device still owns (async devices) are void, their queue is re-initialised.  Serialized against kicks on SMP; never sleeps. */
    void (*reset)(struct dev_vdev *dev);
};

struct dev_vq;
struct dev_vdev {
    u32 device_id, vendor_id;
    u64 device_features;
    u32 device_features_sel;
    u64 driver_features;
    u32 driver_features_sel;
    u32 queue_sel;
    struct dev_vq *queue;
    u32 nqueues;
    u32 int_status;
    u64 irq_t0;                 /* lkl_mw_now() of the first raise after the guest's last acknowledgement: the delivery latency (dev_virtio_irq_acked) */
    u32 status;
    u32 config_gen;
    const struct dev_vdev_ops *ops;
    int irq;                    /* LKL irq number */
    int irq_src;                /* lkl_host_irq_src id, -1 if none */
    void *config_data;
    int config_len;
    void *base;                 /* mmio base returned by dev_iomem_register */
    u32 mmio_id;                /* index in the command line */
    int async;                  /* completions come from worker threads */
    int bufs_lazy;              /* requests may have more descriptors than DEV_VIRTIO_REQ_MAX_BUFS (see struct dev_vreq) */
    u16 max_chain;              /* 0 = transport default; bound a device's lazy chains */
    u32 shm_sel;                /* SHM_SEL register */
    u32 transport;              /* DEV_VIRTIO_MMIO / DEV_VIRTIO_PCI */
    void *pci;                  /* DEV_VIRTIO_PCI: dev_vpci.c state (config space image) */
#ifdef LKL_SMP
    void *reg_lock;             /* transport selectors, config writes, queue setup */
    void *irq_lock;             /* latch and acknowledgement latency bookkeeping */
#endif
    void (*release)(struct dev_vdev *dev);   /* runs when the irq source is released: frees the container */
    struct dev_vdev *next;      /* registry */
};

/* Transport of a device: virtio-mmio (dev_virtio.c, the default) or a modern virtio-PCI function (dev_vpci.c).  The PCI layer of LKL has ONE function. */
#define DEV_VIRTIO_MMIO 0
#define DEV_VIRTIO_PCI  1

/* Registers the device, allocates its irq + irq source and queues, appends the
 * command-line entry.  Returns 0 or a FreeBSD errno (devices can only be added
 * before the kernel runs: EBUSY). */
int  dev_virtio_setup(struct dev_vdev *dev, u32 nqueues, u32 num_max);
/* The same on virtio-PCI: no irq is allocated (pci_ops->irq_init binds the number LKL's PCI layer chose), the command line gets " lkl_pci=<pci_name>"
 * instead of a virtio_mmio.device entry, and the device appears as bus 0 devfn 0.  A second PCI device (or a hot add) returns EBUSY. */
int  dev_virtio_setup_pci(struct dev_vdev *dev, u32 nqueues, u32 num_max, const char *pci_name);
/* Shutdown op, then release the registration.  Frees nothing but its own
 * state; the caller frees `dev` itself (after the irq source released it). */
void dev_virtio_cleanup(struct dev_vdev *dev);

/* Register-file helpers dev_vpci.c shares with the mmio register file (dev_virtio.c).  Queue index `q` must be < dev->nqueues for _get. */
enum { DEV_VQ_NUM_MAX, DEV_VQ_NUM, DEV_VQ_READY, DEV_VQ_DESC, DEV_VQ_AVAIL, DEV_VQ_USED };
u32  dev_virtio_features_read(struct dev_vdev *dev);              /* the device_features_sel word of the device features */
void dev_virtio_features_write(struct dev_vdev *dev, u32 val);    /* the driver_features_sel word of the driver features */
void dev_virtio_status_set(struct dev_vdev *dev, u32 val);        /* drops FEATURES_OK when the negotiation is unacceptable */
void dev_virtio_reset(struct dev_vdev *dev);                      /* PCI device_status = 0 */
u64  dev_virtio_queue_get(struct dev_vdev *dev, u32 q, int field);
int  dev_virtio_queue_set(struct dev_vdev *dev, u32 q, int field, u64 val);   /* 0 or -LKL_EINVAL */

/* ---- virtio-PCI transport (dev_vpci.c) ----------------------------------------------------------------------------------------------------- */
#define DEV_VPCI_BAR0_SIZE 0x4000      /* common cfg @0x0000, ISR @0x1000, device cfg @0x2000, notify @0x3000 */
extern const struct dev_iomem_ops dev_vpci_iomem_ops;
struct lkl_dev_pci_ops;
struct lkl_dev_pci_ops *dev_vpci_pci_ops(void);                   /* installed as host_ops->pci_ops by lkl_dev_init */
int  dev_vpci_attach(struct dev_vdev *dev, const char *name);     /* claims the PCI slot; 0 or a FreeBSD errno (EBUSY: slot taken) */
void dev_vpci_detach(struct dev_vdev *dev);                       /* releases the slot and the PCI state of dev (idempotent) */
void dev_vpci_reset(void);                                        /* registry reset: forget the slot owner */
void dev_virtio_req_complete(struct dev_vreq *req, u32 len);
/* `bytes` written over n requests of one asynchronous queue, in order: published to the driver at once.  Nonzero: the driver wants an interrupt, and the caller owes it
 * dev_virtio_interrupt(), once for any number of completions. */
int dev_virtio_req_complete_all(struct dev_vreq *const *reqs, u32 n, u32 bytes);
/* The interrupt owed.  `here`: on this thread (lkl_host_irq_run's conditions), else on the source's lkl-irq thread. */
void dev_virtio_interrupt(struct dev_vdev *dev, int here);
/* Lock-free peek at a split ring for diagnostics (any thread; values may be torn): the used index the device published, the used_event the driver last wrote
 * (EVENT_IDX: the driver's consumed count after its last get_buf / enable_cb), the avail index, the latched interrupt bits and how long the oldest unacknowledged raise has waited. */
struct dev_vq_peek { u16 used_idx, used_event, avail_idx, last_avail; u32 int_status; u64 irq_pend_ns; };
int dev_virtio_queue_peek(struct dev_vdev *dev, u32 qidx, struct dev_vq_peek *out);
/* The device changed its config space: bumps the generation, latches the config-change interrupt (mmio INT_CONFIG / PCI ISR bit 1) and raises the device irq.
 * Any thread; harmless before the kernel bound the irq (the latch stays set and the driver reads the config when it starts). */
void dev_virtio_config_changed(struct dev_vdev *dev);
#ifdef LKL_SMP
/* Atomically acknowledge interrupt bits and account for the cleared latch. */
u32 dev_virtio_irq_ack(struct dev_vdev *dev, u32 bits);
#else
void dev_virtio_irq_acked(struct dev_vdev *dev, u32 old, u32 cleared);
#endif
/* Copies the descriptors of the request's chain (device-readable AND device-writable, in chain order) into iov[]/write[] (write[i] = 1 for a device-writable
 * descriptor), at most `max`; returns the chain length (copy it with max >= req->buf_count for all).  For devices with bufs_lazy whose chains exceed
 * DEV_VIRTIO_REQ_MAX_BUFS; valid until the request completes.  Re-reads the descriptor table (guest RAM). */
u32  dev_virtio_req_chain(struct dev_vreq *req, struct dev_iovec *iov, u8 *write, u32 max);
struct dev_iovec dev_virtio_req_tail(struct dev_vreq *req);
void dev_virtio_req_slice(struct dev_vreq *req, u32 first, struct dev_iovec *iov, u32 count);
/* Copy a validated device-readable slice before returning its virtqueue head. */
void dev_virtio_req_read(struct dev_vreq *req, u32 first, u32 count, void *dest, u32 bytes);
void dev_virtio_process_queue(struct dev_vdev *dev, u32 qidx);
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
struct dev_vq_cursors {
    u16 avail, last_avail, avail_event, used, used_event;
    u32 irq_status;
};
/* Best-effort sample of a live queue, with qidx < dev->nqueues. Never waits for locks. */
int dev_virtio_queue_cursors(struct dev_vdev *dev, u32 qidx, struct dev_vq_cursors *out);
#endif
struct dev_vdev *dev_virtio_first(void);
int  dev_virtio_ndevices(void);
void dev_virtio_registry_reset(void);

/* ---- block (dev_blk.c) ---------------------------------------------------------- */
#define DEV_BLK_TYPE_READ       0
#define DEV_BLK_TYPE_WRITE      1
#define DEV_BLK_TYPE_FLUSH      4
#define DEV_BLK_TYPE_FLUSH_OUT  5
/* Vendor extension (not in the virtio spec; the stock Linux driver never sets it): a guest that negotiated
 * DEV_BLK_F_FUA may OR this into a WRITE type to ask for "durable when acknowledged".  The bit is in the
 * device-specific range 50..63 (24..41 are transport bits: 40 is VIRTIO_F_RING_RESET, which a guest's
 * virtio core strips).  It is optional: a driver that declines it still gets FEATURES_OK. */
#define DEV_BLK_F_FUA           63
/* Vendor extension: the backing store is solid state.  virtio has no non-rotational feature, so a stock Linux guest sees every virtio-blk disk as rotational (BLK_FEAT_ROTATIONAL:
 * /sys/block/vda/queue/rotational = 1; swap on it is treated as a spinning disk: cluster read-ahead of 8 physically adjacent slots, no per-CPU allocation clusters, no large-folio swap
 * out).  A guest that negotiates this bit clears the flag (kernel/drivers/block/virtio_blk.c).  Optional like FUA. */
#define DEV_BLK_F_NONROT        62
/* Vendor extension, offered by a writable swap disk: the guest hands the device a bitmap in its own memory, one bit per 4 KiB page of the disk, by one request of type
 * DEV_BLK_TYPE_SWAPMAP whose data buffer is the bitmap.  The device sets the bit of every page the guest writes; the guest clears it when its swap code frees the slot.
 * A clear bit means the page's old content is dead, so completing a partly written host block need not read it back.  Optional. */
#define DEV_BLK_F_SWAPMAP       61
#define DEV_BLK_TYPE_SWAPMAP    0x20000001u
#define DEV_BLK_T_FUA           (1u << 30)
#define DEV_BLK_STATUS_OK       0
#define DEV_BLK_STATUS_IOERR    1
#define DEV_BLK_STATUS_UNSUP    2
#define DEV_BLK_MAX_SEGMENTS     254

/* PS5-only, per-disk diagnostics. Queue fields are protected by the disk's
 * host lock; file-backend call counters use relaxed atomics. */
#include "lkl_target.h"
#if LKL_TARGET_PROF_BLK
#define DEV_BLK_PROFILE 1
struct dev_blk_queue_profile {
    u32 q_wt, q_wb, q_flush, q_read;
    u32 peak_wt, peak_wb, peak_flush, peak_all, peak_writers;
    u64 enq_wt, enq_wb, enq_flush, enq_read;
    u64 take_wt, take_wb, take_flush;
    u64 cap_writers, cap_shared, cap_bytes, barrier, overlap, read_first;
    u64 cap_part, read_part_first;
    /* Attributed from the picker's rejection, for waits which both start
     * and end with writes pending. All fields are protected by the disk lock. */
    u64 idle_waits[8], idle_cycles[8];
    u64 idle_ready_sum, idle_running_sum;
    u64 pick_calls, pick_cycles, pick_max_cycles;
};
/* Timings are cycles of the PS5 1599 MHz TSC, sampled every 15 seconds.
 * The first read host call records queue and issue-to-host wait separately. */
struct dev_blk_read_latency {
    u64 n, cycles, max_cycles;
    u64 over_1ms, over_10ms, over_100ms;
    /* Lifetime histogram is never reset by the sampler: lost console lines
     * cannot erase a burst. Buckets are powers of two microseconds. */
    u64 lifetime_n, lifetime_us[32];

};
static inline void
dev_blk_latency_record(struct dev_blk_read_latency *s, u64 cycles)
{
    u64 us = (cycles + 1598u) / 1599u;
    u32 bucket = us > 1 ? 64u - (u32)__builtin_clzll(us - 1) : 0;
    u64 prev = __atomic_load_n(&s->max_cycles, __ATOMIC_RELAXED);

    if (bucket > 31)
        bucket = 31;
    __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->cycles, cycles, __ATOMIC_RELAXED);
    while (prev < cycles && !__atomic_compare_exchange_n(&s->max_cycles, &prev, cycles,
                                                           0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    if (cycles >= 1599000ull)
        __atomic_fetch_add(&s->over_1ms, 1, __ATOMIC_RELAXED);
    if (cycles >= 15990000ull)
        __atomic_fetch_add(&s->over_10ms, 1, __ATOMIC_RELAXED);
    if (cycles >= 159900000ull)
        __atomic_fetch_add(&s->over_100ms, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->lifetime_us[bucket], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->lifetime_n, 1, __ATOMIC_RELAXED);
}
struct dev_blk_part_write {
    u64 calls, bytes, cycles, max_cycles;
};


struct dev_blk_profile {
    struct dev_blk_queue_profile queue;
    u64 host_calls, host_bytes;
    u64 host_le4k, host_le64k, host_le256k, host_gt256k;
    struct dev_blk_read_latency read_queue, read_start, host_read;
    struct dev_blk_read_latency write_queue, host_write;
    u64 read_writers_at_issue, read_writers_at_take;
};
#else
#define DEV_BLK_PROFILE 0
#endif


/* One guest write inside a merged block write: `bytes` at 512-byte `sector`, its data the next `count` entries of
 * dev_blk_req.buf.  Extents are in issue order; where two overlap the later one wins. */
struct dev_blk_wext {
    u64 sector;
    u32 bytes;
    u32 count;
};

/* How urgent a read is, by Linux's ioprio class (the guest's virtio_blk.c sets it): 2 = a realtime thread waits for it, 1 = the guest waits for it, 0 = nobody does yet: it
 * was asked for along with one that somebody waits for. */
static inline u32
dev_blk_urgency(u32 ioprio)
{
    const u32 cls = ioprio >> 13;

    return cls == 1u ? 2u : cls == 3u ? 0u : 1u;
}

struct dev_blk_req {
    u32 type;
    u32 prio;                    /* the guest's ioprio: class << 13 */
    u64 sector;
    struct dev_iovec *buf;
    int count;
    int buf_owned;                       /* backend may consume/mutate these iovec entries */
    int fua;                             /* a WRITE: durable (the touched parts fsynced) before the status is returned */
    const struct dev_blk_wext *wext;     /* a WRITE of a backend with block_bytes: several guest writes, all inside one host part; NULL = one contiguous write of buf at sector */
    u32 nwext;
    struct dev_blk_wtoken *wtok;         /* a WRITE: the backend's token its host calls run under (write_try / write_wait); NULL = the backend takes its own per call */
#if DEV_BLK_PROFILE
    u64 read_issue_tsc, read_take_tsc;
    u8 read_writers_at_issue, read_writers_at_take;
#endif
#if defined(LKL_PF) && LKL_PF
    u64 pf_seq;
    u32 pf_disk, pf_gtid;                /* immutable virtio request correlation through the file backend */
#endif
};

/* The backend's write token (its ticket lives inside). */
struct dev_blk_wtoken {
    u64 opaque[10];
};

/* Host I/O health of one disk. Owned by the disk (struct dev_blk), written by the backend with atomics. */
struct dev_blk_health {
    u32 unit;                           /* registration order: vda, vdb, ... */
    u32 errors;                         /* host I/O calls that failed (reads, writes, fsyncs) */
};

/* Durability state of one disk's host files (backend dur_get), the source of the `blkdiag dur` line.  Times are lkl_mw_now() nanoseconds, 0 = never / none. */
struct dev_blk_dur {
    u64 now_ns;
    u32 parts, dirty_parts;             /* part files / those with a completed write that no successful fsync has covered yet */
    u64 oldest_unsynced_ns;             /* completion time of the oldest such write (0 = none unsynced) */
    u64 last_fsync_ok_ns;               /* the last successful host fsync of any part */
    u64 fsync_n, fsync_err, fsync_lat_sum_us, fsync_lat_max_us;     /* host fsync calls, failed ones, latency of all of them */
    u64 wlog_records, wlog_lines, wlog_holes;                       /* host write/fsync calls logged, wlog lines printed, writes that included a not-yet-known-allocated block */
};

struct dev_blk_backend {
    u64 capacity;                       /* bytes */
    int read_only;
    int write_through;                 /* do not acknowledge a write before the host I/O completes */
    int swap;                          /* volatile swap writes may use the bounded early-ack cache */
    int solid_state;                   /* the backing store is solid state: offer DEV_BLK_F_NONROT */
    /* Nonzero: the backend writes the host file in whole, block_bytes-aligned blocks (a partial block is completed from data it already holds, else read once) and
     * keeps the writes of one block mutually exclusive, so the scheduler treats two writes touching one block as overlapping and may hand the backend one request
     * (wext) carrying every queued write that lies inside the blocks of its first write. */
    u32 block_bytes;
    /* Optional file-backed stripe geometry. Called only under the block
     * queue lock; returns the part containing offset and its remaining bytes
     * before the next host-file boundary. Zero for unstriped backends. */
    u32 stripe_parts;
    u32 (*part_at)(void *ctx, u64 offset, u64 *remaining);
    /* Same locking and striped-only: the byte offset inside that part file at which logical offset lives. Writes of one part at file-adjacent offsets
     * (stripe k and k+parts) may share a host call. */
    u64 (*part_off)(void *ctx, u64 offset);
    /* Optional (swap disks): the guest's live-page bitmap (DEV_BLK_F_SWAPMAP). */
    void (*swapmap)(void *ctx, u64 *bits);
    /* Optional: whether a read needs no host call (the block cache holds it).  Called under the scheduler's lock. */
    int  (*read_cached)(void *ctx, u64 offset, u64 len);
    /* Optional, writable backends: the write token a worker takes before it picks a write (the backend's cap on host writes); the request then carries it in wtok.
     * write_try never waits; write_wait queues first come, first served (`urgent`: FUA or a non-swap disk, ahead of swap). */
    int  (*write_try)(void *ctx, struct dev_blk_wtoken *t, int urgent);
    void (*write_wait)(void *ctx, struct dev_blk_wtoken *t, int urgent);
    void (*write_put)(void *ctx, struct dev_blk_wtoken *t);
    /* Run in a worker kthread. Return a DEV_BLK_STATUS_*. */
    int  (*request)(void *ctx, struct dev_blk_req *req);
    /* Called once by dev_blk_add before any request: the disk's health record, which outlives every request. */
    void (*health_bind)(void *ctx, struct dev_blk_health *health);
#if DEV_BLK_PROFILE
    /* Optional one-time link to per-disk counters for individual host calls. */
    void (*profile_bind)(void *ctx, struct dev_blk_profile *profile);
    void (*parts_line)(void *ctx, u32 disk_unit);
#endif
    /* Optional.  The write log's flush (dev_blk_wlog_tick calls it every sampler pass; force = the teardown flush): seals and prints the pending `ps5: blk wlog` line once it is
     * 1 s old (or at once with force).  dur_get: the durability snapshot behind `blkdiag dur`. */
    void (*wlog_flush)(void *ctx, int force);
    void (*dur_get)(void *ctx, struct dev_blk_dur *out);
    /* Optional.  Called on the adding thread once the device is registered and the
     * workers run (the file backend installs its descriptor here).  Nonzero =
     * FreeBSD errno: the device is torn down and dev_blk_add() returns it. */
    int  (*open)(void *ctx);
    /* Optional.  Run once in a worker kthread before the workers stop (descriptor
     * close needs the kproc table, i.e. a thread of the kproc). */
    void (*close)(void *ctx);
    /* Optional.  Run once in the same worker right before close, after every worker I/O has ended: makes every write the backend completed durable (fsync of each part with
     * writes since its last sync).  Returns the number of parts that could not be synced (0 = all durable). */
    u32  (*sync)(void *ctx);
    /* Frees ctx.  Runs on whichever thread drops the last reference of the device's
     * irq source (not necessarily a worker). */
    void (*release)(void *ctx);
    void *ctx;
};

#define DEV_BLK_WORKERS 5               /* four bulk calls plus one reserved short-read worker */
/* Concurrent host calls on one striped disk: workers, so writes, fan-out pieces of wide requests, flush
 * pieces and the short-read lane together.  The PS5 /data probes measured 3-8 concurrent writers
 * (per-file serialisation; more in flight only adds latency at the ~30-66 MB/s BFS ceiling), and three of
 * the four no-precursor console crashes ended with 19-36 in-kernel pwritev calls in flight.  Never above
 * what was measured. */
#define DEV_BLK_STRIPE_HOST_CALLS 8u
/* Extra read-only workers per disk (on top of the 5 legacy / up to 8 striped ones; the 32-bit idle word caps a disk at 32 threads).  Never a writer: the write caps above are unchanged.  They serve
 * cache hits and wait for the gate's turn (dev_blk_cache.inc: 24 blocks of host reads over all disks); more reads than that in the host only wait there.  `blk_read_lanes=N` on the guest command
 * line overrides it. */
#define DEV_BLK_READ_LANES 6u
#ifdef LKL_DEV_TEST
#define DEV_BLK_QUEUE_DEPTH 1024              /* the host harness queues a few hundred requests with direct descriptors */
#else
#define DEV_BLK_QUEUE_DEPTH 128               /* ring entries; each indirect request uses one.  The guest uses 64 tags a queue (virtio_blk.c) */
#endif
#define DEV_BLK_WB_JOBS 128                    /* cached writes retained after their ring entries have been returned */
#define DEV_BLK_WB_MAXREQ 65536u               /* root's write-back limit */
#define DEV_BLK_BATCH_BYTES (4u << 20)         /* maximum gathered host write, using up to DEV_BLK_MAX_SEGMENTS vectors */
#define DEV_BLK_BFS_BLOCK_BYTES 65536u         /* BFS block: the file backend's host writes are whole blocks aligned to it */

/* Takes ownership of be->ctx in every case: on success or failure it is released
 * exactly once through be->release (after be->close ran in a worker, when the
 * workers were running and the core is not DEAD). */
int  dev_blk_add(const struct dev_blk_backend *be, u32 nqueues, int *id_out);
void dev_blk_fini(void);
/* Zeroed memory for the disk device's buffers: from the donated RAM's device region (core/host/host_mem.c) where there is one, else from the host heap.  dev_blk_free
 * takes either. */
void *dev_blk_alloc(unsigned long size);
void dev_blk_free(void *p);
#if LKL_CORE_TEST
/* dev_blk_model.inc: block commands the modelled Sony filesystem has issued. */
struct dev_blk_model_stats {
    u64 read_cmds, ahead_cmds, map_reads, map_waits, map_puts, map_wrong, write_cmds;
    u64 reading, reading_peak;          /* 64 KiB blocks of host reads under way (read-ahead included), now and at most */
};
void dev_blk_model_stats(struct dev_blk_model_stats *out);
void dev_blk_model_peak_reset(void);
void dev_blk_model_reset(void);
#endif
/* Seal and print every disk's pending write-log line that is 1 s old.  Called each pass of the PS5 profile sampler (core/target/ps5/ps5_prof.c), which runs until before device teardown. */
void dev_blk_wlog_tick(void);

/* ---- file backend (dev_blk_file.c) -------------------------------------------------- */
int  dev_blk_file_open(void *boot_td, const struct lkl_boot_disk *disk,
                       struct dev_blk_backend *out);

/* ---- net (dev_net.c) ---------------------------------------------------------------- */
void dev_net_fini(void);

/* ---- gpu (dev_gpu.c) ------------------------------------------------------------------ */
void dev_gpu_fini(void);
/* ---- input (dev_input.c) ---------------------------------------------------------------- */
void dev_input_fini(void);
#if LKL_TARGET_GPU_CTX_TRACE
void dev_input_trace_window(void);          /* one ring line per input device that moved since its last line (called by the gpu worker's trace window) */
#endif

/* ---- raw HID (dev_rawhid.c) ------------------------------------------------------------- */
void dev_rawhid_fini(void);             /* waits for API calls in progress, then removes the device */

/* ---- snd (dev_snd.c) ------------------------------------------------------------------ */
void dev_snd_fini(void);

#endif /* LKL_DEV_INTERNAL_H */
