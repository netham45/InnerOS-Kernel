/* ps5wl_rammap.c - see ps5wl_rammap.h. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "ps5wl_rammap.h"

#define PAGE 0x1000ull

static unsigned long long now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000ull + (unsigned long long)t.tv_nsec / 1000u;
}

unsigned long long ps5wl_rammap_reserve_mmap(unsigned long long bytes, unsigned long long align)
{
    char *p = mmap(NULL, (size_t)(bytes + align), PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0), *a;

    if (p == MAP_FAILED)
        return 0;
    a = (char *)(((unsigned long long)(unsigned long)p + align - 1) & ~(align - 1));
    if (a > p)
        munmap(p, (size_t)(a - p));
    if (p + bytes + align > a + bytes)
        munmap(a + bytes, (size_t)(p + bytes + align - (a + bytes)));
    return (unsigned long long)(unsigned long)a;
}

int ps5wl_rammap_anchor_mmap(unsigned long long va, unsigned long long bytes)
{
    void *p = mmap((void *)(unsigned long)va, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);

    if (p == MAP_FAILED)
        return -errno;
    *(volatile char *)p = 0;                            /* touched: Sony now has a page table for it, so the PDP page of this 512 GiB exists and stays */
    return 0;
}

int ps5wl_rammap_release_munmap(unsigned long long va, unsigned long long bytes)
{
    return munmap((void *)(unsigned long)va, (size_t)bytes) == 0 ? 0 : -errno;
}

#define LOGF(...) do { if (ops->log) ops->log(__VA_ARGS__); } while (0)

static int rm_unmap(const struct ps5wl_rammap_ops *ops, unsigned long long va)
{
    struct lkl_ctl_rammap_args a;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_UNMAP;
    a.va = va;
    return ops->ctl(LKL_CTL_RAMMAP, &a);
}

static int rm_map(const struct ps5wl_rammap_ops *ops, unsigned flags, unsigned long long va, const struct lkl_rammap_seg *seg, unsigned n, struct lkl_ctl_rammap_args *a)
{
    unsigned i;

    memset(a, 0, sizeof(*a));
    a->size = sizeof(*a);
    a->cmd = LKL_RAMMAP_MAP;
    a->flags = flags;
    a->va = va;
    a->count = n;
    for (i = 0; i < n; i++)
        a->seg[i] = seg[i];
    return ops->ctl(LKL_CTL_RAMMAP, a);
}

/* ---- the arena ----------------------------------------------------------------------------------------------------------------------------------------- */
#define BIT(arr, i)     ((arr)[(i) >> 3] & (1u << ((i) & 7u)))
#define BIT_SET(arr, i) ((arr)[(i) >> 3] |= (unsigned char)(1u << ((i) & 7u)))
#define BIT_CLR(arr, i) ((arr)[(i) >> 3] &= (unsigned char)~(1u << ((i) & 7u)))

/* Reserve the arena and make the anchor, once.  The reservation is never given back; a failed anchor is retried by the next call. */
static int arena_init(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b)
{
    unsigned long long (*reserve)(unsigned long long, unsigned long long) = ops->reserve != NULL ? ops->reserve : ps5wl_rammap_reserve_mmap;
    int (*anchor)(unsigned long long, unsigned long long) = ops->anchor != NULL ? ops->anchor : ps5wl_rammap_anchor_mmap;
    int e;

    if (b->arena == 0) {
        unsigned long long a = reserve(PS5WL_RAMMAP_RESERVE_BYTES, PS5WL_RAMMAP_WINDOW_BYTES);

        if (a == 0 || (a & (PS5WL_RAMMAP_WINDOW_BYTES - 1)) != 0) {      /* the windows are 1 GiB aligned: the core edits the PDPE of a whole GiB */
            LOGF("ps5wl rammap: the arena reservation of %llu bytes failed or is not 1 GiB aligned (%llx)\n", PS5WL_RAMMAP_RESERVE_BYTES, a);
            return -ENOMEM;
        }
        b->arena = a;
    }
    if (!b->anchored) {
        e = anchor(b->arena + PS5WL_RAMMAP_ARENA_BYTES, PS5WL_RAMMAP_ANCHOR_BYTES);
        if (e != 0) {
            LOGF("ps5wl rammap: the anchor mapping beside the windows failed rc=%d\n", e);
            return e < 0 ? e : -e;
        }
        b->anchored = 1;
    }
    return 0;
}

