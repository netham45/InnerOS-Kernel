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

/* Descriptor lifecycle of the part files (the periodic `ps5: stats: host-files` line, lkl_dev_file_line).  Cumulative since the core was loaded, across disks and boots: a
 * leak is a growing difference.  open/close: descriptors in the kproc "lkl" table (finstall in file_open / kern_close in file_close or in file_open's unwinding).
 * ref/unref: the BOOT fget references of the parts (taken in lkl_dev_blk_add_file, dropped in file_open after the install or in file_release). */
static struct {
    u64 open, close, ref, unref;
} file_fds;

/* BFS batch writes (docs/PS5_BLK_WRITEBACK.md "BFS batch writes").  -DLKL_BLK_BFS_SYNC=0 compiles the whole feature out: the split of file_write_part below is then the only behaviour. */
#ifndef LKL_BLK_BFS_SYNC
#define LKL_BLK_BFS_SYNC 1
#endif
/* Counters of the bitmap sync, interval per disk (file_ctx.bsi, printed and reset by file_parts_line) and cumulative over every disk (file_bs, the `ps5: stats: bfs-sync` line). */
struct file_bs_stats {
    u64 calls;                   /* bfs_fbc_sync calls made (a retry is a call) */
    u64 joined;                  /* writes covered by another writer's sync that started after their host call */
    u64 retry;                   /* first call failed, one retry made */
    u64 fail;                    /* syncs that failed after the retry (or without one once latched) */
    u64 latched;                 /* disks switched back to one block per host call */
    u64 us_sum, us_max;          /* time inside bfs_fbc_sync */
    u64 risky, blocks;           /* host calls that touched >= 2 blocks with a possible hole, and the blocks they covered */
    u64 redo;                    /* failed risky calls rewritten block by block */
};
static struct file_bs_stats file_bs;
/* Per-disk state of the sync; state is BS_OFF without the BOOT flag, without the import, or after a failed signature check. */
enum { BS_OFF, BS_ON, BS_LATCHED };
struct file_bsync {
    void *lock;                  /* dev_ops mutex (sleepable), held across the sync call: the group commit */
    u64 issued;                  /* risky host calls completed (atomic): a call's ticket */
    u64 done;                    /* under lock: every ticket <= done is covered by a sync that started after its host call returned */
    u32 state;                   /* atomic */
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
/* Block images kept per disk.  The root write-back ring is 4 MiB, i.e. at most 64 distinct 64 KiB blocks of acknowledged data wait in it; the hot partial-block
 * writers (ext4 journal head, bitmaps, inode tables, directory blocks) rewrite the same few of them.  64 images (4 MiB) cover that whole working set, so a block that was
 * just written is not read back again to take its next 4 KiB, and the memory is bounded by the same figure as the ring. */
#define FILE_CACHE_BLOCKS 64u
/* Blocks one host call may assemble (each needs its own image).  FILE_CALLS concurrent calls pin at most FILE_CALLS * FILE_CALL_BLOCKS = 32 images, so half the cache is always
 * free for the next call and a pin never fails. */
#define FILE_CALL_BLOCKS 4u
#define FILE_CALLS DEV_BLK_STRIPE_HOST_CALLS      /* every worker thread of a disk can be inside the backend at once */
#define FILE_CHUNK_IOVS (DEV_BLK_MAX_SEGMENTS + FILE_CALL_BLOCKS + 2)

/* xfer flags */
#define FX_WRITE      1u
#define FX_FIRST_READ 2u
#define FX_EOF_OK     4u   /* a read that meets the end of the file is not an error: *got says how far it got */

struct file_part {
    void *fp;                    /* BOOT fget reference until installed */
    int kfd;                     /* descriptor in the kproc table */
    u64 size;                    /* bytes of the part file the geometry addresses */
    u64 wgen;                    /* bumped after every completed write call (including a failed one: bytes may have landed) */
    u64 sgen;                    /* highest wgen observed before a successful fsync started; wgen == sgen means nothing to sync */
    u64 dirty_since_ns;          /* lkl_mw_now() of the oldest completed write no successful fsync has covered yet; 0 = none (blkdiag dur) */
    u64 *alloc;                  /* one bit per 64 KiB block: this device has written it successfully, so the host file has it allocated (see file_chunk_flush); NULL on a read-only disk */
    u64 nblk;                    /* blocks of the part file (bits in alloc) */
#if DEV_BLK_PROFILE
    struct dev_blk_part_write write;
#endif
};

struct file_set {
    u64 end;                     /* exclusive logical end, including earlier sets */
    u32 first, parts;            /* range in file_ctx.part[] */
    u32 stripe_bytes;            /* per-set unit, persisted in the recipe */
};

/* One block image.  VALID = data is what the host file holds for (part, block); PINNED = a host call is assembling or writing it. */
enum { SLOT_FREE, SLOT_VALID, SLOT_PINNED };
struct file_slot {
    u64 block;                   /* block index inside the part file */
    u64 used;                    /* LRU stamp */
    u32 part, state;
    u8 *data;
};

/* Per-call work area (a kernel thread stack cannot hold it): the guest writes of one call and the vector of one host call. */
struct file_wext {
    u64 off, len;                /* part-file byte range */
    const struct dev_iovec *iov; /* its data */
    u32 cnt;
};
struct file_call {
    struct file_call *next;
    u32 risky_fail;              /* a risky host call of this write failed (file_write_part redoes it one block at a time) */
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
    u64 solo;                    /* blocks written alone because the device had not written them yet (a possible BFS hole): one host call each */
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

struct file_ctx {
    int read_only;
    struct dev_blk_health *health;   /* owned by the disk; bound before the first request */
    u64 capacity;
    u32 nsets, nparts;
    struct file_set *sets;       /* one allocation with the context and parts */
    struct file_part *part;
    void *lock;                  /* guards the slot table and the free call list, a few instructions at a time, never a copy or a host call */
    struct file_slot *slot;      /* FILE_CACHE_BLOCKS */
    struct file_call *calls, *free_call;
    u8 *data;                    /* FILE_CACHE_BLOCKS * FILE_BLOCK_BYTES */
    u64 tick;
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
        u64 redo = __atomic_exchange_n(&s->redo, 0, __ATOMIC_RELAXED);

