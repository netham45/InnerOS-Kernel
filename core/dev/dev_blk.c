/*
 * dev_blk.c - virtio-blk device over a pluggable backend.
 *
 * Ported from LKL tools/lkl/lib/virtio_blk.c: host-op kthreads serve queued
 * jobs without a CPU lease; completions publish used rings and raise irqs.
 * Legacy disks keep five workers. Striped disks scale by host part (up to the
 * 128 admitted-write limit), retain a reserved short-read lane and add
 * DEV_BLK_READ_LANES read-only workers.  A kick wakes one idle worker (idle_mask, a private
 * wake word per worker); fan-out parents wait on fan_kick.
 *
 * Ordering: disjoint writes can run concurrently, overlapping writes keep issue order, and FLUSH is a write barrier in both directions. Reads can run alongside both, except that a
 * read never starts while an incomplete write overlaps its range.
 * Prefer eligible reads over queued bursts of writes, and leave a worker available to start them even at full write depth.
 * Block backend (dev_blk_backend.block_bytes, the file backend's 64 KiB BFS block): the backend rewrites whole blocks, so two writes in one block are ordered like overlapping
 * ones (ord_lo/ord_hi), and the write a worker picks takes along every queued write inside the blocks it covers (blk_pick_write), up to the next FLUSH, as extents of one host call.
 *
 * Write-back cache (LKL_TARGET_BLK_WB_BYTES != 0; PS5 only, docs/PS5_BLK_WRITEBACK.md):
 * directly admitted writes up to DEV_BLK_WB_MAXREQ bytes are copied into a
 * bounded ring and ACKed to the guest. Swap gets its own 8 MiB ring with at
 * most 2048 cached heads; old data is never returned on a cache hit or after
 * a deferred host error. Root retains its 4 MiB cache and 128-head limit.
 * Parked/oversize writes stay write-through, and overlap and FLUSH still
 * order all requests. HALT / DEAD drain acknowledged bytes before close.
 */
#include "dev_internal.h"
#include "lkl_mw.h"
#include "lkl_ft.h"
#include "lkl_target.h"

extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt);
__attribute__((weak)) unsigned long lkl_core_user_option(const char *key, unsigned long dflt) { (void)key; return dflt; }   /* boot.c overrides it; host tests use this default */

/* Read-only workers of a disk (idle_mask is one 32-bit word: worker_limit + lanes <= 32).  `blk_read_lanes=N` on the guest command line overrides DEV_BLK_READ_LANES. */
static u32
blk_read_lanes(u32 worker_limit)
{
    unsigned long n = lkl_core_user_option("blk_read_lanes", DEV_BLK_READ_LANES);

    return n > 32u - worker_limit ? 32u - worker_limit : (u32)n;
}
#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
extern u32 lkl_pf_blk_gtid(void);        /* valid on this synchronous virtio notify path */
enum {
#define PF_KIND(name, value, fields) name = value,
#include "lkl_pf_kinds_mem.h"
#undef PF_KIND
};
#endif

extern int lkl_printf(const char *fmt, ...);        /* the core log ring (host_log.c); mocked by the host tests */

__attribute__((weak)) void *lkl_host_devbuf_alloc(unsigned long size) { (void)size; return NULL; }    /* host_mem.c */
__attribute__((weak)) int lkl_host_devbuf_owns(const void *p) { (void)p; return 0; }

void *
dev_blk_donated(unsigned long size)
{
    void *p = lkl_host_devbuf_alloc(size);

    if (p != NULL)
        dev_memset(p, 0, size);
    return p;
}

void *
dev_blk_alloc(unsigned long size)
{
    void *p = dev_blk_donated(size);

    return p != NULL ? p : dev_alloc(size);
}

void
dev_blk_free(void *p)
{
    if (p != NULL && !lkl_host_devbuf_owns(p))
        dev_free(p);
}

#define VIRTIO_BLK_F_SEG_MAX 2
#define VIRTIO_BLK_F_RO     5
#define VIRTIO_BLK_F_FLUSH  9
#define VIRTIO_BLK_F_MQ     12
#define BLK_CONFIG_LEN      96          /* sizeof(struct virtio_blk_config) of the pinned kernel */
#define BLK_CONFIG_SEG_MAX  12          /* offsetof(struct virtio_blk_config, seg_max) */
#define BLK_CONFIG_NQUEUES  34          /* offsetof(struct virtio_blk_config, num_queues) */

struct blk_outhdr {                     /* struct virtio_blk_outhdr, little endian */
    u32 type;
    u32 ioprio;
    u64 sector;
};

struct blk_job;
struct blk_part_link {
    struct blk_part_link *next;
    struct blk_job *job;
    u32 part;
};

struct blk_job {
    struct blk_job *next;               /* the queue (issue order) / the free list */
    struct blk_job *write_prev;         /* O(1) removal from the ordered write list */
    struct dev_vreq *req;               /* NULL once the guest was answered (a cached write) */
    struct dev_blk_req io;
    u8 *status;
    u64 sec_lo, sec_hi;                 /* a write: the sectors [lo, hi) it covers */
    u64 ord_lo, ord_hi;                 /* the same widened to whole backend blocks: two writes in one block are ordered like overlapping ones (the backend rewrites the block) */
    u64 seq, epoch;                     /* cross-vq observation order and flush generation */
    struct blk_job *run_next;           /* writes and flushes a worker has taken and not completed */
    struct blk_job *batch_next;         /* the writes merged into this host call, in sector order (this job is the head) */
    struct blk_part_link part_link[2];  /* ordinary <=two-stripe writes, no per-request allocation */
    u8 part_links;                      /* wider requests retain the ordered-scan fallback */
    union {
        struct blk_job *wb_next;        /* cached write ring order */
        struct blk_job *park_next;      /* unadmitted write head per virtqueue */
        struct blk_job *read_next;      /* accepted read in host I/O */
    };
    int is_read, is_flush;
    int admitted, publishing;           /* admitted write budget / WB producer still copying */
    struct blk_job *fan_next;           /* active stripe fan-outs (under disk lock) */
    u64 fan_next_byte, fan_bytes;
    u32 fan_inflight;
    int fan_error;
    int cached;                         /* a write whose data lives in the ring and whose request was already completed */
    int wb_done;                        /* host wrote it, but older writes may still pin its ring space */
    u16 cache_readers;                  /* pinned read overlays keep an acknowledged WB entry in its ring slot */
    u32 qidx, wb_off, write_bytes, read_bytes; /* ring offset when cached; host-call byte budgets */
    u64 ft_enq;                         /* TSC when the lease holder queued it (function timers) */
    u64 wb_ns;                          /* swap ring entry: dev_ops->time() when it was queued (linger age), 0 = none */
    u8 ft_dirty;                        /* a read that was skipped at least once because a write touching its sectors was incomplete (function timers: where the read's queue wait went) */
};

#define BLK_DIRTY_BUCKETS 1024u         /* 64 KiB buckets are a fast negative filter for read/write overlap */
#define BLK_BUCKET_SHIFT 7
#define BLK_READ_BURST 8u               /* give a runnable writer (including FLUSH) a turn */
#define BLK_SMALL_READ_BYTES (128u << 10) /* includes observed 72 KiB executable refault */
#define BLK_BULK_READ_BYTES (16u << 20)   /* host bulk-read calls, one oversize request alone */
#define BLK_MIXED_BATCH_BYTES (256u << 10)
#define BLK_ADMIT_WRITE_JOBS 128u       /* queued plus running, including acknowledged WB obligations */
#define BLK_SWAP_ADMIT_WRITE_JOBS DEV_BLK_SWAP_WB_JOBS
#define BLK_SWAP_ADMIT_WRITE_BYTES (8u << 20)
#define BLK_SWAP_WB_MULTIPLIER 2u       /* 4 MiB root ring -> 8 MiB bounded volatile swap ring */
#define BLK_ADMIT_WRITE_BYTES (8u << 20)
#define BLK_MERGE_SCAN 512u             /* queued writes examined for ones that fall inside the blocks of a picked write */
#define BLK_COALESCE_SCAN 128u          /* queued writes examined, per pass, for ones file-adjacent to a picked write inside its part */
#define BLK_COALESCE_PASSES 8u          /* a taken write can make another adjacent; bounded so the pick stays short */
#define BLK_LINGER_NS 2000000ull        /* an ACKed swap write waits this long for neighbours that share its host block */
#define BLK_SPLIT_MAX 4u                /* pieces one swap ring write is cut into at stripe boundaries */
#define BLK_IDLE_MS 5000u               /* safety bound of an idle wait; every producer wakes a worker, so this is not a poll */

struct blk_queue {
    struct blk_job *first, *last;
};
struct blk_part_queue {
    struct blk_part_link *first, *last;
    struct blk_job *piece_owner;        /* at most one host call per part */
    u32 ready_next;
    int listed;
};


struct blk_worker {
    struct dev_blk *disk;
    lkl_thread_t thread;
    u32 wake;                           /* this worker's private wake word: a kick bumps the word of ONE idle worker */
    u32 idx;
    int read_only;                      /* read lane: never takes a write, a FLUSH piece or a piece of a write (as the parent of a wide read it runs read pieces only, blk_piece_take) */
    struct dev_iovec vec[DEV_BLK_MAX_SEGMENTS];
    struct blk_job *cache_pins[DEV_BLK_SWAP_WB_JOBS]; /* persistent worker storage, not a kernel-thread stack array */
    struct dev_iovec piece_vec[DEV_BLK_MAX_SEGMENTS];
    struct dev_blk_wext ext[DEV_BLK_MAX_SEGMENTS];   /* the guest writes of a merged block write */
};

struct blk_parked {
    struct blk_job *first, *last;
    u32 count, ready_jobs, admitted_jobs, admitted_bytes;
};

struct dev_blk {
    struct dev_vdev dev;
    u8 config[BLK_CONFIG_LEN];
    struct dev_blk_backend be;
    void *lock;                         /* lkl_host_hlock (non-unwinding): queue, order, flags; every section is a few instructions */
    u32 idle_mask;                      /* bit per worker that is (about to be) asleep; a kick claims one */
    struct blk_job *fanouts;            /* admitted parents retain all scheduler reservations */
    u32 fan_kick;                       /* bumped (then woken to all) when a fan-out piece ended: the parents wait on it */
    u32 done;                           /* bumped (then lkl_host_wake) when an open/close request or a cache drain finished */
    struct blk_queue small_reads, reads, writes;
    struct blk_job *available, *running, *active_reads, *first_flush;
    struct blk_parked parked[LKL_BOOT_MAX_CPUS];
    u64 next_seq, epoch;
    u32 nqueues, next_parked_q, next_write_q, posted, parked_jobs, admitted_jobs, admitted_bytes;
    u32 admit_job_limit, admit_byte_limit, wb_job_limit;
    u32 readers, bulk_readers, writers; /* active worker calls; one slot reserved for small reads */
    u32 borrowers;                      /* idle workers running a fan-out piece (outside readers/writers) */
    u32 worker_limit, writer_limit;
    u32 read_lanes;                     /* extra read-only workers on top of worker_limit */
    u64 linger_deadline;                /* earliest ns at which a lingering swap write becomes eligible, 0 = none (under lock) */
    struct blk_job **part_writer;         /* [be.stripe_parts], protected by lock */
    struct blk_part_queue *part_queues;
    u32 ready_part_first, ready_part_last, wide_queued;
    u32 active_read_bytes, active_write_bytes;
    u32 read_streak;                     /* priority reads selected while a writer was queued */
    int stopping;
    int swap_cache, swap_err;           /* deferred swap loss is sticky for reads, even after a FLUSH */
    u32 sync_failed;                    /* parts whose teardown fsync failed (set by the closing worker) */
    int close_req;                      /* 0 none, 1 requested, 2 running, 3 done */
    int open_req;                       /* same states: backend open() runs on a worker (its curthread is a thread of the kproc) */
    int open_err;
    int nworkers;
    u32 ft_inflight;                    /* queued + in service, for the "#blk.qdepth" value site */
#if DEV_BLK_PROFILE || (defined(LKL_PF) && LKL_PF)
    u32 disk_unit;                       /* block registration order: vda, vdb, ... */
#endif
#if DEV_BLK_PROFILE
    struct dev_blk_profile profile;
#endif
    /* write-back cache (all under lock) */
    u8 *wb_buf;                         /* the ring; NULL = write-through only */
    u32 wb_size, wb_head, wb_tail;      /* tail = ring offset of the oldest live cached write */
    u32 wb_live;                        /* cached writes not yet written to the host */
    struct blk_job *wb_first, *wb_last;
    int wb_err;                         /* deferred write failure: sticky, fails every FLUSH for the device's life; swap also latches swap_err */
    u64 wb_cached_total, wb_cached_bytes, wb_written_bytes;     /* cached writes accepted / their bytes / bytes the host calls have written (the drain proof at teardown) */
    u32 wb_errs;                        /* deferred host writes that failed */
    struct dev_blk_health health;       /* host I/O error count, set by the backend */
    u64 *swapmap;                       /* the guest's live-page bits (DEV_BLK_F_SWAPMAP), NULL until it sends them */
    u16 dirty[BLK_DIRTY_BUCKETS];
    struct blk_worker inline_workers[DEV_BLK_WORKERS];
    struct blk_worker *workers;
    struct dev_blk *next_blk;
    struct blk_job jobs[];              /* one per possible live chain plus the independent write-back pool */
};

static struct dev_blk *blk_list;
#if DEV_BLK_PROFILE
static void blk_dur_line(struct dev_blk *b);
#endif
#if DEV_BLK_PROFILE
enum blk_idle_reason {
    BLK_IDLE_ADMISSION,
    BLK_IDLE_WRITER_CAP,
    BLK_IDLE_SHARED_CAP,
    BLK_IDLE_BYTE_CAP,
    BLK_IDLE_PART_BUSY,
    BLK_IDLE_OVERLAP,
    BLK_IDLE_BARRIER,
    BLK_IDLE_UNEXPLAINED,
};
#endif
static u32 blk_disk_unit;
#if defined(LKL_PF) && LKL_PF

static inline u64
blk_pf_start(u64 tsc)
{
    u64 t;

    if (!lkl_pf_active())
        return 0;
    t = tsc ? lkl_pf_tsc_ns(tsc) : lkl_pf_now_ns();
    return t && lkl_pf_on(t) ? t : 0;
}

static inline u32
blk_pf_tid(u32 gtid)
{
    return gtid ? gtid : lkl_pf_btid();
}

static void
blk_pf_complete(const struct dev_blk *b, u64 seq, u32 gtid, u64 tsc, unsigned status)
{
    u64 t = blk_pf_start(tsc);

    if (t)
        lkl_pf_rec(MEM_BLK_COMPLETE, blk_pf_tid(gtid), t, t, seq, b->disk_unit, status);
}

/* The backend span is common to each request in a merged write. True
 * kern_preadv spans are nested in it, and a swap cache hit never enters it. */
static inline int
blk_backend_request(struct dev_blk *b, const struct blk_job *first, struct dev_blk_req *io)
{
    u64 t0 = blk_pf_start(0);
    int result = b->be.request(b->be.ctx, io);

    if (t0) {
        u64 t1 = lkl_pf_now_ns();

        for (const struct blk_job *j = first; j; j = j->batch_next)
            lkl_pf_rec(MEM_BLK_BACKEND, blk_pf_tid(j->io.pf_gtid), t0, t1,
                       j->seq, b->disk_unit, (u32)result);
    }
    return result;
}

static void
blk_pf_abort(const struct dev_blk *b, u64 seq, u32 gtid, unsigned status)
{
    u64 t = blk_pf_start(0);

    if (t)
        lkl_pf_rec(MEM_BLK_ABORT, blk_pf_tid(gtid), t, t, seq, b->disk_unit, status);
}
#else
#define blk_backend_request(b, first, io) ((b)->be.request((b)->be.ctx, (io)))
#endif
#if DEV_BLK_PROFILE

/* Called only with b->lock held. Count individual requests, not host batches. */
static void
blk_profile_enqueue(struct dev_blk *b, const struct blk_job *j, u32 depth)
{
    struct dev_blk_queue_profile *p = &b->profile.queue;

    if (j->is_read) {
        p->q_read++;
        p->enq_read++;
    } else if (j->is_flush) {
        if (++p->q_flush > p->peak_flush)
            p->peak_flush = p->q_flush;
        p->enq_flush++;
    } else if (j->cached) {
        if (++p->q_wb > p->peak_wb)
            p->peak_wb = p->q_wb;
        p->enq_wb++;
    } else {
        if (++p->q_wt > p->peak_wt)
            p->peak_wt = p->q_wt;
        p->enq_wt++;
    }
    if (depth > p->peak_all)
        p->peak_all = depth;
}

static void
blk_profile_take(struct dev_blk *b, const struct blk_job *j)
{
    struct dev_blk_queue_profile *p = &b->profile.queue;

    if (j->is_read)
        p->q_read--;
    else if (j->is_flush) {
        p->q_flush--;
        p->take_flush++;
    } else if (j->cached) {
        p->q_wb--;
        p->take_wb++;
    } else {
        p->q_wt--;
        p->take_wt++;
    }
}
#endif


