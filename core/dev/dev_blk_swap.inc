/*
 * dev_blk_swap.inc - the swap disk's layout (included by dev_blk.c): the core places swap pages, as Sony's swap device does.
 *
 * Linux hands out swap in 4 KiB slots and knows nothing of the 64 KiB blocks BFS stores, so written in place each block was rewritten several times, each time after a
 * read-back.  Here a guest page has no fixed place: written pages are appended, in arrival order, to a 64 KiB segment held in memory, and a segment goes to the file as
 * one whole block when it is full.  `map` says where each guest page is; a read takes it from the segment buffer or from the file.  Segments whose pages are all dead
 * (rewritten, or freed by the guest: its DEV_BLK_F_SWAPMAP bits) are reused; when no segment is empty, the free slots of the emptiest one are filled instead (the file
 * backend reads the block back for that).  Swap needs no durability: a segment that is not full stays in memory, and teardown drops it.
 */
#define SWL_PAGE 4096u
#define SWL_SEG_PAGES 16u                       /* one BFS block */
#define SWL_SEG_BYTES (SWL_PAGE * SWL_SEG_PAGES)
#define SWL_LOST 0xffffffffu                    /* map: the page's write failed; reads of it fail until it is written again */
#define SWL_SWEEP_PAGES 4096u                   /* guest pages checked for having been freed, per segment opened */
#define SWL_SCAN_SEGS 512u                      /* segments looked at for an empty one before a good partial one is taken */
#define SWL_GOOD_HOLES 4u

enum { SWL_FREE, SWL_OPEN, SWL_SEALED, SWL_WRITING, SWL_DRAIN };       /* DRAIN: written, readers still copy from it */

struct swl_buf {
    u32 seg;
    u16 fill;                                   /* the slots of the segment this buffer writes (the free ones when it was opened) */
    u16 taken;                                  /* slots given to pages */
    u16 pending;                                /* of those, pages still being copied in */
    u16 pins;                                   /* readers copying out */
    u8 state;
    u32 page[SWL_SEG_PAGES];                    /* the guest page in each slot */
};

struct swl {
    u32 npages, nseg, nbuf;
    u32 *map;                                   /* guest page -> slot + 1; 0 = never written (reads as zeros) */
    u16 *used;                                  /* per segment, a bit per slot holding a live page: the file backend's live-page bitmap */
    u16 *reading;                               /* per segment: host reads of it under way */
    struct swl_buf *buf;                        /* nbuf buffers over the disk's write-back memory */
    int open;                                   /* the buffer filling, -1 = none */
    int serving;                                /* a worker is feeding the waiting writes */
    u32 cursor, sweep;                          /* next segment to look at / next guest page to check */
    u32 since_full;                             /* segments opened since every guest page was checked */
    struct blk_job *first, *last;               /* writes waiting for buffer space, in order (park_next) */
};

static u32
swl_popcount(u16 m)
{
    u32 n = 0;

    for (; m != 0; m &= (u16)(m - 1))
        n++;
    return n;
}

static void
swl_free(struct swl *s)
{
    if (s == NULL)
        return;
    dev_blk_free(s->map);
    dev_blk_free(s->used);
    dev_blk_free(s->reading);
    dev_blk_free(s->buf);
    dev_free(s);
}