/* Make window w usable: open it in the core on first use (the core points the PDPE of that GiB at page tables it owns). */
static int window_ensure(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned w)
{
    struct lkl_ctl_rammap_args a;
    int e;

    if (b->win_open & (1u << w))
        return 0;
    if (b->win_bad & (1u << w))
        return -EEXIST;
    e = arena_init(ops, b);
    if (e != 0)
        return e;
    if (!(b->win_released & (1u << w))) {               /* the window's GiB is handed to the core: it inserts its own vm entry over it (EEXIST when anything still holds the range) */
        int (*release)(unsigned long long, unsigned long long) = ops->release != NULL ? ops->release : ps5wl_rammap_release_munmap;

        e = release(b->arena + (unsigned long long)w * PS5WL_RAMMAP_WINDOW_BYTES, PS5WL_RAMMAP_WINDOW_BYTES);
        if (e != 0) {
            LOGF("ps5wl rammap: giving up the reservation of window %u failed rc=%d\n", w, e);
            return e < 0 ? e : -e;
        }
        b->win_released |= 1u << w;
    }
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_WINDOW_OPEN;
    a.va = b->arena + (unsigned long long)w * PS5WL_RAMMAP_WINDOW_BYTES;
    e = ops->ctl(LKL_CTL_RAMMAP, &a);
    LOGF("ps5wl rammap: open window %u at %llx rc=%d\n", w, a.va, e);
    if (e == 0)
        b->win_open |= 1u << w;
    else if (e == -EEXIST)
        b->win_bad |= 1u << w;                          /* something of Sony's lives in that GiB: never use it */
    return e;
}

/* first fit: `n` consecutive free pages inside ONE window (a call never straddles two); returns the page index or -1.  Starts at arena_low (everything below is busy) and skips whole fully-busy bytes, so
 * thousands of live resources do not make every attach walk the whole arena (g44: 4000+ live). */
static long arena_find(const struct ps5wl_rammap_budget *b, unsigned long n)
{
    unsigned long i = b->arena_low, run = 0, start = 0;

    if (n == 0 || n > PS5WL_RAMMAP_WINDOW_PAGES)
        return -1;
    while (i < PS5WL_RAMMAP_PAGES) {
        if ((b->win_bad & (1u << (i / PS5WL_RAMMAP_WINDOW_PAGES))) != 0) {
            i = (i / PS5WL_RAMMAP_WINDOW_PAGES + 1) * PS5WL_RAMMAP_WINDOW_PAGES;
            run = 0;
            continue;
        }
        if (i % PS5WL_RAMMAP_WINDOW_PAGES == 0)
            run = 0;
        if ((i & 7ul) == 0 && b->busy[i >> 3] == 0xffu) {
            run = 0;
            i += 8;
            continue;
        }
        if (BIT(b->busy, i)) {
            run = 0;
            i++;
            continue;
        }
        if (run == 0)
            start = i;
        if (++run == n)
            return (long)start;
        i++;
    }
    return -1;
}

static void arena_charge(struct ps5wl_rammap_budget *b, unsigned long g0, unsigned long n)
{
    unsigned long i;

    for (i = g0; i < g0 + n; i++)
        BIT_SET(b->busy, i);
    if (g0 <= b->arena_low) {                           /* the first free page moved up: skip the busy run behind it */
        i = g0 + n;
        while (i < PS5WL_RAMMAP_PAGES && BIT(b->busy, i))
            i++;
        b->arena_low = i;
    }
}

static void arena_release(struct ps5wl_rammap_budget *b, unsigned long long va, unsigned long long bytes)
{
    unsigned long g0, n = (unsigned long)(bytes / PAGE), i;

    if (va < b->arena || n == 0)
        return;
    g0 = (unsigned long)((va - b->arena) / PAGE);
    if (g0 + n > PS5WL_RAMMAP_PAGES)
        return;
    for (i = g0; i < g0 + n; i++)
        BIT_CLR(b->busy, i);
    if (g0 < b->arena_low)
        b->arena_low = g0;                              /* a hole opened below the hint */
}