/* Function timers (docs/PS5_FN_TIMERS.md).  The stamps of one request: enq (queued by the lease holder), take (a worker took it), done (the backend finished the host file io), end (used ring
 * updated, interrupt raised): blk.submit_to_host = enq..take, blk.rd/wr/flush = take..done by size class, blk.complete_to_irq = done..end, blk.total = enq..end. */
static void
blk_ft_end(u32 type, u32 bytes, lkl_u64 enq, lkl_u64 take, lkl_u64 done, lkl_u64 end, u32 dirty)
{
    LKL_FT_SPAN("blk.submit_to_host", enq, take);
    /* the queue wait by request type: a read that never met a dirty write, a read held back by one, a flush (waits for every cached write ahead of it), a write that bypassed the cache */
    if (type == DEV_BLK_TYPE_READ) {
        if (dirty)
            LKL_FT_SPAN("blk.qw_rd_dirty", enq, take);
        else
            LKL_FT_SPAN("blk.qw_rd_free", enq, take);
    } else if (type == DEV_BLK_TYPE_WRITE) {
        LKL_FT_SPAN("blk.qw_wr", enq, take);
    } else {
        LKL_FT_SPAN("blk.qw_flush", enq, take);
    }
    LKL_FT_SPAN("blk.complete_to_irq", done, end);
    LKL_FT_SPAN("blk.total", enq, end);
    if (type == DEV_BLK_TYPE_READ) {
        if (bytes <= 16384u) {
            LKL_FT_SPAN("blk.rd<=16k", take, done);
        } else if (bytes <= 262144u) {
            LKL_FT_SPAN("blk.rd<=256k", take, done);
        } else {
            LKL_FT_SPAN("blk.rd>256k", take, done);
        }
    } else if (type == DEV_BLK_TYPE_WRITE) {
        if (bytes <= 16384u) {
            LKL_FT_SPAN("blk.wr<=16k", take, done);
            if (bytes <= 4096u)
                LKL_FT_SPAN("blk.wr<=4k", take, done);
        } else if (bytes <= 262144u) {
            LKL_FT_SPAN("blk.wr<=256k", take, done);
        } else {
            LKL_FT_SPAN("blk.wr>256k", take, done);
        }
    } else {
        LKL_FT_SPAN("blk.flush", take, done);
    }
}

static int
blk_check_features(struct dev_vdev *dev)
{
    const u64 optional = (1ull << VIRTIO_BLK_F_SEG_MAX) | (1ull << VIRTIO_BLK_F_MQ) |
                         (1ull << DEV_VIRTIO_F_INDIRECT_DESC) | (1ull << DEV_BLK_F_FUA) | (1ull << DEV_BLK_F_NONROT) |
                         (1ull << DEV_BLK_F_SWAPMAP);

    return (dev->driver_features | (dev->device_features & optional)) == dev->device_features ? 0 : -LKL_EINVAL;
}

static void
blk_dirty_add(struct dev_blk *b, u64 lo, u64 hi, int d)
{
    u64 k;

    for (k = lo >> BLK_BUCKET_SHIFT; k <= (hi - 1) >> BLK_BUCKET_SHIFT && k - (lo >> BLK_BUCKET_SHIFT) < BLK_DIRTY_BUCKETS; k++)
        b->dirty[k % BLK_DIRTY_BUCKETS] = (u16)(b->dirty[k % BLK_DIRTY_BUCKETS] + d);
}

static int
blk_dirty_hit(const struct dev_blk *b, u64 lo, u64 hi)
{
    u64 k;

    for (k = lo >> BLK_BUCKET_SHIFT; k <= (hi - 1) >> BLK_BUCKET_SHIFT && k - (lo >> BLK_BUCKET_SHIFT) < BLK_DIRTY_BUCKETS; k++)
        if (b->dirty[k % BLK_DIRTY_BUCKETS] != 0)
            return 1;
    return 0;
}

/* Under b->lock: ring space of `len` bytes (FIFO: freed in allocation order), or -1.  `live` disambiguates empty from full. */
static long
blk_wb_alloc(struct dev_blk *b, u32 len)
{
    long off = -1;

    if (b->wb_buf == NULL || len == 0 || len > b->wb_size)
        return -1;
    if (b->wb_live == 0)
        b->wb_head = b->wb_tail = 0;
    if (b->wb_head >= b->wb_size)
        b->wb_head = 0;
    if (b->wb_live > 0 && b->wb_head <= b->wb_tail) {           /* wrapped (or full): the free space is [head, tail) */
        if (b->wb_tail - b->wb_head >= len) {
            off = b->wb_head;
            b->wb_head += len;
        }
    } else if (b->wb_size - b->wb_head >= len) {               /* free: [head, size) and [0, tail) */
        off = b->wb_head;
        b->wb_head += len;
    } else if (b->wb_tail >= len) {
        off = 0;
        b->wb_head = len;
    }
    return off;
}

static int
blk_overlaps(const struct blk_job *a, const struct blk_job *b)
{
    return a->sec_lo < b->sec_hi && b->sec_lo < a->sec_hi;
}

/* Two writes (or a write and a FLUSH) that must keep their issue order: they touch one backend block, or sector range when the backend has no blocks. */
static int
blk_wconflict(const struct blk_job *a, const struct blk_job *b)
{
    return a->ord_lo < b->ord_hi && b->ord_lo < a->ord_hi;
}

/* No write may pass an older overlapping write, even one still in the queue. */
static int
blk_write_blocked(const struct blk_job *running, const struct blk_job *older, const struct blk_job *job)
{
    for (const struct blk_job *r = running; r != NULL; r = r->run_next)
        if (blk_wconflict(r, job))
            return 1;
    for (; older != NULL && older != job; older = older->next)
        if (blk_wconflict(older, job))
            return 1;
    return 0;
}

/* All file-part ownership is acquired atomically under b->lock, before a
 * worker calls the host. A request may span several stripes or grow sets;
 * walking all of them preserves one active writer per physical file. A large
 * request may revisit a part, in which case the same batch head owns it. */
static int
blk_part_access(struct dev_blk *b, const struct blk_job *j,
                struct blk_job *owner, int action)
{
    u64 offset = j->sec_lo * 512, left = j->write_bytes;

    if (b->part_writer == NULL || left == 0 ||
        offset > b->be.capacity || left > b->be.capacity - offset)
        return 1;                       /* invalid I/O is rejected by the backend */
    while (left != 0) {
        u64 available = 0;
        u32 part = b->be.part_at(b->be.ctx, offset, &available);
        struct blk_job **slot;

        if (part >= b->be.stripe_parts || available == 0)
            return 0;                   /* broken geometry must not reach host I/O */
        slot = &b->part_writer[part];
        if (action == 0) {
            if (*slot != NULL && *slot != owner)
                return 0;
        } else if (action == 1) {
            *slot = owner;
        } else if (*slot == owner) {
            *slot = NULL;
        }
        if (available > left)
            available = left;
        offset += available;
        left -= available;
    }
    return 1;
}

static int
blk_single_part(struct dev_blk *b, const struct blk_job *j, u32 *part)
{
    u64 available = 0;

    if (b->part_writer == NULL || j->write_bytes == 0)
        return 0;
    *part = b->be.part_at(b->be.ctx, j->sec_lo * 512, &available);
    return *part < b->be.stripe_parts && available >= j->write_bytes;
}
/* Ordinary swap writes touch at most two stripe files. Keep them in each
 * file's issue-order queue; workers select idle files, not thousands of busy
 * global heads. Oversized requests retain the existing ordered scan. */
static void
blk_part_ready(struct dev_blk *b, u32 part)
{
    struct blk_part_queue *q = &b->part_queues[part];
    struct blk_job *j = q->first != NULL ? q->first->job : NULL;

    if (q->listed || j == NULL || !j->admitted || j->publishing ||
        b->part_writer[part] != NULL ||
        (b->first_flush != NULL && j->seq >= b->first_flush->seq))
        return;
    q->listed = 1;
    q->ready_next = ~0u;
    if (b->ready_part_last != ~0u)
        b->part_queues[b->ready_part_last].ready_next = part;
    else
        b->ready_part_first = part;
    b->ready_part_last = part;
}

static void
blk_parts_refresh(struct dev_blk *b)
{
    if (b->part_queues != NULL)
        for (u32 part = 0; part < b->be.stripe_parts; part++)
            blk_part_ready(b, part);
}

static void
blk_parts_enqueue(struct dev_blk *b, struct blk_job *j)
{
    u64 off = j->sec_lo * 512, left = j->write_bytes;
    u32 parts[2], n = 0;

    if (b->part_queues == NULL)
        return;
    while (left != 0 && n < 2) {
        u64 available = 0;
        u32 part = b->be.part_at(b->be.ctx, off, &available);

        if (part >= b->be.stripe_parts || available == 0 || (n != 0 && part == parts[0]))
            break;
        parts[n++] = part;
        if (available > left)
            available = left;
        off += available;
        left -= available;
    }
    if (left != 0 || n == 0) {
        b->wide_queued++;
        return;
    }
    j->part_links = (u8)n;
    for (u32 i = 0; i < n; i++) {
        struct blk_part_queue *q = &b->part_queues[parts[i]];
        struct blk_part_link *link = &j->part_link[i];

        link->next = NULL;
        link->job = j;
        link->part = parts[i];
        if (q->last != NULL)
            q->last->next = link;
        else
            q->first = link;
        q->last = link;
        blk_part_ready(b, parts[i]);
    }
}

static void
blk_parts_unlink(struct dev_blk *b, struct blk_job *j)
{
    if (b->part_queues == NULL)
        return;
    if (j->part_links == 0) {
        b->wide_queued--;
        return;
    }
    for (u32 i = 0; i < j->part_links; i++) {
        struct blk_part_link *link = &j->part_link[i];
        struct blk_part_queue *q = &b->part_queues[link->part];
        struct blk_part_link **pp = &q->first, *prev = NULL;

        while (*pp != link) {
            prev = *pp;
            pp = &prev->next;
        }
        *pp = link->next;
        if (q->last == link)
            q->last = prev;
        blk_part_ready(b, link->part);
    }
    j->part_links = 0;
}

static u32
blk_ready_pop(struct dev_blk *b)
{
    u32 part = b->ready_part_first;
    struct blk_part_queue *q = &b->part_queues[part];

    b->ready_part_first = q->ready_next;
    if (b->ready_part_first == ~0u)
        b->ready_part_last = ~0u;
    q->listed = 0;
    return part;
}


/* A host file with a short read already in progress must not start another
 * write. The normal picker gives queued short reads first turn; this protects
 * their host call from the next worker that becomes free. */
static int
blk_part_short_read_active(struct dev_blk *b, const struct blk_job *write)
{
    for (const struct blk_job *r = b->active_reads; r != NULL; r = r->read_next) {
        u64 offset = r->sec_lo * 512, left = r->read_bytes;

        if (left == 0 || left > BLK_SMALL_READ_BYTES ||
            offset > b->be.capacity || left > b->be.capacity - offset)
            continue;
        while (left != 0) {
            u64 available = 0;
            u32 part = b->be.part_at(b->be.ctx, offset, &available);
            u64 woff = write->sec_lo * 512, wleft = write->write_bytes;

            if (part >= b->be.stripe_parts || available == 0)
                break;
            while (wleft != 0) {
                u64 wavailable = 0;
                u32 wpart = b->be.part_at(b->be.ctx, woff, &wavailable);

                if (wpart == part)
                    return 1;
                if (wpart >= b->be.stripe_parts || wavailable == 0)
                    break;
                if (wavailable > wleft)
                    wavailable = wleft;
                woff += wavailable;
                wleft -= wavailable;
            }
            if (available > left)
                available = left;
            offset += available;
            left -= available;
        }
    }
    return 0;
}

static int
blk_read_blocked(const struct dev_blk *b, const struct blk_job *job)
{
    if (!blk_dirty_hit(b, job->sec_lo, job->sec_hi))
        return 0;
    /* A bucket may be dirty anywhere within 64 KiB, or because of a 64 MiB alias.
     * Only actual overlap gates reads; a running FLUSH cannot change read data. */
    for (const struct blk_job *w = b->running; w != NULL; w = w->run_next)
        if (!w->is_flush && w->seq < job->seq && blk_overlaps(w, job) &&
            (!b->swap_cache || !w->cached))
            return 1;
    for (const struct blk_job *w = b->writes.first; w != NULL; w = w->next)
        if (!w->is_flush && w->seq < job->seq && blk_overlaps(w, job) &&
            (!b->swap_cache || !w->cached || w->publishing))
            return 1;
    return 0;
}

/* Ordered writes remain in the issue list even while their transport slots
 * are parked. No guest data is copied or acknowledged before admission. */
static void
blk_park(struct dev_blk *b, struct blk_job *j)
{
    struct blk_parked *q = &b->parked[j->qidx];

    j->park_next = NULL;
    if (q->last != NULL)
        q->last->park_next = j;
    else
        q->first = j;
    q->last = j;
    b->parked_jobs++;
    q->count++;
}

static int
blk_admission_fits(const struct dev_blk *b, const struct blk_job *j)
{
    return b->admitted_jobs < b->admit_job_limit &&
           (b->admitted_jobs == 0 ||
            (j->write_bytes <= b->admit_byte_limit &&
             b->admitted_bytes <= b->admit_byte_limit - j->write_bytes));
}

static void
blk_admit(struct dev_blk *b, struct blk_job *j)
{
    j->admitted = 1;
    b->admitted_jobs++;
    b->admitted_bytes += j->write_bytes;
    b->parked[j->qidx].admitted_jobs++;
    b->parked[j->qidx].admitted_bytes += j->write_bytes;
    b->parked[j->qidx].ready_jobs++;
    if (b->part_queues != NULL)
        for (u32 i = 0; i < j->part_links; i++)
            blk_part_ready(b, j->part_link[i].part);
}

/* An admitted younger write cannot run past an older parked overlapping one.
 * If the younger write consumes the last credit the older head needs, neither
 * can ever run. Walk issue order, not per-vq heads: a parked predecessor may
 * itself be behind another head on its virtqueue. */
static int
blk_older_parked_overlap(const struct dev_blk *b, const struct blk_job *j)
{
    for (const struct blk_job *w = b->writes.first; w != NULL && w != j; w = w->next)
        if (!w->is_flush && !w->admitted && blk_wconflict(w, j))
            return 1;
    return 0;
}

/* Admit parked heads in rotation, but reserve enough credit for the oldest
 * eligible head before admitting a younger disjoint head. Otherwise younger
 * overlapping writes could fill the budget and deadlock behind that head. */
static int
blk_promote(struct dev_blk *b)
{
    int changed = 0;
    u64 fence;

    if (b->parked_jobs == 0)
        return 0;
    fence = b->first_flush != NULL ? b->first_flush->seq : ~0ull;
    while (b->parked_jobs != 0) {
        const struct blk_job *oldest = NULL;
        u32 eligible = 0;
        int selected = 0;

        for (u32 n = 0; n < b->nqueues; n++) {
            struct blk_job *j = b->parked[n].first;

            if (j == NULL || j->seq > fence)
                continue;
            eligible++;
            if (oldest == NULL || j->seq < oldest->seq)
                oldest = j;
        }
        /* Only a single oversized job may be admitted. Stop taking smaller
         * successors until the existing host obligations have drained. */
        if (oldest != NULL && oldest->write_bytes > b->admit_byte_limit &&
            b->admitted_jobs != 0)
            break;
        if (oldest != NULL && !blk_admission_fits(b, oldest))
            break;
        for (u32 n = 0; n < b->nqueues; n++) {
            u32 idx = (b->next_parked_q + n) % b->nqueues;
            struct blk_parked *q = &b->parked[idx];
            struct blk_job *j = q->first;

            if (j == NULL || (eligible != 0 && j->seq > fence) ||
                !blk_admission_fits(b, j) ||
                (j != oldest && blk_older_parked_overlap(b, j)))
                continue;
            if (eligible > 1 && j != oldest && b->admitted_jobs != 0 &&
                (q->admitted_jobs >= (b->admit_job_limit + b->nqueues - 1) / b->nqueues ||
                 q->admitted_bytes >= (b->admit_byte_limit + b->nqueues - 1) / b->nqueues))
                continue;
            q->first = j->park_next;
            if (q->first == NULL)
                q->last = NULL;
            j->park_next = NULL;
            b->parked_jobs--;
            q->count--;
            blk_admit(b, j);
            b->next_parked_q = (idx + 1) % b->nqueues;
            changed = selected = 1;
            break;
        }
        if (!selected)
            break;
    }
    return changed;
}

static int
blk_older_read_overlap(const struct dev_blk *b, const struct blk_job *j)
{
    const struct blk_job *r;

    for (r = b->active_reads; r != NULL; r = r->read_next)
        if (r->seq < j->seq && blk_overlaps(r, j))
            return 1;
    for (r = b->small_reads.first; r != NULL; r = r->next)
        if (r->seq < j->seq && blk_overlaps(r, j))
            return 1;
    for (r = b->reads.first; r != NULL; r = r->next)
        if (r->seq < j->seq && blk_overlaps(r, j))
            return 1;
    return 0;
}