static struct swl *
swl_alloc(u64 capacity, u32 ring_bytes)
{
    struct swl *s;

    if (capacity % SWL_SEG_BYTES != 0 || capacity / SWL_PAGE >= SWL_LOST - 1 || ring_bytes / SWL_SEG_BYTES < 2)
        return NULL;
    s = dev_alloc(sizeof(*s));
    if (s == NULL)
        return NULL;
    dev_memset(s, 0, sizeof(*s));
    s->npages = (u32)(capacity / SWL_PAGE);
    s->nseg = s->npages / SWL_SEG_PAGES;
    s->nbuf = ring_bytes / SWL_SEG_BYTES;
    s->open = -1;
    s->map = dev_blk_alloc((unsigned long)s->npages * sizeof(*s->map));
    s->used = dev_blk_alloc(((unsigned long)s->nseg + 3) / 4 * 8);      /* read as u64 words by the backend */
    s->reading = dev_blk_alloc((unsigned long)s->nseg * sizeof(*s->reading));
    s->buf = dev_blk_alloc((unsigned long)s->nbuf * sizeof(*s->buf));
    if (s->map == NULL || s->used == NULL || s->reading == NULL || s->buf == NULL) {
        swl_free(s);
        return NULL;
    }
    dev_memset(s->map, 0, (unsigned long)s->npages * sizeof(*s->map));
    dev_memset(s->used, 0, ((unsigned long)s->nseg + 3) / 4 * 8);
    dev_memset(s->reading, 0, (unsigned long)s->nseg * sizeof(*s->reading));
    dev_memset(s->buf, 0, (unsigned long)s->nbuf * sizeof(*s->buf));
    return s;
}

static void
swl_release(struct swl *s, u32 slot)
{
    s->used[slot / SWL_SEG_PAGES] &= (u16)~(1u << (slot % SWL_SEG_PAGES));
}

/* Under b->lock: forget pages the guest has freed, `n` guest pages from the sweep cursor on. */
static void
swl_sweep(struct dev_blk *b, u32 n)
{
    struct swl *s = b->swl;

    if (b->swapmap == NULL)
        return;
    for (u32 i = 0; i < n && i < s->npages; i++) {
        const u32 g = s->sweep;

        s->sweep = g + 1 == s->npages ? 0 : g + 1;
        if (s->map[g] != 0 && (__atomic_load_n(&b->swapmap[g / 64], __ATOMIC_SEQ_CST) >> (g % 64) & 1) == 0) {
            if (s->map[g] != SWL_LOST)
                swl_release(s, s->map[g] - 1);
            s->map[g] = 0;
        }
    }
}

static struct swl_buf *
swl_buf_of(const struct swl *s, u32 seg)
{
    for (u32 i = 0; i < s->nbuf; i++)
        if (s->buf[i].state != SWL_FREE && s->buf[i].seg == seg)
            return &s->buf[i];
    return NULL;
}

static u8 *
swl_data(const struct dev_blk *b, const struct swl_buf *u)
{
    return b->wb_buf + (unsigned long)(u - b->swl->buf) * SWL_SEG_BYTES;
}

/* Under b->lock: the next segment to fill: an empty one from the cursor on, else the one with the most free slots; -1 = none (every free slot is buffered or being read). */
static long
swl_segment(struct dev_blk *b)
{
    struct swl *s = b->swl;

    swl_sweep(b, SWL_SWEEP_PAGES);
    s->since_full++;
    for (int swept = 0; swept < 2; swept++) {
        long best = -1;
        u32 most = 0;

        for (u32 i = 0; i < s->nseg; i++) {
            const u32 seg = (s->cursor + i) % s->nseg;
            const u32 holes = SWL_SEG_PAGES - swl_popcount(s->used[seg]);

            if (i == SWL_SCAN_SEGS && most >= SWL_GOOD_HOLES)
                break;
            if (holes <= most || s->reading[seg] != 0 || swl_buf_of(s, seg) != NULL)
                continue;
            best = seg;
            most = holes;
            if (holes == SWL_SEG_PAGES)
                break;
        }
        /* Nearly full: find every page the guest has freed, at most once per 1/16 of the disk's segments written (the pass takes milliseconds). */
        if (most >= SWL_GOOD_HOLES || swept != 0 || b->swapmap == NULL || (best >= 0 && s->since_full < s->nseg / 16)) {
            if (best >= 0)
                s->cursor = ((u32)best + 1) % s->nseg;
            return best;
        }
        swl_sweep(b, s->npages);
        s->since_full = 0;
    }
    return -1;
}