static int rm_q(const struct ps5wl_rammap_ops *ops, unsigned cmd, unsigned *state)
{
    struct lkl_ctl_rammap_args a;
    int e;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = cmd;
    e = ops->ctl(LKL_CTL_RAMMAP, &a);
    if (state != NULL)
        *state = a.quiesce;
    return e;
}

int ps5wl_rammap_quiesce_arm(const struct ps5wl_rammap_ops *ops) { return rm_q(ops, LKL_RAMMAP_QUIESCE_ARM, NULL); }
int ps5wl_rammap_quiesce_state(const struct ps5wl_rammap_ops *ops, unsigned *state) { return rm_q(ops, LKL_RAMMAP_QUERY, state); }
int ps5wl_rammap_quiesce_done(const struct ps5wl_rammap_ops *ops) { return rm_q(ops, LKL_RAMMAP_QUIESCE_DONE, NULL); }
int ps5wl_rammap_quiesce_fail(const struct ps5wl_rammap_ops *ops) { return rm_q(ops, LKL_RAMMAP_QUIESCE_FAIL, NULL); }

void ps5wl_rammap_forget_after_halt(struct ps5wl_rammap_res *res)
{
    free(res->call);
    memset(res, 0, sizeof(*res));
}

void ps5wl_rammap_budget_reset_after_halt(struct ps5wl_rammap_budget *b)
{
    const unsigned long long arena = b->arena;
    const unsigned anchored = b->anchored, released = b->win_released;

    memset(b, 0, sizeof(*b));
    b->arena = arena;                                   /* the anchor is the process's for life; the window ranges are the core's parked entries: the next boot opens them again without giving anything up */
    b->anchored = anchored;
    b->win_released = released;
}

/* ---- self-test -------------------------------------------------------------------------------------------------------------------------------------------- */

static int st_fail(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_selftest *t, int step, int err, unsigned long long t0, const char *what)
{
    t->ok = 0;
    t->step = step;
    t->err = err;
    t->us_total = now_us() - t0;
    LOGF("ps5wl rammap: FAIL step=%d (%s) err=%d after %llu us leaked_maps=%d: GET_PARAM 0x10A1 stays valid=0: the caller must FAIL CLOSED (no BOOT of a virgl guest, there is no staging copy)\n", step, what, err, t->us_total, t->leaked_maps);
    return err;
}