/* Helpers below run under b->lock. Older accepted reads pin overlapping writes. */
static void
blk_unlink(struct blk_queue *q, struct blk_job *prev, struct blk_job *job)
{
    if (prev != NULL)
        prev->next = job->next;
    else
        q->first = job->next;
    if (q->last == job)
        q->last = prev;
    job->next = NULL;
}

static void
blk_unlink_write(struct dev_blk *b, struct blk_job *prev, struct blk_job *job)
{
    if (b->part_queues != NULL)
        blk_parts_unlink(b, job);
    if (job->next != NULL)
        job->next->write_prev = prev;
    blk_unlink(&b->writes, prev, job);
    if (!job->is_flush && job->admitted)
        b->parked[job->qidx].ready_jobs--;
}

static void
blk_advance_flush(struct dev_blk *b)
{
    b->first_flush = NULL;
    for (struct blk_job *j = b->writes.first; j != NULL; j = j->next)
        if (j->is_flush) {
            b->first_flush = j;
            break;
        }
    blk_parts_refresh(b);
}

static void
blk_drop_queue(struct dev_blk *b, struct blk_queue *q)
{
    struct blk_job *job;

    while ((job = q->first) != NULL) {
        q->first = job->next;
#if defined(LKL_PF) && LKL_PF
        blk_pf_abort(b, job->seq, job->io.pf_gtid, DEV_BLK_STATUS_IOERR);
#endif
        job->next = b->available;
        b->available = job;
    }
    q->last = NULL;
    if (q == &b->writes) {
        b->first_flush = NULL;
        for (u32 n = 0; n < b->nqueues; n++)
            b->parked[n].ready_jobs = 0;
    }
}

static struct blk_job *
blk_pick_read(struct dev_blk *b, int urgent_only)
{
    struct blk_queue *q = &b->small_reads;
    struct blk_job *prev, *j;

    if (b->readers + b->writers >= b->worker_limit + b->read_lanes)
        return NULL;
    /* Avoid a full bulk-queue scan for every page fault while retaining FIFO
     * within each size class and reserving a worker for short reads. */
    for (int small = 1; small >= urgent_only; small--, q = &b->reads) {
        if (!small && (b->bulk_readers + b->writers >= b->worker_limit - 1 ||
                       b->active_read_bytes >= BLK_BULK_READ_BYTES))
            break;
        prev = NULL;
        for (j = q->first; j != NULL; prev = j, j = j->next) {
            if (blk_read_blocked(b, j)) {
                j->ft_dirty = 1;
                continue;
            }
            if (!small && b->active_read_bytes != 0 &&
                j->read_bytes > BLK_BULK_READ_BYTES - b->active_read_bytes)
                break;
            if (!small) {
                b->bulk_readers++;
                b->active_read_bytes += j->read_bytes;
            }
            blk_unlink(q, prev, j);
#if DEV_BLK_PROFILE
            j->io.read_take_tsc = lkl_ft_tsc();
            dev_blk_latency_record(&b->profile.read_queue,
                                   j->io.read_take_tsc - j->io.read_issue_tsc);
            j->io.read_writers_at_take = (u8)b->writers;
            blk_profile_take(b, j);
#endif
            b->readers++;
            j->read_next = b->active_reads;
            b->active_reads = j;
            if (b->writes.first != NULL && b->read_streak < BLK_READ_BURST)
                b->read_streak++;
            return j;
        }
    }
    return NULL;
}

/* A virtio FLUSH makes durable the writes the guest has seen complete; it says nothing about writes still
 * queued or in flight that the guest has not been answered for (the guest block layer orders its own
 * preflush after the data it covers). So a FLUSH waits only for older write-back (cached, already ACKed)
 * writes, writes still being copied into the cache, and an older FLUSH; ordinary write-through writes ahead
 * of it, queued or running, may complete after it. Without this an fsync of a 2 KiB file waited 14-21 s
 * behind a Steam download's queued writes (kwin's config save on each brightness step: the KDE dim stall). */
static int
blk_flush_ready(const struct dev_blk *b, const struct blk_job *flush)
{
    for (const struct blk_job *r = b->running; r != NULL; r = r->run_next)
        if (r->is_flush || r->cached || r->publishing)
            return 0;
    for (const struct blk_job *j = b->writes.first; j != NULL && j != flush; j = j->next)
        if (j->is_flush || j->cached || j->publishing)
            return 0;
    return 1;
}

/* The extent [*lo, *hi) in the part file of a write lying wholly inside one stripe of a striped disk, and its part. */
static int
blk_part_extent(struct dev_blk *b, const struct blk_job *j, u32 *part, u64 *lo, u64 *hi)
{
    const u64 offset = j->sec_lo * 512;
    u64 available = 0;

    if (j->write_bytes == 0)
        return 0;
    *part = b->be.part_at(b->be.ctx, offset, &available);
    if (*part >= b->be.stripe_parts || available < j->write_bytes)
        return 0;
    *lo = b->be.part_off(b->be.ctx, offset);
    *hi = *lo + j->write_bytes;
    return 1;
}

/* A striped disk with a 64 KiB stripe puts consecutive logical blocks in different part files, so writes queued together can still be file-adjacent in one part (stripe
 * k and k+nparts).  Take every queued single-stripe write of the picked write's part whose blocks touch the blocks the call already covers, repeatedly, so one host
 * write carries them all.  Each must pass the checks of a write started now, against everything older left behind: `older` (what the picker skipped) and the first write
 * this scan leaves behind; nothing crosses a FLUSH or an epoch, and the byte budget, segment limit and read overlap hold.  The result is a contiguous run of blocks of
 * one part file, so a taken write never reorders against one it conflicts with. */
static void
blk_coalesce_part(struct dev_blk *b, struct blk_job *j, struct blk_job *prev, struct blk_job *older,
                  struct blk_job *running, struct blk_job **tailp, u32 *bytesp, unsigned *np,
                  u32 limit, int dead, u32 part)
{
    const u64 mask = b->be.block_bytes - 1;
    struct blk_job *tail = *tailp;
    u32 bytes = *bytesp, took = 1;
    unsigned n = *np;
    u64 lo = ~0ull, hi = 0;

    for (const struct blk_job *m = j; m != NULL; m = m->batch_next) {
        u32 p = 0;
        u64 xl = 0, xh = 0;

        if (!blk_part_extent(b, m, &p, &xl, &xh) || p != part)
            return;
        if (xl < lo)
            lo = xl;
        if (xh > hi)
            hi = xh;
    }
    lo &= ~mask;
    hi = (hi + mask) & ~mask;
    for (u32 pass = 0; took != 0 && pass < BLK_COALESCE_PASSES; pass++) {
        struct blk_job *x = prev != NULL ? prev->next : b->writes.first, *xprev = prev, *rel = older;

        took = 0;
        for (u32 scanned = 0; x != NULL && !x->is_flush && scanned < BLK_COALESCE_SCAN; scanned++) {
            struct blk_job *xn = x->next;
            const unsigned extra = x->cached ? 1u : (unsigned)x->io.count;
            u32 p = 0;
            u64 xl = 0, xh = 0;

            if (x->admitted && !x->publishing && x->write_bytes != 0 && x->epoch == j->epoch &&
                x->io.fua == j->io.fua && (!dead || x->cached) &&
                blk_part_extent(b, x, &p, &xl, &xh) && p == part &&
                (xl & ~mask) <= hi && ((xh + mask) & ~mask) >= lo &&
                n + extra <= DEV_BLK_MAX_SEGMENTS &&
                x->write_bytes <= (limit > bytes ? limit - bytes : 0) &&
                (rel == NULL || !blk_write_blocked(running, rel, x)) &&
                !blk_older_read_overlap(b, x)) {
                blk_unlink_write(b, xprev, x);
#if DEV_BLK_PROFILE
                blk_profile_take(b, x);
#endif
                x->batch_next = NULL;
                x->run_next = b->running;
                b->running = x;
                tail->batch_next = x;
                tail = x;
                bytes += x->write_bytes;
                n += extra;
                if ((xl & ~mask) < lo)
                    lo = xl & ~mask;
                if (((xh + mask) & ~mask) > hi)
                    hi = (xh + mask) & ~mask;
                took = 1;
            } else {
                if (rel == NULL)
                    rel = x;            /* a write left behind that may order against a later candidate */
                xprev = x;
            }
            x = xn;
        }
    }
    *tailp = tail;
    *bytesp = bytes;
    *np = n;
}

/* Under b->lock. Wake of the idle wait at the earliest linger deadline. */
static u32
blk_linger_wait_ms(const struct dev_blk *b)
{
    u64 now = dev_ops->time(), dl = b->linger_deadline;

    if (dl <= now)
        return 1;
    dl = (dl - now + 999999ull) / 1000000ull;
    return dl < BLK_IDLE_MS ? (u32)dl : BLK_IDLE_MS;
}

/* Under b->lock. A held part head was popped off the ready list: once its linger ran out, list the parts again. */
static void
blk_linger_due(struct dev_blk *b)
{
    if (dev_ops->time() >= b->linger_deadline) {
        b->linger_deadline = 0;
        blk_parts_refresh(b);
    }
}

/* Under b->lock.  An ACKed swap write waits briefly in the ring so that more pages of its host block join it (one whole-block write instead of one read-modify-write per
 * page).  Never held: past its age, under ring pressure (half the ring bytes or entries), with a FLUSH queued, with a read waiting, while stopping, or without a clock. */
static int
blk_linger_hold(struct dev_blk *b, const struct blk_job *j)
{
    u64 now, dl, used;

    if (!b->swap_cache || !j->cached || j->wb_ns == 0 || b->first_flush != NULL || b->stopping ||
        b->small_reads.first != NULL || b->reads.first != NULL || dev_ops->time == NULL)
        return 0;
    used = b->wb_live == 0 ? 0 : b->wb_head > b->wb_tail ? b->wb_head - b->wb_tail :
           (u64)b->wb_size - b->wb_tail + b->wb_head;
    if (used * 2 >= b->wb_size || b->wb_live * 2 >= b->wb_job_limit)
        return 0;
    now = dev_ops->time();
    dl = j->wb_ns + BLK_LINGER_NS;
    if (now >= dl)
        return 0;
    if (b->linger_deadline == 0 || dl < b->linger_deadline)
        b->linger_deadline = dl;
    return 1;
}

static struct blk_job *
blk_pick_write(struct dev_blk *b, int dead)
{
    struct blk_queue *q = &b->writes;
    struct blk_job *prev = NULL, *older = NULL, *j, *nx;
    const int barrier = b->running != NULL && b->running->is_flush;
    u32 room, limit, preferred = 0;
    int fair = 0;
    /* Striped disks use a writer per distinct part; legacy disks retain
     * three active writers. The final worker is reserved for short reads. */
    if (b->writers >= b->writer_limit) {
#if DEV_BLK_PROFILE
        if (q->first != NULL)
            b->profile.queue.cap_writers++;
#endif
        return NULL;
    }
    if (b->writers + b->bulk_readers >= b->worker_limit - 1) {
#if DEV_BLK_PROFILE
        if (q->first != NULL)
            b->profile.queue.cap_shared++;
#endif
        return NULL;
    }
    if (barrier && !dead) {
#if DEV_BLK_PROFILE
        if (q->first != NULL)
            b->profile.queue.barrier++;
#endif
        return NULL;
    }
    room = b->active_write_bytes < DEV_BLK_BATCH_BYTES ?
           DEV_BLK_BATCH_BYTES - b->active_write_bytes : 0;
    limit = (b->small_reads.first != NULL || b->reads.first != NULL || b->readers != 0) &&
            room > BLK_MIXED_BATCH_BYTES ? BLK_MIXED_BATCH_BYTES : room;
    /* Every ordinary write is indexed in every host part it touches. The
     * head of each FIFO is oldest for that file, so a candidate that heads
     * all its parts cannot pass an older overlapping write. FLUSH and wider
     * writes use the original ordered scan until they leave the queue. */
    if (!dead && b->part_queues != NULL && b->wide_queued == 0) {
        for (u32 tried = 0; tried < b->be.stripe_parts &&
             b->ready_part_first != ~0u; tried++) {
            u32 part = blk_ready_pop(b);
            struct blk_part_link *link = b->part_queues[part].first;
            int all_heads = 1;

            if (link == NULL || b->part_writer[part] != NULL)
                continue;
            j = link->job;
            if (!j->admitted || j->publishing ||
                (b->first_flush != NULL && j->seq >= b->first_flush->seq))
                continue;
            if (blk_linger_hold(b, j))
                continue;
            for (u32 i = 0; i < j->part_links; i++) {
                struct blk_part_link *other = &j->part_link[i];

                if (b->part_queues[other->part].first != other) {
                    all_heads = 0;
                    break;
                }
            }
            if (!all_heads)
                continue;
            if (!blk_part_access(b, j, NULL, 0) || blk_part_short_read_active(b, j)) {
#if DEV_BLK_PROFILE
                b->profile.queue.cap_part++;
#endif
                continue;
            }
            if (blk_older_read_overlap(b, j)) {
#if DEV_BLK_PROFILE
                b->profile.queue.overlap++;
#endif
                continue;
            }
            if (b->active_write_bytes != 0 && j->write_bytes > room) {
#if DEV_BLK_PROFILE
                b->profile.queue.cap_bytes++;
#endif
                return NULL;            /* let the older head's byte budget drain */
            }
            prev = j->write_prev;
            nx = j->next;
            goto start_write;
        }
        return NULL;
    }
    if (!dead && b->nqueues > 1) {
        for (u32 n = 0; n < b->nqueues; n++) {
            u32 idx = (b->next_write_q + n) % b->nqueues;

            if (b->parked[idx].ready_jobs != 0) {
                preferred = idx;
                fair = 1;
                break;
            }
        }
    }
retry_without_queue:
    prev = older = NULL;
    for (j = q->first; j != NULL; j = nx) {
        nx = j->next;
        if (dead && !j->cached) {
            blk_unlink_write(b, prev, j);
            if (j == b->first_flush)
                blk_advance_flush(b);
            if (!j->is_flush)
                blk_dirty_add(b, j->sec_lo, j->sec_hi, -1);
#if defined(LKL_PF) && LKL_PF
            blk_pf_abort(b, j->seq, j->io.pf_gtid, DEV_BLK_STATUS_IOERR);
#endif
            j->next = b->available;
            b->available = j;
            continue;
        }
        if (!j->is_flush && (!j->admitted || j->publishing)) {
            if (older == NULL)
                older = j;
            goto skip;
        }
        if (!dead && !j->is_flush && blk_linger_hold(b, j)) {
            if (older == NULL)
                older = j;
            goto skip;
        }
        if (barrier)
            goto skip;
        if (!j->is_flush && fair && j->qidx != preferred) {
            if (older == NULL)
                older = j;
            goto skip;
        }
        if (j->is_flush) {
            if (!blk_flush_ready(b, j)) {
#if DEV_BLK_PROFILE
                b->profile.queue.barrier++;
#endif
                break;
            }
        } else if (blk_write_blocked(b->running, older, j) || blk_older_read_overlap(b, j)) {
#if DEV_BLK_PROFILE
            b->profile.queue.overlap++;
#endif
            if (older == NULL)
                older = j;
            goto skip;
        }
        if (b->part_writer != NULL && !j->is_flush &&
            (!blk_part_access(b, j, NULL, 0) || blk_part_short_read_active(b, j))) {
#if DEV_BLK_PROFILE
            b->profile.queue.cap_part++;
#endif
            if (older == NULL)
                older = j;
            goto skip;
        }
        /* Don't let smaller successors starve a write that needs the budget to drain. */
        if (b->active_write_bytes != 0 && j->write_bytes > room) {
#if DEV_BLK_PROFILE
            b->profile.queue.cap_bytes++;
#endif
            break;
        }
start_write:
#if DEV_BLK_PROFILE
        blk_profile_take(b, j);
#endif
        blk_unlink_write(b, prev, j);
        if (j == b->first_flush)
            blk_advance_flush(b);
        j->batch_next = NULL;
        struct blk_job *running = b->running;
        struct blk_job *tail = j;
        u32 bytes = j->write_bytes;
        unsigned n = j->cached ? 1 : (unsigned)j->io.count;
        u32 batch_part = 0;
        int single_part = blk_single_part(b, j, &batch_part);
        const int blockmode = b->be.block_bytes != 0;

        j->run_next = running;
        b->running = j;
        /* The mixed limit applies to merging, never to an individual guest request. */
        while (bytes != 0 && bytes < limit && (b->part_writer == NULL || single_part) &&
               (nx = prev != NULL ? prev->next : q->first) != NULL &&
               nx->admitted && !nx->publishing && nx->write_bytes != 0 &&
               (blockmode ? (!dead || nx->cached) : nx->cached == j->cached) && nx->epoch == j->epoch &&
               nx->sec_lo == tail->sec_hi &&
               nx->io.prio == j->io.prio && nx->io.fua == j->io.fua &&
               nx->write_bytes <= limit - bytes) {
            /* A block backend gets every member's data in its own vectors, so cached and write-through writes may share a call. */
            const unsigned extra = blockmode ? (nx->cached ? 1u : (unsigned)nx->io.count) :
                !nx->cached ? (unsigned)nx->io.count : (tail->wb_off + tail->write_bytes != nx->wb_off);
            u32 next_part = 0;
            if (b->part_writer != NULL &&
                (!blk_single_part(b, nx, &next_part) || next_part != batch_part))
                break;

            /* The candidate is adjacent to, not overlapping, every member already batched. */
            if (n + extra > DEV_BLK_MAX_SEGMENTS || blk_write_blocked(running, older, nx) ||
                blk_older_read_overlap(b, nx))
                break;
            blk_unlink_write(b, prev, nx);
#if DEV_BLK_PROFILE
            blk_profile_take(b, nx);
#endif
            nx->batch_next = NULL;
            nx->run_next = b->running;
            b->running = nx;
            tail->batch_next = nx;
            tail = nx;
            bytes += nx->write_bytes;
            n += extra;
        }
        /* A block backend rewrites whole blocks, so every queued write inside the blocks this call covers costs nothing extra: take it in, in issue order, so N
         * small writes to a block become one host write.  Each must pass the checks of a write started now: nothing older that touches its block may be left
         * behind (the blocks of the call itself were checked above), no older read overlaps it, and nothing crosses a FLUSH or into another epoch. */
        if (blockmode && bytes != 0 && (b->part_writer == NULL || single_part)) {
            const u64 mask = b->be.block_bytes / 512 - 1;
            const u64 lo = j->sec_lo & ~mask, hi = (tail->sec_hi + mask) & ~mask;
            struct blk_job *x = prev != NULL ? prev->next : q->first, *xprev = prev, *rel = NULL;

            for (u32 scanned = 0; x != NULL && !x->is_flush && scanned < BLK_MERGE_SCAN; scanned++) {
                struct blk_job *xn = x->next;
                const unsigned extra = x->cached ? 1u : (unsigned)x->io.count;

                if (x->admitted && !x->publishing && x->write_bytes != 0 && x->epoch == j->epoch &&
                    x->io.fua == j->io.fua && (!dead || x->cached) &&
                    x->sec_lo >= lo && x->sec_hi <= hi &&
                    n + extra <= DEV_BLK_MAX_SEGMENTS &&
                    x->write_bytes <= (room > bytes ? room - bytes : 0) &&
                    (rel == NULL || !blk_write_blocked(NULL, rel, x)) &&
                    !blk_older_read_overlap(b, x)) {
                    blk_unlink_write(b, xprev, x);
#if DEV_BLK_PROFILE
                    blk_profile_take(b, x);
#endif
                    x->batch_next = NULL;
                    x->run_next = b->running;
                    b->running = x;
                    tail->batch_next = x;
                    tail = x;
                    bytes += x->write_bytes;
                    n += extra;
                } else {
                    if (rel == NULL && x->ord_lo < hi && lo < x->ord_hi)
                        rel = x;        /* a write left behind that could order against a later candidate */
                    xprev = x;
                }
                x = xn;
            }
        }
        if (blockmode && b->part_writer != NULL && single_part && bytes != 0)
            blk_coalesce_part(b, j, prev, older, running, &tail, &bytes, &n, limit, dead, batch_part);
        if (b->part_writer != NULL)
            for (struct blk_job *m = j; m != NULL; m = m->batch_next)
                (void)blk_part_access(b, m, j, 1);
        b->read_streak = 0;
        b->writers++;
#if DEV_BLK_PROFILE
        if (b->writers > b->profile.queue.peak_writers)
            b->profile.queue.peak_writers = b->writers;
#endif
        b->active_write_bytes += bytes;
        b->next_write_q = (j->qidx + 1) % b->nqueues;
        return j;
skip:
        prev = j;
    }
    if (fair) {
        fair = 0;
        goto retry_without_queue;
    }
    return NULL;
}