        if (risky != 0 || fail != 0)
            lkl_printf("ps5: blkdiag disk=vd%c bfssync calls=%llu joined=%llu retry=%llu fail=%llu avg_us=%llu max_us=%llu risky=%llu blocks=%llu redo=%llu\n",
                       (int)('a' + disk_unit), (unsigned long long)calls, (unsigned long long)joined, (unsigned long long)retry, (unsigned long long)fail,
                       (unsigned long long)(calls ? us_sum / calls : 0), (unsigned long long)us_max, (unsigned long long)risky,
                       (unsigned long long)nblocks, (unsigned long long)redo);
    }
    {
        struct file_block_stats *s = &c->stats;
        u64 full = __atomic_exchange_n(&s->full, 0, __ATOMIC_RELAXED);
        u64 assembled = __atomic_exchange_n(&s->assembled, 0, __ATOMIC_RELAXED);
        u64 writes = __atomic_exchange_n(&s->writes, 0, __ATOMIC_RELAXED);
        u64 most = __atomic_exchange_n(&s->max_writes, 0, __ATOMIC_RELAXED);
        u64 reads = __atomic_exchange_n(&s->rmw_reads, 0, __ATOMIC_RELAXED);
        u64 hits = __atomic_exchange_n(&s->cache_hits, 0, __ATOMIC_RELAXED);
        u64 solo = __atomic_exchange_n(&s->solo, 0, __ATOMIC_RELAXED);

        if (full != 0 || assembled != 0)
            lkl_printf("ps5: blkdiag disk=vd%c blocks full=%llu assembled=%llu guest_writes=%llu writes_per_block_x10=%llu max_writes=%llu rmw_reads=%llu cache_hits=%llu solo=%llu\n",
                       (int)('a' + disk_unit), (unsigned long long)full, (unsigned long long)assembled,
                       (unsigned long long)writes,
                       (unsigned long long)(assembled ? writes * 10 / assembled : 0),
                       (unsigned long long)most, (unsigned long long)reads, (unsigned long long)hits, (unsigned long long)solo);
    }
}
#endif



/* One transfer of `length` bytes at byte `offset`; returns 0 or a FreeBSD errno. */
static int
file_xfer(struct file_ctx *c, struct dev_blk_req *r, u32 part, u64 length, u64 offset,
          unsigned flags, u64 *got)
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
    file_host_error(c, part, is_write ? "write" : "read", offset + done, (u64)before, error);
    return error;
}

