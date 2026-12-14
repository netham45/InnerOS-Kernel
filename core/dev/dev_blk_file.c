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

struct file_part {
    void *fp;                    /* BOOT fget reference until installed */
    int kfd;                     /* descriptor in the kproc table */
    u64 wgen;                    /* bumped after every completed write call (including a failed one: bytes may have landed) */
    u64 sgen;                    /* highest wgen observed before a successful fsync started; wgen == sgen means nothing to sync */
#if DEV_BLK_PROFILE
    struct dev_blk_part_write write;
#endif
};

struct file_set {
    u64 end;                     /* exclusive logical end, including earlier sets */
    u32 first, parts;            /* range in file_ctx.part[] */
    u32 stripe_bytes;            /* per-set unit, persisted in the recipe */
};

struct file_ctx {
    int read_only;
    struct dev_blk_health *health;   /* owned by the disk; bound before the first request */
    u64 capacity;
    u32 nsets, nparts;
    struct file_set *sets;       /* one allocation with the context and parts */
    struct file_part *part;
#if DEV_BLK_PROFILE
    struct dev_blk_profile *profile;
#endif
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

/* A host call failed (or transferred short and could not finish). The first error of the disk logs one line;
 * later ones only count. A failed write or fsync also stops all later writes and flushes on the disk (file_request):
 * the host filesystem may be damaged and the guest must see errors rather than have us write more into it.
 * `off` is part-relative; `error` is the FreeBSD errno the host call returned. */
static void
file_host_error(struct file_ctx *c, u32 part, const char *op, int mutates, u64 off, u64 len, int error)
{
    struct dev_blk_health *h = c->health;

    if (mutates)
        __atomic_store_n(&h->write_failed, 1, __ATOMIC_SEQ_CST);
    if (__atomic_fetch_add(&h->errors, 1, __ATOMIC_SEQ_CST) == 0)
        lkl_printf("ps5: blk host-error disk=vd%c part=%u op=%s off=0x%llx len=0x%llx errno=%d\n",
                   (int)('a' + h->unit), part, op, (unsigned long long)off,
                   (unsigned long long)len, error);
}

static int
file_write_stopped(const struct file_ctx *c)
{
    return __atomic_load_n(&c->health->write_failed, __ATOMIC_SEQ_CST);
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
}
#endif



/* One transfer of `length` bytes at byte `offset`; returns 0 or a FreeBSD errno. */
static int
file_xfer(struct file_ctx *c, struct dev_blk_req *r, u32 part, u64 length, u64 offset,
          int is_write, int first_read)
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
                error = DK(kern_pwritev)(td, c->part[part].kfd, uio, (lkl_s64)(offset + done));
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
                error = DK(kern_preadv)(td, c->part[part].kfd, uio, (lkl_s64)(offset + done));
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
        if (resid == before) {
            error = 5;                  /* EIO: zero-length transfer = end of file */
            goto fail;
        }
        DEV_ATOMIC_ADD(&dev_stats.blk_partial, 1);
    }
    return 0;
fail:
    file_host_error(c, part, is_write ? "write" : "read", is_write, offset + done, (u64)before, error);
    return error;
}

/* fsync one part unless nothing was written to it since its last successful sync. The generation is read
 * before the fsync starts, so a write that completes meanwhile bumps wgen past it and stays dirty. */