static struct blk_job *
pick_runnable(struct dev_blk *b, int dead)
{
    struct blk_job *j;

    if (dead) {
        blk_drop_queue(b, &b->small_reads);
        blk_drop_queue(b, &b->reads);
        return blk_pick_write(b, 1);
    }
    /* Short reads retain priority, but once eight have passed an eligible
     * queued write (including FLUSH), give a free writer slot its turn. The
     * final worker remains available for short reads while writers run. */
    if (b->writes.first != NULL && b->read_streak >= BLK_READ_BURST &&
        (j = blk_pick_write(b, 0)) != NULL)
        return j;
    if (b->small_reads.first != NULL && (j = blk_pick_read(b, 1)) != NULL) {
#if DEV_BLK_PROFILE
        if (b->writes.first != NULL)
            b->profile.queue.read_first++;
#endif
        return j;
    }
    if (b->read_streak < BLK_READ_BURST || b->writes.first == NULL) {
        j = blk_pick_read(b, 0);
#if DEV_BLK_PROFILE
        if (j != NULL && b->writes.first != NULL)
            b->profile.queue.read_first++;
#endif
        return j != NULL ? j : blk_pick_write(b, 0);
    }
    return blk_pick_read(b, 0);
}

/* Under b->lock. Leave completed cache entries in the ring until its allocation-order prefix is done. */
static int
blk_unrun(struct dev_blk *b, struct blk_job *job)
{
    struct blk_job **pp = &b->running;

    while (*pp != job)
        pp = &(*pp)->run_next;
    *pp = job->run_next;
    b->active_write_bytes -= job->write_bytes;
    if (!job->is_flush) {
        blk_dirty_add(b, job->sec_lo, job->sec_hi, -1);
        b->admitted_jobs--;
        b->admitted_bytes -= job->write_bytes;
        b->parked[job->qidx].admitted_jobs--;
        b->parked[job->qidx].admitted_bytes -= job->write_bytes;
        return b->parked_jobs != 0 && !b->stopping && !lkl_host_is_dead() ? blk_promote(b) : 0;
    }
    return 0;
}

static void
blk_wb_reap(struct dev_blk *b)
{
    struct blk_job *job;

    while ((job = b->wb_first) != NULL && job->wb_done && job->cache_readers == 0) {
        b->wb_first = job->wb_next;
        b->wb_live--;
        job->next = b->available;
        b->available = job;
    }
    if (job == NULL)
        b->wb_last = NULL;
    b->wb_tail = job != NULL ? job->wb_off : b->wb_head;
}

/* Wake ONE idle worker: claim its bit, bump its private word, wake it.  Workers set their bit BEFORE scanning for work, so either the scan sees the new state or the kicker sees the bit. */
static void
blk_kick(struct dev_blk *b)
{
    u32 m;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while ((m = __atomic_load_n(&b->idle_mask, __ATOMIC_SEQ_CST)) != 0) {
        const u32 bit = m & (~m + 1u);

        if (__atomic_fetch_and(&b->idle_mask, ~bit, __ATOMIC_SEQ_CST) & bit) {
            struct blk_worker *w = &b->workers[__builtin_ctz(bit)];

            __atomic_add_fetch(&w->wake, 1, __ATOMIC_SEQ_CST);
            lkl_host_wake(&w->wake);
            return;
        }
    }
}

/* Open, close, stop: every worker and every fan-out parent. */
static void
blk_kick_all(struct dev_blk *b)
{
    for (int i = 0; i < b->nworkers; i++) {
        __atomic_add_fetch(&b->workers[i].wake, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&b->workers[i].wake);
    }
    __atomic_add_fetch(&b->fan_kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&b->fan_kick);
}

/* This worker stops being idle.  Its bit already claimed by a kicker means a wake meant for it: pass that on. */
static void
blk_busy(struct blk_worker *w)
{
    const u32 bit = 1u << w->idx;

    if ((__atomic_fetch_and(&w->disk->idle_mask, ~bit, __ATOMIC_SEQ_CST) & bit) == 0)
        blk_kick(w->disk);
}

static void
blk_done(struct dev_blk *b)
{
    __atomic_add_fetch(&b->done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&b->done);
}
struct blk_piece {
    struct blk_job *job;
    u64 offset, bytes;
    u32 part;
};

/* The scheduler owns the parent until every part's host call has returned.
 * In particular FLUSH cannot overtake its still-running parent.
 *
 * reads_only: the caller is the parent of a READ.  It must never run a piece of a write or a FLUSH, whatever worker it is (a read lane, or the short-read worker):
 * the host-call cap (DEV_BLK_STRIPE_HOST_CALLS) and the backend's per-call work areas (file_call, one per allowed writer) are sized for the writers and the borrowers
 * alone.  A read parent whose own next piece waits for its part used to take the next piece of ANY job in the list and run it, i.e. a write call on a thread that holds no
 * writer lane: nine write calls against eight work areas, ENOMEM from the backend, and the wide write failed with no host error. */
static int
blk_piece_take(struct dev_blk *b, struct blk_piece *piece, int reads_only)
{
    for (struct blk_job *j = b->fanouts; j != NULL; j = j->fan_next) {
        u64 available;
        u32 part;

        if (j->fan_next_byte == j->fan_bytes)
            continue;
        if (reads_only && !j->is_read)
            continue;
        if (j->is_flush) {              /* one piece per part; the backend skips parts with nothing new to sync */
            piece->job = j;
            piece->part = (u32)j->fan_next_byte++;
            piece->offset = piece->bytes = 0;
            j->fan_inflight++;
            return 1;
        }
        part = b->be.part_at(b->be.ctx, j->io.sector * 512 + j->fan_next_byte,
                             &available);
        if (part >= b->be.stripe_parts || available == 0) {
            /* Bad geometry must fail the parent, not leave it waiting for a
             * stripe which can never be taken. Already issued pieces drain. */
            if (j->fan_error == DEV_BLK_STATUS_OK)
                j->fan_error = DEV_BLK_STATUS_IOERR;
            j->fan_next_byte = j->fan_bytes;
            continue;
        }
        if (b->part_queues[part].piece_owner != NULL)
            continue;
        piece->job = j;
        piece->part = part;
        piece->offset = j->fan_next_byte;
        piece->bytes = available < j->fan_bytes - j->fan_next_byte ?
                       available : j->fan_bytes - j->fan_next_byte;
        j->fan_next_byte += piece->bytes;
        b->part_queues[part].piece_owner = j;
        j->fan_inflight++;
        return 1;
    }
    return 0;
}

static int
blk_piece_run(struct blk_worker *worker, const struct blk_piece *piece)
{
    struct dev_blk *b = worker->disk;
    const struct dev_blk_req *parent = &piece->job->io;
    struct dev_blk_req io = *parent;
    u64 skip = piece->offset, left = piece->bytes;
    int n = 0;

    if (piece->job->is_flush) {
        io.buf = NULL;
        io.count = 0;
        io.flush_one = 1;
        io.flush_part = piece->part;
        return b->be.request(b->be.ctx, &io);
    }

    for (int i = 0; i < parent->count && left != 0; ++i) {
        u64 take = parent->buf[i].iov_len;

        if (skip >= take) {
            skip -= take;
            continue;
        }
        take -= skip;
        if (take > left)
            take = left;
        worker->piece_vec[n].iov_base = (u8 *)parent->buf[i].iov_base + skip;
        worker->piece_vec[n++].iov_len = take;
        left -= take;
        skip = 0;
    }
    if (left != 0)
        return DEV_BLK_STATUS_IOERR;
    io.buf = worker->piece_vec;
    io.count = n;
    io.buf_owned = 1;
    io.sector += piece->offset / 512;
    return b->be.request(b->be.ctx, &io);
}

/* Under b->lock.  Does the part of `j` still have bytes that are not yet taken as pieces? */
static int
blk_fan_part_left(struct dev_blk *b, const struct blk_job *j, u32 part)
{
    u64 off = j->io.sector * 512 + j->fan_next_byte, left = j->fan_bytes - j->fan_next_byte;

    while (left != 0) {
        u64 available = 0;
        const u32 p = b->be.part_at(b->be.ctx, off, &available);

        if (p == part || p >= b->be.stripe_parts || available == 0)
            return 1;                   /* broken geometry is kept owned: the parent releases it at its end */
        if (available > left)
            available = left;
        off += available;
        left -= available;
    }
    return 0;
}

static void
blk_piece_finish(struct dev_blk *b, const struct blk_piece *piece, int status)
{
    struct blk_job *j = piece->job;

    lkl_host_hlock_lock(b->lock);
    if (status != DEV_BLK_STATUS_OK && j->fan_error == DEV_BLK_STATUS_OK)
        j->fan_error = status;
    if (!j->is_flush) {
        b->part_queues[piece->part].piece_owner = NULL;
        /* The part is free for other writers once this parent has nothing more for it (the piece owner is the only exclusion its remaining pieces need). */
        if (b->part_writer[piece->part] == j && !blk_fan_part_left(b, j, piece->part)) {
            b->part_writer[piece->part] = NULL;
            blk_parts_refresh(b);
        }
    }
    j->fan_inflight--;
    lkl_host_hlock_unlock(b->lock);
    __atomic_add_fetch(&b->fan_kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&b->fan_kick);        /* a parent waiting for its last piece or for this part */
    blk_kick(b);                        /* an idle worker may borrow the next stripe */
}

static int
blk_fanout(struct blk_worker *worker, struct blk_job *job)
{
    struct dev_blk *b = worker->disk;
    struct blk_piece piece;
    u32 seen;
    int finished, status;

    job->fan_bytes = 0;
    if (job->is_flush)
        job->fan_bytes = b->be.stripe_parts;
    else
        for (int i = 0; i < job->io.count; ++i)
            job->fan_bytes += job->io.buf[i].iov_len;
    job->fan_next_byte = 0;
    job->fan_inflight = 0;
    job->fan_error = DEV_BLK_STATUS_OK;
    lkl_host_hlock_lock(b->lock);
    job->fan_next = b->fanouts;
    b->fanouts = job;
    lkl_host_hlock_unlock(b->lock);
    blk_kick(b);
    for (;;) {
        seen = __atomic_load_n(&b->fan_kick, __ATOMIC_SEQ_CST);
        lkl_host_hlock_lock(b->lock);
        if (job->fan_next_byte == job->fan_bytes && job->fan_inflight == 0) {
            struct blk_job **pp = &b->fanouts;

            while (*pp != job)
                pp = &(*pp)->fan_next;
            *pp = job->fan_next;
            status = job->fan_error;
            lkl_host_hlock_unlock(b->lock);
            return status;
        }
        finished = blk_piece_take(b, &piece, job->is_read);     /* a parent of a read runs read pieces only (see blk_piece_take) */
        lkl_host_hlock_unlock(b->lock);
        if (finished) {
            status = blk_piece_run(worker, &piece);
            blk_piece_finish(b, &piece, status);
        } else {
            (void)lkl_host_wait_ms_teardown(&b->fan_kick, seen, BLK_IDLE_MS);
        }
    }
}

/* The swap cache can answer a complete read without touching the host file.
 * For a partially cached read, overlay the pinned acknowledged writes onto
 * the host result in issue order. A writer may finish meanwhile, but its
 * ring slot cannot be reused until this reader drops its reference. */
static void
blk_cache_copy(struct dev_iovec *iov, int count, u64 dst_off, const u8 *src, u64 bytes)
{
    for (int i = 0; i < count && bytes != 0; i++) {
        u64 take;

        if (dst_off >= iov[i].iov_len) {
            dst_off -= iov[i].iov_len;
            continue;
        }
        take = iov[i].iov_len - dst_off;
        if (take > bytes)
            take = bytes;
        dev_memcpy((u8 *)iov[i].iov_base + dst_off, src, take);
        src += take;
        bytes -= take;
        dst_off = 0;
    }
}