/* Under b->lock: a buffer to fill, -1 = none free or no free slot. */
static int
swl_open(struct dev_blk *b)
{
    struct swl *s = b->swl;
    struct swl_buf *u;
    long seg;
    u32 i;

    if (s->open >= 0)
        return s->open;
    for (i = 0; i < s->nbuf && s->buf[i].state != SWL_FREE; i++)
        ;
    if (i == s->nbuf || (seg = swl_segment(b)) < 0)
        return -1;
    u = &s->buf[i];
    u->seg = (u32)seg;
    u->fill = (u16)~s->used[seg];
    u->taken = 0;
    u->pending = 0;
    u->state = SWL_OPEN;
    s->open = (int)i;
    return (int)i;
}

/* Guest memory of the vector from byte `skip` on into dst, `n` bytes. */
static void
swl_gather(u8 *dst, const struct dev_iovec *iov, int count, u64 skip, u64 n)
{
    for (int i = 0; i < count && n != 0; i++) {
        u64 take = iov[i].iov_len;

        if (skip >= take) {
            skip -= take;
            continue;
        }
        take -= skip;
        if (take > n)
            take = n;
        dev_memcpy(dst, (const u8 *)iov[i].iov_base + skip, take);
        dst += take;
        n -= take;
        skip = 0;
    }
}

/* Copy as much of the write into buffers as they take now; `iov` is its data.  Called with b->lock held, returns with it held (dropped around the copies).  Each page
 * takes its new place when it has been copied.  Returns 1 when the whole write is in. */
static int
swl_fill(struct dev_blk *b, struct blk_job *j, const struct dev_iovec *iov, int count)
{
    struct swl *s = b->swl;
    const u32 first = (u32)(j->sec_lo / (SWL_PAGE / 512)), pages = j->write_bytes / SWL_PAGE;

    while (j->fan_next_byte < pages) {
        u8 slots[SWL_SEG_PAGES];
        u32 n = 0, done = (u32)j->fan_next_byte;
        const int i = swl_open(b);
        struct swl_buf *u;
        u8 *data;

        if (i < 0)
            return 0;
        u = &s->buf[i];
        data = swl_data(b, u);
        for (u32 k = 0; k < SWL_SEG_PAGES && done + n < pages; k++) {
            if (((u->fill & ~u->taken) >> k & 1) == 0)
                continue;
            u->taken |= (u16)(1u << k);
            u->pending++;
            u->page[k] = first + done + n;
            s->used[u->seg] |= (u16)(1u << k);
            slots[n++] = (u8)k;
        }
        if (u->taken == u->fill) {
            u->state = SWL_SEALED;
            s->open = -1;
        }
        j->fan_next_byte += n;
        lkl_host_hlock_unlock(b->lock);
        for (u32 m = 0; m < n; m++)
            swl_gather(data + slots[m] * SWL_PAGE, iov, count, (u64)(done + m) * SWL_PAGE, SWL_PAGE);
        lkl_host_hlock_lock(b->lock);
        for (u32 m = 0; m < n; m++) {
            const u32 g = first + done + m, old = s->map[g];

            if (old != 0 && old != SWL_LOST)
                swl_release(s, old - 1);
            s->map[g] = u->seg * SWL_SEG_PAGES + slots[m] + 1;
            u->pending--;
        }
    }
    return 1;
}

/* Under b->lock: is there a segment ready to be written?  Picks it (one write per part file at a time). */
static struct swl_buf *
swl_pick_write(struct dev_blk *b)
{
    struct swl *s = b->swl;

    for (u32 i = 0; i < s->nbuf; i++) {
        struct swl_buf *u = &s->buf[i];
        u64 available = 0;
        u32 part = 0;

        if (u->state != SWL_SEALED || u->pending != 0)
            continue;
        if (b->part_writer != NULL) {
            part = b->be.part_at(b->be.ctx, (u64)u->seg * SWL_SEG_BYTES, &available);
            if (part >= b->be.stripe_parts || b->part_writer[part] != NULL)
                continue;
            b->part_writer[part] = (struct blk_job *)(void *)u;     /* only an owner tag */
        }
        u->state = SWL_WRITING;
        return u;
    }
    return NULL;
}