static int
file_sync_part(struct file_ctx *c, u32 part)
{
    struct file_part *p = &c->part[part];
    const u64 gen = __atomic_load_n(&p->wgen, __ATOMIC_SEQ_CST);
    u64 seen = __atomic_load_n(&p->sgen, __ATOMIC_SEQ_CST);
    int error;

    if (gen == seen)
        return 0;
    do {
        const lkl_u64 ft0 = lkl_ft_tsc();

        error = DK(kern_fsync)(dev_curthread(), p->kfd, 1);
        LKL_FT_END("blk.host_fsync", ft0);
    } while (error == DEV_B_EINTR || error == DEV_B_ERESTART);
    if (error == 0) {
        while (seen < gen &&
               !__atomic_compare_exchange_n(&p->sgen, &seen, gen, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            ;
    } else {
        file_host_error(c, part, "fsync", 1, 0, 0, error);
    }
    return error;
}

/* One transfer to one part. A write marks the part dirty once the host call is done; FUA then syncs that
 * part alone before returning. */
static int
file_io(struct file_ctx *c, struct dev_blk_req *r, u32 part, u64 length, u64 offset,
        int is_write, int first_read)
{
    int error = file_xfer(c, r, part, length, offset, is_write, first_read);

    if (is_write) {
        (void)__atomic_add_fetch(&c->part[part].wgen, 1, __ATOMIC_SEQ_CST);
        if (error == 0 && r->fua)
            error = file_sync_part(c, part);
    }
    return error;
}

/* The scheduler calls this only for striped disks while holding its queue
 * lock. Geometry is immutable after BOOT; no kernel or host I/O is involved. */
static u32
file_part_at(void *ctx, u64 offset, u64 *remaining)
{
    const struct file_ctx *c = ctx;
    u32 set = 0;
    u64 start, local;

    while (set + 1 < c->nsets && offset >= c->sets[set].end)
        set++;
    start = set ? c->sets[set - 1].end : 0;
    local = offset - start;
    *remaining = c->sets[set].stripe_bytes - local % c->sets[set].stripe_bytes;
    if (*remaining > c->sets[set].end - offset)
        *remaining = c->sets[set].end - offset;
    return c->sets[set].first +
           (u32)((local / c->sets[set].stripe_bytes) % c->sets[set].parts);
}

/* A guest request may cross stripe or grow-set boundaries. Split at the
 * persisted unit of each set without copying payloads or modifying the
 * caller's iovecs; one disk queue still orders all the parts. */
static int
file_striped_io(struct file_ctx *c, struct dev_blk_req *r, u64 length, u64 offset, int is_write)
{
    struct dev_iovec scratch[DEV_BLK_MAX_SEGMENTS];
    u64 done = 0, seg_off = 0;
    u32 seg = 0, set = 0;

    while (done < length) {
        const u64 logical = offset + done;
        u64 local, chunk, left;
        u32 nvec = 0, part;
        struct dev_blk_req piece;
        int error;

        while (logical >= c->sets[set].end)
            set++;
        local = logical - (set ? c->sets[set - 1].end : 0);
        part = c->sets[set].first +
               (u32)((local / c->sets[set].stripe_bytes) % c->sets[set].parts);
        chunk = c->sets[set].stripe_bytes - local % c->sets[set].stripe_bytes;
        if (chunk > length - done)
            chunk = length - done;
        left = chunk;
        while (left != 0) {
            u64 take;

            if (seg >= (u32)r->count || nvec == DEV_BLK_MAX_SEGMENTS)
                return DEV_B_EINVAL;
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
        error = file_io(c, &piece, part, chunk,
                        (local / ((u64)c->sets[set].parts * c->sets[set].stripe_bytes)) *
                            c->sets[set].stripe_bytes + local % c->sets[set].stripe_bytes,
                        is_write, done == 0);
        if (error != 0)
            return error;
        done += chunk;
    }
    return 0;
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
        if (file_write_stopped(c)) {    /* fail-stop: no fsync either; the guest must see the error */
            DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, DEV_L_EIO);
            return DEV_BLK_STATUS_IOERR;
        }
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
    if (is_write && file_write_stopped(c)) {    /* fail-stop after the first host write or fsync error */
        DEV_ATOMIC_STORE(&dev_stats.blk_last_errno, DEV_L_EIO);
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
                            file_io(c, r, 0, length, offset, is_write, 1);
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
                c->part[j].kfd = -1;
            }
            return error;
        }
        c->part[i].kfd = kfd;
        (void)DK(fdrop)(c->part[i].fp, dev_curthread());
        c->part[i].fp = NULL;
    }
    return 0;
}

static void
file_close(void *ctx)
{
    struct file_ctx *c = ctx;

    /* HALT invokes close on a kproc worker, never on the controller's FD
     * table; file_open's partial failure has already closed its prefix. */
    for (u32 i = 0; i < c->nparts; i++) {
        if (c->part[i].kfd >= 0) {
            if (!c->read_only)
                (void)file_sync_part(c, i);     /* a failed fsync is logged there; dirty BFS pages must not wait for the syncer */
            (void)DK(kern_close)(dev_curthread(), c->part[i].kfd);
            c->part[i].kfd = -1;
        }
    }
}

static void
file_release(void *ctx)
{
    struct file_ctx *c = ctx;

    for (u32 i = 0; i < c->nparts; i++)
        if (c->part[i].fp != NULL)
            (void)DK(fdrop)(c->part[i].fp, dev_curthread());
    dev_free(c);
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
            part->wgen = 1;             /* the first flush syncs every part once: earlier writers' pages are unknown */
            part->sgen = 0;
            if (fd < 0 || (error = ki->fget(boot_td, fd, rights, &part->fp)) != 0) {
                file_release(c);
                return fd < 0 ? LKL_EINVAL : error;
            }
        }
        first += count;
    }
    dev_memset(&be, 0, sizeof(be));
    be.capacity = disk->size;
    be.read_only = c->read_only;
    be.swap = (disk->flags & LKL_BOOT_F_DISK_SWAP) != 0;
    be.write_through = 0;             /* no durability requirement for swap; early ACK only with a bounded ring */
    be.stripe_parts = nsets ? nparts : 0;
    be.part_at = nsets ? file_part_at : NULL;
    be.request = file_request;
    be.health_bind = file_health_bind;
#if DEV_BLK_PROFILE
    be.profile_bind = file_profile_bind;
    be.parts_line = file_parts_line;
#endif
    be.open = file_open;
    be.close = file_close;
    be.release = file_release;
    be.ctx = c;
    return dev_blk_add(&be, nqueues, id_out);    /* consumes c on every path */
}