static void file_stat_add(u64 *p, u64 v);
static void file_stat_max(u64 *p, u64 v);

/* fsync one part unless nothing was written to it since its last successful sync. The generation is read
 * before the fsync starts, so a write that completes meanwhile bumps wgen past it and stays dirty. */
static int
file_sync_part(struct file_ctx *c, u32 part)
{
    struct file_part *p = &c->part[part];
    const u64 gen = __atomic_load_n(&p->wgen, __ATOMIC_SEQ_CST);
    u64 seen = __atomic_load_n(&p->sgen, __ATOMIC_SEQ_CST);
    u64 t0, t1, lat_us, prev;
    int error;

    if (gen == seen)
        return 0;
    t0 = lkl_mw_now();
    do {
        const lkl_u64 ft0 = lkl_ft_tsc();

        {
            void *const td = dev_curthread();
            const int hw = lkl_hw_enter(LKL_HW_FSYNC, td);

            error = DK(kern_fsync)(td, p->kfd, 1);
            lkl_hw_leave(hw);
        }
        LKL_FT_END("blk.host_fsync", ft0);
    } while (error == DEV_B_EINTR || error == DEV_B_ERESTART);
    t1 = lkl_mw_now();
    lat_us = (t1 - t0) / 1000u;
    file_stat_add(&c->fsync_n, 1);
    file_stat_add(&c->fsync_lat_sum_us, lat_us);
    file_stat_max(&c->fsync_lat_max_us, lat_us);
    if (error == 0) {
        while (seen < gen &&
               !__atomic_compare_exchange_n(&p->sgen, &seen, gen, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            ;
        __atomic_store_n(&c->last_fsync_ok_ns, t1, __ATOMIC_RELAXED);
        (void)__atomic_exchange_n(&p->dirty_since_ns, 0, __ATOMIC_RELAXED);
        if (__atomic_load_n(&p->wgen, __ATOMIC_SEQ_CST) != gen) {      /* a write completed during the fsync: it is not covered */
            prev = 0;
            (void)__atomic_compare_exchange_n(&p->dirty_since_ns, &prev, t0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        }
    } else {
        file_stat_add(&c->fsync_err, 1);
    }
    file_wlog_put(c, t1, part, 1, 0, 0, 0, error);
    if (error != 0)
        file_host_error(c, part, "fsync", 0, 0, error);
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

/* Pin the image slot of (part, block) for one host call.  *hit = 1: the slot still holds what the host file holds for that block.  Otherwise it is a
 * least recently used unpinned slot whose data is garbage.  NULL only if every slot is pinned, which FILE_CALLS * FILE_CALL_BLOCKS < FILE_CACHE_BLOCKS rules out. */
static struct file_slot *
file_slot_pin(struct file_ctx *c, u32 part, u64 block, int *hit)
{
    struct file_slot *found = NULL, *victim = NULL;

    lkl_host_hlock_lock(c->lock);
    for (u32 i = 0; i < FILE_CACHE_BLOCKS; i++) {
        struct file_slot *s = &c->slot[i];

        if (s->state == SLOT_PINNED)
            continue;
        if (s->state == SLOT_VALID && s->part == part && s->block == block) {
            found = s;
            break;
        }
        if (victim == NULL || (s->state == SLOT_FREE && victim->state != SLOT_FREE) ||
            (s->state == victim->state && s->used < victim->used))
            victim = s;
    }
    *hit = found != NULL;
    if (found == NULL && victim != NULL) {
        found = victim;
        found->part = part;
        found->block = block;
    }
    if (found != NULL) {
        found->state = SLOT_PINNED;
        found->used = ++c->tick;
    }
    lkl_host_hlock_unlock(c->lock);
    return found;
}

/* Unpin a slot: its image is now what the host file holds (`valid`), or unknown (a failed or abandoned write). */
static void
file_slot_unpin(struct file_ctx *c, struct file_slot *s, int valid)
{
    lkl_host_hlock_lock(c->lock);
    s->state = valid ? SLOT_VALID : SLOT_FREE;
    lkl_host_hlock_unlock(c->lock);
}

/* A block goes to the host without being assembled: its image, if any, is stale. */
static void
file_slot_forget(struct file_ctx *c, u32 part, u64 block)
{
    lkl_host_hlock_lock(c->lock);
    for (u32 i = 0; i < FILE_CACHE_BLOCKS; i++)
        if (c->slot[i].state == SLOT_VALID && c->slot[i].part == part && c->slot[i].block == block)
            c->slot[i].state = SLOT_FREE;
    lkl_host_hlock_unlock(c->lock);
}

static struct file_call *
file_call_get(struct file_ctx *c)
{
    struct file_call *k;

    lkl_host_hlock_lock(c->lock);
    k = c->free_call;
    if (k != NULL)
        c->free_call = k->next;
    lkl_host_hlock_unlock(c->lock);
    return k;
}

static void
file_call_put(struct file_ctx *c, struct file_call *k)
{
    lkl_host_hlock_lock(c->lock);
    k->next = c->free_call;
    c->free_call = k;
    lkl_host_hlock_unlock(c->lock);
}

/* The consecutive blocks one host pwritev will cover: its vector lives in file_call.iov, the images it assembled are pinned until the call returns. */
struct file_chunk {
    struct file_slot *pin[FILE_CALL_BLOCKS];
    u64 off, len;
    u32 npin, niov;
};

/* BFS (Sony's filesystem under /user) allocates a pwrite that covers two or more 64 KiB blocks, one of them unallocated, in one batch that publishes the block map (L1, written
 * synchronously inside the call) without persisting the free bitmap; an unclean stop then leaves the map referencing blocks the bitmap calls free (fsck: "ref bn expected to be
 * free"), and an error mid-batch leaves mapped blocks that were never written (no rollback).  A single-block allocation syncs the bitmap first.  Two modes:
 *  - split (default, and whenever the sync below is unavailable): no host write call ever allocates more than one block: a block the device has not yet written successfully is
 *    treated as a hole and goes to the host alone; only runs of known-allocated blocks are coalesced;
 *  - batch (LKL_BOOT_F_DISK_BFS_BATCH with the bfs_fbc_sync import, state BS_ON): holes are coalesced like any block, and every "risky" host call (>= 2 blocks touched, at least one
 *    not known) is followed, before the next host call, fsync or acknowledgement of the request, by Sony's own bitmap sync (bfs_fbc_sync(NULL) = every dirty free-block cache,
 *    the call BFS makes itself after a single-block allocation).  The window in which the map is durable and the bitmap is not is the call plus one sync.  Several writers share
 *    a sync (group commit).  A sync that fails twice switches the disk back to split mode; a risky call that failed is redone block by block.
 * The bitmap starts empty on every open (core has no proven hole query for BFS: no lseek in the kabi table, and SEEK_DATA/SEEK_HOLE answers on BFS have never been checked against
 * its allocation), and a failed call marks nothing. */
#ifdef LKL_DEV_TEST
int dev_blk_file_test_assume_allocated;     /* host tests of call shapes that are not about holes: treat every block as already allocated */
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
    for (u64 b = off / FILE_BLOCK_BYTES; b <= (off + len - 1) / FILE_BLOCK_BYTES && b < p->nblk; b++)
        (void)__atomic_fetch_or(&p->alloc[b / 64], 1ull << (b % 64), __ATOMIC_RELAXED);
}


#if LKL_BLK_BFS_SYNC
#define BS_ADD(c, f, v) do { file_stat_add(&file_bs.f, (v)); file_stat_add(&(c)->bsi.f, (v)); } while (0)

static int
file_bsync_on(const struct file_ctx *c)
{
    return __atomic_load_n(&c->bs.state, __ATOMIC_ACQUIRE) == BS_ON;
}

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

/* Make the allocation of the host call that just returned durable in the bitmap.  Ticket = completed risky calls so far; a sync that started after our host call returned covers us. */
static void
file_bfs_sync(struct file_ctx *c)
{
    const u64 mine = __atomic_add_fetch(&c->bs.issued, 1, __ATOMIC_SEQ_CST);
    u64 start;
    int rc;

    dev_ops->mutex_lock(c->bs.lock);
    if (c->bs.done >= mine) {
        dev_ops->mutex_unlock(c->bs.lock);
        BS_ADD(c, joined, 1);
        return;
    }
    start = __atomic_load_n(&c->bs.issued, __ATOMIC_SEQ_CST);     /* >= mine: every host call completed before this instant is covered */
    rc = file_bsync_call(c);
    if (rc != 0 && file_bsync_on(c)) {
        BS_ADD(c, retry, 1);
        rc = file_bsync_call(c);
    }
    if (rc == 0) {
        c->bs.done = start;
    } else {
        BS_ADD(c, fail, 1);
        if (file_bsync_on(c)) {
            __atomic_store_n(&c->bs.state, BS_LATCHED, __ATOMIC_RELEASE);
            BS_ADD(c, latched, 1);
            lkl_printf("ps5: blk bfssync FAILED rc=%d twice: BFS batch writes disabled on this disk, one block per host call from now on\n", rc);
        }
    }
    dev_ops->mutex_unlock(c->bs.lock);
}
#else
static int
file_bsync_on(const struct file_ctx *c)
{
    (void)c;
    return 0;
}
#endif
/* Write the chunk with one host call, then unpin its images: valid (they are what the file holds now) after a success, free after a failure. */
static int
file_chunk_flush(struct file_ctx *c, struct file_call *call, const struct dev_blk_req *r, u32 part,
                 struct file_chunk *ch)
{
    struct dev_blk_req t;
    int error = 0;

    if (ch->len != 0) {
        const u64 b0 = ch->off / FILE_BLOCK_BYTES, b1 = (ch->off + ch->len - 1) / FILE_BLOCK_BYTES;
        int hole = 0, risky;
        u64 done;

        for (u64 b = b0; b <= b1 && !hole; b++)
            hole = !file_blk_known(c, part, b);       /* before the call: the call itself marks them known */
        /* BFS batch path: >= 2 blocks touched with a possible hole (a single-block call syncs the bitmap itself; known blocks allocate nothing).  Only with a sync to follow. */
        risky = LKL_BLK_BFS_SYNC && hole && b1 > b0 && __atomic_load_n(&c->bs.state, __ATOMIC_ACQUIRE) != BS_OFF;
        t = *r;
        t.buf = call->iov;
        t.count = (int)ch->niov;
        t.buf_owned = 1;
        t.wext = NULL;
        t.nwext = 0;
        error = file_xfer(c, &t, part, ch->len, ch->off, FX_WRITE, NULL);
#if LKL_BLK_BFS_SYNC
        if (risky) {                       /* success or not: a failed batch has mapped and flushed its holes too */
            BS_ADD(c, risky, 1);
            BS_ADD(c, blocks, b1 - b0 + 1);
            file_bfs_sync(c);
            if (error != 0)
                call->risky_fail = 1;
        }
#else
        (void)risky;
#endif
        (void)__atomic_add_fetch(&c->part[part].wgen, 1, __ATOMIC_SEQ_CST);
        done = lkl_mw_now();
        {
            u64 none = 0;

            (void)__atomic_compare_exchange_n(&c->part[part].dirty_since_ns, &none, done, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        }
        file_wlog_put(c, done, part, 0, hole, b0, b1 - b0 + 1, error);
        if (error == 0)
            file_blk_mark(c, part, ch->off, ch->len);     /* only a completed call proves the blocks allocated */
    }
    for (u32 i = 0; i < ch->npin; i++)
        file_slot_unpin(c, ch->pin[i], error == 0);
    ch->off = ch->len = 0;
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
    ch->npin = ch->niov = 0;
}

/* Read a whole block into dst for a partial write.  The end of the file is not an error here: the bytes past it are zeros. */
static int
file_block_read(struct file_ctx *c, const struct dev_blk_req *r, u32 part, u64 off, u64 len, u8 *dst)
{
    struct dev_iovec one = { dst, len };
    struct dev_blk_req t = *r;
    u64 got = 0;
    int error;

    t.buf = &one;
    t.count = 1;
    t.buf_owned = 1;
    t.wext = NULL;
    t.nwext = 0;
    error = file_xfer(c, &t, part, len, off, FX_EOF_OK, &got);
    if (error == 0 && got < len)
        dev_memset(dst + got, 0, len - got);
    return error;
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
 *  - consecutive blocks share a host call (at most FILE_CALL_BLOCKS assembled images each); the last block of a part file may be shorter than FILE_BLOCK_BYTES.
 * Returns 0 or a FreeBSD errno. */
static int
file_write_part_run(struct file_ctx *c, struct file_call *call, const struct dev_blk_req *r, u32 part,
                    u32 nx, int fua, int batch)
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
        const int known = file_blk_known(c, part, blk);

        for (u32 i = 0; i < nx; i++)
            if (x[i].off < be && x[i].off + x[i].len > bs) {
                hits++;
                only = i;
            }
        if (hits == 0)
            continue;
        direct = hits == 1 && x[only].off <= bs && x[only].off + x[only].len >= be;
        if ((ch.len != 0 && ch.off + ch.len != bs) || (!batch && !known && ch.len != 0) ||
            ch.niov + (direct ? x[only].cnt : 0) + 1 > FILE_CHUNK_IOVS ||
            (!direct && ch.npin == FILE_CALL_BLOCKS)) {
            error = file_chunk_flush(c, call, r, part, &ch);
            if (error != 0)
                return error;
        }
        if (ch.len == 0)
            ch.off = bs;
        if (direct) {
            file_slot_forget(c, part, blk);
            file_append(call, &ch, &x[only], bs - x[only].off, be - bs);
            ch.len += be - bs;
            file_stat_add(&c->stats.full, 1);
        } else {
            u64 cov[FILE_BLOCK_BYTES / 512 / 64] = { 0 };
            const u32 sectors = (u32)((be - bs) / 512);
            struct file_slot *s;
            int hit = 0, full = 1;

            s = file_slot_pin(c, part, blk, &hit);
            if (s == NULL) {
                file_chunk_drop(c, &ch);
                return DEV_B_ENOMEM;
            }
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
                } else {
                    error = file_block_read(c, r, part, bs, be - bs, s->data);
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
            ch.pin[ch.npin++] = s;
            call->iov[ch.niov].iov_base = s->data;
            call->iov[ch.niov++].iov_len = be - bs;
            ch.len += be - bs;
            file_stat_add(&c->stats.assembled, 1);
            file_stat_add(&c->stats.writes, hits);
            file_stat_max(&c->stats.max_writes, hits);
        }
        if (!known && !batch) {             /* split mode: a possible hole goes to the host alone */
            file_stat_add(&c->stats.solo, 1);
            error = file_chunk_flush(c, call, r, part, &ch);
            if (error != 0)
                return error;
        }
    }
    error = file_chunk_flush(c, call, r, part, &ch);
    if (error == 0 && fua)
        error = file_sync_part(c, part);
    return error;
}

/* The block writer.  In batch mode a failed risky host call is redone once in split mode: BFS may have mapped holes it never wrote, and this writes every block of the request
 * (one-block calls for the unknown ones, whose allocation BFS rolls back itself on failure).  The same data goes out again, so a repeated error is the real error. */
static int
file_write_part(struct file_ctx *c, struct file_call *call, const struct dev_blk_req *r, u32 part,
                u32 nx, int fua)
{
    const int batch = file_bsync_on(c);
    int error;

    call->risky_fail = 0;
    error = file_write_part_run(c, call, r, part, nx, fua, batch);
#if LKL_BLK_BFS_SYNC
    if (error != 0 && batch && call->risky_fail) {
        BS_ADD(c, redo, 1);
        call->risky_fail = 0;
        error = file_write_part_run(c, call, r, part, nx, fua, 0);
    }
#endif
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

/* The scheduler calls this only for striped disks while holding its queue lock. */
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
 * Runs on the blk worker that met the error, after it. */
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

/* After a failed read: read the same 64 KiB block again, FILE_PROBE_NB blocks on each side of it in the same part, and the block at the same offset of every other part of its
 * set (the same row of the stripe), and log which of them fail.  A block that fails alone, a run of neighbours, or one row of the stripe each point at a different layer. */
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
        for (u32 q = first; q < first + parts; q++) {
            int r;

            if (q == part)
                continue;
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
            error = file_xfer(c, &piece, part, chunk, poff, done == 0 ? FX_FIRST_READ : 0, NULL);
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
        return file_xfer(c, r, 0, length, offset, FX_FIRST_READ, NULL);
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
        if (r->flush_one) {             /* one piece of a striped flush; the scheduler issues one per part */
            if (r->flush_part >= c->nparts)
                return DEV_BLK_STATUS_IOERR;
            error = file_sync_part(c, r->flush_part);
            return error == 0 ? DEV_BLK_STATUS_OK : file_error_status(error);
        }
        DEV_ATOMIC_ADD(&dev_stats.blk_flush_ops, 1);
        error = 0;
        for (u32 part = 0; part < c->nparts; part++) {
            int one = file_sync_part(c, part);

            if (one != 0 && error == 0)
                error = one;          /* flush every shard even if one fails */
        }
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
        int error = DK(finstall)(dev_curthread(), c->part[i].fp, &kfd, 0, NULL);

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
    return 0;
}

/* Teardown sync: file_close only closes (a close is not an fsync), so every part written since its last sync is fsynced here first. Returns the parts that failed. */
static u32
file_sync_all(void *ctx)
{
    struct file_ctx *c = ctx;
    u32 failed = 0;

    for (u32 i = 0; i < c->nparts; i++)
        if (c->part[i].kfd >= 0 && file_sync_part(c, i) != 0)
            failed++;
    file_wlog_flush(c, 1);
    return failed;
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
    for (u32 i = 0; i < c->nparts; i++)
        dev_free(c->part[i].alloc);
    if (c->lock != NULL)
        lkl_host_hlock_free(c->lock);
    if (c->bs.lock != NULL)
        dev_ops->mutex_free(c->bs.lock);
    dev_free(c->wl.end);
    dev_free(c->probe_buf);
    dev_free(c->data);
    dev_free(c);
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
        lkl_printf("ps5: stats: bfs-sync calls=%llu joined=%llu retry=%llu fail=%llu latched=%llu avg_us=%llu max_us=%llu risky=%llu blocks=%llu redo=%llu\n",
                   (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.calls), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.joined), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.retry),
                   (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.fail), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.latched),
                   (unsigned long long)(file_bs.calls ? DEV_ATOMIC_LOAD(&file_bs.us_sum) / DEV_ATOMIC_LOAD(&file_bs.calls) : 0), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.us_max),
                   (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.risky), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.blocks), (unsigned long long)DEV_ATOMIC_LOAD(&file_bs.redo));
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
    if (disk->size == 0 || (disk->size & 511) != 0 || disk->stripe_reserved != 0 ||
        (disk->flags & ~(LKL_BOOT_F_DISK_RO | LKL_BOOT_F_DISK_SWAP |
                         LKL_BOOT_F_DISK_GROW | LKL_BOOT_F_DISK_STRIPED | LKL_BOOT_F_DISK_BFS_BATCH)) != 0)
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
            expected = (set->size - 1) / LKL_BOOT_STRIPE_MAX_PART_BYTES + 1;
            if (expected < LKL_BOOT_STRIPE_MIN_PARTS)
                expected = LKL_BOOT_STRIPE_MIN_PARTS;
            if (expected != set->part_count || stripes < set->part_count ||
                ((stripes + expected - 1) / expected) * set->stripe_bytes >
                    LKL_BOOT_STRIPE_MAX_PART_BYTES ||
                set->part_count > ~0u - nparts)
                return LKL_EINVAL;
            nparts += set->part_count;
            total += set->size;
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
    if ((disk->flags & LKL_BOOT_F_DISK_RO) == 0)       /* a read-only disk never writes: no image slots or call areas */
        alloc_bytes += FILE_CACHE_BLOCKS * sizeof(struct file_slot) + FILE_CALLS * sizeof(struct file_call);
    c = dev_alloc(alloc_bytes);
    if (c == NULL)
        return LKL_ENOMEM;
    dev_memset(c, 0, alloc_bytes);
    c->nsets = nsets;
    c->nparts = nparts;
    c->sets = (struct file_set *)(c + 1);
    c->part = (struct file_part *)(c->sets + nsets);
    c->read_only = (disk->flags & LKL_BOOT_F_DISK_RO) != 0;
    c->capacity = disk->size;
    if (!c->read_only) {
        c->slot = (struct file_slot *)(c->part + nparts);
        c->calls = (struct file_call *)(c->slot + FILE_CACHE_BLOCKS);
    }