static int
swl_writes_ready(const struct swl *s)
{
    for (u32 i = 0; i < s->nbuf; i++)
        if (s->buf[i].state == SWL_SEALED && s->buf[i].pending == 0)
            return 1;
    return 0;
}

/* Write a picked segment (its free slots only, when it was not empty), retrying a failure; a page that still cannot be written is lost alone. */
static void
swl_write(struct blk_worker *w, struct swl_buf *u)
{
    struct dev_blk *b = w->disk;
    struct swl *s = b->swl;
    u8 *const data = swl_data(b, u);
    const u64 sector = (u64)u->seg * (SWL_SEG_BYTES / 512);
    int st = DEV_BLK_STATUS_IOERR;

    for (u32 tries = 0; tries < BLK_WRITE_TRIES && st != DEV_BLK_STATUS_OK; tries++) {
        struct dev_blk_req io = { .type = DEV_BLK_TYPE_WRITE, .buf = w->vec, .buf_owned = 1, .wtok = w->has_token ? &w->tok : NULL };
        u32 runs = 0;

        if (tries != 0)
            blk_retry_pause(w);
        for (u32 k = 0; k < SWL_SEG_PAGES;) {
            u32 e = k;

            while (e < SWL_SEG_PAGES && (u->fill >> e & 1) != 0)
                e++;
            if (e == k) {
                k++;
                continue;
            }
            w->vec[runs].iov_base = data + k * SWL_PAGE;
            w->vec[runs].iov_len = (e - k) * SWL_PAGE;
            w->ext[runs] = (struct dev_blk_wext){ .sector = sector + k * (SWL_PAGE / 512), .bytes = (e - k) * SWL_PAGE, .count = 1 };
            runs++;
            k = e;
        }
        io.count = (int)runs;
        io.sector = w->ext[0].sector;
        if (runs > 1) {
            io.wext = w->ext;
            io.nwext = runs;
        }
        st = b->be.request(b->be.ctx, &io);
    }
    blk_token_put(w);
    lkl_host_hlock_lock(b->lock);
    if (b->part_writer != NULL) {
        u64 available = 0;

        b->part_writer[b->be.part_at(b->be.ctx, (u64)u->seg * SWL_SEG_BYTES, &available)] = NULL;
    }
    if (st != DEV_BLK_STATUS_OK) {
        DEV_ATOMIC_ADD(&dev_stats.blk_errors, 1);
        b->wb_errs++;
        for (u32 k = 0; k < SWL_SEG_PAGES; k++)
            if ((u->fill >> k & 1) != 0 && s->map[u->page[k]] == u->seg * SWL_SEG_PAGES + k + 1) {
                s->map[u->page[k]] = SWL_LOST;
                s->used[u->seg] &= (u16)~(1u << k);
            }
    }
    u->state = u->pins != 0 ? SWL_DRAIN : SWL_FREE;
    b->writers--;
    lkl_host_hlock_unlock(b->lock);
    blk_kick(b);                        /* a buffer came free for waiting writes */
}

/* Under b->lock: the write is in the buffers; recycle its record and answer the guest.  Returns with the lock released. */
static void
swl_answer(struct dev_blk *b, struct blk_job *j)
{
    struct dev_vreq *req = j->req;
    u8 *const status = j->status;
#if defined(LKL_PF) && LKL_PF
    const u64 pf_seq = j->seq;
    const u32 pf_gtid = j->io.pf_gtid;
#endif

    DEV_ATOMIC_ADD(&dev_stats.blk_write_ops, 1);
    DEV_ATOMIC_ADD(&dev_stats.blk_write_bytes, j->write_bytes);
    blk_job_put(b, j);
    lkl_host_hlock_unlock(b->lock);
    *status = DEV_BLK_STATUS_OK;
    dev_virtio_req_complete(req, 1);
#if defined(LKL_PF) && LKL_PF
    blk_pf_complete(b, pf_seq, pf_gtid, 0, DEV_BLK_STATUS_OK | (1u << 8));
#endif
}