static int
blk_swap_read(struct blk_worker *worker, struct blk_job *j)
{
    struct dev_blk *b = worker->disk;
    struct blk_job **pinned = worker->cache_pins;
    u64 covered[BLK_SMALL_READ_BYTES / 512 / 64] = {0};
    u32 n = 0, sectors = j->read_bytes <= BLK_SMALL_READ_BYTES ?
                       (j->read_bytes + 511) / 512 : 0;
    int full = sectors != 0, st;
    u32 live_before, live_after;

    lkl_host_hlock_lock(b->lock);
    if (b->swap_err) {
        lkl_host_hlock_unlock(b->lock);
        return DEV_BLK_STATUS_IOERR;
    }
    for (struct blk_job *w = b->wb_first; w != NULL; w = w->wb_next) {
        if (w->seq >= j->seq || !blk_overlaps(w, j))
            continue;
        /* b->wb_live <= DEV_BLK_SWAP_WB_JOBS. Ring entries are not freed
         * while pinned, so this bound also holds across a host preadv. */
        w->cache_readers++;
        pinned[n++] = w;
        if (sectors != 0) {
            u64 lo = w->sec_lo > j->sec_lo ? w->sec_lo : j->sec_lo;
            u64 hi = w->sec_hi < j->sec_hi ? w->sec_hi : j->sec_hi;

            for (u64 sec = lo; sec < hi && sec - j->sec_lo < sectors; sec++)
                covered[(sec - j->sec_lo) / 64] |= 1ull << ((sec - j->sec_lo) % 64);
        }
    }
    lkl_host_hlock_unlock(b->lock);
    for (u32 sec = 0; sec < sectors; sec++)
        if ((covered[sec / 64] & (1ull << (sec % 64))) == 0) {
            full = 0;
            break;
        }

    st = full ? DEV_BLK_STATUS_OK : blk_backend_request(b, j, &j->io);
    if (st == DEV_BLK_STATUS_OK && n != 0) {
        /* file_io consumes owned iovecs; reconstruct the guest destination
         * after the host call before applying the most recent cached data. */
        dev_virtio_req_slice(j->req, 1, worker->vec, (u32)j->io.count);
        for (u32 i = 0; i < n; i++) {
            struct blk_job *w = pinned[i];
            u64 lo = w->sec_lo > j->sec_lo ? w->sec_lo : j->sec_lo;
            u64 hi = w->sec_hi < j->sec_hi ? w->sec_hi : j->sec_hi;

            blk_cache_copy(worker->vec, j->io.count, (lo - j->sec_lo) * 512,
                           b->wb_buf + w->wb_off + (lo - w->sec_lo) * 512,
                           (hi - lo) * 512);
        }
    }
    lkl_host_hlock_lock(b->lock);
    if (b->swap_err)
        st = DEV_BLK_STATUS_IOERR;
    live_before = b->wb_live;
    if (st == DEV_BLK_STATUS_OK && full) {
        DEV_ATOMIC_ADD(&dev_stats.blk_read_ops, 1);
        DEV_ATOMIC_ADD(&dev_stats.blk_read_bytes, j->read_bytes);
#if DEV_BLK_PROFILE
        __atomic_fetch_add(&b->profile.swap_cache_full_reads, 1, __ATOMIC_RELAXED);
#endif
    }
#if DEV_BLK_PROFILE
    if (st == DEV_BLK_STATUS_OK && !full && n != 0)
        __atomic_fetch_add(&b->profile.swap_cache_partial_reads, 1, __ATOMIC_RELAXED);
#endif
    for (u32 i = 0; i < n; i++)
        pinned[i]->cache_readers--;
    if (n != 0)
        blk_wb_reap(b);
    live_after = b->wb_live;
    lkl_host_hlock_unlock(b->lock);
    if (live_after != live_before)
        blk_kick(b);
    if (live_before != 0 && live_after == 0)
        blk_done(b);
    return st;
}

/* Wait (DEAD-agnostic) until *state reaches 3.  bound_ms 0 = until it does. */
static int
blk_wait_req(struct dev_blk *b, int *state, lkl_u32 bound_ms)
{
    lkl_u32 waited = 0;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("blk.req_wait"));

    for (;;) {
        lkl_u32 seen = __atomic_load_n(&b->done, __ATOMIC_SEQ_CST);
        int reached;

        lkl_host_hlock_lock(b->lock);           /* the workers write the state under this lock */
        reached = *state == 3;
        lkl_host_hlock_unlock(b->lock);
        if (reached) {
            lkl_mw_found(&mw, &b->done);        /* the worker finished after a timed-out slice without moving done: a wake that did not come */
            return 0;
        }
        if (bound_ms != 0 && waited >= bound_ms)
            return -1;
        (void)lkl_mw_wait_ms_teardown(&mw, &b->done, seen, 100);
        waited += 100;
    }
}

/* Gather the already queued writes. Write-through buffers still belong to their virtqueue requests.  A block backend gets the merged writes as extents (each with
 * its own vectors, in issue order), because they need not be contiguous; any other backend gets one contiguous request. */
static int
blk_write_batch(struct blk_worker *worker, struct blk_job *first, unsigned *requests)
{
    struct dev_blk *b = worker->disk;
    struct dev_iovec *iov = worker->vec;
    struct dev_blk_req io = { .type = DEV_BLK_TYPE_WRITE, .prio = first->io.prio, .sector = first->sec_lo,
                             .buf = iov, .buf_owned = 1, .fua = first->io.fua };
    const struct blk_job *prev = NULL;
    const int extents = b->be.block_bytes != 0 && first->batch_next != NULL;

    *requests = 0;
    for (struct blk_job *m = first; m != NULL; m = m->batch_next) {
        const int start = io.count;

        if (m->cached) {
            if (!extents && prev != NULL && prev->wb_off + prev->write_bytes == m->wb_off) {
                iov[io.count - 1].iov_len += m->write_bytes;
            } else {
                iov[io.count].iov_base = b->wb_buf + m->wb_off;
                iov[io.count++].iov_len = m->write_bytes;
            }
        } else {
            if (m->io.buf == NULL)
                dev_virtio_req_slice(m->req, 1, &iov[io.count], (u32)m->io.count);
            else
                dev_memcpy(&iov[io.count], m->io.buf, (u32)m->io.count * sizeof(*iov));
            io.count += m->io.count;
        }
        if (extents)
            worker->ext[*requests] = (struct dev_blk_wext){ .sector = m->sec_lo, .bytes = m->write_bytes,
                                                            .count = (u32)(io.count - start) };
        (*requests)++;
        prev = m;
    }
    if (extents) {
        io.wext = worker->ext;
        io.nwext = *requests;
    }
    return blk_backend_request(b, first, &io);
}

/* Does a merged write contain an acknowledged (ring) write?  Only a block backend merges ring and write-through writes into one call. */
static int
blk_chain_cached(const struct blk_job *job)
{
    for (; job != NULL; job = job->batch_next)
        if (job->cached)
            return 1;
    return 0;
}

static void
blk_complete(struct dev_blk *b, struct blk_job *job, int st, lkl_u64 take, lkl_u64 done, int release_writer)
{
    struct dev_vreq *req = job->req;
    const u32 type = job->io.type, dirty = job->ft_dirty;
    const int ordered = !job->is_read;
    const lkl_u64 enq = job->ft_enq;
    const u32 bytes = job->is_flush ? 0 : req->total_len - (u32)sizeof(struct blk_outhdr) - 1;
    const u32 len = 1 + (st == DEV_BLK_STATUS_OK && job->is_read ? bytes : 0);
    int kick = ordered && job->batch_next == NULL;
#if defined(LKL_PF) && LKL_PF
    const u64 pf_seq = job->seq;
    const u32 pf_gtid = job->io.pf_gtid;
#endif

    if (st != DEV_BLK_STATUS_OK)
        DEV_ATOMIC_ADD(&dev_stats.blk_errors, 1);
    *job->status = (u8)st;
#if DEV_BLK_PROFILE
    if (type == DEV_BLK_TYPE_WRITE)
        dev_blk_latency_record(&b->profile.write_queue, take - enq);
#endif
    lkl_host_hlock_lock(b->lock);
    if (ordered) {
        if (blk_unrun(b, job))
            kick = 1;
        if (release_writer)
            b->writers--;
    } else {
        struct blk_job **pp = &b->active_reads;

        while (*pp != job)
            pp = &(*pp)->read_next;
        *pp = job->read_next;
        b->readers--;
        if (job->read_bytes > BLK_SMALL_READ_BYTES) {
            b->bulk_readers--;
            b->active_read_bytes -= job->read_bytes;
        }
    }
    if (b->part_queues != NULL && b->writes.first != NULL)
        blk_parts_refresh(b);
    b->posted--;                       /* release the transport head only after completion */
    if (!ordered && (b->small_reads.first != NULL ||
        (b->writes.first != NULL &&
         (b->part_queues == NULL || b->wide_queued != 0 ||
          b->ready_part_first != ~0u))))
        kick = 1;                       /* a read may have unblocked a popped part head */
    job->next = b->available;
    b->available = job;
    lkl_host_hlock_unlock(b->lock);
    if (kick)
        blk_kick(b);                    /* an ordered write or urgent read made progress */
    dev_virtio_req_complete(req, len);
    const lkl_u64 end = lkl_ft_tsc();
#if defined(LKL_PF) && LKL_PF
    blk_pf_complete(b, pf_seq, pf_gtid, end, (u32)st);
#endif
    blk_ft_end(type, bytes, enq, take, done, end, dirty);
    __atomic_sub_fetch(&b->ft_inflight, 1, __ATOMIC_RELAXED);
}


/*
 * A worker owns what only a thread of the kproc can touch: the backend's descriptor lives in the kproc's table (open and close run here).  HALT with
 * processes flags the core DEAD before the devices are torn down, and DEAD wakes and unwinds every thread asleep in a host semaphore, so a worker
 * waiting for work through a semaphore left at that moment WITHOUT closing the descriptor, and nobody else could.  The idle wait is therefore
 * DEAD-agnostic; under DEAD a worker takes no more guest work (completing a request would run Linux: the used ring, the device irq) and only serves
 * the open/close requests, the stop and the CACHED writes (already acknowledged to the guest: they need no Linux to complete).
 */
static void
blk_worker(void *arg)
{
    struct blk_worker *worker = arg;
    struct dev_blk *b = worker->disk;
    struct blk_job *job;
    int st, stop, more;
    u32 wait_ms;
    lkl_u64 ft_take, ft_done;
#if defined(LKL_PF) && LKL_PF
    u64 pf_take;
#endif
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("blk.worker"));
#if DEV_BLK_PROFILE
    struct dev_blk_queue_profile *p = &b->profile.queue;
#endif

    for (;;) {
        u32 seen = __atomic_load_n(&worker->wake, __ATOMIC_SEQ_CST);

        __atomic_or_fetch(&b->idle_mask, 1u << worker->idx, __ATOMIC_SEQ_CST);
        lkl_host_hlock_lock(b->lock);
        if (b->linger_deadline != 0)
            blk_linger_due(b);
        if (b->open_req == 1) {
            lkl_mw_found(&mw, &worker->wake);   /* an open / close request or a runnable job found after a timed-out idle wait, the wake word unmoved: the producer's wake never came */
            /* The backend installs a descriptor into the kproc's table: finstall()/fdalloc() require td == curthread of
             * the owning process (INVARIANTS asserts it), so open() runs here, never on the BOOT caller's thread. */
            b->open_req = 2;
            lkl_host_hlock_unlock(b->lock);
            blk_busy(worker);
            b->open_err = b->be.open(b->be.ctx);
            lkl_host_hlock_lock(b->lock);
            b->open_req = 3;
            lkl_host_hlock_unlock(b->lock);
            blk_done(b);
            continue;
        }
        if (b->close_req == 1 && b->readers == 0 && b->writers == 0) {
            lkl_mw_found(&mw, &worker->wake);
            b->close_req = 2;
            lkl_host_hlock_unlock(b->lock);
            blk_busy(worker);
            if (b->be.sync != NULL)
                b->sync_failed = b->be.sync(b->be.ctx);
            if (b->be.close != NULL)
                b->be.close(b->be.ctx);
            lkl_host_hlock_lock(b->lock);
            b->close_req = 3;
            lkl_host_hlock_unlock(b->lock);
            blk_done(b);
            continue;
        }
        job = worker->read_only ? (!lkl_host_is_dead() ? blk_pick_read(b, 0) : NULL) :
              !lkl_host_is_dead() && b->fanouts != NULL &&
              b->writes.first != NULL && b->read_streak >= BLK_READ_BURST ?
              blk_pick_write(b, 0) : NULL;
        if (job == NULL && !worker->read_only && !lkl_host_is_dead() && b->fanouts != NULL &&
            b->small_reads.first != NULL)
            job = blk_pick_read(b, 1);
        /* A piece worker borrows an idle lane, not another scheduler slot.
         * Its parent retains the part reservations and is the only completion.
         * Borrowers never take the last lane: a short read still finds a worker
         * while a wide write or a FLUSH fans out (DEV_BLK_STRIPE_HOST_CALLS). */
        struct blk_piece piece;
        if (job == NULL && !worker->read_only &&
            b->readers + b->writers + b->borrowers + 1 < b->worker_limit &&
            blk_piece_take(b, &piece, 0)) {
            b->borrowers++;
            lkl_host_hlock_unlock(b->lock);
            blk_busy(worker);
            if (b->fanouts != NULL)
                blk_kick(b);                /* more stripes for another idle worker */
            st = blk_piece_run(worker, &piece);
            lkl_host_hlock_lock(b->lock);
            b->borrowers--;
            lkl_host_hlock_unlock(b->lock);
            blk_piece_finish(b, &piece, st);
            continue;
        }
#if DEV_BLK_PROFILE
        u64 before_writers = p->cap_writers, before_shared = p->cap_shared;
        u64 before_bytes = p->cap_bytes, before_part = p->cap_part;
        u64 before_overlap = p->overlap, before_barrier = p->barrier;
        int pending_writes = b->writes.first != NULL;
        lkl_u64 pick_start = lkl_ft_tsc(), pick_cycles;
#endif
        if (job == NULL && !worker->read_only)
            job = pick_runnable(b, lkl_host_is_dead());
#if DEV_BLK_PROFILE
        pick_cycles = lkl_ft_tsc() - pick_start;
        if (pending_writes) {
            p->pick_calls++;
            p->pick_cycles += pick_cycles;
            if (p->pick_max_cycles < pick_cycles)
                p->pick_max_cycles = pick_cycles;
        }
#endif
        if (job == NULL) {
            stop = b->stopping;
#if DEV_BLK_PROFILE
            int idle_reason = BLK_IDLE_UNEXPLAINED;
            u64 idle_start = 0;
            u32 ready = 0;

            if (pending_writes && !stop && !lkl_host_is_dead()) {
                for (u32 n = 0; n < b->nqueues; n++)
                    ready += b->parked[n].ready_jobs;
                if (ready == 0 && !b->writes.first->is_flush)
                    idle_reason = BLK_IDLE_ADMISSION;
                else if (p->cap_writers != before_writers)
                    idle_reason = BLK_IDLE_WRITER_CAP;
                else if (p->cap_shared != before_shared)
                    idle_reason = BLK_IDLE_SHARED_CAP;
                else if (p->barrier != before_barrier)
                    idle_reason = BLK_IDLE_BARRIER;
                else if (p->cap_bytes != before_bytes)
                    idle_reason = BLK_IDLE_BYTE_CAP;
                else if (p->cap_part != before_part)
                    idle_reason = BLK_IDLE_PART_BUSY;
                else if (p->overlap != before_overlap)
                    idle_reason = BLK_IDLE_OVERLAP;
                idle_start = lkl_ft_tsc();
            }
#endif
            wait_ms = BLK_IDLE_MS;
            if (b->linger_deadline != 0)
                wait_ms = blk_linger_wait_ms(b);
            lkl_host_hlock_unlock(b->lock);
            if (stop) {
                __atomic_and_fetch(&b->idle_mask, ~(1u << worker->idx), __ATOMIC_SEQ_CST);
                break;
            }
            (void)lkl_mw_wait_ms_teardown(&mw, &worker->wake, seen, wait_ms);
#if DEV_BLK_PROFILE
            if (idle_start != 0) {
                u64 idle_cycles = lkl_ft_tsc() - idle_start;

                lkl_host_hlock_lock(b->lock);
                if (b->writes.first != NULL) {
                    p->idle_waits[idle_reason]++;
                    p->idle_cycles[idle_reason] += idle_cycles;
                    p->idle_ready_sum += ready;
                    p->idle_running_sum += b->writers;
                }
                lkl_host_hlock_unlock(b->lock);
            }
#endif
            continue;
        }
        lkl_mw_found(&mw, &worker->wake);
        more = b->writes.first != NULL || b->small_reads.first != NULL || b->reads.first != NULL ||
               b->fanouts != NULL;
        lkl_host_hlock_unlock(b->lock);
        blk_busy(worker);
        if (more)
            blk_kick(b);                    /* runnable work may remain for another idle worker */
        ft_take = lkl_ft_tsc();
#if defined(LKL_PF) && LKL_PF
        pf_take = blk_pf_start(ft_take);
        if (pf_take) {
            u32 btid = lkl_pf_btid();

            for (const struct blk_job *j = job; j; j = j->batch_next)
                lkl_pf_rec(MEM_BLK_ISSUE, j->io.pf_gtid ? j->io.pf_gtid : btid,
                           pf_take, pf_take, j->seq, b->disk_unit,
                           ((u64)btid << 32) | (u32)j->cached);
        }
#endif
        if (job->cached || (job->batch_next != NULL && blk_chain_cached(job))) {
            /* Acknowledged (ring) writes finish here; any write-through writes merged into the same host call complete their requests afterwards.  Each kind is
             * split off into its own list first: a completed ring job returns to the pool and may be reused at once, so the chain cannot be walked again. */
            struct blk_job *m, *next, *cl = NULL, *ctail = NULL, *nl = NULL, *ntail = NULL;
            unsigned n, k, ncached = 0;
            int flush_err, tail_cached = 0;

            st = blk_write_batch(worker, job, &n);
            ft_done = lkl_ft_tsc();
            LKL_FT_SPAN("blk.host_batch", ft_take, ft_done);
            LKL_FT_VALUE("#blk.wb_batch", n);
            lkl_host_hlock_lock(b->lock);
            if (b->part_writer != NULL)
                for (m = job; m != NULL; m = m->batch_next)
                    (void)blk_part_access(b, m, job, 2);
            lkl_host_hlock_unlock(b->lock);
            for (m = job; m != NULL; m = next) {
                struct blk_job **list = m->cached ? &cl : &nl, **end = m->cached ? &ctail : &ntail;

                next = m->batch_next;
                m->batch_next = NULL;
                if (*end != NULL)
                    (*end)->batch_next = m;
                else
                    *list = m;
                *end = m;
                tail_cached = m->cached;
            }
            flush_err = st != DEV_BLK_STATUS_OK && cl != NULL;
            if (flush_err)
                DEV_ATOMIC_ADD(&dev_stats.blk_errors, 1);
            lkl_host_hlock_lock(b->lock);
            if (flush_err) {
                b->wb_err = 1;              /* the guest was told "written": every later FLUSH tells it otherwise */
                b->wb_errs++;
                if (b->swap_cache)
                    b->swap_err = 1;        /* never return stale host data after losing an ACKed swap write */
            }
            for (m = cl; m != NULL; m = m->batch_next) {
                blk_unrun(b, m);
                if (!flush_err)
                    b->wb_written_bytes += m->write_bytes;
                LKL_FT_SPAN("blk.wb_dirty", m->ft_enq, ft_done);
                m->wb_done = 1;
                ncached++;
            }
            if (cl != NULL) {
                if (tail_cached)
                    b->writers--;
                blk_wb_reap(b);
            }
            blk_parts_refresh(b);
            k = b->wb_live;
            lkl_host_hlock_unlock(b->lock);
            __atomic_sub_fetch(&b->ft_inflight, ncached, __ATOMIC_RELAXED);
            blk_kick(b);                    /* the successor may run, ring space and a pool job came back */
            if (k == 0)
                blk_done(b);                /* a drain waiter (shutdown) */
            for (m = nl; m != NULL; m = next) {
                next = m->batch_next;
                blk_complete(b, m, st, ft_take, ft_done, next == NULL && !tail_cached);
            }
            continue;
        }
        if (job->is_flush) {
            int werr;

            lkl_host_hlock_lock(b->lock);
            werr = b->wb_err;               /* sticky: a lost ACKed write is never forgotten, every later FLUSH fails */
            lkl_host_hlock_unlock(b->lock);
            st = b->part_queues != NULL ? blk_fanout(worker, job) :
                 blk_backend_request(b, job, &job->io);
            if (werr && st == DEV_BLK_STATUS_OK)
                st = DEV_BLK_STATUS_IOERR;  /* a deferred write was lost: do not claim durability */
        } else if (job->batch_next != NULL) {
            unsigned n;

            st = blk_write_batch(worker, job, &n);
            LKL_FT_VALUE("#blk.wt_batch", n);
        } else {
            if (job->io.buf == NULL && job->io.count != 0) {
                dev_virtio_req_slice(job->req, 1, worker->vec, (u32)job->io.count);
                job->io.buf = worker->vec;
                job->io.buf_owned = 1;
            }
#if defined(LKL_PF) && LKL_PF
            /* Match a blocked file-cache folio by the actual DMA destination,
             * not by the notifier TID. Swap already has a whole-disk sector key. */
            if (pf_take && job->is_read && !b->be.swap) {
                u32 tid = blk_pf_tid(job->io.pf_gtid);

                for (int i = 0; i < job->io.count; i++) {
                    const struct dev_iovec *buf = &job->io.buf[i];

                    lkl_pf_rec(MEM_BLK_READ_DST, tid, pf_take, pf_take, job->seq,
                               (u64)(unsigned long)buf->iov_base,
                               ((u64)b->disk_unit << 32) | (u32)buf->iov_len);
                }
            }
#endif
            u64 first_available = 0;
            u64 offset = job->io.sector * 512;
            u32 length = job->is_read ? job->read_bytes : job->write_bytes;
            u32 first_part = 0;

            /* The backend rejects an invalid whole request before touching
             * any guest buffer. Never split one into a valid first stripe and
             * an impossible next stripe (nor call part_at past capacity). */
            if (job->io.sector > (0x7fffffffffffffffull >> 9) ||
                offset > b->be.capacity || length > b->be.capacity - offset) {
                st = blk_backend_request(b, job, &job->io);
            } else {
                if (b->be.part_at != NULL)
                    first_part = b->be.part_at(b->be.ctx, offset, &first_available);
                if (b->be.part_at != NULL &&
                    first_part < b->be.stripe_parts && first_available != 0 &&
                    first_available < length && !(b->swap_cache && job->is_read))
                    st = blk_fanout(worker, job);
                else
                    st = b->swap_cache && job->is_read ?
                         blk_swap_read(worker, job) : blk_backend_request(b, job, &job->io);
            }
        }
        ft_done = lkl_ft_tsc();
        if (b->part_writer != NULL && !job->is_read && !job->is_flush) {
            struct blk_job *m;

            lkl_host_hlock_lock(b->lock);
            for (m = job; m != NULL; m = m->batch_next)
                (void)blk_part_access(b, m, job, 2);
            lkl_host_hlock_unlock(b->lock);
        }
        do {
            struct blk_job *next = job->batch_next;

            blk_complete(b, job, st, ft_take, ft_done, next == NULL);
            job = next;
        } while (job != NULL);
    }
}