int ps5wl_rammap_selftest(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long ram_bytes, struct ps5wl_rammap_selftest *t)
{
    struct lkl_ctl_rammap_args a;
    struct lkl_rammap_seg seg[2] = { { 0, PAGE }, { 0, PAGE } }, one = { 0, PAGE };
    unsigned long long t0 = now_us(), t1, v0, v1, sum = 0;
    volatile unsigned long long *w;
    unsigned off;
    long g0;
    int e, tries, k;

    memset(t, 0, sizeof(*t));
    if (ops->ctl == NULL || b == NULL || ram_bytes < 2 * PAGE || (ram_bytes & (PAGE - 1)) != 0)
        return st_fail(ops, t, 1, -EINVAL, t0, "args");
    seg[1].frame_off = ram_bytes - PAGE;                /* the first and the last 4 KiB page of guest RAM: scattered by construction */
    e = arena_init(ops, b);
    if (e != 0)
        return st_fail(ops, t, 1, e, t0, "arena");
    g0 = arena_find(b, 3);
    if (g0 < 0)
        return st_fail(ops, t, 1, -ENOMEM, t0, "arena-full");
    t1 = now_us();
    e = window_ensure(ops, b, (unsigned)((unsigned long)g0 / PS5WL_RAMMAP_WINDOW_PAGES));
    if (e != 0)
        return st_fail(ops, t, 2, e, t0, "open-window");
    arena_charge(b, (unsigned long)g0, 3);              /* the test's pages are the arena's for its duration; nothing is charged to the byte budget */
    v0 = b->arena + (unsigned long long)g0 * PAGE;
    v1 = v0 + 2 * PAGE;
#define ST_RELEASE() arena_release(b, v0, 3 * PAGE)
    e = rm_map(ops, 0, v0, seg, 2, &a);
    LOGF("ps5wl rammap: step 3 map 2 scattered 4K pages ro va=%llx rc=%d %llu us\n", v0, e, now_us() - t1);
    if (e != 0) {
        ST_RELEASE();
        return st_fail(ops, t, 3, e, t0, "map-2x4k-ro");
    }
    for (k = 0; k < 2; k++) {
        w = (volatile unsigned long long *)(unsigned long)(v0 + (unsigned long long)k * PAGE);
        for (off = 0; off < PAGE / 8; off++)
            sum += w[off];
    }
    LOGF("ps5wl rammap: step 4 read 2x4K ro ok (sum %llx)\n", sum);
    e = rm_unmap(ops, v0);
    LOGF("ps5wl rammap: step 5 unmap rc=%d\n", e);
    if (e != 0) {
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        ST_RELEASE();
        return st_fail(ops, t, 5, e, t0, "unmap-ro");
    }
    t1 = now_us();
    e = rm_map(ops, LKL_RAMMAP_F_WRITE, v0, seg, 2, &a);
    LOGF("ps5wl rammap: step 6 map 2 scattered 4K pages rw va=%llx rc=%d %llu us\n", v0, e, now_us() - t1);
    if (e != 0) {
        ST_RELEASE();
        return st_fail(ops, t, 6, e, t0, "map-2x4k-rw");
    }
    for (k = 0; k < 2; k++) {
        w = (volatile unsigned long long *)(unsigned long)(v0 + (unsigned long long)k * PAGE);
        (void)__atomic_fetch_or((unsigned long long *)&w[0], 0, __ATOMIC_SEQ_CST);
        (void)__atomic_fetch_or((unsigned long long *)&w[PAGE / 8 - 1], 0, __ATOMIC_SEQ_CST);
    }
    LOGF("ps5wl rammap: step 7 atomic rmw(0) first+last word of both pages ok\n");
    e = rm_map(ops, LKL_RAMMAP_F_WRITE, v1, &one, 1, &a);
    LOGF("ps5wl rammap: step 8 alias map va=%llx rc=%d\n", v1, e);
    if (e != 0) {
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        ST_RELEASE();
        return st_fail(ops, t, 8, e, t0, "map-alias");
    }
    for (tries = 0; tries < 8; tries++) {
        unsigned long long x = __atomic_load_n((unsigned long long *)(unsigned long)v0, __ATOMIC_SEQ_CST);
        unsigned long long y = __atomic_load_n((unsigned long long *)(unsigned long)v1, __ATOMIC_SEQ_CST);
        unsigned long long z = __atomic_load_n((unsigned long long *)(unsigned long)v0, __ATOMIC_SEQ_CST);

        if (x == y || y == z)
            break;
    }
    if (tries == 8) {
        if (rm_unmap(ops, v1) != 0)
            t->leaked_maps++;
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        ST_RELEASE();
        return st_fail(ops, t, 8, -EIO, t0, "alias-differs");
    }
    LOGF("ps5wl rammap: step 8 two views of one frame agree (%d retr%s)\n", tries, tries == 1 ? "y" : "ies");
    e = rm_unmap(ops, v1);
    if (e == 0)
        e = rm_unmap(ops, v0);
    LOGF("ps5wl rammap: step 9 unmap both rc=%d\n", e);
    if (e != 0) {
        if (rm_unmap(ops, v1) != 0)
            t->leaked_maps++;
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        ST_RELEASE();
        return st_fail(ops, t, 9, e, t0, "unmap-alias");
    }
    ST_RELEASE();
#undef ST_RELEASE
    t->ok = 1;
    t->us_total = now_us() - t0;
    LOGF("ps5wl rammap: self-test PASSED in %llu us (two scattered 4 KiB pages, nothing stays mapped)\n", t->us_total);
    return 0;
}

/* ---- per-resource windows ----------------------------------------------------------------------------------------------------------------------------- */

/* Map one call's segments at the first free place of the arena, opening the window it lands in when it is not open yet.  A window the core refuses (EEXIST: its PDPE is not empty) is never used again and the
 * next free place is tried. */