/* A write of the swap disk: into the buffers at once when they have room (the guest is answered then), else in line behind the writes already waiting.  Page aligned:
 * the disk's logical block is 4 KiB. */
static void
swl_enqueue(struct dev_blk *b, struct blk_job *j)
{
    struct swl *s = b->swl;
    struct dev_vreq *req = j->req;

    lkl_host_hlock_lock(b->lock);
    if (s->first == NULL && !s->serving && req->buf_count <= DEV_VIRTIO_REQ_MAX_BUFS && swl_fill(b, j, &req->buf[1], req->buf_count - 2)) {
        swl_answer(b, j);
    } else {
        j->park_next = NULL;
        if (s->last != NULL && s->first != NULL)
            s->last->park_next = j;
        else
            s->first = j;
        s->last = j;
        lkl_host_hlock_unlock(b->lock);
    }
    blk_kick(b);
}

/* Under b->lock: can a worker move the waiting writes on? */
static int
swl_wait_ready(struct dev_blk *b)
{
    struct swl *s = b->swl;

    return s->first != NULL && !s->serving && !b->stopping && swl_open(b) >= 0;
}

/* Feed the waiting writes, oldest first, until the buffers are full.  Called with b->lock held; returns with it released. */
static void
swl_serve(struct blk_worker *w)
{
    struct dev_blk *b = w->disk;
    struct swl *s = b->swl;
    struct blk_job *j;

    s->serving = 1;
    while ((j = s->first) != NULL && !b->stopping && swl_open(b) >= 0) {
        struct dev_vreq *req = j->req;
        int done;

        lkl_host_hlock_unlock(b->lock);
        dev_virtio_req_slice(req, 1, w->vec, (u32)j->io.count);
        lkl_host_hlock_lock(b->lock);
        done = swl_fill(b, j, w->vec, j->io.count);
        if (!done)
            break;
        s->first = j->park_next;
        swl_answer(b, j);
        lkl_host_hlock_lock(b->lock);
    }
    s->serving = 0;
    lkl_host_hlock_unlock(b->lock);
    blk_kick(b);
}

/* Under b->lock: would the read need no host call? */
static int
swl_cached(struct dev_blk *b, const struct blk_job *j)
{
    struct swl *s = b->swl;
    u64 byte = j->sec_lo * 512;
    const u64 end = byte + j->read_bytes;

    if (b->be.read_cached == NULL || end > (u64)s->npages * SWL_PAGE)
        return 0;
    for (; byte < end; byte = (byte / SWL_PAGE + 1) * SWL_PAGE) {
        const u32 slot = s->map[byte / SWL_PAGE];
        const struct swl_buf *u;

        if (slot == 0 || slot == SWL_LOST)
            continue;
        u = swl_buf_of(s, (slot - 1) / SWL_SEG_PAGES);
        if ((u == NULL || (u->fill >> ((slot - 1) % SWL_SEG_PAGES) & 1) == 0) &&
            !b->be.read_cached(b->be.ctx, (u64)(slot - 1) * SWL_PAGE, SWL_PAGE))
            return 0;
    }
    return 1;
}