#if LKL_BLK_BFS_SYNC
    if ((disk->flags & LKL_BOOT_F_DISK_BFS_BATCH) != 0 && !c->read_only) {
        const char *why = NULL;

        if (ki->bfs_fbc_sync == NULL)
            why = "no bfs_fbc_sync import";
        else if ((c->bs.lock = dev_ops->mutex_alloc(0)) == NULL)
            why = "no mutex";
        else
            c->bs.state = BS_ON;
        if (why != NULL)
            lkl_printf("ps5: blk bfsbatch requested but unavailable (%s): one block per host call\n", why);
    }
#endif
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
            if (!c->read_only) {
                part->alloc = dev_alloc((unsigned long)((part->nblk + 63) / 64 * 8));
                if (part->alloc == NULL) {
                    file_release(c);
                    return LKL_ENOMEM;
                }
                dev_memset(part->alloc, 0, (unsigned long)((part->nblk + 63) / 64 * 8));   /* nothing known allocated: every block is a possible hole until written once */
            }
            part->wgen = 1;             /* the first flush syncs every part once: earlier writers' pages are unknown */
            part->sgen = 0;
            if (fd < 0 || (error = ki->fget(boot_td, fd, rights, &part->fp)) != 0) {
                file_release(c);
                return fd < 0 ? LKL_EINVAL : error;
            }
            DEV_ATOMIC_ADD(&file_fds.ref, 1);
        }
        first += count;
    }
    if (!c->read_only) {
        c->lock = lkl_host_hlock_alloc();
        c->data = dev_alloc((unsigned long)FILE_CACHE_BLOCKS * FILE_BLOCK_BYTES);
        if (c->lock == NULL || c->data == NULL) {
            file_release(c);
            return LKL_ENOMEM;
        }
        for (u32 i = 0; i < FILE_CACHE_BLOCKS; i++)
            c->slot[i].data = c->data + (unsigned long)i * FILE_BLOCK_BYTES;       /* SLOT_FREE is 0 */
        for (u32 i = 0; i < FILE_CALLS; i++) {
            c->calls[i].next = c->free_call;
            c->free_call = &c->calls[i];
        }
    }
    c->probe_buf = dev_alloc(FILE_BLOCK_BYTES);     /* the one block buffer of the failed-read probe */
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
    be.close = file_close;
    be.release = file_release;
    be.health_bind = file_health_bind;
    be.ctx = c;
    return dev_blk_add(&be, nqueues, id_out);    /* consumes c on every path */
}