static int attach_call(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, const struct lkl_rammap_seg *seg, unsigned n, unsigned long long bytes, unsigned long long *va_out)
{
    const unsigned long pages = (unsigned long)(bytes / PAGE);
    int tries, e = -ENOMEM;

    for (tries = 0; tries <= (int)PS5WL_RAMMAP_WINDOWS; tries++) {
        struct lkl_ctl_rammap_args a;
        long g0 = arena_find(b, pages);
        unsigned long long va;

        if (g0 < 0)
            return -ENOMEM;
        e = window_ensure(ops, b, (unsigned)((unsigned long)g0 / PS5WL_RAMMAP_WINDOW_PAGES));
        if (e == -EEXIST)
            continue;
        if (e != 0)
            return e;
        va = b->arena + (unsigned long long)g0 * PAGE;
        e = rm_map(ops, LKL_RAMMAP_F_WRITE, va, seg, n, &a);
        if (e == 0) {
            arena_charge(b, (unsigned long)g0, pages);
            *va_out = va;
        }
        return e;
    }
    return e;
}

int ps5wl_rammap_attach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long ram_bytes, const struct ps5wl_run *runs, unsigned nruns,
                        struct ps5wl_rammap_res *res, void **iov)
{
    struct lkl_rammap_seg *seg = NULL;
    unsigned long long *segva = NULL, total = 0, backing_bytes = 0;
    unsigned nseg = 0, ncalls, i, c;
    int rc = 0;

