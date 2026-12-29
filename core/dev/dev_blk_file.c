/*
 * dev_blk_file.c - virtio-blk backend over a FreeBSD descriptor, at syscall
 * level (kern_preadv/kern_pwritev/kern_fsync/kern_close, fget/finstall).
 *
 * The descriptor belongs to the BOOT caller (controller).  It is fget()ed, then
 * finstall()ed into the process table of kproc "lkl" so the I/O worker kthreads
 * (threads of that process) can address it; the controller's own descriptor is
 * left alone.  I/O uses UIO_SYSSPACE uios over the guest buffers, which are LKL
 * RAM kernel addresses (kern_pread/kern_pwrite would treat them as user
 * pointers).  Linux semantics preserved from src/lkl/image.c and
 * host/freebsd/lkl_image_file.c: whole-request transfer with retry of short
 * transfers and EINTR, EIO on EOF, capacity range check, flush = fsync.
 */
#include "dev_internal.h"
#include "lkl_blk_gate.h"
#include "lkl_ft.h"
#include "lkl_hostwait.h"
#include "lkl_mw.h"
#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
enum {
#define PF_KIND(name, value, fields) name = value,
#include "lkl_pf_kinds_mem.h"
#undef PF_KIND
};
#endif
extern int lkl_printf(const char *fmt, ...);        /* the core log ring (host_log.c); mocked by the host tests */

#define FILE_UIO_BYTES 128

#if LKL_CORE_TEST
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt);
__attribute__((weak)) unsigned long lkl_core_user_option(const char *key, unsigned long dflt) { (void)key; return dflt; }   /* boot.c overrides it; host tests use this default */
#include "dev_blk_model.inc"
#endif

/* Descriptor lifecycle of the part files (the periodic `ps5: stats: host-files` line, lkl_dev_file_line).  Cumulative since the core was loaded, across disks and boots: a
 * leak is a growing difference.  open/close: descriptors in the kproc "lkl" table (finstall in file_open / kern_close in file_close or in file_open's unwinding).
 * ref/unref: the BOOT fget references of the parts (taken in lkl_dev_blk_add_file, dropped in file_open after the install or in file_release). */
static struct {
    u64 open, close, ref, unref;
} file_fds;

/* BFS batch writes (docs/PS5_BLK_WRITEBACK.md "BFS batch writes"): the only way a host write call allocates.  Counters of the bitmap sync, interval per disk (file_ctx.bsi, printed and reset
 * by file_parts_line) and cumulative over every disk (file_bs, the `ps5: stats: bfs-sync` line). */
struct file_bs_stats {
    u64 calls;                   /* bfs_fbc_sync calls made (a retry is a call) */
    u64 joined;                  /* writes covered by another writer's sync that started after their host call */
    u64 retry;                   /* first call failed, one retry made */
    u64 fail;                    /* syncs that failed after the retry */
    u64 us_sum, us_max;          /* time inside bfs_fbc_sync */
    u64 risky, blocks;           /* host calls that touched >= 2 blocks with a possible hole, and the blocks they covered */
};
static struct file_bs_stats file_bs;
/* Per-disk state of the sync; lock is NULL on a read-only disk and on a target without the import (no BFS there: nothing to sync). */
struct file_bsync {
    void *lock;                  /* dev_ops mutex (sleepable), held across the sync call: the group commit */
    u64 issued;                  /* risky host calls completed (atomic): a call's ticket */
    u64 done;                    /* under lock: every ticket <= done is covered by a sync that started after its host call returned */
};

/* BFS, Sony's filesystem under /user, stores a file in 64 KiB blocks.  A host write that is smaller than a block or not aligned to one makes BFS read the old block from the SSD
 * (a synchronous round trip through the single-threaded IOD pipeline, about 0.7 ms) and, in a hole, allocate it and flush metadata (more round trips).  Every host write
 * therefore covers whole blocks aligned to 64 KiB in its part file (docs/PS5_BLK_WRITEBACK.md "Whole-block host writes").  A stripe is a multiple of 64 KiB and starts at a
 * multiple of its size inside the part file, so a logical 64 KiB block is exactly one file block. */
#define FILE_BLOCK_BYTES DEV_BLK_BFS_BLOCK_BYTES
/* Error reporting (file_error_report).  Distinct errors remembered so a retrying guest does not repeat a line; lines per disk and boot; failed reads probed per disk and boot
 * (each probe is 5 + parts - 1 block reads); neighbours read on each side of a failed block; failing parts named in a probe line. */
#define FILE_ERR_KEYS 64u
#define FILE_ERR_LINES 256u
#define FILE_PROBE_RUNS 16u
#define FILE_PROBE_NB 2u
#define FILE_PROBE_FAILPARTS 8u     /* a probe line must stay under the 199 bytes lkl_printf keeps */
/* A call is written by one thread at a time and the scheduler lets at most FILE_CALLS threads write at once (the writer lanes and the fan-out borrowers; a read lane or a
 * read parent never runs a write piece, dev_blk.c blk_piece_take). */
#define FILE_CALLS DEV_BLK_STRIPE_HOST_CALLS      /* the host-call cap of a disk: every thread that may write at once owns one work area */
#define BLKC_WRITE_CALL_BLOCKS 4u                 /* the most 64 KiB blocks one host write call carries */
#define FILE_CHUNK_IOVS (DEV_BLK_MAX_SEGMENTS + BLKC_WRITE_CALL_BLOCKS + 2)     /* the assembled images of one call */
/* Sony's BFS holds block maps for at most 128 files on the whole console.  Past that, loading a map evicts the oldest file's while holding the volume's one map buffer,
 * and two such loads deadlock every map load on the volume for good (blkc_map_turn_take).  The part files of all disks together may be 120, so the limit is raised to 256
 * while a disk exists (each further file costs at most two 64 KiB maps: 16 MiB of console memory).  A file has one map at a time unless it is bigger than 32 GiB; the core
 * keeps copies of the others itself (struct blkc_maps). */
#define FILE_BFS_MAP_FILES 128
#define FILE_BFS_MAP_FILES_RAISED 256
/* Row neighbours probed after a failed read (file_probe). */
#define FILE_PROBE_ROW 4u
/* xfer flags */
#define FX_WRITE      1u
#define FX_FIRST_READ 2u
#define FX_EOF_OK     4u   /* a read that meets the end of the file is not an error: *got says how far it got */

struct file_part {
    void *fp;                    /* BOOT fget reference until installed */
    int kfd;                     /* descriptor in the kproc table */
    u64 size;                    /* bytes of the part file the geometry addresses */
    /* BFS writes are synchronous: a returned pwrite is on the drive.  What an fsync still has to make durable is the file's inode after a write that may have filled a
     * hole, so only such writes count here. */
    u64 wgen;                    /* bumped after every completed write call that may have filled a hole (including a failed one: bytes may have landed) */
    u64 sgen;                    /* highest wgen observed before a successful fsync started; wgen == sgen means nothing to sync */
    u64 dirty_since_ns;          /* lkl_mw_now() of the oldest such write no successful fsync has covered yet; 0 = none (blkdiag dur) */
    u64 ra_next;                 /* under the disk's gate.lock: where the last read of the part ended (BFS reads ahead past it) */
    u32 win;                     /* under the disk's gate.lock: the map window + 1 BFS holds for the file */
    u32 filling;                 /* under the disk's gate.lock: write calls under way that may allocate blocks: the file's maps are neither copied nor handed back */
    void *bfs;                   /* the file for lkl_target_bfs_map_get and _put; NULL = its maps can't be had */
    struct blkc_map *maps;       /* [windows] the copies of the file's maps; NULL = one map covers the whole file, or bfs == NULL */
    u32 wbusy;                   /* under the disk's gate.lock: writes and fsyncs of the file under way (Sony's file lock: reads of it wait at the gate) */
    u8 ra_on;                    /* under the disk's gate.lock: the current sequential stream has been charged its read-ahead */
    u8 loading;                  /* under the disk's gate.lock: one of its maps is being loaded */
    u64 *alloc;                  /* one bit per 64 KiB block: this device has written it successfully, so the host file has it allocated (see file_chunk_flush); NULL on a read-only disk */
    u64 nblk;                    /* blocks of the part file (bits in alloc) */
    void *smx;                   /* one flush of the part at a time (concurrent flush pieces join the running fsync); NULL when dev_ops has no mutex */
#if DEV_BLK_PROFILE
    struct dev_blk_part_write write;
#endif
};

struct file_set {
    u64 end;                     /* exclusive logical end, including earlier sets */
    u32 first, parts;            /* range in file_ctx.part[] */
    u32 stripe_bytes;            /* per-set unit, persisted in the recipe */
};

/* Per-call work area (a kernel thread stack cannot hold it): the guest writes of one call and the vector of one host call. */
struct file_wext {
    u64 off, len;                /* part-file byte range */
    const struct dev_iovec *iov; /* its data */
    u32 cnt;
};
struct file_call {
    struct file_call *next;
    struct file_wext x[DEV_BLK_MAX_SEGMENTS];
    struct dev_iovec iov[FILE_CHUNK_IOVS];
};

/* blkdiag counters of the whole-block writer, interval values (the parts line resets them). */
struct file_block_stats {
    u64 full;                    /* blocks written straight from one guest write that covered them */
    u64 assembled;               /* blocks built in an image from several guest writes and/or old data */
    u64 writes;                  /* guest writes merged into those blocks (sum over assembled blocks) */
    u64 max_writes;              /* most guest writes in one assembled block */
    u64 rmw_reads;               /* block reads the host had to do because bytes of a block were missing */
    u64 cache_hits;              /* assembled blocks that took their missing bytes from a cached image instead */
    u64 rd_hits, rd_fills, rd_bypass;   /* sub-block reads served from the cache / that filled it / that went to the host alone */
    u64 fsync_join;              /* flush pieces that found the part synced by another flush while they waited */
};

/* Host write log (`ps5: blk wlog`): one record per host write call and per host fsync call, packed into base64 lines of at most 199 characters (what lkl_printf keeps) and printed
 * once 32 records are pending, the raw buffer is full, or the oldest pending record is 1 s old (file_wlog_flush, called by the profile sampler).  Wire, see ps5/pf/pfview/blkwlog.py:
 *   "ps5: blk wlog d=<a|b..> s=<seq of record 0> t=<ms of record 0> n=<records> <base64>"; seq and t are u32 (they wrap); the raw bytes are zero padded to a multiple of 3 (no '=').
 *   record = flags(op fsync=1, hole=2, err=4, one block=8, part<15 in the high nibble, 15 = escape, a varint follows) [varint part] varint dt_ms (completion, since the previous record)
 *            write: varint zigzag(first block - end block of the previous write to the part in this line, 0 at the start of a line) [varint count-2 unless one block] ; [varint linux errno if err].
 * Every line decodes alone; the record sequence is gapless per disk, so a missing line shows as a jump in s. */
#define FILE_WLOG_RAW 108u
#define FILE_WLOG_RECS 32u
#define FILE_WLOG_MAXREC 24u         /* the longest record: flags, part, dt, block, count, errno */
#define FILE_WLOG_AGE_NS 1000000000ull
struct file_wline {
    u32 seq, ms, n, len;
    u8 raw[FILE_WLOG_RAW];
};
struct file_wlog {
    u32 lock;
    u32 n, len;                  /* pending records and their raw bytes */
    u32 seq_next;                /* sequence number of the next record */
    u32 first_seq, first_ms, last_ms;
    u64 first_ns;                /* lkl_mw_now() of the first pending record */
    u32 *end;                    /* [nparts] end block of the previous write to the part within the pending line */
    u64 records, lines, holes;   /* cumulative, atomics */
    u8 raw[FILE_WLOG_RAW];
};

/* The block cache and the gate of a disk (dev_blk_cache.inc). */
#define BLKC_HASH 128u
struct blkc_slot;
struct blkc_ticket;
struct blkc_cache {
    void *lock;                  /* a few instructions at a time: never a copy, a wait or a host call */
    struct blkc_slot *slot;
    u8 *data;
    struct blkc_slot *head, *tail;
    u32 free_seq, free_waiters;  /* a writer that found every slot busy */
    struct blkc_slot *hash[BLKC_HASH];
};
/* Copies of the block maps BFS drops (dev_blk_cache.inc), all under gate.lock except the data of the file `busy` names. */
struct blkc_chunk;
struct blkc_maps {
    struct blkc_map *map;        /* one per window of every file that has more than one; NULL = no copies */
    u32 nmap, nchunk;
    int ready;                   /* chunk[] was allocated, or there is no room for it (nchunk == 0) */
    struct blkc_chunk *chunk;    /* the packed maps */
    u32 free, nfree;             /* the free chunks: index + 1 of the first */
    struct blkc_map *head, *tail;        /* the copies, most recently used first */
    u32 *scratch;                /* one map, unpacked */
    struct file_part *busy;      /* a map of this file is being copied or handed back: owns scratch */
    u32 seq, waiters;            /* seq: bumped and woken when `busy` ends */
};
struct blkc_gate {
    void *lock;                  /* a few instructions at a time */
    struct blkc_maps *copies;    /* NULL: innerhostfs */
    u32 blocks, wblocks, maps, slow;     /* charged to running calls: blocks of reads, blocks of writes, map loads; calls that gave their share back */
    u8 bfs;                      /* the files are on Sony's BFS: its block maps, its file lock and its reading ahead cost what dev_blk_cache.inc says; elsewhere there are none */
    struct blkc_ticket *rq, *wq, *run;
};