/* The part [skip, skip + n) of the vector src into dst; returns the entries used. */
static int
swl_slice(const struct dev_iovec *src, int count, u64 skip, u64 n, struct dev_iovec *dst)
{
    int m = 0;

    for (int i = 0; i < count && n != 0; i++) {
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

/* A read of the swap disk: each page from where the core put it, a buffer or the file; a page never written reads as zeros.  A batch of pages at a time, the segments
 * it reads from the file and the buffers it copies from held until it is done. */
static int
swl_read(struct blk_worker *w, struct blk_job *j)
{
    struct dev_blk *b = w->disk;
    struct swl *s = b->swl;
    const u64 start = j->sec_lo * 512, len = j->read_bytes;
    u64 done = 0;
    int st = DEV_BLK_STATUS_OK, host = 0;

    if (start > b->be.capacity || len > b->be.capacity - start)
        return DEV_BLK_STATUS_IOERR;
    dev_virtio_req_slice(j->req, 1, w->vec, (u32)j->io.count);
    while (done < len && st == DEV_BLK_STATUS_OK) {
        struct {
            u64 off, len, at;           /* bytes of the request; where on the disk (0 with a buffer or zeros) */
            struct swl_buf *u;
            const u8 *src;
            u32 seg;
            u8 disk;
        } run[SWL_SEG_PAGES + 1];
        u32 n = 0, pages = 0;

        lkl_host_hlock_lock(b->lock);
        while (done < len && pages < SWL_SEG_PAGES + 1) {
            const u64 byte = start + done, in = byte % SWL_PAGE;
            const u64 take = SWL_PAGE - in < len - done ? SWL_PAGE - in : len - done;
            const u32 slot = s->map[byte / SWL_PAGE];
            struct swl_buf *u = NULL;
            const u8 *src = NULL;
            u64 at = 0;
            u32 seg = 0;
            u8 disk = 0;

            if (slot == SWL_LOST) {
                st = DEV_BLK_STATUS_IOERR;
                break;
            }
            if (slot != 0) {
                seg = (slot - 1) / SWL_SEG_PAGES;
                u = swl_buf_of(s, seg);
                if (u != NULL && (u->fill >> ((slot - 1) % SWL_SEG_PAGES) & 1) != 0) {
                    src = swl_data(b, u) + (slot - 1) % SWL_SEG_PAGES * SWL_PAGE + in;
                } else {
                    u = NULL;
                    at = (u64)(slot - 1) * SWL_PAGE + in;
                    disk = 1;
                }
            }
            if (disk && n != 0 && run[n - 1].disk && run[n - 1].at + run[n - 1].len == at && run[n - 1].seg == seg) {
                run[n - 1].len += take;
            } else {
                if (u != NULL)
                    u->pins++;
                else if (disk)
                    s->reading[seg]++;
                run[n].off = done;
                run[n].len = take;
                run[n].at = at;
                run[n].u = u;
                run[n].src = src;
                run[n].seg = seg;
                run[n].disk = disk;
                n++;
            }
            done += take;
            pages++;
        }
        lkl_host_hlock_unlock(b->lock);
        for (u32 i = 0; i < n && st == DEV_BLK_STATUS_OK; i++) {
            const int m = swl_slice(w->vec, j->io.count, run[i].off, run[i].len, w->piece_vec);

            if (run[i].disk) {
                struct dev_blk_req io = j->io;

                io.buf = w->piece_vec;
                io.count = m;
                io.buf_owned = 1;
                io.sector = run[i].at / 512;
                host = 1;
                st = blk_backend_request(b, j, &io);
            } else {
                u64 off = 0;

                for (int k = 0; k < m; k++) {
                    if (run[i].src != NULL)
                        dev_memcpy(w->piece_vec[k].iov_base, run[i].src + off, w->piece_vec[k].iov_len);
                    else
                        dev_memset(w->piece_vec[k].iov_base, 0, w->piece_vec[k].iov_len);
                    off += w->piece_vec[k].iov_len;
                }
            }
        }
        lkl_host_hlock_lock(b->lock);
        for (u32 i = 0; i < n; i++) {
            if (run[i].u != NULL) {
                if (--run[i].u->pins == 0 && run[i].u->state == SWL_DRAIN)
                    run[i].u->state = SWL_FREE;
            } else if (run[i].disk) {
                s->reading[run[i].seg]--;
            }
        }
        lkl_host_hlock_unlock(b->lock);
    }
    if (st == DEV_BLK_STATUS_OK && !host) {
        DEV_ATOMIC_ADD(&dev_stats.blk_read_ops, 1);
        DEV_ATOMIC_ADD(&dev_stats.blk_read_bytes, len);
    }
    return st;
}