/* Under b->lock: the backend-block widening of a job's sector range (two writes in one block order like overlapping ones). */
static void
blk_ord_set(const struct dev_blk *b, struct blk_job *j)
{
    j->ord_lo = j->sec_lo;
    j->ord_hi = j->sec_hi;
    if (b->be.block_bytes != 0 && j->sec_hi != ~0ull) {
        const u64 mask = b->be.block_bytes / 512 - 1;

        j->ord_lo &= ~mask;
        j->ord_hi = (j->sec_hi + mask) & ~mask;
    }
}

/* Under b->lock: the admitted write `head` goes to the ring at woff.  A swap ring write that crosses a stripe boundary is cut at the boundaries into one entry per stripe (each
 * a single-part write, so the per-part queues, the in-block merge and the part coalescer take it, and no write of the disk is "wide"): returns the number of entries, pieces[0] being
 * `head`, shrunk to the first stripe.  Falls back to one entry when the pool, the ring entries or the admission slots do not cover them.  Every entry is cached and publishing:
 * the caller links them, then copies the payload, then publishes. */
static u32
blk_cache_pieces(struct dev_blk *b, struct blk_job *head, u32 bytes, long woff, struct blk_job **pieces)
{
    u64 off = head->sec_lo * 512, left = bytes, sector;
    u32 size[BLK_SPLIT_MAX], n = 0, i, delta;
    const struct blk_job *p;

    head->cached = 1;
    head->publishing = 1;
    head->wb_off = (u32)woff;
    head->wb_ns = b->swap_cache && dev_ops->time != NULL ? dev_ops->time() : 0;
    pieces[0] = head;
    if (!b->swap_cache || b->part_queues == NULL)
        return 1;
    while (left != 0 && n < BLK_SPLIT_MAX) {
        u64 available = 0, take;
        const u32 part = b->be.part_at(b->be.ctx, off, &available);

        if (part >= b->be.stripe_parts || available == 0 || (available & 511) != 0)
            return 1;
        take = available < left ? available : left;
        size[n++] = (u32)take;
        off += take;
        left -= take;
    }
    if (left != 0 || n < 2 || b->wb_live + n > b->wb_job_limit || b->admitted_jobs + n > b->admit_job_limit)
        return 1;
    for (p = b->available, i = 1; i < n; i++, p = p->next)
        if (p == NULL)
            return 1;
    blk_dirty_add(b, head->sec_lo, head->sec_hi, -1);
    head->write_bytes = size[0];
    head->sec_hi = head->sec_lo + size[0] / 512;
    blk_ord_set(b, head);
    blk_dirty_add(b, head->sec_lo, head->sec_hi, +1);
    sector = head->sec_hi;
    delta = size[0];
    for (i = 1; i < n; i++) {
        struct blk_job *x = b->available;

        b->available = x->next;
        x->next = NULL;
        x->write_prev = NULL;
        x->req = NULL;
        x->status = NULL;
        x->io.type = DEV_BLK_TYPE_WRITE;
        x->io.prio = head->io.prio;
        x->io.sector = sector;
        x->io.buf = NULL;
        x->io.count = 0;
        x->io.buf_owned = 0;
        x->io.fua = 0;
        x->io.flush_one = 0;
        x->io.flush_part = 0;
        x->io.wext = NULL;
        x->io.nwext = 0;
#if defined(LKL_PF) && LKL_PF
        x->io.pf_disk = b->disk_unit;
        x->io.pf_gtid = 0;
#endif
        x->is_read = 0;
        x->is_flush = 0;
        x->run_next = NULL;
        x->batch_next = NULL;
        x->wb_next = NULL;
        x->fan_next = NULL;
        x->fan_next_byte = x->fan_bytes = 0;
        x->fan_inflight = 0;
        x->fan_error = DEV_BLK_STATUS_OK;
        x->cached = 1;
        x->wb_done = 0;
        x->cache_readers = 0;
        x->admitted = 0;
        x->publishing = 1;
        x->part_links = 0;
        x->qidx = head->qidx;
        x->seq = ++b->next_seq;
#if defined(LKL_PF) && LKL_PF
        x->io.pf_seq = x->seq;
#endif
        x->epoch = head->epoch;
        x->write_bytes = size[i];
        x->read_bytes = 0;
        x->sec_lo = sector;
        x->sec_hi = sector + size[i] / 512;
        blk_ord_set(b, x);
        x->wb_off = (u32)woff + delta;
        x->wb_ns = head->wb_ns;
        x->ft_dirty = 0;
        blk_dirty_add(b, x->sec_lo, x->sec_hi, +1);
        pieces[i] = x;
        sector = x->sec_hi;
        delta += size[i];
    }
    return n;
}

/* Under b->lock: a further entry of a split ring write joins the ordered write queue behind its predecessor. */
static void
blk_link_write(struct dev_blk *b, struct blk_job *j)
{
    j->write_prev = b->writes.last;
    if (b->writes.last != NULL)
        b->writes.last->next = j;
    else
        b->writes.first = j;
    b->writes.last = j;
    blk_parts_enqueue(b, j);
}

/* Under b->lock: the entry takes its place in the ring order at allocation (publishing keeps it from the host until its payload is copied). */
static void
blk_wb_link(struct dev_blk *b, struct blk_job *j)
{
    if (b->wb_last != NULL)
        b->wb_last->wb_next = j;
    else
        b->wb_first = j;
    b->wb_last = j;
    if (b->wb_live == 0)
        b->wb_tail = j->wb_off;
    b->wb_live++;
    b->wb_cached_total++;
    b->wb_cached_bytes += j->write_bytes;
}

static int
blk_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct dev_blk *b = (struct dev_blk *)dev;
    struct blk_outhdr *h;
    struct dev_iovec status;
    struct blk_job *job;
    struct blk_queue *pending;
    u8 *t;
    u32 type, ft_depth, bytes = 0, write_bytes = 0, i;
    u32 live = 0;
    int cacheable = 0, fua = 0;
#if DEV_BLK_PROFILE
    lkl_u64 cached_enq = 0;
#endif
    long woff = -1;
    struct blk_job *pieces[BLK_SPLIT_MAX];
    u32 npieces = 1;
#if defined(LKL_PF) && LKL_PF
    u64 pf_seq;
    u32 pf_gtid;
#endif

    if (req->buf_count < 2)
        goto out;                       /* no status buffer: nothing to report into */
    h = req->buf[0].iov_base;
    status = dev_virtio_req_tail(req);
    t = status.iov_base;
    if (req->buf[0].iov_len != sizeof(*h) || status.iov_len != 1)
        goto out;
    type = h->type;
    if ((type & DEV_BLK_T_FUA) != 0) {
        if ((type & ~DEV_BLK_T_FUA) != DEV_BLK_TYPE_WRITE ||
            !(b->dev.driver_features & (1ull << DEV_BLK_F_FUA)))
            goto unsupported;
        type = DEV_BLK_TYPE_WRITE;
        fua = 1;
    }
    if (type == DEV_BLK_TYPE_SWAPMAP && (b->dev.driver_features & (1ull << DEV_BLK_F_SWAPMAP)) != 0) {
        if (req->buf_count != 3 || req->buf[1].iov_len < (b->be.capacity / 4096 + 63) / 64 * 8)
            goto out;
        lkl_host_hlock_lock(b->lock);
        b->swapmap = req->buf[1].iov_base;
        b->be.swapmap(b->be.ctx, b->swapmap);
        lkl_host_hlock_unlock(b->lock);
        *t = DEV_BLK_STATUS_OK;
        dev_virtio_req_complete(req, 1);
        return 0;
    }
    if (type != DEV_BLK_TYPE_READ && type != DEV_BLK_TYPE_WRITE &&
        type != DEV_BLK_TYPE_FLUSH && type != DEV_BLK_TYPE_FLUSH_OUT)
        goto unsupported;
    if (req->buf_count < 3 && type != DEV_BLK_TYPE_FLUSH && type != DEV_BLK_TYPE_FLUSH_OUT)
        goto out;
    if (type == DEV_BLK_TYPE_WRITE) {
        bytes = req->total_len - (u32)sizeof(struct blk_outhdr) - 1;
        if (bytes != 0 && (bytes & 511) == 0 && h->sector <= (0x7fffffffffffffffull >> 9) &&
            h->sector < b->be.capacity / 512 && bytes <= b->be.capacity - h->sector * 512)
            write_bytes = bytes;
        /* Live from now on: before the write can reach the file, and before the guest can free the slot again. */
        if (b->swapmap != NULL && write_bytes != 0)
            for (u64 page = h->sector / 8; page <= (h->sector + write_bytes / 512 - 1) / 8; page++)
                (void)__atomic_fetch_or(&b->swapmap[page / 64], 1ull << (page % 64), __ATOMIC_SEQ_CST);
        cacheable = b->wb_buf != NULL && !b->be.read_only && !fua && write_bytes != 0 &&
                    (b->swap_cache ? write_bytes <= DEV_BLK_SWAP_WB_MAXREQ :
                     write_bytes <= DEV_BLK_WB_MAXREQ && req->buf_count <= DEV_VIRTIO_REQ_MAX_BUFS);
    }
    lkl_host_hlock_lock(b->lock);
    job = b->available;
    if (job != NULL)
        b->available = job->next;
    if (job == NULL || b->stopping) {
        if (job != NULL) {
            job->next = b->available;
            b->available = job;
        }
        lkl_host_hlock_unlock(b->lock);
        goto out;
    }
    job->next = NULL;
    pieces[0] = job;
    job->req = req;
    job->status = t;
    job->io.type = type;
    job->io.prio = h->ioprio;
    job->io.sector = h->sector;
    job->io.buf = req->buf_count <= DEV_VIRTIO_REQ_MAX_BUFS ? &req->buf[1] : NULL;
    job->io.count = req->buf_count - 2;
    job->io.buf_owned = 0;
    job->io.fua = fua;
    job->io.flush_one = 0;
    job->io.flush_part = 0;
    job->is_read = type == DEV_BLK_TYPE_READ;
    job->is_flush = type == DEV_BLK_TYPE_FLUSH || type == DEV_BLK_TYPE_FLUSH_OUT;
    job->run_next = NULL;
    job->batch_next = NULL;
    job->wb_next = NULL;
    job->cached = 0;
    job->wb_done = 0;
    job->cache_readers = 0;
    job->admitted = 0;
    job->publishing = 0;
    job->part_links = 0;
    job->qidx = (u32)q;
    job->seq = ++b->next_seq;
    job->epoch = b->epoch;
    if (job->is_flush)
        b->epoch++;
    job->write_bytes = write_bytes;
    job->read_bytes = job->is_read ?
        req->total_len - (u32)sizeof(struct blk_outhdr) - 1 : 0;
    job->sec_lo = 0;
    job->sec_hi = ~0ull;
    if (type == DEV_BLK_TYPE_READ || type == DEV_BLK_TYPE_WRITE) {
        const u32 length = req->total_len - (u32)sizeof(struct blk_outhdr) - 1;
        const u64 sectors = ((u64)length + 511) >> 9;

        job->sec_lo = h->sector;
        job->sec_hi = h->sector + (sectors ? sectors : 1) < h->sector ? ~0ull : h->sector + (sectors ? sectors : 1);
        if (type == DEV_BLK_TYPE_WRITE)
            blk_dirty_add(b, job->sec_lo, job->sec_hi, +1);
    }
    blk_ord_set(b, job);
    if (type == DEV_BLK_TYPE_WRITE) {
        if (b->parked_jobs == 0 && blk_admission_fits(b, job)) {
            if (cacheable && b->wb_live < b->wb_job_limit)
                woff = blk_wb_alloc(b, bytes);
            if (woff >= 0)
                npieces = blk_cache_pieces(b, job, bytes, woff, pieces);
            for (i = 0; i < npieces; i++)
                blk_admit(b, pieces[i]);
        } else {
            blk_park(b, job);
        }
    }
    job->ft_enq = lkl_ft_tsc();