struct file_ctx {
    int read_only;
    struct dev_blk_health *health;   /* owned by the disk; bound before the first request */
    u64 capacity;
    u32 nsets, nparts;
    struct file_set *sets;       /* one allocation with the context and parts */
    struct file_part *part;
    void *lock;                  /* guards the free call list, a few instructions at a time */
    struct file_call *calls, *free_call;
    u32 call_seq, call_waiters;  /* under lock: bumped when a work area is returned while a caller waits for one; the callers waiting (file_call_get) */
    u32 call_waits;              /* atomic: times a write had to wait for a work area (0 unless the scheduler lets more writers in than FILE_CALLS) */
    u64 *written;                /* a swap disk: one bit per 4 KiB page, set = live data (the guest's DEV_BLK_F_SWAPMAP bitmap, or the core's when it places the pages); NULL = unknown */
    int counted;                 /* one of blkc_disks */
    u8 swap;
    struct blkc_cache cache;
    struct blkc_gate gate;
    struct blkc_maps copies;
    u64 wgen;                    /* atomic: completed host write calls of the disk */
    u64 sgen;                    /* atomic: highest wgen observed before a successful fsync of any part started (on an M.2 volume an fsync flushes the drive) */
    struct file_block_stats stats;
#if DEV_BLK_PROFILE
    struct dev_blk_profile *profile;
#endif
    /* Per-error report (file_error_report): the distinct errors seen lately, the line budget and the single probe buffer.  All lock-free: a race can only print a duplicate line. */
    u64 err_key[FILE_ERR_KEYS];
    u32 err_head, err_lines, err_suppressed, probe_runs, probe_busy;
    u8 *probe_buf;               /* FILE_BLOCK_BYTES, used by the one probe run at a time */
    struct file_wlog wl;
    u64 fsync_n, fsync_err, fsync_lat_sum_us, fsync_lat_max_us, last_fsync_ok_ns;     /* host fsync calls (atomics) */
    struct file_bsync bs;
    struct file_bs_stats bsi;
};

__attribute__((weak)) volatile int *lkl_target_bfs_map_list(void) { return NULL; }      /* ps5_hostbe.c: { files holding block maps, the most there may be } */
/* ps5_hostbe.c.  The BFS file behind an open one (its maps can be had while it stays open), or NULL.  _get: copy the map BFS holds of the GiB that starts at 64 KiB block
 * `base` to `map` (NULL: only ask) and tell where on the disk it lies; 0 = BFS doesn't hold it.  _put: BFS takes a copy of `map` as the file's map, for the one it holds. */
__attribute__((weak)) void *lkl_target_bfs_file(void *fp) { (void)fp; return NULL; }
__attribute__((weak)) int lkl_target_bfs_map_get(void *bfs, u64 base, u32 *map, int *at) { (void)bfs; (void)base; (void)map; (void)at; return 0; }
__attribute__((weak)) void lkl_target_bfs_map_put(void *bfs, u64 base, const u32 *map, int at) { (void)bfs; (void)base; (void)map; (void)at; }

/* The three above for a part file; in test builds with the disk model, the model's. */
static void *
file_bfs_file(const struct file_ctx *c, u32 part)
{
#if LKL_CORE_TEST
    if (lkl_core_user_option("blk_bfs", 0) != 0)
        return (void *)(unsigned long)blk_bfs_key((int)c->health->unit, part);
#endif
    return lkl_target_bfs_file(c->part[part].fp);
}

static int
file_map_get(const struct file_part *p, u64 base, u32 *map, int *at)
{
#if LKL_CORE_TEST
    if (lkl_core_user_option("blk_bfs", 0) != 0)
        return blk_bfs_map_get((u64)(unsigned long)p->bfs, base, map, at);
#endif
    return lkl_target_bfs_map_get(p->bfs, base, map, at);
}

static void
file_map_put(const struct file_part *p, u64 base, const u32 *map, int at)
{
#if LKL_CORE_TEST
    if (lkl_core_user_option("blk_bfs", 0) != 0) {
        blk_bfs_map_put((u64)(unsigned long)p->bfs, base, map, at);
        return;
    }
#endif
    lkl_target_bfs_map_put(p->bfs, base, map, at);
}

/* Raise (or restore) the word that bounds BFS's list of files holding block maps.  Only Sony's own value is replaced. */
static void
file_bfs_map_limit(int raise)
{
    volatile int *list = lkl_target_bfs_map_list();
    const int from = raise ? FILE_BFS_MAP_FILES : FILE_BFS_MAP_FILES_RAISED;

    if (list != NULL && list[1] == from)
        list[1] = raise ? FILE_BFS_MAP_FILES_RAISED : FILE_BFS_MAP_FILES;
}

#include "dev_blk_cache.inc"

/* ---- uio access through the kabi table -------------------------------------------- */

static inline void
uio_put_ptr(void *uio, u32 off, const void *v) { *(const void **)((char *)uio + off) = v; }
static inline void
uio_put_i32(void *uio, u32 off, int v) { *(int *)((char *)uio + off) = v; }
static inline void
uio_put_i64(void *uio, u32 off, lkl_s64 v) { *(lkl_s64 *)((char *)uio + off) = v; }
static inline lkl_s64
uio_get_i64(const void *uio, u32 off) { return *(const lkl_s64 *)((const char *)uio + off); }

static int
file_error_status(int bsd_errno)
{
    DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, (u32)lkl_dev_errno_bsd_to_linux(bsd_errno));
    return (bsd_errno == DEV_B_EOPNOTSUPP || bsd_errno == DEV_B_ENOSYS)
        ? DEV_BLK_STATUS_UNSUP : DEV_BLK_STATUS_IOERR;
}
static void
file_health_bind(void *ctx, struct dev_blk_health *health)
{
    ((struct file_ctx *)ctx)->health = health;
}
/* A host call failed, or a transfer fell short and cannot complete. The first error of the disk logs the one line the earlier tooling reads; every distinct error also gets a
 * `blk hosterr` detail line, and a failed read a `blk hostprobe` line (file_error_report).  `off` is part-relative; `error` is the FreeBSD errno. */
static void file_error_report(struct file_ctx *c, u32 part, const char *op, u64 off, u64 len, int error, u32 n);

static void
file_host_error(struct file_ctx *c, u32 part, const char *op, u64 off, u64 len, int error)
{
    struct dev_blk_health *h = c->health;
    const u32 n = __atomic_fetch_add(&h->errors, 1, __ATOMIC_SEQ_CST) + 1;

    if (n == 1)
        lkl_printf("ps5: blk host-error disk=vd%c part=%u op=%s off=0x%llx len=0x%llx errno=%d\n",
                   (int)('a' + h->unit), part, op, (unsigned long long)off,
                   (unsigned long long)len, error);
    file_error_report(c, part, op, off, len, error, n);
}

static void
wl_lock(u32 *l)
{
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE) != 0)
        ;
}

static void
wl_unlock(u32 *l)
{
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

static u8 *
wl_varint(u8 *p, u64 v)
{
    while (v >= 0x80) {
        *p++ = (u8)(v | 0x80);
        v >>= 7;
    }
    *p++ = (u8)v;
    return p;
}

/* Seal the pending line into *l and start a new one.  Called with the lock held and w->n != 0. */
static void
wl_take(struct file_wlog *w, struct file_wline *l)
{
    l->seq = w->first_seq;
    l->ms = w->first_ms;
    l->n = w->n;
    l->len = w->len;
    dev_memcpy(l->raw, w->raw, w->len);
    w->n = w->len = 0;
}

static void
file_wlog_emit(struct file_ctx *c, const struct file_wline *l)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    u8 raw[FILE_WLOG_RAW];
    char b64[FILE_WLOG_RAW / 3 * 4 + 1];
    u32 o = 0;

    dev_memset(raw, 0, sizeof(raw));
    dev_memcpy(raw, l->raw, l->len);
    for (u32 i = 0; i < l->len; i += 3) {
        const u32 v = (u32)raw[i] << 16 | (u32)raw[i + 1] << 8 | raw[i + 2];

        b64[o++] = alphabet[v >> 18];
        b64[o++] = alphabet[v >> 12 & 63];
        b64[o++] = alphabet[v >> 6 & 63];
        b64[o++] = alphabet[v & 63];
    }
    b64[o] = 0;
    (void)__atomic_fetch_add(&c->wl.lines, 1, __ATOMIC_RELAXED);
    lkl_printf("ps5: blk wlog d=%c s=%u t=%u n=%u %s\n", c->health != NULL ? (int)('a' + c->health->unit) : '?', l->seq, l->ms, l->n, b64);
}

/* Log one completed host call (`now` = lkl_mw_now() at its completion): a write of `cnt` blocks from `blk` of the part, or an fsync of it. */
static void
file_wlog_put(struct file_ctx *c, u64 now, u32 part, int is_fsync, int hole, u64 blk, u64 cnt, int bsd_err)
{
    struct file_wlog *w = &c->wl;
    struct file_wline line;
    const u32 ms = (u32)(now / 1000000u);
    const u32 err = bsd_err != 0 ? (u32)lkl_dev_errno_bsd_to_linux(bsd_err) : 0;
    int sealed = 0;
    u8 rec[FILE_WLOG_MAXREC], *p;
    u32 reclen, dt;

    wl_lock(&w->lock);
    if (w->n != 0 && (w->n >= FILE_WLOG_RECS || now - w->first_ns >= FILE_WLOG_AGE_NS)) {
        wl_take(w, &line);
        sealed = 1;
    }
    for (;;) {        /* encode against the pending line; a record that does not fit seals it and is encoded again against an empty one */
        const u32 last = w->n != 0 ? w->last_ms : ms;
        const u32 prev_end = w->n != 0 ? w->end[part] : 0;

        p = rec;
        *p++ = (u8)((is_fsync ? 1 : 0) | (hole ? 2 : 0) | (err != 0 ? 4 : 0) | (!is_fsync && cnt == 1 ? 8 : 0) | (part < 15 ? part : 15) << 4);
        if (part >= 15)
            p = wl_varint(p, part);
        dt = (int)(ms - last) > 0 ? ms - last : 0;
        p = wl_varint(p, dt);
        if (!is_fsync) {
            const lkl_s64 d = (lkl_s64)blk - (lkl_s64)prev_end;

            p = wl_varint(p, ((u64)d << 1) ^ (u64)(d >> 63));
            if (cnt != 1)
                p = wl_varint(p, cnt - 2);
        }
        if (err != 0)
            p = wl_varint(p, err);
        reclen = (u32)(p - rec);
        if (w->n == 0 || w->len + reclen <= FILE_WLOG_RAW)
            break;
        wl_take(w, &line);      /* not both this and the seal above: that one left n == 0 */
        sealed = 1;
    }
    if (w->n == 0) {
        w->first_seq = w->seq_next;
        w->first_ms = w->last_ms = ms;
        w->first_ns = now;
        dev_memset(w->end, 0, (unsigned long)c->nparts * sizeof(u32));
    }
    dev_memcpy(w->raw + w->len, rec, reclen);
    w->len += reclen;
    w->last_ms += dt;
    if (!is_fsync)
        w->end[part] = (u32)(blk + cnt);
    w->n++;
    w->seq_next++;
    wl_unlock(&w->lock);
    (void)__atomic_fetch_add(&w->records, 1, __ATOMIC_RELAXED);
    if (hole)
        (void)__atomic_fetch_add(&w->holes, 1, __ATOMIC_RELAXED);
    if (sealed)
        file_wlog_emit(c, &line);
}

static void
file_wlog_flush(void *ctx, int force)
{
    struct file_ctx *c = ctx;
    struct file_wlog *w = &c->wl;
    struct file_wline line;
    int sealed = 0;

    if (__atomic_load_n(&w->n, __ATOMIC_RELAXED) == 0)
        return;
    wl_lock(&w->lock);
    if (w->n != 0 && (force || lkl_mw_now() - w->first_ns >= FILE_WLOG_AGE_NS)) {
        wl_take(w, &line);
        sealed = 1;
    }
    wl_unlock(&w->lock);
    if (sealed)
        file_wlog_emit(c, &line);
}

static void
file_dur_get(void *ctx, struct dev_blk_dur *o)
{
    struct file_ctx *c = ctx;

    dev_memset(o, 0, sizeof(*o));
    o->now_ns = lkl_mw_now();
    o->parts = c->nparts;
    for (u32 i = 0; i < c->nparts; i++) {
        const u64 t = __atomic_load_n(&c->part[i].dirty_since_ns, __ATOMIC_RELAXED);

        if (t != 0) {
            o->dirty_parts++;
            if (o->oldest_unsynced_ns == 0 || t < o->oldest_unsynced_ns)
                o->oldest_unsynced_ns = t;
        }
    }
    o->last_fsync_ok_ns = __atomic_load_n(&c->last_fsync_ok_ns, __ATOMIC_RELAXED);
    o->fsync_n = __atomic_load_n(&c->fsync_n, __ATOMIC_RELAXED);
    o->fsync_err = __atomic_load_n(&c->fsync_err, __ATOMIC_RELAXED);
    o->fsync_lat_sum_us = __atomic_load_n(&c->fsync_lat_sum_us, __ATOMIC_RELAXED);
    o->fsync_lat_max_us = __atomic_load_n(&c->fsync_lat_max_us, __ATOMIC_RELAXED);
    o->wlog_records = __atomic_load_n(&c->wl.records, __ATOMIC_RELAXED);
    o->wlog_lines = __atomic_load_n(&c->wl.lines, __ATOMIC_RELAXED);
    o->wlog_holes = __atomic_load_n(&c->wl.holes, __ATOMIC_RELAXED);
}

#if DEV_BLK_PROFILE
static void
file_profile_bind(void *ctx, struct dev_blk_profile *profile)
{
    ((struct file_ctx *)ctx)->profile = profile;
}