    if (res->live)
        return -EBUSY;
    memset(res, 0, sizeof(*res));
    if (ops->ctl == NULL || runs == NULL || iov == NULL || nruns == 0 || nruns > PS5WL_RAMMAP_MAX_RUNS || ram_bytes == 0)
        return -EINVAL;
    /* The number of 4 KiB guest pages, not a fixed segment count, bounds a
     * resource's descriptors. Validate before allocating any segment table. */
    for (i = 0; i < nruns; i++) {
        if (!runs[i].len || runs[i].off > ram_bytes ||
            runs[i].len > ram_bytes - runs[i].off ||
            runs[i].off + runs[i].len > ~0ull - (PAGE - 1))
            return -EINVAL;
        if (runs[i].len > PS5WL_RAMMAP_MAX_BYTES - backing_bytes)
            return -ENOMEM;
        backing_bytes += runs[i].len;
    }
    /* Sub-page iovs occur in real renderer transfers; keep the two-run
     * minimum while scaling the resource's admission bound with its bytes. */
    if (nruns > (backing_bytes + 4095u) / 4096u && nruns > 2u)
        return -E2BIG;
    seg = malloc(sizeof(*seg) * (size_t)nruns);
    segva = malloc(sizeof(*segva) * (size_t)nruns);
    if (seg == NULL || segva == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    /* 1: validate and coalesce, in resource order; a segment is a 4 KiB-page aligned range of frame offsets: the pages the run touches (runs that touch or overlap the previous segment extend it) */
    for (i = 0; i < nruns; i++) {
        unsigned long long s, e2;

        s = runs[i].off & ~(PAGE - 1);
        e2 = (runs[i].off + runs[i].len + PAGE - 1) & ~(PAGE - 1);
        if (nseg != 0 && s >= seg[nseg - 1].frame_off && s <= seg[nseg - 1].frame_off + seg[nseg - 1].len) {
            if (e2 > seg[nseg - 1].frame_off + seg[nseg - 1].len)
                seg[nseg - 1].len = e2 - seg[nseg - 1].frame_off;
        } else {
            seg[nseg].frame_off = s;
            seg[nseg].len = e2 - s;
            nseg++;
        }
        iov[i] = (void *)(unsigned long)(nseg - 1);     /* the segment of run i, until the VAs are known */
    }
    for (i = 0; i < nseg; i++)
        total += seg[i].len;
    ncalls = (nseg + PS5WL_RAMMAP_CALL_SEGS - 1u) / PS5WL_RAMMAP_CALL_SEGS;
    if (b->bytes > PS5WL_RAMMAP_MAX_BYTES || total > PS5WL_RAMMAP_MAX_BYTES - b->bytes ||
        b->maps > PS5WL_RAMMAP_MAX_LIVE_MAPS || ncalls > PS5WL_RAMMAP_MAX_LIVE_MAPS - b->maps) {
        LOGF("ps5wl rammap: refuse attach: %u segments %llu bytes (live %llu bytes %u maps; budget %llu bytes %u maps)\n", nseg, total, b->bytes, b->maps,
             PS5WL_RAMMAP_MAX_BYTES, PS5WL_RAMMAP_MAX_LIVE_MAPS);
        rc = -ENOMEM;
        goto out;
    }
    res->call = malloc(sizeof(*res->call) * ncalls);
    if (res->call == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    /* 2: map, up to PS5WL_RAMMAP_CALL_SEGS segments per call, back to back inside the call; all or nothing */
    for (c = 0; c < ncalls; c++) {
        unsigned first = c * PS5WL_RAMMAP_CALL_SEGS, n = nseg - first > PS5WL_RAMMAP_CALL_SEGS ? PS5WL_RAMMAP_CALL_SEGS : nseg - first, k;
        unsigned long long bytes = 0, va = 0;
        int e;

        for (k = 0; k < n; k++)
            bytes += seg[first + k].len;
        e = attach_call(ops, b, &seg[first], n, bytes, &va);
        if (e != 0) {
            for (unsigned done = 0; done < c; done++) {
                const struct ps5wl_rammap_call call = res->call[done];

                if (rm_unmap(ops, call.va) == 0) {
                    arena_release(b, call.va, call.bytes);
                } else {
                    res->call[res->ncalls++] = call;
                    res->bytes += call.bytes;
                    LOGF("ps5wl rammap: rollback UNMAP va=%llx (%llu bytes) failed; retained by this resource\n", call.va, call.bytes);
                }
            }
            res->live = res->ncalls != 0;
            if (res->live) {
                b->bytes += res->bytes;
                b->maps += res->ncalls;
            } else {
                free(res->call);
                res->call = NULL;
            }
            LOGF("ps5wl rammap: attach call %u/%u failed rc=%d, retained %u windows\n", c + 1, ncalls, e, res->ncalls);
            rc = e;
            goto out;
        }
        res->call[c].va = va;
        res->call[c].bytes = bytes;
        for (k = 0; k < n; k++) {
            segva[first + k] = va;
            va += seg[first + k].len;
        }
    }
    res->ncalls = ncalls;
    res->bytes = total;
    res->live = 1;
    b->bytes += total;
    b->maps += ncalls;
    for (i = 0; i < nruns; i++) {
        unsigned sidx = (unsigned)(unsigned long)iov[i];

        iov[i] = (void *)(unsigned long)(segva[sidx] + (runs[i].off - seg[sidx].frame_off));
    }
    LOGF("ps5wl rammap: attach %u runs -> %u segments %llu bytes in %u calls (live now %llu bytes %u maps)\n", nruns, nseg, total, ncalls, b->bytes, b->maps);
out:
    free(seg);
    free(segva);
    return rc;
}

int ps5wl_rammap_detach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, struct ps5wl_rammap_res *res)
{
    int first = 0;
    unsigned c, keep = 0;
    unsigned long long kept_bytes = 0;

    if (!res->live)
        return 0;
    for (c = 0; c < res->ncalls; c++) {
        int e = rm_unmap(ops, res->call[c].va);

        if (e == 0) {
            b->bytes -= res->call[c].bytes;
            b->maps--;
            arena_release(b, res->call[c].va, res->call[c].bytes);
            continue;
        }
        if (first == 0)
            first = e;
        LOGF("ps5wl rammap: detach: UNMAP va=%llx (%llu bytes) failed rc=%d: the window is KEPT (charged) in the resource\n", res->call[c].va, res->call[c].bytes, e);
        res->call[keep] = res->call[c];                            /* failed calls stay in res: the pages may still be mapped */
        kept_bytes += res->call[c].bytes;
        keep++;
    }
    if (keep == 0) {
        free(res->call);
        memset(res, 0, sizeof(*res));
        return 0;
    }
    res->ncalls = keep;
    res->bytes = kept_bytes;
    return first;
}