#if defined(LKL_PF) && LKL_PF
    {
        u64 pf_enq = blk_pf_start(job->ft_enq);

        job->io.pf_seq = pf_seq = job->seq;
        job->io.pf_disk = b->disk_unit;
        job->io.pf_gtid = pf_gtid = 0;
        if (pf_enq) {
            u32 length = job->is_flush ? 0 :
                req->total_len - (u32)sizeof(struct blk_outhdr) - 1;

            job->io.pf_gtid = pf_gtid = lkl_pf_blk_gtid();
            lkl_pf_rec(MEM_BLK_QUEUE, pf_gtid, pf_enq, pf_enq,
                       pf_seq, h->sector,
                       ((u64)length << 32) | ((u64)b->disk_unit << 16) |
                       ((u32)q << 8) | ((u32)!!b->be.swap << 7) | type);
        }
    }
#endif
#if DEV_BLK_PROFILE
    if (job->is_read) {
        job->io.read_issue_tsc = job->ft_enq;
        job->io.read_writers_at_issue = (u8)b->writers;
    }
#endif
    job->ft_dirty = 0;
    ft_depth = __atomic_add_fetch(&b->ft_inflight, npieces, __ATOMIC_RELAXED);
    b->posted++;
    pending = job->is_read ?
        (job->read_bytes <= BLK_SMALL_READ_BYTES ? &b->small_reads : &b->reads) : &b->writes;
#if DEV_BLK_PROFILE
    for (i = 0; i < npieces; i++)
        blk_profile_enqueue(b, pieces[i], ft_depth);
#endif
    if (pending == &b->writes)
        job->write_prev = pending->last;
    if (pending->last != NULL)
        pending->last->next = job;
    else
        pending->first = job;
    pending->last = job;
    if (pending == &b->writes) {
        blk_parts_enqueue(b, job);
        for (i = 1; i < npieces; i++) {
            pieces[i]->ft_enq = job->ft_enq;
            blk_link_write(b, pieces[i]);
        }
    }
    for (i = 0; woff >= 0 && i < npieces; i++)
        blk_wb_link(b, pieces[i]);
    if (job->is_flush && b->first_flush == NULL)
        b->first_flush = job;
    lkl_host_hlock_unlock(b->lock);

    if (woff >= 0) {
        if (req->buf_count > DEV_VIRTIO_REQ_MAX_BUFS) {
            dev_virtio_req_read(req, 1, req->buf_count - 2, b->wb_buf + woff, bytes);
        } else {
            u32 pos = 0;

            for (i = 1; i + 1 < (u32)req->buf_count; i++) {
                dev_memcpy(b->wb_buf + woff + pos, req->buf[i].iov_base, req->buf[i].iov_len);
                pos += (u32)req->buf[i].iov_len;
            }
        }
        lkl_host_hlock_lock(b->lock);
        job->io.buf = NULL;
        job->io.count = 0;
        job->req = NULL;
        for (i = 0; i < npieces; i++) {
            pieces[i]->publishing = 0;
            if (b->part_queues != NULL)
                for (u32 n = 0; n < pieces[i]->part_links; n++)
                    blk_part_ready(b, pieces[i]->part_link[n].part);
        }
        b->posted--;                   /* WB has copied the payload and returns its head */
        live = b->wb_live;
#if DEV_BLK_PROFILE
        cached_enq = job->ft_enq;
#endif
        lkl_host_hlock_unlock(b->lock);
    }
    LKL_FT_VALUE("#blk.qdepth", ft_depth);
    if (woff >= 0) {
        LKL_FT_VALUE("#blk.wb_live", live);
#if DEV_BLK_PROFILE
        if (b->swap_cache)
            dev_blk_latency_record(&b->profile.write_queue, lkl_ft_tsc() - cached_enq);
#endif
        *t = DEV_BLK_STATUS_OK;
        dev_virtio_req_complete(req, 1);
#if defined(LKL_PF) && LKL_PF
        blk_pf_complete(b, pf_seq, pf_gtid, 0, DEV_BLK_STATUS_OK | (1u << 8));
#endif
    }
    blk_kick(b);
    return 0;
out:
    if (req->buf_count >= 2)
        *t = DEV_BLK_STATUS_IOERR;
    dev_virtio_req_complete(req, req->buf_count >= 2 ? 1 : 0);
#if defined(LKL_PF) && LKL_PF
    blk_pf_abort(b, 0, 0, DEV_BLK_STATUS_IOERR);
#endif
    return 0;
unsupported:
    *t = DEV_BLK_STATUS_UNSUP;
    dev_virtio_req_complete(req, 1);
#if defined(LKL_PF) && LKL_PF
    blk_pf_abort(b, 0, 0, DEV_BLK_STATUS_UNSUP);
#endif
    return 0;
}

/* Wait (DEAD-agnostic, bounded) until every cached write reached the host file; returns the milliseconds waited (100 ms steps). */
static lkl_u32
blk_wb_drain(struct dev_blk *b, lkl_u32 bound_ms)
{
    lkl_u32 waited = 0;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("blk.wb_drain"));

    for (;;) {
        lkl_u32 seen = __atomic_load_n(&b->done, __ATOMIC_SEQ_CST);
        u32 live;

        lkl_host_hlock_lock(b->lock);
        live = b->wb_live;
        lkl_host_hlock_unlock(b->lock);
        if (live == 0) {
            lkl_mw_found(&mw, &b->done);
            return waited;
        }
        if (waited >= bound_ms)
            return waited;
        blk_kick(b);
        (void)lkl_mw_wait_ms_teardown(&mw, &b->done, seen, 100);
        waited += 100;
    }
}

/* Shutdown waits for ACKed cached writes this long, root and swap alike.  The slowest host call observed is 22 s (docs/PS5_BLK_WRITEBACK.md); 60 s lets a drain survive
 * two such calls back to back (the ring merges to a few host calls, so the rest is milliseconds) while a wedged host still cannot hold the teardown forever.  The old
 * 10 s / 30 s were below the tail, so a slow but healthy host lost ACKed data. */
#define BLK_SHUTDOWN_DRAIN_MS 60000u
#ifdef LKL_DEV_TEST
lkl_u32 dev_blk_test_drain_ms;          /* host tests shorten the bound to exercise the loss path */
#endif

static lkl_u32
blk_drain_bound_ms(void)
{
#ifdef LKL_DEV_TEST
    if (dev_blk_test_drain_ms != 0)
        return dev_blk_test_drain_ms;
#endif
    return BLK_SHUTDOWN_DRAIN_MS;
}

static void
blk_shutdown(struct dev_vdev *dev)
{
    struct dev_blk *b = (struct dev_blk *)dev;
    int i, n = b->nworkers;
    u32 lost_jobs = 0;
    u64 lost_bytes = 0;

    if (n > 0) {
        /* The descriptor lives in the kproc table: close it from a worker.  Also under DEAD (HALT): the workers keep serving this request.  First the write-back cache: the guest was
         * told those writes happened. */
        if (b->wb_buf != NULL) {
            u32 live0, live1, errs;
            u64 cached, cbytes, wbytes0, wbytes1;
            lkl_u32 waited;

            lkl_host_hlock_lock(b->lock);
            live0 = b->wb_live; cached = b->wb_cached_total; cbytes = b->wb_cached_bytes; wbytes0 = b->wb_written_bytes;
            lkl_host_hlock_unlock(b->lock);
            lkl_printf("ps5: blk wb drain begin: live=%u cached_writes=%llu cached_bytes=%llu written_bytes=%llu dead=%d\n", live0, (unsigned long long)cached, (unsigned long long)cbytes,
                       (unsigned long long)wbytes0, lkl_host_is_dead() ? 1 : 0);
            waited = blk_wb_drain(b, blk_drain_bound_ms());
            lkl_host_hlock_lock(b->lock);
            live1 = b->wb_live; errs = b->wb_errs; wbytes1 = b->wb_written_bytes;
            lkl_host_hlock_unlock(b->lock);
            lkl_printf("ps5: blk wb drained: live_left=%u written_bytes=%llu of cached_bytes=%llu (%llu at begin) deferred_write_errors=%u waited_ms<=%u -> %s\n", live1, (unsigned long long)wbytes1,
                       (unsigned long long)cbytes, (unsigned long long)wbytes0, errs, waited + 100, live1 == 0 && errs == 0 && wbytes1 == cbytes ? "OK" : "INCOMPLETE");
        }
        /* Stop admission before requesting close: an in-flight stripe still
         * owns its guest destination and backend descriptors until its parent
         * has observed every piece's completion. */
        lkl_host_hlock_lock(b->lock);
        b->stopping = 1;
        for (const struct blk_job *j = b->writes.first; j != NULL; j = j->next)
            if (j->cached && !j->wb_done) {     /* ACKed to the guest, not yet on the host: dropping it loses it */
                lost_jobs++;
                lost_bytes += j->write_bytes;
            }
        blk_drop_queue(b, &b->small_reads);
        blk_drop_queue(b, &b->reads);
        blk_drop_queue(b, &b->writes);
        b->close_req = 1;
        lkl_host_hlock_unlock(b->lock);
        blk_kick_all(b);
        (void)blk_wait_req(b, &b->close_req, 10000);
        lkl_host_hlock_lock(b->lock);
        {
            const u32 errs = b->wb_errs, sync_failed = b->sync_failed;
            const u64 wb_bytes = b->wb_cached_bytes - b->wb_written_bytes;

            lkl_host_hlock_unlock(b->lock);
            if (lost_jobs != 0 || errs != 0 || sync_failed != 0)
                lkl_printf("ps5: blk DATA LOSS at shutdown: dropped_acked_writes=%u dropped_bytes=%llu unwritten_bytes=%llu failed_deferred_writes=%u fsync_failed_parts=%u\n",
                           lost_jobs, (unsigned long long)lost_bytes, (unsigned long long)wb_bytes, errs, sync_failed);
            else
                lkl_printf("ps5: blk shutdown synced: fsync_failed_parts=0\n");
        }
    }
    lkl_host_hlock_lock(b->lock);
    b->stopping = 1;
    lkl_host_hlock_unlock(b->lock);
    blk_kick_all(b);
    for (i = 0; i < n; i++) {
        dev_ops->thread_join(b->workers[i].thread);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
    }
    b->nworkers = 0;
}

static void
blk_release(struct dev_vdev *dev)
{
    struct dev_blk *b = (struct dev_blk *)dev;

    if (b->be.release != NULL)
        b->be.release(b->be.ctx);
    if (b->lock != NULL)
        lkl_host_hlock_free(b->lock);
    dev_blk_free(b->wb_buf);
    if (b->part_writer != NULL)
        dev_free(b->part_writer);
    if (b->part_queues != NULL)
        dev_free(b->part_queues);
    if (b->workers != NULL && b->workers != b->inline_workers)
        dev_blk_free(b->workers);
    dev_blk_free(b);
}

static const struct dev_vdev_ops blk_vdev_ops = {
    .check_features = blk_check_features,
    .enqueue = blk_enqueue,
    .shutdown = blk_shutdown,
};

static void
blk_destroy_unregistered(struct dev_blk *b)
{
    /* Never registered with the transport: stop whatever started and free
     * (release() hands the backend context back exactly once). */
    blk_shutdown(&b->dev);
    blk_release(&b->dev);
}

/* The write-back ring size: the target's (PS5: 4 MiB root, 32 MiB swap; the FreeBSD tiers: none).  A test blob can ask for the PS5's ring on the VM tier with `blk_wb_kib=4096`, so the tier
 * measures the cached-write behaviour the console has (docs/PS5_DISK_STALL.md). */
static u32
blk_wb_bytes(void)
{
#if LKL_CORE_TEST
    return (u32)(lkl_core_user_option("blk_wb_kib", LKL_TARGET_BLK_WB_BYTES >> 10) << 10);
#else
    return LKL_TARGET_BLK_WB_BYTES;
#endif
}

int
dev_blk_add(const struct dev_blk_backend *be, u32 nqueues, int *id_out)
{
    struct dev_blk *b;
    u32 njobs;
    int err;

    if (be == NULL)
        return LKL_EINVAL;
    if (be->request == NULL || be->capacity == 0 || (be->capacity & 511) != 0 ||
        (be->stripe_parts != 0 && (be->part_at == NULL || be->part_off == NULL)) ||
        (be->stripe_parts == 0 && (be->part_at != NULL || be->part_off != NULL)) ||
        nqueues == 0 || nqueues > LKL_BOOT_MAX_CPUS) {
        if (be->release != NULL)
            be->release(be->ctx);
        return LKL_EINVAL;
    }
    const u32 wb_bytes = blk_wb_bytes();

    njobs = nqueues * DEV_BLK_QUEUE_DEPTH +
            (be->swap && wb_bytes != 0 ?
             DEV_BLK_SWAP_WB_JOBS : DEV_BLK_WB_JOBS);
    b = dev_blk_alloc(sizeof(*b) + njobs * sizeof(b->jobs[0]));
    if (b == NULL) {
        if (be->release != NULL)
            be->release(be->ctx);
        return LKL_ENOMEM;
    }
    b->be = *be;
    b->nqueues = nqueues;
    b->worker_limit = DEV_BLK_WORKERS;
    b->read_lanes = 0;
    b->writer_limit = 3;
    b->workers = b->inline_workers;
    b->admit_job_limit = BLK_ADMIT_WRITE_JOBS;
    b->admit_byte_limit = BLK_ADMIT_WRITE_BYTES;
    b->wb_job_limit = DEV_BLK_WB_JOBS;
    if (be->stripe_parts != 0) {
        b->worker_limit = be->stripe_parts + 1 < DEV_BLK_STRIPE_HOST_CALLS ? be->stripe_parts + 1 : DEV_BLK_STRIPE_HOST_CALLS;
        b->writer_limit = b->worker_limit - 1;          /* one worker stays the short-read lane */
        /* read_lanes: set below, for every disk */
        b->part_writer = dev_alloc((unsigned long)be->stripe_parts * sizeof(*b->part_writer));
        if (b->part_writer == NULL) {
            blk_release(&b->dev);
            return LKL_ENOMEM;
        }
        dev_memset(b->part_writer, 0,
                   (unsigned long)be->stripe_parts * sizeof(*b->part_writer));
        b->part_queues = dev_alloc((unsigned long)be->stripe_parts * sizeof(*b->part_queues));
        if (b->part_queues == NULL) {
            blk_release(&b->dev);
            return LKL_ENOMEM;
        }
        dev_memset(b->part_queues, 0,
                   (unsigned long)be->stripe_parts * sizeof(*b->part_queues));
        b->ready_part_first = b->ready_part_last = ~0u;
    }
    b->read_lanes = blk_read_lanes(b->worker_limit);     /* read-only workers on top: reads queue behind neither the writers' lanes nor the five legacy workers */
    if (b->worker_limit + b->read_lanes > DEV_BLK_WORKERS) {
        b->workers = dev_blk_alloc((b->worker_limit + b->read_lanes) * sizeof(*b->workers));
        if (b->workers == NULL) {
            blk_release(&b->dev);
            return LKL_ENOMEM;
        }
    }
    b->health.unit = blk_disk_unit++;
#if DEV_BLK_PROFILE || (defined(LKL_PF) && LKL_PF)
    b->disk_unit = b->health.unit;
#endif
    if (b->be.health_bind != NULL)
        b->be.health_bind(b->be.ctx, &b->health);
#if DEV_BLK_PROFILE
    if (b->be.profile_bind != NULL)
        b->be.profile_bind(b->be.ctx, &b->profile);
#endif
    b->dev.device_id = DEV_VIRTIO_ID_BLOCK;
    b->dev.device_features = (1ull << VIRTIO_BLK_F_FLUSH) | (1ull << VIRTIO_BLK_F_SEG_MAX) |
                             (1ull << DEV_VIRTIO_F_INDIRECT_DESC);
    if (be->read_only)
        b->dev.device_features |= 1ull << VIRTIO_BLK_F_RO;
    else
        b->dev.device_features |= 1ull << DEV_BLK_F_FUA;
    if (be->solid_state)
        b->dev.device_features |= 1ull << DEV_BLK_F_NONROT;
    if (be->swapmap != NULL && !be->read_only)
        b->dev.device_features |= 1ull << DEV_BLK_F_SWAPMAP;
    if (nqueues > 1) {
        b->dev.device_features |= 1ull << VIRTIO_BLK_F_MQ;
        *(u16 *)(b->config + BLK_CONFIG_NQUEUES) = (u16)nqueues;
    }
    b->dev.config_data = b->config;
    b->dev.config_len = BLK_CONFIG_LEN;
    b->dev.ops = &blk_vdev_ops;
    b->dev.async = 1;
    b->dev.bufs_lazy = 1;
    b->dev.max_chain = DEV_BLK_MAX_SEGMENTS + 2;
    b->dev.release = blk_release;
    *(u64 *)b->config = be->capacity / 512;
    *(u32 *)(b->config + BLK_CONFIG_SEG_MAX) = DEV_BLK_MAX_SEGMENTS;
    for (u32 j = 0; j < njobs; j++) {
        b->jobs[j].next = b->available;
        b->available = &b->jobs[j];
    }
    if (wb_bytes != 0 && !be->read_only && !be->write_through) {
        b->swap_cache = be->swap;
        b->wb_job_limit = be->swap ? DEV_BLK_SWAP_WB_JOBS : DEV_BLK_WB_JOBS;
        b->admit_job_limit = be->swap ? BLK_SWAP_ADMIT_WRITE_JOBS : BLK_ADMIT_WRITE_JOBS;
        b->admit_byte_limit = be->swap ? BLK_SWAP_ADMIT_WRITE_BYTES : BLK_ADMIT_WRITE_BYTES;
        b->wb_size = be->swap ? wb_bytes * BLK_SWAP_WB_MULTIPLIER : wb_bytes;
        b->wb_buf = dev_blk_alloc(b->wb_size);
        if (b->wb_buf == NULL) {
            b->swap_cache = 0;
            b->wb_size = 0;
        }
    }
    b->lock = lkl_host_hlock_alloc();
    if (b->lock == NULL) {
        blk_release(&b->dev);
        return LKL_ENOMEM;
    }
    for (b->nworkers = 0; b->nworkers < (int)(b->worker_limit + b->read_lanes); b->nworkers++) {
        struct blk_worker *w = &b->workers[b->nworkers];
        lkl_thread_t t;

        w->disk = b;
        w->wake = 0;
        w->idx = (u32)b->nworkers;
        w->read_only = w->idx >= b->worker_limit;
        t = dev_thread_create(blk_worker, w);

        if (t == 0) {
            blk_destroy_unregistered(b);
            return LKL_ENOMEM;
        }
        w->thread = t;
        DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    }
    err = dev_virtio_setup(&b->dev, nqueues, DEV_BLK_QUEUE_DEPTH);
    if (err != 0) {
        blk_destroy_unregistered(b);
        return err;
    }
    b->next_blk = blk_list;
    blk_list = b;
    if (be->open != NULL) {
        lkl_host_hlock_lock(b->lock);
        b->open_req = 1;
        lkl_host_hlock_unlock(b->lock);
        blk_kick_all(b);
        (void)blk_wait_req(b, &b->open_req, 0);
        err = b->open_err;
        if (err != 0) {
            blk_list = b->next_blk;
            dev_virtio_cleanup(&b->dev);    /* shutdown, then release() frees b and ctx */
            return err;
        }
    }
    if (id_out != NULL)
        *id_out = (int)b->dev.mmio_id;
    return 0;
}