static void
file_parts_line(void *ctx, u32 disk_unit)
{
    struct file_ctx *c = ctx;

    for (u32 i = 0; i < c->nparts; i++) {
        struct dev_blk_part_write *p = &c->part[i].write;
        u64 calls = __atomic_exchange_n(&p->calls, 0, __ATOMIC_RELAXED);
        u64 bytes = __atomic_exchange_n(&p->bytes, 0, __ATOMIC_RELAXED);
        u64 cycles = __atomic_exchange_n(&p->cycles, 0, __ATOMIC_RELAXED);
        u64 longest = __atomic_exchange_n(&p->max_cycles, 0, __ATOMIC_RELAXED);

        if (calls != 0)
            lkl_printf("ps5: blkdiag disk=vd%c part=%u pwritev calls=%llu kib=%llu avg_us=%llu max_us=%llu\n",
                       (int)('a' + disk_unit), i, (unsigned long long)calls,
                       (unsigned long long)(bytes >> 10),
                       (unsigned long long)(cycles / calls / 1599u),
                       (unsigned long long)(longest / 1599u));
    }
    {
        struct file_bs_stats *s = &c->bsi;
        u64 calls = __atomic_exchange_n(&s->calls, 0, __ATOMIC_RELAXED);
        u64 joined = __atomic_exchange_n(&s->joined, 0, __ATOMIC_RELAXED);
        u64 retry = __atomic_exchange_n(&s->retry, 0, __ATOMIC_RELAXED);
        u64 fail = __atomic_exchange_n(&s->fail, 0, __ATOMIC_RELAXED);
        u64 us_sum = __atomic_exchange_n(&s->us_sum, 0, __ATOMIC_RELAXED);
        u64 us_max = __atomic_exchange_n(&s->us_max, 0, __ATOMIC_RELAXED);
        u64 risky = __atomic_exchange_n(&s->risky, 0, __ATOMIC_RELAXED);
        u64 nblocks = __atomic_exchange_n(&s->blocks, 0, __ATOMIC_RELAXED);

        if (risky != 0 || fail != 0)
            lkl_printf("ps5: blkdiag disk=vd%c bfssync calls=%llu joined=%llu retry=%llu fail=%llu avg_us=%llu max_us=%llu risky=%llu blocks=%llu\n",
                       (int)('a' + disk_unit), (unsigned long long)calls, (unsigned long long)joined, (unsigned long long)retry, (unsigned long long)fail,
                       (unsigned long long)(calls ? us_sum / calls : 0), (unsigned long long)us_max, (unsigned long long)risky,
                       (unsigned long long)nblocks);
    }
    {
        struct file_block_stats *s = &c->stats;
        u64 full = __atomic_exchange_n(&s->full, 0, __ATOMIC_RELAXED);
        u64 assembled = __atomic_exchange_n(&s->assembled, 0, __ATOMIC_RELAXED);
        u64 writes = __atomic_exchange_n(&s->writes, 0, __ATOMIC_RELAXED);
        u64 most = __atomic_exchange_n(&s->max_writes, 0, __ATOMIC_RELAXED);
        u64 reads = __atomic_exchange_n(&s->rmw_reads, 0, __ATOMIC_RELAXED);
        u64 hits = __atomic_exchange_n(&s->cache_hits, 0, __ATOMIC_RELAXED);

        if (full != 0 || assembled != 0)
            lkl_printf("ps5: blkdiag disk=vd%c blocks full=%llu assembled=%llu guest_writes=%llu writes_per_block_x10=%llu max_writes=%llu rmw_reads=%llu cache_hits=%llu\n",
                       (int)('a' + disk_unit), (unsigned long long)full, (unsigned long long)assembled,
                       (unsigned long long)writes,
                       (unsigned long long)(assembled ? writes * 10 / assembled : 0),
                       (unsigned long long)most, (unsigned long long)reads, (unsigned long long)hits);
    }
    {
        struct file_block_stats *s = &c->stats;
        u64 hits = __atomic_exchange_n(&s->rd_hits, 0, __ATOMIC_RELAXED);
        u64 fills = __atomic_exchange_n(&s->rd_fills, 0, __ATOMIC_RELAXED);
        u64 bypass = __atomic_exchange_n(&s->rd_bypass, 0, __ATOMIC_RELAXED);
        u64 fj = __atomic_exchange_n(&s->fsync_join, 0, __ATOMIC_RELAXED);

        if (hits != 0 || fills != 0 || bypass != 0 || fj != 0)
            lkl_printf("ps5: blkdiag disk=vd%c rdcache hits=%llu fills=%llu bypass=%llu fsync_join=%llu\n",
                       (int)('a' + disk_unit), (unsigned long long)hits, (unsigned long long)fills, (unsigned long long)bypass,
                       (unsigned long long)fj);
    }
}
#endif



/* One transfer of `length` bytes at byte `offset`; returns 0 or a FreeBSD errno.  `held`: the read's gate ticket, given back before a failure is reported (the report
 * probes the file with reads of its own). */