#if DEV_BLK_PROFILE
static void
blk_latency_snapshot(struct dev_blk_read_latency *dst, struct dev_blk_read_latency *src)
{
    dst->n = __atomic_exchange_n(&src->n, 0, __ATOMIC_RELAXED);
    dst->cycles = __atomic_exchange_n(&src->cycles, 0, __ATOMIC_RELAXED);
    dst->max_cycles = __atomic_exchange_n(&src->max_cycles, 0, __ATOMIC_RELAXED);
    dst->over_1ms = __atomic_exchange_n(&src->over_1ms, 0, __ATOMIC_RELAXED);
    dst->over_10ms = __atomic_exchange_n(&src->over_10ms, 0, __ATOMIC_RELAXED);
    dst->over_100ms = __atomic_exchange_n(&src->over_100ms, 0, __ATOMIC_RELAXED);
}

/* Lifetime histograms are monotonically counted even when the logger drops
 * a 15-second snapshot. The threshold is conservative (bucket upper bound). */
static u64
blk_latency_p99(const struct dev_blk_read_latency *src, u64 *total)
{
    u64 n = __atomic_load_n(&src->lifetime_n, __ATOMIC_RELAXED);
    u64 target = n - n / 100, seen = 0;

    *total = n;
    if (n == 0)
        return 0;
    for (u32 bucket = 0; bucket < 32; bucket++) {
        seen += __atomic_load_n(&src->lifetime_us[bucket], __ATOMIC_RELAXED);
        if (seen >= target)
            return 1ull << bucket;
    }
    return 1ull << 31;
}

static void
blk_latency_line(int disk, const char *site, const struct dev_blk_read_latency *s,
                 const struct dev_blk_read_latency *src)
{
    u64 total, p99_us = blk_latency_p99(src, &total);

    lkl_printf("ps5: blkdiag disk=vd%c %s n=%llu avg_us=%llu max_us=%llu gt1ms=%llu gt10ms=%llu gt100ms=%llu lifetime_n=%llu p99_le_us=%llu\n",
               disk, site, (unsigned long long)s->n,
               (unsigned long long)(s->n ? s->cycles / s->n / 1599u : 0),
               (unsigned long long)(s->max_cycles / 1599u),
               (unsigned long long)s->over_1ms, (unsigned long long)s->over_10ms,
               (unsigned long long)s->over_100ms, (unsigned long long)total,
               (unsigned long long)p99_us);
}
#endif

#if DEV_BLK_PROFILE
/* The PS5 sampler stops before device teardown (core/entry/boot.c), so the
 * live disk list and its locks remain valid throughout this snapshot. */
void
dev_blk_profile_line(void)
{
    for (struct dev_blk *b = blk_list; b != NULL; b = b->next_blk) {
        struct dev_blk_queue_profile q;
        struct dev_blk_queue_profile *p = &b->profile.queue;
        u64 calls, bytes, s4k, s64k, s256k, big;
        struct dev_blk_read_latency read_queue, read_start, host_read, write_queue, host_write;
        u64 writers_issue, writers_take;
        u32 posted, parked, admitted, admitted_bytes, running, acked, max_parked_q = 0;

        lkl_host_hlock_lock(b->lock);
        dev_memcpy(&q, p, sizeof(q));
        posted = b->posted;
        parked = b->parked_jobs;
        admitted = b->admitted_jobs;
        admitted_bytes = b->admitted_bytes;
        running = b->writers;
        for (struct blk_job *j = b->fanouts; j != NULL; j = j->fan_next)
            if (!j->is_read && j->fan_inflight > 1)
                running += j->fan_inflight - 1;
        acked = b->wb_live;
        for (u32 n = 0; n < b->nqueues; n++)
            if (b->parked[n].count > max_parked_q)
                max_parked_q = b->parked[n].count;
        dev_memset(&p->enq_wt, 0, sizeof(*p) - offsetof(struct dev_blk_queue_profile, enq_wt));
        p->peak_wt = p->q_wt;
        p->peak_wb = p->q_wb;
        p->peak_flush = p->q_flush;
        p->peak_all = __atomic_load_n(&b->ft_inflight, __ATOMIC_RELAXED);
        p->peak_writers = b->writers;
        lkl_host_hlock_unlock(b->lock);
        calls = __atomic_exchange_n(&b->profile.host_calls, 0, __ATOMIC_RELAXED);
        bytes = __atomic_exchange_n(&b->profile.host_bytes, 0, __ATOMIC_RELAXED);
        s4k = __atomic_exchange_n(&b->profile.host_le4k, 0, __ATOMIC_RELAXED);
        s64k = __atomic_exchange_n(&b->profile.host_le64k, 0, __ATOMIC_RELAXED);
        s256k = __atomic_exchange_n(&b->profile.host_le256k, 0, __ATOMIC_RELAXED);
        big = __atomic_exchange_n(&b->profile.host_gt256k, 0, __ATOMIC_RELAXED);
        blk_latency_snapshot(&read_queue, &b->profile.read_queue);
        blk_latency_snapshot(&read_start, &b->profile.read_start);
        blk_latency_snapshot(&host_read, &b->profile.host_read);
        blk_latency_snapshot(&write_queue, &b->profile.write_queue);
        blk_latency_snapshot(&host_write, &b->profile.host_write);
        writers_issue = __atomic_exchange_n(&b->profile.read_writers_at_issue, 0, __ATOMIC_RELAXED);
        writers_take = __atomic_exchange_n(&b->profile.read_writers_at_take, 0, __ATOMIC_RELAXED);
        lkl_printf("ps5: blkdiag disk=vd%c swap=%d wb=%u q wt=%u wb=%u fl=%u rd=%u peak wt=%u wb=%u fl=%u all=%u wr=%u\n",
                   (int)('a' + b->disk_unit), b->be.swap, b->wb_size,
                   q.q_wt, q.q_wb, q.q_flush, q.q_read,
                   q.peak_wt, q.peak_wb, q.peak_flush, q.peak_all, q.peak_writers);
        lkl_printf("ps5: blkdiag disk=vd%c host_errors=%u\n",
                   (int)('a' + b->disk_unit), __atomic_load_n(&b->health.errors, __ATOMIC_RELAXED));
        {
            u64 waits = 0;

            for (u32 r = 0; r <= BLK_IDLE_UNEXPLAINED; r++)
                waits += q.idle_waits[r];
            lkl_printf("ps5: blkdiag disk=vd%c idle_queue n=%llu ready_avg=%llu running_avg=%llu wait_ms admission=%llu writers=%llu shared=%llu bytes=%llu part=%llu overlap=%llu barrier=%llu unexplained=%llu pick_n=%llu pick_avg_us=%llu pick_max_us=%llu\n",
                       (int)('a' + b->disk_unit), (unsigned long long)waits,
                       (unsigned long long)(waits ? q.idle_ready_sum / waits : 0),
                       (unsigned long long)(waits ? q.idle_running_sum / waits : 0),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_ADMISSION] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_WRITER_CAP] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_SHARED_CAP] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_BYTE_CAP] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_PART_BUSY] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_OVERLAP] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_BARRIER] / 1599000u),
                       (unsigned long long)(q.idle_cycles[BLK_IDLE_UNEXPLAINED] / 1599000u),
                       (unsigned long long)q.pick_calls,
                       (unsigned long long)(q.pick_calls ? q.pick_cycles / q.pick_calls / 1599u : 0),
                       (unsigned long long)(q.pick_max_cycles / 1599u));
        }
        lkl_printf("ps5: blkdiag disk=vd%c enq wt=%llu wb=%llu fl=%llu rd=%llu take wt=%llu wb=%llu fl=%llu\n",
                   (int)('a' + b->disk_unit), (unsigned long long)q.enq_wt, (unsigned long long)q.enq_wb,
                   (unsigned long long)q.enq_flush, (unsigned long long)q.enq_read,
                   (unsigned long long)q.take_wt, (unsigned long long)q.take_wb, (unsigned long long)q.take_flush);
        lkl_printf("ps5: blkdiag disk=vd%c blocked writers=%llu shared=%llu bytes=%llu overlap=%llu barrier=%llu read_first=%llu\n",
                   (int)('a' + b->disk_unit), (unsigned long long)q.cap_writers, (unsigned long long)q.cap_shared,
                   (unsigned long long)q.cap_bytes, (unsigned long long)q.overlap, (unsigned long long)q.barrier,
                   (unsigned long long)q.read_first);
        if (b->part_writer != NULL)
            lkl_printf("ps5: blkdiag disk=vd%c stripe parts=%u writer_cap=%u blocked_part=%llu\n",
                       (int)('a' + b->disk_unit), b->be.stripe_parts, b->writer_limit,
                       (unsigned long long)q.cap_part);
        lkl_printf("ps5: blkdiag disk=vd%c pwritev calls=%llu kib=%llu size_le4k=%llu le64k=%llu le256k=%llu gt256k=%llu\n",
                   (int)('a' + b->disk_unit), (unsigned long long)calls, (unsigned long long)(bytes >> 10),
                   (unsigned long long)s4k, (unsigned long long)s64k, (unsigned long long)s256k, (unsigned long long)big);
        lkl_printf("ps5: blkdiag disk=vd%c posted=%u deferred=%u max_vq_deferred=%u admitted_jobs=%u admitted_kib=%u running_calls=%u wb_ack_pending=%u\n",
                   (int)('a' + b->disk_unit), posted, parked, max_parked_q, admitted, admitted_bytes >> 10, running, acked);
        blk_latency_line((int)('a' + b->disk_unit), "read_queue", &read_queue, &b->profile.read_queue);
        blk_latency_line((int)('a' + b->disk_unit), "read_to_host", &read_start, &b->profile.read_start);
        blk_latency_line((int)('a' + b->disk_unit), "host_preadv", &host_read, &b->profile.host_read);
        blk_latency_line((int)('a' + b->disk_unit), "write_queue", &write_queue, &b->profile.write_queue);
        blk_latency_line((int)('a' + b->disk_unit), "host_pwritev", &host_write, &b->profile.host_write);
        lkl_printf("ps5: blkdiag disk=vd%c read_writers issue=%llu dispatch=%llu cache_full=%llu cache_partial=%llu\n",
                   (int)('a' + b->disk_unit), (unsigned long long)writers_issue,
                   (unsigned long long)writers_take,
                   (unsigned long long)__atomic_load_n(&b->profile.swap_cache_full_reads, __ATOMIC_RELAXED),
                   (unsigned long long)__atomic_load_n(&b->profile.swap_cache_partial_reads, __ATOMIC_RELAXED));
        if (b->be.parts_line != NULL)
            b->be.parts_line(b->be.ctx, b->disk_unit);
        blk_dur_line(b);
    }
}
#endif

#if DEV_BLK_PROFILE
/* `blkdiag dur`, from the sampler's dump (an independent carrier: not the guest tick).  Per disk: when the oldest write no fsync has covered yet completed and when the last
 * successful fsync did (`now_ms` and `fsync_ok_ms` are lkl_mw_now() milliseconds, the clock of the `blk wlog` lines), fsync count/errors/latency, and the write-back state that the
 * teardown `DATA LOSS` line only prints at the end.  The device-wide lkl_dev_stats follow the last disk. */
static void
blk_dur_line(struct dev_blk *b)
{
    struct dev_blk_dur d;
    u32 wb_live, wb_errs, sync_failed;
    int wb_err;
    u64 cached, cbytes, wbytes;

    if (b->be.dur_get == NULL)
        return;
    lkl_host_hlock_lock(b->lock);
    wb_live = b->wb_live;
    wb_errs = b->wb_errs;
    wb_err = b->wb_err;
    sync_failed = b->sync_failed;
    cached = b->wb_cached_total;
    cbytes = b->wb_cached_bytes;
    wbytes = b->wb_written_bytes;
    lkl_host_hlock_unlock(b->lock);
    b->be.dur_get(b->be.ctx, &d);
    lkl_printf("ps5: blkdiag dur disk=vd%c now_ms=%llu parts=%u dirty=%u unsynced_ms=%llu fsync_ok_ms=%llu fsync_ago_ms=%llu\n",
               (int)('a' + b->disk_unit), (unsigned long long)(d.now_ns / 1000000u), d.parts, d.dirty_parts,
               (unsigned long long)(d.oldest_unsynced_ns ? (d.now_ns - d.oldest_unsynced_ns) / 1000000u : 0),
               (unsigned long long)(d.last_fsync_ok_ns / 1000000u),
               (unsigned long long)(d.last_fsync_ok_ns ? (d.now_ns - d.last_fsync_ok_ns) / 1000000u : 0));
    lkl_printf("ps5: blkdiag dur2 disk=vd%c fsync=%llu/%llu/%llu/%llu wb=%u/%u/%d/%u cached=%llu/%llu written_kib=%llu wlog=%llu/%llu/%llu\n",
               (int)('a' + b->disk_unit), (unsigned long long)d.fsync_n, (unsigned long long)d.fsync_err,
               (unsigned long long)(d.fsync_n ? d.fsync_lat_sum_us / d.fsync_n : 0), (unsigned long long)d.fsync_lat_max_us,
               wb_live, wb_errs, wb_err, sync_failed, (unsigned long long)cached, (unsigned long long)(cbytes >> 10),
               (unsigned long long)(wbytes >> 10), (unsigned long long)d.wlog_records, (unsigned long long)d.wlog_lines,
               (unsigned long long)d.wlog_holes);
    if (b->next_blk == NULL) {
        struct lkl_dev_stats s;

        lkl_dev_stats(&s);
        lkl_printf("ps5: blkdiag durs rd=%llu/%llu wr=%llu/%llu fl=%llu err=%llu partial=%llu errno=%u dev=%u workers=%u\n",
                   (unsigned long long)s.blk_read_ops, (unsigned long long)(s.blk_read_bytes >> 10),
                   (unsigned long long)s.blk_write_ops, (unsigned long long)(s.blk_write_bytes >> 10),
                   (unsigned long long)s.blk_flush_ops, (unsigned long long)s.blk_errors, (unsigned long long)s.blk_partial,
                   s.blk_last_errno, s.ndevices, s.nworkers);
    }
}
#endif

/* The profile sampler's pass: print each disk's pending write-log line once it is 1 s old, so a death loses at most the last second of host calls. */
void
dev_blk_wlog_tick(void)
{
    for (struct dev_blk *b = blk_list; b != NULL; b = b->next_blk)
        if (b->be.wlog_flush != NULL)
            b->be.wlog_flush(b->be.ctx, 0);
}

void
dev_blk_fini(void)
{
    struct dev_blk *b;

    while ((b = blk_list) != NULL) {
        blk_list = b->next_blk;
        dev_virtio_cleanup(&b->dev);    /* shutdown, then release() frees b */
    }
    blk_disk_unit = 0;
}