static int
file_xfer(struct file_ctx *c, struct dev_blk_req *r, u32 part, u64 length, u64 offset,
          unsigned flags, u64 *got, struct blkc_ticket *held)
{
    unsigned long long uio_mem[FILE_UIO_BYTES / 8];
    struct dev_iovec scratch[DEV_VIRTIO_REQ_MAX_BUFS];
    struct dev_iovec *iov = r->buf;
    void *uio = uio_mem;
    const struct lkl_kabi *k = dev_kabi;
    void *td = dev_curthread();
    lkl_s64 resid, before;
    u64 done = 0;
    int i, error;
    const int is_write = (flags & FX_WRITE) != 0;
    const int first_read = (flags & FX_FIRST_READ) != 0;
#if !DEV_BLK_PROFILE
    (void)first_read;
#endif

    dev_memset(uio_mem, 0, sizeof(uio_mem));
    if (!r->buf_owned) {
        iov = scratch;
        for (i = 0; i < r->count; i++)
            iov[i] = r->buf[i];
    }
    uio_put_ptr(uio, k->uio_uio_iov, iov);
    uio_put_i32(uio, k->uio_uio_iovcnt, r->count);
    uio_put_i64(uio, k->uio_uio_resid, (lkl_s64)length);
    uio_put_i32(uio, k->uio_uio_segflg, (int)k->k_UIO_SYSSPACE);
    uio_put_ptr(uio, k->uio_uio_td, td);
    while (done < length) {
        before = uio_get_i64(uio, k->uio_uio_resid);
        uio_put_i64(uio, k->uio_uio_offset, (lkl_s64)(offset + done));
        /* the host call itself (function timers: kern_pwritev / kern_preadv per call; calls > requests = partial transfers) */
        {
            const lkl_u64 ft0 = lkl_ft_tsc();

#if DEV_BLK_PROFILE
            if (is_write && c->profile != NULL) {
                struct dev_blk_profile *p = c->profile;
                u64 *bucket = before <= 4096 ? &p->host_le4k :
                              before <= 65536 ? &p->host_le64k :
                              before <= 262144 ? &p->host_le256k : &p->host_gt256k;

                __atomic_fetch_add(&p->host_calls, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&p->host_bytes, (u64)before, __ATOMIC_RELAXED);
                __atomic_fetch_add(bucket, 1, __ATOMIC_RELAXED);
            }
#endif
#if DEV_BLK_PROFILE
            if (!is_write && first_read && done == 0 && c->profile != NULL) {
                struct dev_blk_profile *p = c->profile;

                dev_blk_latency_record(&p->read_start, ft0 - r->read_issue_tsc);
                __atomic_fetch_add(&p->read_writers_at_issue,
                                   r->read_writers_at_issue != 0, __ATOMIC_RELAXED);
                __atomic_fetch_add(&p->read_writers_at_take,
                                   r->read_writers_at_take != 0, __ATOMIC_RELAXED);
            }
#endif
            if (is_write) {
#if LKL_CORE_TEST
                file_test_model(FILE_OP_WRITE, c->health != NULL ? (int)c->health->unit : -1, part, (u64)before, offset + done);
#endif
                const int hw = lkl_hw_enter(LKL_HW_WRITE, td);

                error = DK(kern_pwritev)(td, c->part[part].kfd, uio, (lkl_s64)(offset + done));
                lkl_hw_leave(hw);
                const lkl_u64 ft1 = lkl_ft_tsc();
#if DEV_BLK_PROFILE
                {
                    struct dev_blk_part_write *p = &c->part[part].write;
                    u64 cycles = ft1 - ft0;
                    u64 prev = __atomic_load_n(&p->max_cycles, __ATOMIC_RELAXED);

                    __atomic_fetch_add(&p->calls, 1, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&p->bytes, (u64)before, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&p->cycles, cycles, __ATOMIC_RELAXED);
                    while (cycles > prev &&
                           !__atomic_compare_exchange_n(&p->max_cycles, &prev, cycles, 1,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                        ;
                    if (c->profile != NULL)
                        dev_blk_latency_record(&c->profile->host_write, cycles);
                }
#endif

                LKL_FT_SPAN("blk.host_pwritev", ft0, ft1);
                if (LKL_TARGET_PROF_FT) {
                    /* The residue before this call is the actual host
                     * submission size, after any virtio/WB coalescing. */
                    LKL_FT_VALUE("#blk.host_write_kib", (lkl_u64)before >> 10);
                    if (before == 4096)
                        LKL_FT_SPAN("blk.host_pw4k", ft0, ft1);
                    else if (before == 65536)
                        LKL_FT_SPAN("blk.host_pw64k", ft0, ft1);
                    else if (before == 1048576)
                        LKL_FT_SPAN("blk.host_pw1m", ft0, ft1);
                }
            } else {
#if defined(LKL_PF) && LKL_PF
                u64 pf_start = 0;
                if (lkl_pf_active())
                    pf_start = ft0 ? lkl_pf_tsc_ns(ft0) : lkl_pf_now_ns();
                int pf_sample = pf_start && lkl_pf_on(pf_start);
#endif
#if LKL_CORE_TEST
                file_test_model(FILE_OP_READ, c->health != NULL ? (int)c->health->unit : -1, part, (u64)before, offset + done);
#endif
                const int hw = lkl_hw_enter(LKL_HW_READ, td);

                error = DK(kern_preadv)(td, c->part[part].kfd, uio, (lkl_s64)(offset + done));
                lkl_hw_leave(hw);
                const lkl_u64 ft1 = lkl_ft_tsc();
#if defined(LKL_PF) && LKL_PF
                if (pf_sample)
                    lkl_pf_rec(MEM_BLK_HOST_READ,
                               r->pf_gtid ? r->pf_gtid : lkl_pf_btid(),
                               pf_start, ft1 ? lkl_pf_tsc_ns(ft1) : lkl_pf_now_ns(),
                               r->pf_seq, r->pf_disk, ((u64)(u32)error << 32) | (u32)before);
#endif

                LKL_FT_SPAN("blk.host_preadv", ft0, ft1);
#if DEV_BLK_PROFILE
                if (c->profile != NULL)
                    dev_blk_latency_record(&c->profile->host_read, ft1 - ft0);
#endif
            }
        }
        resid = uio_get_i64(uio, k->uio_uio_resid);
        if (resid < 0 || resid > before) {
            error = DEV_B_EINVAL;       /* the kernel broke the uio contract */
            goto fail;
        }
        done += (u64)(before - resid);
        if (error == DEV_B_EINTR || error == DEV_B_ERESTART) {
            if (resid == before)
                continue;               /* interrupted, nothing moved: retry */
            error = 0;
        }
        if (error != 0)
            goto fail;
        if (resid == 0)
            break;
        if (resid == before && (flags & FX_EOF_OK) != 0)
            break;                      /* the caller reads past the end of a file as zeros */
        if (resid == before) {
            error = 5;                  /* EIO: zero-length transfer = end of file */
            goto fail;
        }
        DEV_ATOMIC_ADD(&dev_stats.blk_partial, 1);
    }
    if (got != NULL)
        *got = done;
    return 0;
fail:
    if (held != NULL)
        blkc_end(held);
    file_host_error(c, part, is_write ? "write" : "read", offset + done, (u64)before, error);
    return error;
}

static void file_stat_add(u64 *p, u64 v);
static void file_stat_max(u64 *p, u64 v);

/* Nothing for an fsync of the part to do: no hole filled since its last one, and the disk's writes up to `cover` are flushed. */
static int
file_part_synced(struct file_ctx *c, const struct file_part *p, u64 cover)
{
    return __atomic_load_n(&p->wgen, __ATOMIC_SEQ_CST) == __atomic_load_n(&p->sgen, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&c->sgen, __ATOMIC_SEQ_CST) >= cover;
}

static void
file_gen_raise(u64 *gen, u64 to)
{
    u64 seen = __atomic_load_n(gen, __ATOMIC_SEQ_CST);

    while (seen < to && !__atomic_compare_exchange_n(gen, &seen, to, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        ;
}

/* fsync one part unless it has nothing to sync (cover: the disk write generation that must reach the medium, 0 = only the part's own holes). The generations are read
 * before the fsync starts, so a write that completes meanwhile bumps wgen past them and stays dirty.  Syncs of one part run one at a time: a caller that waited finds the generation
 * synced by the one ahead of it and returns without a second fsync. */
static int
file_sync_part(struct file_ctx *c, u32 part, u64 cover)
{
    struct file_part *p = &c->part[part];
    struct blkc_ticket tk;
    u64 gen, dgen, t0, t1, lat_us, prev;
    int error;

    if (file_part_synced(c, p, cover))
        return 0;
    if (p->smx != NULL) {
        dev_ops->mutex_lock(p->smx);
        if (file_part_synced(c, p, cover)) {
            dev_ops->mutex_unlock(p->smx);
            file_stat_add(&c->stats.fsync_join, 1);
            return 0;
        }
    }
    blkc_write_begin(&tk, &c->gate, 1, 1);
    blkc_part_busy(&c->gate, p, 1);
    gen = __atomic_load_n(&p->wgen, __ATOMIC_SEQ_CST);
    dgen = __atomic_load_n(&c->wgen, __ATOMIC_SEQ_CST);
    t0 = lkl_mw_now();
    do {
        const lkl_u64 ft0 = lkl_ft_tsc();

        {
            void *const td = dev_curthread();
#if LKL_CORE_TEST
            file_test_model(FILE_OP_FSYNC, c->health != NULL ? (int)c->health->unit : -1, part, 0, 0);
#endif
            const int hw = lkl_hw_enter(LKL_HW_FSYNC, td);

            error = DK(kern_fsync)(td, p->kfd, 1);
            lkl_hw_leave(hw);
        }
        LKL_FT_END("blk.host_fsync", ft0);
    } while (error == DEV_B_EINTR || error == DEV_B_ERESTART);
    blkc_part_busy(&c->gate, p, -1);
    blkc_end(&tk);
    t1 = lkl_mw_now();
    lat_us = (t1 - t0) / 1000u;
    file_stat_add(&c->fsync_n, 1);
    file_stat_add(&c->fsync_lat_sum_us, lat_us);
    file_stat_max(&c->fsync_lat_max_us, lat_us);
    if (error == 0) {
        file_gen_raise(&p->sgen, gen);
        file_gen_raise(&c->sgen, dgen);
        __atomic_store_n(&c->last_fsync_ok_ns, t1, __ATOMIC_RELAXED);
        (void)__atomic_exchange_n(&p->dirty_since_ns, 0, __ATOMIC_RELAXED);
        if (__atomic_load_n(&p->wgen, __ATOMIC_SEQ_CST) != gen) {      /* a write completed during the fsync: it is not covered */
            prev = 0;
            (void)__atomic_compare_exchange_n(&p->dirty_since_ns, &prev, t0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        }
    } else {
        file_stat_add(&c->fsync_err, 1);
    }
    if (p->smx != NULL)
        dev_ops->mutex_unlock(p->smx);
    file_wlog_put(c, t1, part, 1, 0, 0, 0, error);
    if (error != 0)
        file_host_error(c, part, "fsync", 0, 0, error);
    return error;
}

/* Every part with a filled hole, then one flush of the drive for everything else written so far (teardown and FLUSH).  Returns the first errno; `failed` counts parts. */
static int
file_sync_disk(struct file_ctx *c, u32 *failed)
{
    const u64 cover = __atomic_load_n(&c->wgen, __ATOMIC_SEQ_CST);
    int error = 0;
    u32 n = 0;

    for (u32 part = 0; part < c->nparts; part++) {
        int one = c->part[part].kfd >= 0 ? file_sync_part(c, part, 0) : 0;

        if (one != 0) {
            n++;
            if (error == 0)
                error = one;          /* sync every part even if one fails */
        }
    }
    if (error == 0 && c->part[0].kfd >= 0 && (error = file_sync_part(c, 0, cover)) != 0)
        n++;
    if (failed != NULL)
        *failed = n;
    return error;
}

/* ---- whole-block writes --------------------------------------------------------------------------------------------------------------------------------------------- */

static void
file_stat_add(u64 *p, u64 v)
{
    (void)__atomic_fetch_add(p, v, __ATOMIC_RELAXED);
}

static void
file_stat_max(u64 *p, u64 v)
{
    u64 prev = __atomic_load_n(p, __ATOMIC_RELAXED);

    while (prev < v && !__atomic_compare_exchange_n(p, &prev, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

/* Pin the cache block of (part, block) for one host call.  *hit = 1: it holds what the host file holds for that block.  Otherwise its data is garbage and it stays `loading`
 * (reads of the block wait) until the caller has assembled it.  Waits while every block is in use. */
static struct blkc_slot *
file_slot_pin(struct file_ctx *c, u32 part, u64 block, int *hit)
{
    struct blkc_slot *s;

    lkl_host_hlock_lock(c->cache.lock);
    for (;;) {
        s = blkc_find(&c->cache, part, block);
        if (s != NULL && (s->loading || s->pinned)) {
            blkc_wait(&c->cache, &s->seq, &s->waiters);
            continue;
        }
        if (s != NULL) {
            blkc_lru_front(&c->cache, s);
            *hit = 1;
            break;
        }
        s = blkc_claim(&c->cache, part, block);
        if (s != NULL) {
            s->loading = 1;
            *hit = 0;
            break;
        }
        blkc_wait(&c->cache, &c->cache.free_seq, &c->cache.free_waiters);
    }
    s->pinned = 1;
    lkl_host_hlock_unlock(c->cache.lock);
    return s;
}

/* The block is assembled: reads may copy the bytes this write does not touch. */
static void
file_slot_ready(struct file_ctx *c, struct blkc_slot *s)
{
    if (!s->loading)
        return;
    lkl_host_hlock_lock(c->cache.lock);
    s->loading = 0;
    blkc_unlock_wake(&c->cache, s);
}

/* Unpin a block: its data is now what the host file holds (`valid`), or unknown (a failed or abandoned write).  A swap disk's written blocks are the first reused: the
 * guest just put those pages out of its memory. */
static void
file_slot_unpin(struct file_ctx *c, struct blkc_slot *s, int valid)
{
    lkl_host_hlock_lock(c->cache.lock);
    s->pinned = 0;
    s->loading = 0;
    s->hurry = 0;
    if (!valid)
        blkc_drop(&c->cache, s);
    else if (c->swap)
        blkc_lru_back(&c->cache, s);
    blkc_unlock_wake(&c->cache, s);
}

/* Take a call work area.  The scheduler never has more write callers than areas, so this does not wait; if a caller ever outnumbers the areas it waits for the one ahead
 * of it instead of failing the guest's write with ENOMEM (before: file_striped_io / file_plain_io / file_write_ext returned DEV_B_ENOMEM and a large guest write got an I/O
 * error with no host error).  The holders never wait for an area (they take theirs first and only release it), so the wait cannot deadlock.  Only a DEAD core stops waiting:
 * its holders may have been unwound without returning theirs, and the request fails as before. */
static struct file_call *
file_call_get(struct file_ctx *c)
{
    int waiting = 0;

    for (;;) {
        struct file_call *k;
        const int dead = lkl_host_is_dead();
        u32 seen = 0;

        lkl_host_hlock_lock(c->lock);
        if (waiting)
            c->call_waiters--;
        k = c->free_call;
        if (k != NULL) {
            c->free_call = k->next;
        } else if (!dead) {
            c->call_waiters++;
            seen = c->call_seq;
        }
        lkl_host_hlock_unlock(c->lock);
        if (k != NULL || dead)
            return k;
        waiting = 1;
        if (__atomic_fetch_add(&c->call_waits, 1, __ATOMIC_RELAXED) == 0)
            lkl_printf("ps5: blk call areas exhausted disk=vd%c: a write waits for one (more write callers than FILE_CALLS: a scheduler bug)\n",
                       (int)('a' + c->health->unit));
        (void)lkl_host_wait_ms_teardown(&c->call_seq, seen, 100);
    }
}

static void
file_call_put(struct file_ctx *c, struct file_call *k)
{
    int wake;

    lkl_host_hlock_lock(c->lock);
    k->next = c->free_call;
    c->free_call = k;
    wake = c->call_waiters != 0;
    if (wake)
        c->call_seq++;
    lkl_host_hlock_unlock(c->lock);
    if (wake)
        lkl_host_wake(&c->call_seq);
}

/* The consecutive blocks one host pwritev will cover (at most BLKC_WRITE_CALL_BLOCKS): its vector lives in file_call.iov, the images it assembled are pinned until the
 * call returns. */
struct file_chunk {
    struct blkc_slot *pin[BLKC_WRITE_CALL_BLOCKS];
    u64 off, len;
    u32 direct;                 /* blocks written past the cache: bit (block - off / FILE_BLOCK_BYTES) */
    u32 npin, niov;
    u32 calls;                  /* host calls made for this write */
};

/* BFS (Sony's filesystem under /user) allocates a pwrite that covers two or more 64 KiB blocks, one of them unallocated, in one batch that publishes the block map (L1, written
 * synchronously inside the call) without persisting the free bitmap; an unclean stop then leaves the map referencing blocks the bitmap calls free (fsck: "ref bn expected to be
 * free").  A single-block allocation syncs the bitmap first.  Holes are coalesced like any block, and every "risky" host call (>= 2 blocks touched, at least one not known) is followed,
 * before the next host call, fsync or acknowledgement of the request, by Sony's own bitmap sync (bfs_fbc_sync(NULL) = every dirty free-block cache, the call BFS makes itself after a
 * single-block allocation).  The window in which the map is durable and the bitmap is not is the call plus one sync.  Several writers share a sync (group commit).  A sync that fails
 * twice fails the request.
 * The bitmap starts empty on every open (core has no proven hole query for BFS: no lseek in the kabi table, and SEEK_DATA/SEEK_HOLE answers on BFS have never been checked against
 * its allocation), and a failed call marks nothing. */
#ifdef LKL_DEV_TEST
int dev_blk_file_test_assume_allocated;     /* host tests of call shapes that are not about holes: treat every block as already allocated */
int dev_blk_file_test_no_read_cache;        /* host tests of host-call counts and exact error ranges: every read goes to the host for just the bytes asked for */
int dev_blk_file_test_calls;                /* host tests of a caller that outnumbers the call areas: link only this many (0 = FILE_CALLS) */
#endif

static int
file_blk_known(const struct file_ctx *c, u32 part, u64 blk)
{
    const struct file_part *p = &c->part[part];

#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_assume_allocated)
        return 1;
#endif
    return p->alloc != NULL && blk < p->nblk &&
           (__atomic_load_n(&p->alloc[blk / 64], __ATOMIC_RELAXED) >> (blk % 64) & 1) != 0;
}

static void
file_blk_mark(struct file_ctx *c, u32 part, u64 off, u64 len)
{
    struct file_part *p = &c->part[part];

    if (p->alloc == NULL || len == 0)
        return;
    for (u64 b = off / FILE_BLOCK_BYTES; b <= (off + len - 1) / FILE_BLOCK_BYTES && b < p->nblk; b++) {
        (void)__atomic_fetch_or(&p->alloc[b / 64], 1ull << (b % 64), __ATOMIC_RELAXED);
    }
}

#define BS_ADD(c, f, v) do { file_stat_add(&file_bs.f, (v)); file_stat_add(&(c)->bsi.f, (v)); } while (0)

/* One bfs_fbc_sync(NULL) call (fs NULL: all mounts, as Sony's own teardown paths do), timed and counted.  Runs in the writer's own worker thread: sleepable, no lock of ours held but bs.lock
 * (a sleep mutex), no vnode lock.  Returns 0 or the errno of the last processed bitmap cache. */
static int
file_bsync_call(struct file_ctx *c)
{
    void *const td = dev_curthread();
    const u64 t0 = lkl_mw_now();
    u64 us;
    int hw, rc;

    hw = lkl_hw_enter(LKL_HW_FSYNC, td);       /* the sampler files it with the other metadata-sync stalls */
    rc = DK(bfs_fbc_sync)(NULL);
    lkl_hw_leave(hw);
    us = (lkl_mw_now() - t0) / 1000u;
    BS_ADD(c, calls, 1);
    BS_ADD(c, us_sum, us);
    file_stat_max(&file_bs.us_max, us);
    file_stat_max(&c->bsi.us_max, us);
    return rc;
}

/* Make the allocation of the host call that just returned durable in the bitmap.  Ticket = completed risky calls so far; a sync that started after our host call returned covers us.
 * Returns 0 or the errno of the failed sync (after one retry). */
static int
file_bfs_sync(struct file_ctx *c)
{
    const u64 mine = __atomic_add_fetch(&c->bs.issued, 1, __ATOMIC_SEQ_CST);
    u64 start;
    int rc;

    dev_ops->mutex_lock(c->bs.lock);
    if (c->bs.done >= mine) {
        dev_ops->mutex_unlock(c->bs.lock);
        BS_ADD(c, joined, 1);
        return 0;
    }
    start = __atomic_load_n(&c->bs.issued, __ATOMIC_SEQ_CST);     /* >= mine: every host call completed before this instant is covered */
    rc = file_bsync_call(c);
    if (rc != 0) {
        BS_ADD(c, retry, 1);
        rc = file_bsync_call(c);
    }
    if (rc == 0)
        c->bs.done = start;
    else {
        BS_ADD(c, fail, 1);
        lkl_printf("ps5: blk bfssync FAILED rc=%d twice: the write fails\n", rc);
    }
    dev_ops->mutex_unlock(c->bs.lock);
    return rc;
}

/* Write the chunk with one host call, then unpin its images: valid (they are what the file holds now) after a success, free after a failure.  `last`: no chunk follows. */
static int
file_chunk_flush(struct file_ctx *c, struct file_call *call, const struct dev_blk_req *r, u32 part,
                 struct file_chunk *ch, int last)
{
    struct file_part *p = &c->part[part];
    struct dev_blk_req t;
    int error = 0;

    if (ch->len != 0) {
        const u64 b0 = ch->off / FILE_BLOCK_BYTES, b1 = (ch->off + ch->len - 1) / FILE_BLOCK_BYTES;
        int hole = 0, risky;
        u64 done;

        for (u64 b = b0; b <= b1 && !hole; b++)
            hole = !file_blk_known(c, part, b);       /* before the call: the call itself marks them known */
        /* >= 2 blocks touched with a possible hole (a single-block call syncs the bitmap itself; known blocks allocate nothing).  Only with a sync to follow (a target without the import has no BFS). */
        risky = hole && b1 > b0 && c->bs.lock != NULL;
        t = *r;
        t.buf = call->iov;
        t.count = (int)ch->niov;
        t.buf_owned = 1;
        t.wext = NULL;
        t.nwext = 0;
        {
            struct blkc_ticket own, map, *tk = (struct blkc_ticket *)(void *)r->wtok;
            const u32 blocks = (u32)(b1 - b0 + 1);

            if (hole)
                blkc_fill_begin(&c->gate, p, ch->off, ch->len);
            if (tk != NULL && tk->granted)          /* not given back by a FUA sync before a retry */
                blkc_write_call(tk, blocks, last && ch->calls == 0);
            else
                blkc_write_begin(tk = &own, &c->gate, r->fua || !c->swap, blocks);
            blkc_map_begin(&map, &c->gate, p, ch->off);
            blkc_part_busy(&c->gate, p, 1);
            error = file_xfer(c, &t, part, ch->len, ch->off, FX_WRITE, NULL, NULL);
            blkc_part_busy(&c->gate, p, -1);
            if (hole)
                blkc_fill_end(&c->gate, p);
            blkc_end(&map);
            if (tk == &own)
                blkc_end(tk);
            ch->calls++;
        }
        /* A read that started during the call may have cached the old content of a block written past the cache: forget them only now. */
        for (u64 b = b0; b <= b1; b++)
            if ((ch->direct >> (b - b0) & 1) != 0)
                blkc_forget(&c->cache, part, b);
        if (risky) {                       /* success or not: a failed batch has mapped and flushed its holes too */
            const int rc = file_bfs_sync(c);

            BS_ADD(c, risky, 1);
            BS_ADD(c, blocks, b1 - b0 + 1);
            if (error == 0)
                error = rc;
        }
        if (error == 0)
            file_blk_mark(c, part, ch->off, ch->len);     /* only a completed call proves the blocks allocated; before the wgen bump, so a flush that sees the generation sees the bits */
        done = lkl_mw_now();
        if (hole) {
            u64 none = 0;

            (void)__atomic_add_fetch(&p->wgen, 1, __ATOMIC_SEQ_CST);
            (void)__atomic_compare_exchange_n(&p->dirty_since_ns, &none, done, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        }
        (void)__atomic_add_fetch(&c->wgen, 1, __ATOMIC_SEQ_CST);
        file_wlog_put(c, done, part, 0, hole, b0, b1 - b0 + 1, error);
    }
    for (u32 i = 0; i < ch->npin; i++)
        file_slot_unpin(c, ch->pin[i], error == 0);
    ch->off = ch->len = 0;
    ch->direct = 0;
    ch->npin = ch->niov = 0;
    return error;
}

/* Give up on the chunk (an error before its host call): nothing of it was written. */
static void
file_chunk_drop(struct file_ctx *c, struct file_chunk *ch)
{
    for (u32 i = 0; i < ch->npin; i++)
        file_slot_unpin(c, ch->pin[i], 0);
    ch->off = ch->len = 0;
    ch->direct = 0;
    ch->npin = ch->niov = 0;
}

/* ---- reads ---------------------------------------------------------------------------------------------------------------------------------------------------------- */

/* Copy n bytes from src into the vector dst. */
static void
file_scatter(const struct dev_iovec *dst, int cnt, const u8 *src, u64 n)
{
    for (int i = 0; i < cnt && n != 0; i++) {
        u64 take = dst[i].iov_len;

        if (take > n)
            take = n;
        dev_memcpy(dst[i].iov_base, src, take);
        src += take;
        n -= take;
    }
}

/* The part [skip, skip + n) of the vector src into dst (at most src's number of entries); returns the entries used. */
static int
file_slice(const struct dev_iovec *src, int cnt, u64 skip, u64 n, struct dev_iovec *dst)
{
    int m = 0;

    for (int i = 0; i < cnt && n != 0; i++) {
        u64 take = src[i].iov_len;

        if (skip >= take) {
            skip -= take;
            continue;
        }
        take -= skip;
        if (take > n)
            take = n;
        dst[m].iov_base = (u8 *)src[i].iov_base + skip;
        dst[m++].iov_len = take;
        n -= take;
        skip = 0;
    }
    return m;
}

/* One gated host read of `n` bytes at `offset` of the part into the slice [skip, skip + n) of the request.  Not inlined, like file_read_run: each has a vector of 4 KiB,
 * and only one of them may be on the worker's stack. */
static __attribute__((noinline)) int
file_read_host(struct file_ctx *c, const struct dev_blk_req *r, u32 part, u64 n, u64 offset, u64 skip, unsigned flags)
{
    struct dev_iovec iov[DEV_BLK_MAX_SEGMENTS];
    struct dev_blk_req t = *r;
    struct blkc_ticket k;
    int error;

    t.buf = iov;
    t.count = file_slice(r->buf, r->count, skip, n, iov);
    t.buf_owned = 1;
    blkc_read_begin(&k, &c->gate, &c->part[part], offset, (u32)((offset + n - 1) / FILE_BLOCK_BYTES - offset / FILE_BLOCK_BYTES + 1), (int)dev_blk_urgency(r->prio));
    error = file_xfer(c, &t, part, n, offset, flags, NULL, &k);
    blkc_end(&k);
    return error;
}

/* Read on from `offset`, at most `left` bytes, into the request from byte `skip` on; *did says how many bytes that was.  A block the cache holds (or another read is
 * loading) is copied from it.  Otherwise one host call covers the blocks up to the next cached one, at most BLKC_CALL_BLOCKS: whole ones go straight into the guest's
 * buffers; the first and the last, if the guest wants only part of them, are read whole into the cache, since Sony's filesystem reads them whole anyway.  Returns 1 if the
 * bytes were delivered; 0 = the caller reads those *did bytes with file_read_host (nothing to cache, no free slot, or the read failed: the plain read then reports the error
 * for the bytes asked for). */
static __attribute__((noinline)) int
file_read_run(struct file_ctx *c, const struct dev_blk_req *r, u32 part, u64 left, u64 offset, u64 skip, unsigned flags, u64 *did)
{
    const u64 blk = offset / FILE_BLOCK_BYTES, bs = blk * FILE_BLOCK_BYTES, plen = c->part[part].size, end = offset + left;
    struct dev_iovec iov[DEV_BLK_MAX_SEGMENTS + 2];
    struct blkc_slot *s, *head = NULL, *tail = NULL;
    struct dev_blk_req t = *r;
    struct blkc_ticket k;
    u64 to = bs + FILE_BLOCK_BYTES, from, stop;
    int boosted = 0, error;

    lkl_host_hlock_lock(c->cache.lock);
    for (;;) {
        s = blkc_find(&c->cache, part, blk);
        if (s == NULL || !s->loading)
            break;
        if (!boosted) {                 /* a read-back of this block must not wait behind other urgent reads */
            boosted = 1;
            if (s->hurry < dev_blk_urgency(r->prio))
                s->hurry = (u8)dev_blk_urgency(r->prio);
            lkl_host_hlock_unlock(c->cache.lock);
            blkc_boost(&c->gate, &c->part[part], blk, (int)dev_blk_urgency(r->prio));
            lkl_host_hlock_lock(c->cache.lock);
            continue;
        }
        blkc_wait(&c->cache, &s->seq, &s->waiters);
    }
    if (s != NULL) {
        s->refs++;
        blkc_lru_front(&c->cache, s);
        lkl_host_hlock_unlock(c->cache.lock);
        file_stat_add(&c->stats.rd_hits, 1);
        *did = to < end ? to - offset : left;
        file_scatter(iov, file_slice(r->buf, r->count, skip, *did, iov), s->data + (offset - bs), *did);
        blkc_unref(&c->cache, s);
        return 1;
    }
    if (offset != bs || end < to) {
        head = blkc_claim(&c->cache, part, blk);
        if (head == NULL) {
            lkl_host_hlock_unlock(c->cache.lock);
            file_stat_add(&c->stats.rd_bypass, 1);
            *did = to < end ? to - offset : left;
            return 0;
        }
        head->loading = 1;
    }
    for (u32 n = 1; n < BLKC_CALL_BLOCKS && to < end && tail == NULL && blkc_find(&c->cache, part, to / FILE_BLOCK_BYTES) == NULL; n++) {
        if (end - to < FILE_BLOCK_BYTES) {
            tail = blkc_claim(&c->cache, part, to / FILE_BLOCK_BYTES);
            if (tail == NULL)
                break;
            tail->loading = 1;
        }
        to += FILE_BLOCK_BYTES;
    }
    lkl_host_hlock_unlock(c->cache.lock);
    *did = to < end ? to - offset : left;
    if (head == NULL && tail == NULL)
        return 0;
    if (to > plen)
        to = plen;                      /* a part file's last block may be short */
    from = head != NULL ? bs + FILE_BLOCK_BYTES : offset;           /* the whole blocks: [from, stop) */
    stop = tail != NULL ? tail->block * FILE_BLOCK_BYTES : to;
    t.buf = iov;
    t.count = 0;
    t.buf_owned = 1;
    if (head != NULL) {
        iov[0].iov_base = head->data;
        iov[t.count++].iov_len = (unsigned long)((from < to ? from : to) - bs);
    }
    if (from < stop)
        t.count += file_slice(r->buf, r->count, skip + (from - offset), stop - from, iov + t.count);
    if (tail != NULL) {
        iov[t.count].iov_base = tail->data;
        iov[t.count++].iov_len = (unsigned long)(to - stop);
    }
    blkc_read_begin(&k, &c->gate, &c->part[part], bs, (u32)((to - 1) / FILE_BLOCK_BYTES - blk + 1), (int)dev_blk_urgency(r->prio));
    error = file_xfer(c, &t, part, to - bs, bs, flags, NULL, &k);      /* no FX_EOF_OK: a host file shorter than the geometry is an error here, never zeros */
    blkc_end(&k);
    for (u32 i = 0; i < 2; i++) {
        struct blkc_slot *const q = i == 0 ? head : tail;

        if (q == NULL)
            continue;
        lkl_host_hlock_lock(c->cache.lock);
        q->loading = 0;
        if (error != 0)
            blkc_drop(&c->cache, q);
        else
            q->refs++;
        blkc_unlock_wake(&c->cache, q);
        file_stat_add(error != 0 ? &c->stats.rd_bypass : &c->stats.rd_fills, 1);
    }
    if (error != 0)
        return 0;
    if (head != NULL) {
        const u64 n = from - offset < *did ? from - offset : *did;

        file_scatter(iov, file_slice(r->buf, r->count, skip, n, iov), head->data + (offset - bs), n);
        blkc_unref(&c->cache, head);
    }
    if (tail != NULL) {
        const u64 n = offset + *did - stop;

        file_scatter(iov, file_slice(r->buf, r->count, skip + (stop - offset), n, iov), tail->data, n);
        blkc_unref(&c->cache, tail);
    }
    return 1;
}

/* `length` bytes at `offset` of the part into the request from byte `skip` on. */
static int
file_read_span(struct file_ctx *c, const struct dev_blk_req *r, u32 part, u64 length, u64 offset, u64 skip, unsigned flags)
{
    u64 done = 0;

    while (done < length) {
        u64 n;
        const int error = file_read_run(c, r, part, length - done, offset + done, skip + done, flags, &n) ? 0 :
                          file_read_host(c, r, part, n, offset + done, skip + done, flags);

        if (error != 0)
            return error;
        flags &= ~FX_FIRST_READ;
        done += n;
    }
    return 0;
}

/* The guest read path, inside one part file.  A read over two or three blocks makes Sony read three more, most of them for nothing when the guest's run is short.  While the
 * disk has enough to do, its blocks are read one by one from the last to the first: Sony takes neither for a sequential read. */
static int
file_read(struct file_ctx *c, struct dev_blk_req *r, u32 part, u64 length, u64 offset, unsigned flags)
{
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_no_read_cache)
        return length == 0 ? 0 : file_read_host(c, r, part, length, offset, 0, flags);
#endif
    if (length != 0) {
        const u64 first = offset / FILE_BLOCK_BYTES, last = (offset + length - 1) / FILE_BLOCK_BYTES;

        if (last != first && last - first < BLKC_AHEAD_BLOCKS && __atomic_load_n(&c->gate.blocks, __ATOMIC_RELAXED) >= BLKC_BUSY_BLOCKS) {
            for (u64 end = offset + length; end != offset;) {
                const u64 bs = (end - 1) / FILE_BLOCK_BYTES * FILE_BLOCK_BYTES, at = bs > offset ? bs : offset;
                const int error = file_read_span(c, r, part, end - at, at, at - offset, flags);

                if (error != 0)
                    return error;
                flags &= ~FX_FIRST_READ;
                end = at;
            }
            return 0;
        }
    }
    return file_read_span(c, r, part, length, offset, 0, flags);
}

/* Read a whole block into its cache slot for a partial write.  The end of the file is not an error here: the bytes past it are zeros. */
static int
file_block_read(struct file_ctx *c, const struct dev_blk_req *r, u32 part, u64 off, u64 len, const struct blkc_slot *s)
{
    u8 *const dst = s->data;
    struct dev_iovec one = { dst, len };
    struct dev_blk_req t = *r;
    struct blkc_ticket k;
    u64 got = 0;
    int error;

    t.buf = &one;
    t.count = 1;
    t.buf_owned = 1;
    t.wext = NULL;
    t.nwext = 0;
    blkc_read_begin(&k, &c->gate, &c->part[part], off, 1, __atomic_load_n(&s->hurry, __ATOMIC_RELAXED));
    error = file_xfer(c, &t, part, len, off, FX_EOF_OK, &got, &k);
    blkc_end(&k);
    if (error == 0 && got < len)
        dev_memset(dst + got, 0, len - got);
    return error;
}

/* A swap disk: does any page of the block at part offset `bs` that the writes do not fully cover (`cov`, one bit per sector) hold data the guest still wants?  The guest
 * keeps the bits: the host sets them for every write before it can reach the file (dev_blk.c), the guest's swap code clears a page's bit when it frees the slot. */
static u64 file_logical_of(const struct file_ctx *c, u32 part, u64 poff);
static int
file_old_data_live(const struct file_ctx *c, u32 part, u64 bs, u32 sectors, const u64 *cov)
{
    const u64 lg = c->written != NULL ? file_logical_of(c, part, bs) : ~0ull;

    if (lg == ~0ull)
        return 1;
    for (u32 k = 0; k < sectors; k += 8) {
        const u64 page = (lg >> 12) + k / 8;
        const u32 n = sectors - k < 8 ? sectors - k : 8;
        const u64 want = ((1ull << n) - 1) << (k % 64);

        if ((cov[k / 64] & want) != want && (__atomic_load_n(&c->written[page / 64], __ATOMIC_SEQ_CST) >> (page % 64) & 1) != 0)
            return 1;
    }
    return 0;
}

static void
file_swapmap(void *ctx, u64 *bits)
{
    ((struct file_ctx *)ctx)->written = bits;
}

/* Copy n bytes of a guest write, starting `skip` bytes into it. */
static void
file_gather(u8 *dst, const struct file_wext *x, u64 skip, u64 n)
{
    for (u32 k = 0; k < x->cnt && n != 0; k++) {
        const u64 len = x->iov[k].iov_len;
        u64 take;

        if (skip >= len) {
            skip -= len;
            continue;
        }
        take = len - skip;
        if (take > n)
            take = n;
        dev_memcpy(dst, (const u8 *)x->iov[k].iov_base + skip, take);
        dst += take;
        n -= take;
        skip = 0;
    }
}

/* Append n bytes of a guest write, starting `skip` bytes into it, to the chunk's vector without copying. */
static void
file_append(struct file_call *call, struct file_chunk *ch, const struct file_wext *x, u64 skip, u64 n)
{
    for (u32 k = 0; k < x->cnt && n != 0; k++) {
        const u64 len = x->iov[k].iov_len;
        u64 take;

        if (skip >= len) {
            skip -= len;
            continue;
        }
        take = len - skip;
        if (take > n)
            take = n;
        call->iov[ch->niov].iov_base = (u8 *)x->iov[k].iov_base + skip;
        call->iov[ch->niov++].iov_len = take;
        n -= take;
        skip = 0;
    }
}

/* Write call->x[0..nx) (guest writes inside one part file, in issue order, later wins) as whole blocks aligned to FILE_BLOCK_BYTES:
 *  - a block covered by exactly one write and touched by no other goes to the host straight from the guest buffers;
 *  - any other block is assembled in an image: the guest writes in order over the old content, which is taken from the cached image of the block if there is one, and
 *    read from the host (one aligned block read) only if the guest writes do not cover the whole block;
 *  - consecutive blocks share a host call (at most BLKC_WRITE_CALL_BLOCKS blocks each); the last block of a part file may be shorter than FILE_BLOCK_BYTES.
 * Returns 0 or a FreeBSD errno. */
static int
file_write_part(struct file_ctx *c, struct file_call *call, const struct dev_blk_req *r, u32 part,
                u32 nx, int fua)
{
    const struct file_wext *x = call->x;
    const u64 plen = c->part[part].size;
    struct file_chunk ch = { .npin = 0 };
    u64 lo = ~0ull, hi = 0;
    int error;

    for (u32 i = 0; i < nx; i++) {
        if (x[i].off < lo)
            lo = x[i].off;
        if (x[i].off + x[i].len > hi)
            hi = x[i].off + x[i].len;
    }
    for (u64 blk = lo / FILE_BLOCK_BYTES; blk <= (hi - 1) / FILE_BLOCK_BYTES; blk++) {
        const u64 bs = blk * FILE_BLOCK_BYTES;
        const u64 be = bs + FILE_BLOCK_BYTES < plen ? bs + FILE_BLOCK_BYTES : plen;
        u32 hits = 0, only = 0;
        int direct;

        for (u32 i = 0; i < nx; i++)
            if (x[i].off < be && x[i].off + x[i].len > bs) {
                hits++;
                only = i;
            }
        if (hits == 0)
            continue;
        direct = hits == 1 && x[only].off <= bs && x[only].off + x[only].len >= be;
        if (ch.len != 0 && (ch.off + ch.len != bs || ch.len == (u64)BLKC_WRITE_CALL_BLOCKS * FILE_BLOCK_BYTES ||
                            ch.niov + (direct ? x[only].cnt : 0) + 1 > FILE_CHUNK_IOVS)) {
            error = file_chunk_flush(c, call, r, part, &ch, 0);
            if (error != 0)
                return error;
        }
        if (ch.len == 0)
            ch.off = bs;
        if (direct) {
            ch.direct |= 1u << (blk - ch.off / FILE_BLOCK_BYTES);
            file_append(call, &ch, &x[only], bs - x[only].off, be - bs);
            ch.len += be - bs;
            file_stat_add(&c->stats.full, 1);
        } else {
            u64 cov[FILE_BLOCK_BYTES / 512 / 64] = { 0 };
            const u32 sectors = (u32)((be - bs) / 512);
            struct blkc_slot *s;
            int hit = 0, full = 1;

            s = file_slot_pin(c, part, blk, &hit);
            for (u32 i = 0; i < nx; i++) {
                const u64 a = x[i].off > bs ? x[i].off : bs;
                const u64 b = x[i].off + x[i].len < be ? x[i].off + x[i].len : be;

                if (x[i].off >= be || x[i].off + x[i].len <= bs)
                    continue;
                for (u32 k = (u32)((a - bs + 511) / 512); k < (u32)((b - bs) / 512); k++)
                    cov[k / 64] |= 1ull << (k % 64);
            }
            for (u32 k = 0; k < sectors; k++)
                if ((cov[k / 64] & (1ull << (k % 64))) == 0) {
                    full = 0;
                    break;
                }
            if (!full) {
                if (hit) {
                    file_stat_add(&c->stats.cache_hits, 1);
                } else if (!file_old_data_live(c, part, bs, sectors, cov)) {
                    dev_memset(s->data, 0, be - bs);         /* freed or never written this session: nothing to read back */
                } else {
                    error = file_block_read(c, r, part, bs, be - bs, s);
                    if (error != 0) {
                        file_slot_unpin(c, s, 0);
                        file_chunk_drop(c, &ch);
                        return error;
                    }
                    file_stat_add(&c->stats.rmw_reads, 1);
                }
            }
            for (u32 i = 0; i < nx; i++) {
                const u64 a = x[i].off > bs ? x[i].off : bs;
                const u64 b = x[i].off + x[i].len < be ? x[i].off + x[i].len : be;

                if (x[i].off < be && x[i].off + x[i].len > bs)
                    file_gather(s->data + (a - bs), &x[i], a - x[i].off, b - a);
            }
            file_slot_ready(c, s);
            ch.pin[ch.npin++] = s;
            call->iov[ch.niov].iov_base = s->data;
            call->iov[ch.niov++].iov_len = be - bs;
            ch.len += be - bs;
            file_stat_add(&c->stats.assembled, 1);
            file_stat_add(&c->stats.writes, hits);
            file_stat_max(&c->stats.max_writes, hits);
        }
    }
    error = file_chunk_flush(c, call, r, part, &ch, 1);
    if (error == 0 && fua) {
        if (r->wtok != NULL)
            blkc_end((struct blkc_ticket *)(void *)r->wtok);    /* the writes are done: the fsync takes its own share */
        error = file_sync_part(c, part, __atomic_load_n(&c->wgen, __ATOMIC_SEQ_CST));
    }
    return error;
}

/* Where logical byte `offset` lives: its part, the byte offset inside that part file, and how many bytes remain before the next stripe or set boundary (the
 * end of the disk for an unstriped one).  offset must be inside the disk.  Geometry is immutable after BOOT; no kernel or host I/O is involved. */
static u32
file_locate(const struct file_ctx *c, u64 offset, u64 *poff, u64 *remaining)
{
    u32 set = 0;
    u64 start, local;

    if (c->nsets == 0) {
        *poff = offset;
        *remaining = c->capacity - offset;
        return 0;
    }
    while (set + 1 < c->nsets && offset >= c->sets[set].end)
        set++;
    start = set ? c->sets[set - 1].end : 0;
    local = offset - start;
    *remaining = c->sets[set].stripe_bytes - local % c->sets[set].stripe_bytes;
    if (*remaining > c->sets[set].end - offset)
        *remaining = c->sets[set].end - offset;
    *poff = (local / ((u64)c->sets[set].parts * c->sets[set].stripe_bytes)) * c->sets[set].stripe_bytes +
            local % c->sets[set].stripe_bytes;
    return c->sets[set].first +
           (u32)((local / c->sets[set].stripe_bytes) % c->sets[set].parts);
}

/* The scheduler calls this only for striped disks. Pure: geometry arithmetic, no locks, no host or kernel I/O. */
static u32
file_part_at(void *ctx, u64 offset, u64 *remaining)
{
    u64 poff;

    return file_locate(ctx, offset, &poff, remaining);
}

static u64
file_part_off(void *ctx, u64 offset)
{
    u64 poff, remaining;

    (void)file_locate(ctx, offset, &poff, &remaining);
    return poff;
}

/* ---- error report and probe ----------------------------------------------------------------------- */

/* Guest byte offset of byte `poff` of part file `part`: the inverse of file_locate.  ~0 when the part or offset lies outside the geometry. */
static u64
file_logical_of(const struct file_ctx *c, u32 part, u64 poff)
{
    if (c->nsets == 0)
        return part == 0 && poff < c->capacity ? poff : ~0ull;
    for (u32 s = 0; s < c->nsets; s++) {
        const struct file_set *st = &c->sets[s];
        u64 start, local;

        if (part < st->first || part - st->first >= st->parts)
            continue;
        start = s ? c->sets[s - 1].end : 0;
        local = ((poff / st->stripe_bytes) * st->parts + (part - st->first)) * st->stripe_bytes + poff % st->stripe_bytes;
        return start + local < st->end ? start + local : ~0ull;
    }
    return ~0ull;
}

static u32
file_dec(char *b, u32 n, u32 v)
{
    char t[10];
    u32 k = 0;

    do {
        t[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    while (k != 0)
        b[n++] = t[--k];
    return n;
}

/* A probe result as a word: "ok", "-" (not probed: outside the file) or "e<errno>".  `buf` needs 12 bytes. */
static const char *
file_probe_text(char *buf, int r)
{
    u32 n;

    if (r == 0)
        return "ok";
    if (r < 0)
        return "-";
    buf[0] = 'e';
    n = file_dec(buf, 1, (u32)r);
    buf[n] = 0;
    return buf;
}

/* One block-sized read of a part file for diagnosis: no logging, no counters.  0 = read, a FreeBSD errno = failed, -1 = nothing to read there (outside the part file).
 * Runs on the blk worker that met the error, after its ticket was given back, under the probe's own one-block ticket. */
static int
file_probe_read(struct file_ctx *c, u32 part, u64 off)
{
    const struct file_part *p = &c->part[part];
    unsigned long long uio_mem[FILE_UIO_BYTES / 8];
    struct dev_iovec iov;
    const struct lkl_kabi *k = dev_kabi;
    void *td = dev_curthread();
    u64 len, done = 0;
    int error = 0;

    if (p->kfd < 0 || off >= p->size)
        return -1;
    len = p->size - off < FILE_BLOCK_BYTES ? p->size - off : FILE_BLOCK_BYTES;
    iov.iov_base = c->probe_buf;
    iov.iov_len = (unsigned long)len;
    dev_memset(uio_mem, 0, sizeof(uio_mem));
    uio_put_ptr(uio_mem, k->uio_uio_iov, &iov);
    uio_put_i32(uio_mem, k->uio_uio_iovcnt, 1);
    uio_put_i64(uio_mem, k->uio_uio_resid, (lkl_s64)len);
    uio_put_i32(uio_mem, k->uio_uio_segflg, (int)k->k_UIO_SYSSPACE);
    uio_put_ptr(uio_mem, k->uio_uio_td, td);
    for (u32 tries = 0; done < len && tries < 8; tries++) {
        const lkl_s64 before = uio_get_i64(uio_mem, k->uio_uio_resid);
        lkl_s64 resid;
        int hw;

        uio_put_i64(uio_mem, k->uio_uio_offset, (lkl_s64)(off + done));
        hw = lkl_hw_enter(LKL_HW_READ, td);
        error = DK(kern_preadv)(td, p->kfd, uio_mem, (lkl_s64)(off + done));
        lkl_hw_leave(hw);
        resid = uio_get_i64(uio_mem, k->uio_uio_resid);
        if (resid < 0 || resid > before)
            return DEV_B_EINVAL;
        done += (u64)(before - resid);
        if ((error == DEV_B_EINTR || error == DEV_B_ERESTART) && resid != before)
            error = 0;
        if (error == DEV_B_EINTR || error == DEV_B_ERESTART)
            continue;
        if (error != 0)
            return error;
        if (resid == 0)
            return 0;
        if (resid == before)
            return 5;                   /* end of file inside the part: the same EIO the data path reports */
    }
    return done == len ? 0 : (error != 0 ? error : 5);
}

/* After a failed read: read the same 64 KiB block again, FILE_PROBE_NB blocks on each side of it in the same part, and the block at the same offset of the next
 * FILE_PROBE_ROW parts of its set (the same row of the stripe), and log which of them fail.  A block that fails alone, a run of neighbours, or one row of the stripe each
 * point at a different layer. */
static void
file_probe(struct file_ctx *c, u32 part, u64 off, u32 n)
{
    static const int step[2 * FILE_PROBE_NB] = { -2, -1, 1, 2 };
    const u64 blk = off & ~(u64)(FILE_BLOCK_BYTES - 1);
    char text[2 * FILE_PROBE_NB + 1][12], failparts[4 * FILE_PROBE_FAILPARTS + 4];
    const char *nbw[2 * FILE_PROBE_NB];
    u32 first = 0, parts = 0, rowed = 0, rowfail = 0, fp = 0, nfp = 0;
    int retry, rowerr = 0;
    unsigned expect = 0;

    if (c->probe_buf == NULL ||
        !__atomic_compare_exchange_n(&c->probe_busy, &expect, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    if (__atomic_fetch_add(&c->probe_runs, 1, __ATOMIC_RELAXED) >= FILE_PROBE_RUNS) {
        __atomic_store_n(&c->probe_busy, 0u, __ATOMIC_RELEASE);
        return;
    }
    struct blkc_ticket k;

    blkc_read_begin(&k, &c->gate, NULL, blk, 1, 0);
    retry = file_probe_read(c, part, blk);
    for (u32 i = 0; i < 2 * FILE_PROBE_NB; i++) {
        const int d = step[i];
        const u64 back = (u64)(d < 0 ? -d : d) * FILE_BLOCK_BYTES;
        const int r = d < 0 && blk < back ? -1 : file_probe_read(c, part, d < 0 ? blk - back : blk + back);

        nbw[i] = file_probe_text(text[i + 1], r);
    }
    if (c->nsets != 0) {
        for (u32 s = 0; s < c->nsets; s++)
            if (part >= c->sets[s].first && part - c->sets[s].first < c->sets[s].parts) {
                first = c->sets[s].first;
                parts = c->sets[s].parts;
            }
        for (u32 i = 1; i < parts && i <= FILE_PROBE_ROW; i++) {
            const u32 q = first + (part - first + i) % parts;
            int r;

            r = file_probe_read(c, q, blk);
            if (r < 0)
                continue;
            rowed++;
            if (r != 0) {
                rowfail++;
                if (rowerr == 0)
                    rowerr = r;
                if (nfp < FILE_PROBE_FAILPARTS) {
                    if (nfp++ != 0)
                        failparts[fp++] = '+';
                    fp = file_dec(failparts, fp, q);
                }
            }
        }
    }
    blkc_end(&k);
    if (fp == 0)
        failparts[fp++] = '-';
    failparts[fp] = 0;
    lkl_printf("ps5: blk hostprobe disk=vd%c n=%u part=%u blk=%llu off=0x%llx retry=%s nb=%s,%s,%s,%s row=%u/%u rowerr=%d failparts=%s\n",
               (int)('a' + c->health->unit), n, part, (unsigned long long)(blk / FILE_BLOCK_BYTES), (unsigned long long)blk,
               file_probe_text(text[0], retry), nbw[0], nbw[1], nbw[2], nbw[3], rowfail, rowed, rowerr, failparts);
    __atomic_store_n(&c->probe_busy, 0u, __ATOMIC_RELEASE);
}

/* The detail line of a host error and, for a read, its probe.  A retrying guest repeats the same failure: an error already reported lately (same part, op, block and errno) is
 * counted, not logged, and the suppressed count prints at 1, 2, 4, 8 ...; at most FILE_ERR_LINES lines per disk and boot. */
static void
file_error_report(struct file_ctx *c, u32 part, const char *op, u64 off, u64 len, int error, u32 n)
{
    const int is_read = op[0] == 'r';
    const int has_off = op[0] != 'f';                           /* fsync has no offset */
    const u64 blk = has_off ? off / FILE_BLOCK_BYTES : 0;
    const u64 key = (blk & 0xfffffffffull) | ((u64)(part & 0xff) << 36) | ((u64)(is_read ? 1 : has_off ? 2 : 3) << 44) |
                    ((u64)(error & 0xff) << 48) | (1ull << 63);
    int fresh = 1;

    for (u32 i = 0; i < FILE_ERR_KEYS; i++)
        if (__atomic_load_n(&c->err_key[i], __ATOMIC_RELAXED) == key)
            fresh = 0;
    if (fresh) {
        __atomic_store_n(&c->err_key[__atomic_fetch_add(&c->err_head, 1, __ATOMIC_RELAXED) % FILE_ERR_KEYS], key, __ATOMIC_RELAXED);
        fresh = __atomic_fetch_add(&c->err_lines, 1, __ATOMIC_RELAXED) < FILE_ERR_LINES;
    }
    if (!fresh) {
        const u32 sup = __atomic_add_fetch(&c->err_suppressed, 1, __ATOMIC_RELAXED);

        if ((sup & (sup - 1)) == 0)
            lkl_printf("ps5: blk hosterr disk=vd%c summary n=%u lines=%u suppressed=%u\n",
                       (int)('a' + c->health->unit), n,
                       (u32)__atomic_load_n(&c->err_lines, __ATOMIC_RELAXED) < FILE_ERR_LINES ?
                       (u32)__atomic_load_n(&c->err_lines, __ATOMIC_RELAXED) : FILE_ERR_LINES, sup);
        return;
    }
    if (has_off) {
        const u64 lg = file_logical_of(c, part, off), bl = file_logical_of(c, part, blk * FILE_BLOCK_BYTES);

        if (lg != ~0ull && bl != ~0ull) {
            lkl_printf("ps5: blk hosterr disk=vd%c n=%u part=%u op=%s off=0x%llx len=0x%llx errno=%d blk=%llu sector=%llu bsector=%llu\n",
                       (int)('a' + c->health->unit), n, part, op, (unsigned long long)off, (unsigned long long)len, error,
                       (unsigned long long)blk, (unsigned long long)(lg / 512), (unsigned long long)(bl / 512));
        } else {
            lkl_printf("ps5: blk hosterr disk=vd%c n=%u part=%u op=%s off=0x%llx len=0x%llx errno=%d blk=%llu sector=- bsector=-\n",
                       (int)('a' + c->health->unit), n, part, op, (unsigned long long)off, (unsigned long long)len, error,
                       (unsigned long long)blk);
        }
    } else {
        lkl_printf("ps5: blk hosterr disk=vd%c n=%u part=%u op=%s off=- len=- errno=%d blk=- sector=- bsector=-\n",
                   (int)('a' + c->health->unit), n, part, op, error);
    }
    if (is_read)
        file_probe(c, part, off, n);
}

/* A guest request may cross stripe or grow-set boundaries. Split at the
 * persisted unit of each set without copying payloads or modifying the
 * caller's iovecs; one disk queue still orders all the parts. */
static int
file_striped_io(struct file_ctx *c, struct dev_blk_req *r, u64 length, u64 offset, int is_write)
{
    struct dev_iovec scratch[DEV_BLK_MAX_SEGMENTS];
    struct file_call *call = NULL;
    u64 done = 0, seg_off = 0;
    u32 seg = 0;
    int error = 0;

    if (is_write && (call = file_call_get(c)) == NULL)
        return DEV_B_ENOMEM;
    while (done < length) {
        u64 poff, chunk, left;
        u32 nvec = 0;
        const u32 part = file_locate(c, offset + done, &poff, &chunk);
        struct dev_blk_req piece;

        if (chunk > length - done)
            chunk = length - done;
        left = chunk;
        while (left != 0) {
            u64 take;

            if (seg >= (u32)r->count || nvec == DEV_BLK_MAX_SEGMENTS) {
                error = DEV_B_EINVAL;
                goto out;
            }
            take = r->buf[seg].iov_len - seg_off;
            if (take > left)
                take = left;
            if (take != 0) {
                scratch[nvec].iov_base = (u8 *)r->buf[seg].iov_base + seg_off;
                scratch[nvec++].iov_len = take;
                left -= take;
            }
            seg_off += take;
            if (seg_off == r->buf[seg].iov_len) {
                seg++;
                seg_off = 0;
            }
        }
        piece = *r;
        piece.buf = scratch;
        piece.count = (int)nvec;
        piece.buf_owned = 1;
        if (is_write) {
            call->x[0] = (struct file_wext){ .off = poff, .len = chunk, .iov = scratch, .cnt = nvec };
            error = file_write_part(c, call, &piece, part, 1, r->fua);
        } else {
            error = file_read(c, &piece, part, chunk, poff, done == 0 ? FX_FIRST_READ : 0);
        }
        if (error != 0)
            goto out;
        done += chunk;
    }
out:
    if (call != NULL)
        file_call_put(c, call);
    return error;
}

/* One unstriped file: a read is one transfer, a write goes through the block writer like any stripe piece. */
static int
file_plain_io(struct file_ctx *c, struct dev_blk_req *r, u64 length, u64 offset, int is_write)
{
    struct file_call *call;
    int error;

    if (!is_write)
        return file_read(c, r, 0, length, offset, FX_FIRST_READ);
    call = file_call_get(c);
    if (call == NULL)
        return DEV_B_ENOMEM;
    call->x[0] = (struct file_wext){ .off = offset, .len = length, .iov = r->buf, .cnt = (u32)r->count };
    error = file_write_part(c, call, r, 0, 1, r->fua);
    file_call_put(c, call);
    return error;
}

/* Several guest writes merged by the scheduler into one request (r->wext): all inside one part file, handed to the block writer in issue order. */
static int
file_write_ext(struct file_ctx *c, struct dev_blk_req *r)
{
    struct file_call *call;
    u32 seg = 0, part = 0;
    int error = 0;

    if (r->nwext > DEV_BLK_MAX_SEGMENTS)
        return DEV_B_EINVAL;
    call = file_call_get(c);
    if (call == NULL)
        return DEV_B_ENOMEM;
    for (u32 i = 0; i < r->nwext; i++) {
        const struct dev_blk_wext *e = &r->wext[i];
        u64 logical, poff, avail, sum = 0;
        u32 p;

        if (e->bytes == 0 || e->count == 0 || e->sector > (u64)0x7fffffffffffffffull / 512 ||
            e->count > (u32)r->count - seg) {
            error = DEV_B_EINVAL;
            goto out;
        }
        logical = e->sector * 512;
        if (logical >= c->capacity || e->bytes > c->capacity - logical) {
            error = DEV_B_EINVAL;
            goto out;
        }
        p = file_locate(c, logical, &poff, &avail);
        if (e->bytes > avail || (i != 0 && p != part)) {
            error = DEV_B_EINVAL;
            goto out;
        }
        part = p;
        for (u32 k = 0; k < e->count; k++)
            sum += r->buf[seg + k].iov_len;
        if (sum != e->bytes) {
            error = DEV_B_EINVAL;
            goto out;
        }
        call->x[i] = (struct file_wext){ .off = poff, .len = e->bytes, .iov = &r->buf[seg], .cnt = e->count };
        seg += e->count;
    }
    if (seg != (u32)r->count) {
        error = DEV_B_EINVAL;
        goto out;
    }
    error = file_write_part(c, call, r, part, r->nwext, r->fua);
out:
    file_call_put(c, call);
    return error;
}


static int
file_request(void *ctx, struct dev_blk_req *r)
{
    struct file_ctx *c = ctx;
    u64 length = 0, offset;
    int i, error, is_write;

    if (r == NULL || r->count < 0 || r->count > DEV_BLK_MAX_SEGMENTS ||
        (!r->buf_owned && r->count > DEV_VIRTIO_REQ_MAX_BUFS) || (r->count != 0 && r->buf == NULL))
        return DEV_BLK_STATUS_IOERR;
    switch (r->type) {
    case DEV_BLK_TYPE_FLUSH:
    case DEV_BLK_TYPE_FLUSH_OUT:
        DEV_ATOMIC_ADD(&dev_stats.blk_flush_ops, 1);
        error = file_sync_disk(c, NULL);
        return error == 0 ? DEV_BLK_STATUS_OK : file_error_status(error);
    case DEV_BLK_TYPE_READ:
    case DEV_BLK_TYPE_WRITE:
        break;
    default:
        return DEV_BLK_STATUS_UNSUP;
    }
    is_write = r->type == DEV_BLK_TYPE_WRITE;
    if (is_write && c->read_only) {
        DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, DEV_L_EROFS);
        return DEV_BLK_STATUS_IOERR;
    }
    if (r->sector > (u64)0x7fffffffffffffffull / 512) {
        DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, DEV_L_EINVAL);
        return DEV_BLK_STATUS_IOERR;
    }
    offset = r->sector * 512;
    for (i = 0; i < r->count; i++) {
        if (r->buf[i].iov_len > (u64)0x7fffffff - length) {     /* kern_*v: ssize resid, keep it sane */
            DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, DEV_L_EINVAL);
            return DEV_BLK_STATUS_IOERR;
        }
        length += r->buf[i].iov_len;
    }
    if (is_write && r->nwext != 0) {
        DEV_ATOMIC_ADD(&dev_stats.blk_write_ops, 1);
        DEV_ATOMIC_ADD(&dev_stats.blk_write_bytes, length);
        error = file_write_ext(c, r);
        return error == 0 ? DEV_BLK_STATUS_OK : file_error_status(error);
    }
    if (offset > c->capacity || length > c->capacity - offset) {
        DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, DEV_L_EINVAL);
        return DEV_BLK_STATUS_IOERR;
    }
    if (is_write) {
        DEV_ATOMIC_ADD(&dev_stats.blk_write_ops, 1);
        DEV_ATOMIC_ADD(&dev_stats.blk_write_bytes, length);
    } else {
        DEV_ATOMIC_ADD(&dev_stats.blk_read_ops, 1);
        DEV_ATOMIC_ADD(&dev_stats.blk_read_bytes, length);
    }
    if (length == 0)
        return DEV_BLK_STATUS_OK;
    error = c->nsets != 0 ? file_striped_io(c, r, length, offset, is_write) :
                            file_plain_io(c, r, length, offset, is_write);
    return error == 0 ? DEV_BLK_STATUS_OK : file_error_status(error);
}

static int
file_open(void *ctx)
{
    struct file_ctx *c = ctx;

    /* All descriptors must enter the kproc's table from one of its workers.
     * On a partial open, close the already-installed descriptors here; the
     * remaining fget references are dropped by release(). */
    for (u32 i = 0; i < c->nparts; i++) {
        int kfd = -1;
        int error;

        c->part[i].bfs = file_bfs_file(c, i);
        error = DK(finstall)(dev_curthread(), c->part[i].fp, &kfd, 0, NULL);

        if (error != 0) {
            for (u32 j = 0; j < i; j++) {
                (void)DK(kern_close)(dev_curthread(), c->part[j].kfd);
                DEV_ATOMIC_ADD(&file_fds.close, 1);
                c->part[j].kfd = -1;
            }
            return error;
        }
        DEV_ATOMIC_ADD(&file_fds.open, 1);
        c->part[i].kfd = kfd;
        (void)DK(fdrop)(c->part[i].fp, dev_curthread());
        DEV_ATOMIC_ADD(&file_fds.unref, 1);
        c->part[i].fp = NULL;
    }
    blkc_maps_init(c);
    return 0;
}

/* Teardown sync: file_close only closes (a close is not an fsync), so what still needs an fsync gets it here first. Returns the parts that failed. */
static u32
file_sync_all(void *ctx)
{
    struct file_ctx *c = ctx;
    u32 failed = 0;

    (void)file_sync_disk(c, &failed);
    file_wlog_flush(c, 1);
    return failed;
}

/* Is every block of [off, off + len) in the cache (the read needs no host call)?  Called under the scheduler's lock. */
static int
file_read_cached(void *ctx, u64 off, u64 len)
{
    struct file_ctx *c = ctx;
    int cached = 1;

    if (off >= c->capacity || len > c->capacity - off)
        return 0;
    lkl_host_hlock_lock(c->cache.lock);
    while (len != 0 && cached) {
        u64 poff, left;
        const u32 part = file_locate(c, off, &poff, &left);

        if (left > len)
            left = len;
        for (u64 b = poff / FILE_BLOCK_BYTES; b <= (poff + left - 1) / FILE_BLOCK_BYTES && cached; b++) {
            const struct blkc_slot *s = blkc_find(&c->cache, part, b);

            cached = s != NULL && !s->loading;
        }
        off += left;
        len -= left;
    }
    lkl_host_hlock_unlock(c->cache.lock);
    return cached;
}

/* The scheduler's write token (dev_blk_wtoken): taken before it picks the write, so a waiting write keeps merging with its neighbours. */
static int
file_write_try(void *ctx, struct dev_blk_wtoken *t, int urgent)
{
    struct file_ctx *c = ctx;

    return blkc_write_try((struct blkc_ticket *)(void *)t, &c->gate, urgent, BLKC_WRITE_CALL_BLOCKS);
}

static void
file_write_wait(void *ctx, struct dev_blk_wtoken *t, int urgent)
{
    struct file_ctx *c = ctx;

    blkc_write_begin((struct blkc_ticket *)(void *)t, &c->gate, urgent, BLKC_WRITE_CALL_BLOCKS);
}

static void
file_write_put(void *ctx, struct dev_blk_wtoken *t)
{
    (void)ctx;
    blkc_end((struct blkc_ticket *)(void *)t);
}

static void
file_close(void *ctx)
{
    struct file_ctx *c = ctx;

    /* HALT invokes close on a kproc worker, never on the controller's FD
     * table; file_open's partial failure has already closed its prefix. */
    file_wlog_flush(c, 1);
    for (u32 i = 0; i < c->nparts; i++) {
        if (c->part[i].kfd >= 0) {
            (void)DK(kern_close)(dev_curthread(), c->part[i].kfd);
            DEV_ATOMIC_ADD(&file_fds.close, 1);
            c->part[i].kfd = -1;
        }
    }
}

static void
file_release(void *ctx)
{
    struct file_ctx *c = ctx;

    for (u32 i = 0; i < c->nparts; i++)
        if (c->part[i].fp != NULL) {
            (void)DK(fdrop)(c->part[i].fp, dev_curthread());
            DEV_ATOMIC_ADD(&file_fds.unref, 1);
        }
    if (c->counted)
        blkc_disk_put();
    if (c->gate.lock != NULL)
        lkl_host_hlock_free(c->gate.lock);
    blkc_cache_fini(&c->cache);
    blkc_maps_fini(&c->copies);
    for (u32 i = 0; i < c->nparts; i++) {
        dev_free(c->part[i].alloc);
        if (c->part[i].smx != NULL)
            dev_ops->mutex_free(c->part[i].smx);
    }
    if (c->lock != NULL)
        lkl_host_hlock_free(c->lock);
    if (c->bs.lock != NULL)
        dev_ops->mutex_free(c->bs.lock);
    dev_free(c->wl.end);
    dev_blk_free(c->probe_buf);
    dev_blk_free(c);
}

void
lkl_dev_file_counts(struct lkl_dev_file_counts *out)
{
    out->part_open = DEV_ATOMIC_LOAD(&file_fds.open);
    out->part_close = DEV_ATOMIC_LOAD(&file_fds.close);
    out->part_ref = DEV_ATOMIC_LOAD(&file_fds.ref);
    out->part_unref = DEV_ATOMIC_LOAD(&file_fds.unref);
}

/* The periodic `ps5: stats: host-files` ring line (core/target/ps5 lkl_target_stats_line); silent until a part file was ever opened. */
void
lkl_dev_file_line(void)
{
    struct lkl_dev_file_counts n;

    lkl_dev_file_counts(&n);
    if (n.part_ref == 0 && n.part_open == 0)
        return;
    lkl_printf("ps5: stats: host-files part_open=%llu part_close=%llu part_ref=%llu part_unref=%llu\n",
               (unsigned long long)n.part_open, (unsigned long long)n.part_close,
               (unsigned long long)n.part_ref, (unsigned long long)n.part_unref);
    if (file_bs.risky != 0 || file_bs.fail != 0)
        lkl_printf("ps5: stats: bfs-sync calls=%llu joined=%llu retry=%llu fail=%llu avg_us=%llu max_us=%llu risky=%llu blocks=%llu\n",
                   (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.calls), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.joined), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.retry),
                   (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.fail),
                   (unsigned long long)(file_bs.calls ? DEV_ATOMIC_LOAD(&file_bs.us_sum) / DEV_ATOMIC_LOAD(&file_bs.calls) : 0), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.us_max),
                   (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.risky), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.blocks));
}

int
lkl_dev_blk_add_file(void *boot_td, const struct lkl_boot_disk *disk, lkl_u32 nqueues, int *id_out)
{
    const struct lkl_kimports *ki = dev_ki;
    const struct lkl_kabi *k = dev_kabi;
    unsigned long long rights[4];
    struct dev_blk_backend be;
    struct file_ctx *c;
    u32 nsets = 0, nparts = 1, first = 0;
    u64 total = 0;
    unsigned long alloc_bytes;
    int error;

    if (ki == NULL || disk == NULL || boot_td == NULL || disk->fd < 0)
        return LKL_EINVAL;
    if (disk->size == 0 || (disk->size & 511) != 0 ||
        (disk->flags & ~(LKL_BOOT_F_DISK_RO | LKL_BOOT_F_DISK_SWAP |
                         LKL_BOOT_F_DISK_GROW | LKL_BOOT_F_DISK_STRIPED)) != 0)
        return LKL_EINVAL;
    if (disk->flags & LKL_BOOT_F_DISK_STRIPED) {
        nsets = disk->stripe_set_count;
        nparts = 0;
        if (nsets == 0 || disk->stripe_sets == NULL)
            return LKL_EINVAL;
        for (u32 s = 0; s < nsets; s++) {
            const struct lkl_boot_stripe_set *set = &disk->stripe_sets[s];
            u64 stripes, expected;

            if (set->size == 0 || (set->stripe_bytes != 65536 &&
                                   set->stripe_bytes != 262144 && set->stripe_bytes != 1048576) ||
                set->size % set->stripe_bytes != 0 || set->fds == NULL ||
                set->part_count < LKL_BOOT_STRIPE_MIN_PARTS ||
                set->size > (u64)0x7fffffffffffffffull - total)
                return LKL_EINVAL;
            stripes = set->size / set->stripe_bytes;
            expected = set->part_count;                   /* the part count of the 8 GiB layout or of the 2 GiB layout (disk_stripe_v2) */
            if (!lkl_boot_stripe_parts_ok(set->size, expected) || stripes < set->part_count ||
                ((stripes + expected - 1) / expected) * set->stripe_bytes >
                    LKL_BOOT_STRIPE_MAX_PART_BYTES ||
                set->part_count > ~0u - nparts)
                return LKL_EINVAL;
            nparts += set->part_count;
            total += set->size;
        }
        if (nparts > LKL_BOOT_STRIPE_MAX_FILES) {
            lkl_printf("ps5: blk REFUSED: %u striped part files on one disk, the limit is %u (BFS keeps map caches for 128 files; more stalls every host write)\n",
                       (unsigned)nparts, (unsigned)LKL_BOOT_STRIPE_MAX_FILES);
            return LKL_EINVAL;
        }
        if (total != disk->size || disk->fd != disk->stripe_sets[0].fds[0])
            return LKL_EINVAL;
    } else if (disk->stripe_sets != NULL || disk->stripe_set_count != 0) {
        return LKL_EINVAL;
    }
    if (ki->kern_preadv == NULL || ki->kern_pwritev == NULL || ki->kern_fsync == NULL ||
        ki->kern_close == NULL || ki->fget == NULL || ki->finstall == NULL || ki->fdrop == NULL ||
        ki->cap_rights_init_ == NULL)
        return LKL_ENOSYS;
    if (k->uio_uio_iov == LKL_KABI_ABSENT || k->uio_uio_iovcnt == LKL_KABI_ABSENT ||
        k->uio_uio_offset == LKL_KABI_ABSENT || k->uio_uio_resid == LKL_KABI_ABSENT ||
        k->uio_uio_segflg == LKL_KABI_ABSENT || k->uio_uio_td == LKL_KABI_ABSENT ||
        k->sizeof_uio == 0 || k->sizeof_uio > FILE_UIO_BYTES)
        return LKL_EINVAL;
    if ((u64)nsets * sizeof(*c->sets) + (u64)nparts * sizeof(*c->part) >
        ~0ul - sizeof(*c))
        return LKL_EINVAL;
    alloc_bytes = sizeof(*c) + (unsigned long)nsets * sizeof(*c->sets) +
                  (unsigned long)nparts * sizeof(*c->part);
    if ((disk->flags & LKL_BOOT_F_DISK_RO) == 0)       /* a read-only disk never writes: no call areas */
        alloc_bytes += FILE_CALLS * sizeof(struct file_call);
    c = dev_blk_alloc(alloc_bytes);
    if (c == NULL)
        return LKL_ENOMEM;
    dev_memset(c, 0, alloc_bytes);
    c->nsets = nsets;
    c->nparts = nparts;
    c->sets = (struct file_set *)(c + 1);
    c->part = (struct file_part *)(c->sets + nsets);
    c->read_only = (disk->flags & LKL_BOOT_F_DISK_RO) != 0;
    c->swap = (disk->flags & LKL_BOOT_F_DISK_SWAP) != 0;
    c->capacity = disk->size;
    c->wgen = 1;                            /* earlier writers' files are unknown: the first flush syncs every part once */
    if (!c->read_only)
        c->calls = (struct file_call *)(c->part + nparts);
    if (!c->read_only && ki->bfs_fbc_sync != NULL && (c->bs.lock = dev_ops->mutex_alloc(LKL_MUTEX_NOUNWIND)) == NULL) {
        file_release(c);
        return LKL_ENOMEM;
    }
    (void)ki->cap_rights_init_(0, rights, 0ull);
    for (u32 s = 0; s < (nsets ? nsets : 1); s++) {
        const struct lkl_boot_stripe_set *set = nsets ? &disk->stripe_sets[s] : NULL;
        u32 count = set ? set->part_count : 1;

        if (set != NULL) {
            total = s ? c->sets[s - 1].end : 0;
            c->sets[s] = (struct file_set){ .end = total + set->size, .first = first,
                                           .parts = count, .stripe_bytes = set->stripe_bytes };
        }
        for (u32 p = 0; p < count; p++) {
            struct file_part *part = &c->part[first + p];
            int fd = set ? set->fds[p] : disk->fd;

            part->kfd = -1;
            part->size = set ? ((set->size / set->stripe_bytes) / count + (p < (set->size / set->stripe_bytes) % count)) *
                                   set->stripe_bytes : disk->size;
            part->nblk = (part->size + FILE_BLOCK_BYTES - 1) / FILE_BLOCK_BYTES;
            if (dev_ops != NULL && dev_ops->mutex_alloc != NULL)
                part->smx = dev_ops->mutex_alloc(LKL_MUTEX_NOUNWIND);
            if (!c->read_only) {
                part->alloc = dev_alloc((unsigned long)((part->nblk + 63) / 64 * 8));
                if (part->alloc == NULL) {
                    file_release(c);
                    return LKL_ENOMEM;
                }
                dev_memset(part->alloc, 0, (unsigned long)((part->nblk + 63) / 64 * 8));   /* nothing known allocated: every block is a possible hole until written once */
            }
            part->wgen = 1;
            part->sgen = 0;
            if (fd < 0 || (error = ki->fget(boot_td, fd, rights, &part->fp)) != 0) {
                file_release(c);
                return fd < 0 ? LKL_EINVAL : error;
            }
            DEV_ATOMIC_ADD(&file_fds.ref, 1);
        }
        first += count;
    }
    {
        unsigned long cache_bytes = BLKC_BYTES;

#if LKL_CORE_TEST
        cache_bytes = lkl_core_user_option("blk_cache_mib", BLKC_BYTES >> 20) << 20;
#endif
        if (blkc_cache_init(&c->cache, cache_bytes) != 0 || blkc_gate_init(&c->gate) != 0 || blkc_disk_get() != 0) {
            file_release(c);
            return LKL_ENOMEM;
        }
    }
    c->counted = 1;
    if (!c->read_only) {
        c->lock = lkl_host_hlock_alloc();
        if (c->lock == NULL) {
            file_release(c);
            return LKL_ENOMEM;
        }
        u32 ncalls = FILE_CALLS;

#ifdef LKL_DEV_TEST
        if (dev_blk_file_test_calls != 0 && (u32)dev_blk_file_test_calls < ncalls)
            ncalls = (u32)dev_blk_file_test_calls;
#endif
        for (u32 i = 0; i < ncalls; i++) {
            c->calls[i].next = c->free_call;
            c->free_call = &c->calls[i];
        }
    }
    c->probe_buf = dev_blk_alloc(FILE_BLOCK_BYTES);     /* the one block buffer of the failed-read probe */
    c->wl.end = dev_alloc((unsigned long)nparts * sizeof(u32));
    if (c->probe_buf == NULL || c->wl.end == NULL) {
        file_release(c);
        return LKL_ENOMEM;
    }
    dev_memset(&be, 0, sizeof(be));
    be.capacity = disk->size;
    be.block_bytes = FILE_BLOCK_BYTES;
    be.read_only = c->read_only;
    be.swap = (disk->flags & LKL_BOOT_F_DISK_SWAP) != 0;
    be.solid_state = LKL_TARGET_BLK_SOLID_STATE;
    be.write_through = 0;             /* no durability requirement for swap; early ACK only with a bounded ring */
    be.stripe_parts = nsets ? nparts : 0;
    be.part_at = nsets ? file_part_at : NULL;
    be.part_off = nsets ? file_part_off : NULL;
    be.request = file_request;
#if DEV_BLK_PROFILE
    be.profile_bind = file_profile_bind;
    be.parts_line = file_parts_line;
#endif
    be.wlog_flush = file_wlog_flush;
    be.dur_get = file_dur_get;
    be.open = file_open;
    be.sync = file_sync_all;
    be.read_cached = file_read_cached;
    if (!c->read_only) {
        be.write_try = file_write_try;
        be.write_wait = file_write_wait;
        be.write_put = file_write_put;
    }
    be.close = file_close;
    be.release = file_release;
    be.health_bind = file_health_bind;
    if (be.swap)
        be.swapmap = file_swapmap;
    be.ctx = c;
    return dev_blk_add(&be, nqueues, id_out);    /* consumes c on every path */
}
