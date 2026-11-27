/* ps5wl_rammap.c - see ps5wl_rammap.h. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "ps5wl_rammap.h"

#define GROUP 0x4000ull

static unsigned long long now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000ull + (unsigned long long)t.tv_nsec / 1000u;
}

unsigned long long ps5wl_rammap_pick_va_mmap(unsigned long long bytes)
{
    void *p = mmap(NULL, (size_t)(bytes + GROUP), PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    unsigned long long a;

    if (p == MAP_FAILED)
        return 0;
    a = ((unsigned long long)(unsigned long)p + GROUP - 1) & ~(GROUP - 1);
    munmap(p, (size_t)(bytes + GROUP));
    return a;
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

/* ---- the packed VA arena -------------------------------------------------------------------------------------------------------------------------------- */
#define BIT(arr, i)     ((arr)[(i) >> 3] & (1u << ((i) & 7u)))
#define BIT_SET(arr, i) ((arr)[(i) >> 3] |= (unsigned char)(1u << ((i) & 7u)))
#define BIT_CLR(arr, i) ((arr)[(i) >> 3] &= (unsigned char)~(1u << ((i) & 7u)))
#define WINDOW 0x200000ull

static int arena_init(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b)
{
    unsigned long long (*pick)(unsigned long long) = ops->pick_va != NULL ? ops->pick_va : ps5wl_rammap_pick_va_mmap;
    unsigned long long a;

    if (b->arena != 0)
        return 0;
    a = pick(PS5WL_RAMMAP_ARENA_BYTES);
    if (a == 0 || (a & (WINDOW - 1)) != 0) {                        /* the arena starts on a 2 MiB boundary so windows line up with page-table pages */
        if (a != 0)
            a = (a + WINDOW - 1) & ~(WINDOW - 1);
        if (a == 0)
            return -ENOMEM;
    }
    b->arena = a;
    return 0;
}

/* first fit: `n` consecutive free granules; returns the granule index or -1.  Same answer as a scan from granule 0, but starts at arena_low (everything below is busy or blocked) and skips whole fully-busy bytes, so thousands of live resources do not make every attach walk the whole arena (g44: 4000+ live). */
static long arena_find(const struct ps5wl_rammap_budget *b, unsigned long n)
{
    unsigned long i = b->arena_low, run = 0, start = 0;

    while (i < PS5WL_RAMMAP_GRANULES) {
        if ((i & 7ul) == 0 && (b->busy[i >> 3] | b->blocked[i >> 3]) == 0xffu) {
            run = 0;
            i += 8;
            continue;
        }
        if (BIT(b->busy, i) || BIT(b->blocked, i)) {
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

static unsigned arena_new_windows(const struct ps5wl_rammap_budget *b, unsigned long g0, unsigned long n)
{
    unsigned long w, w0 = (g0 * 0x4000ull) / WINDOW, w1 = ((g0 + n) * 0x4000ull - 1) / WINDOW;
    unsigned fresh = 0;

    for (w = w0; w <= w1; w++)
        if (b->win[w] == 0)
            fresh++;
    return fresh;
}

static void arena_charge(struct ps5wl_rammap_budget *b, unsigned long g0, unsigned long n)
{
    unsigned long i, w, w0 = (g0 * 0x4000ull) / WINDOW, w1 = ((g0 + n) * 0x4000ull - 1) / WINDOW;

    for (i = g0; i < g0 + n; i++)
        BIT_SET(b->busy, i);
    for (w = w0; w <= w1; w++)
        if (b->win[w]++ == 0)
            b->pt_pages++;
    if (g0 <= b->arena_low) {                           /* the first free granule moved up: skip the busy/blocked run behind it */
        i = g0 + n;
        while (i < PS5WL_RAMMAP_GRANULES && (BIT(b->busy, i) || BIT(b->blocked, i)))
            i++;
        b->arena_low = i;
    }
}

static void arena_release(struct ps5wl_rammap_budget *b, unsigned long long va, unsigned long long bytes)
{
    unsigned long g0 = (unsigned long)((va - b->arena) / 0x4000ull), n = (unsigned long)(bytes / 0x4000ull), i, w, w0, w1;

    if (va < b->arena || n == 0 || g0 + n > PS5WL_RAMMAP_GRANULES)
        return;
    w0 = (g0 * 0x4000ull) / WINDOW;
    w1 = ((g0 + n) * 0x4000ull - 1) / WINDOW;
    for (i = g0; i < g0 + n; i++)
        BIT_CLR(b->busy, i);
    for (w = w0; w <= w1; w++)
        if (b->win[w] != 0 && --b->win[w] == 0)
            b->pt_pages--;
    if (g0 < b->arena_low)
        b->arena_low = g0;                              /* a hole opened below the hint */
}

/* A mapping that could not be unmapped stays charged and tracked (retried later); with no room left it is counted as lost and the budget is poisoned (attach fails closed). */
static void rm_retain(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long va, unsigned long long bytes, int charge)
{
    if (charge) {
        b->bytes += bytes;
        b->maps++;
    }
    if (b->nstuck < PS5WL_RAMMAP_MAX_STUCK) {
        b->stuck[b->nstuck].va = va;
        b->stuck[b->nstuck].bytes = bytes;
        b->nstuck++;
        LOGF("ps5wl rammap: UNMAP of va=%llx (%llu bytes) FAILED: kept charged and tracked (%u stuck), will retry\n", va, bytes, b->nstuck);
    } else {
        b->lost_bytes += bytes;
        b->lost_maps++;
        b->poisoned = 1;
        LOGF("ps5wl rammap: UNMAP of va=%llx (%llu bytes) FAILED with the stuck table full: LOST, budget poisoned, attach fails closed\n", va, bytes);
    }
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
    memset(b, 0, sizeof(*b));
}

unsigned ps5wl_rammap_reap(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b)
{
    unsigned i = 0;

    while (i < b->nstuck) {
        if (rm_unmap(ops, b->stuck[i].va) == 0) {
            b->bytes -= b->stuck[i].bytes;
            b->maps--;
            arena_release(b, b->stuck[i].va, b->stuck[i].bytes);
            LOGF("ps5wl rammap: stuck mapping va=%llx unmapped on retry\n", b->stuck[i].va);
            b->stuck[i] = b->stuck[b->nstuck - 1];
            b->nstuck--;
        } else {
            i++;
        }
    }
    return b->nstuck;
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

int ps5wl_rammap_selftest(const struct ps5wl_rammap_ops *ops, unsigned long long ram_bytes, struct ps5wl_rammap_selftest *t)
{
    unsigned long long (*pick)(unsigned long long) = ops->pick_va != NULL ? ops->pick_va : ps5wl_rammap_pick_va_mmap;
    struct lkl_ctl_rammap_args a;
    struct lkl_rammap_seg seg = { 0, GROUP };
    unsigned long long t0 = now_us(), t1, v0, v1, off, sum = 0;
    volatile unsigned long long *w;
    int e, tries;

    memset(t, 0, sizeof(*t));
    if (ops->ctl == NULL || ram_bytes < GROUP || (ram_bytes & (GROUP - 1)) != 0)
        return st_fail(ops, t, 1, -EINVAL, t0, "args");
    v0 = pick(2 * GROUP);
    if (v0 == 0)
        return st_fail(ops, t, 1, -ENOMEM, t0, "pick-va");
    t1 = now_us();
    e = rm_map(ops, 0, v0, &seg, 1, &a);
    LOGF("ps5wl rammap: step 2 map 16K ro va=%llx rc=%d %llu us\n", v0, e, now_us() - t1);
    if (e != 0)
        return st_fail(ops, t, 2, e, t0, "map-16k-ro");
    w = (volatile unsigned long long *)(unsigned long)v0;
    for (off = 0; off < GROUP / 8; off++)
        sum += w[off];
    LOGF("ps5wl rammap: step 3 read 16K ro ok (sum %llx)\n", sum);
    e = rm_unmap(ops, v0);
    LOGF("ps5wl rammap: step 4 unmap rc=%d\n", e);
    if (e != 0) {
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        return st_fail(ops, t, 4, e, t0, "unmap-16k-ro");
    }
    t1 = now_us();
    e = rm_map(ops, LKL_RAMMAP_F_WRITE, v0, &seg, 1, &a);
    LOGF("ps5wl rammap: step 5 map 16K rw va=%llx rc=%d %llu us\n", v0, e, now_us() - t1);
    if (e != 0)
        return st_fail(ops, t, 5, e, t0, "map-16k-rw");
    w = (volatile unsigned long long *)(unsigned long)v0;
    (void)__atomic_fetch_or((unsigned long long *)&w[0], 0, __ATOMIC_SEQ_CST);
    (void)__atomic_fetch_or((unsigned long long *)&w[GROUP / 8 - 1], 0, __ATOMIC_SEQ_CST);
    LOGF("ps5wl rammap: step 6 atomic rmw(0) first+last word ok\n");
    v1 = pick(2 * GROUP);
    if (v1 == 0 || v1 == v0) {
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        return st_fail(ops, t, 7, -ENOMEM, t0, "pick-alias-va");
    }
    e = rm_map(ops, LKL_RAMMAP_F_WRITE, v1, &seg, 1, &a);
    LOGF("ps5wl rammap: step 7 alias map va=%llx rc=%d\n", v1, e);
    if (e != 0) {
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        return st_fail(ops, t, 7, e, t0, "map-alias");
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
        return st_fail(ops, t, 7, -EIO, t0, "alias-differs");
    }
    LOGF("ps5wl rammap: step 7 two views of one frame agree (%d retr%s)\n", tries, tries == 1 ? "y" : "ies");
    e = rm_unmap(ops, v1);
    if (e == 0)
        e = rm_unmap(ops, v0);
    LOGF("ps5wl rammap: step 8 unmap both rc=%d\n", e);
    if (e != 0) {
        if (rm_unmap(ops, v1) != 0)
            t->leaked_maps++;
        if (rm_unmap(ops, v0) != 0)
            t->leaked_maps++;
        return st_fail(ops, t, 8, e, t0, "unmap-alias");
    }
    t->ok = 1;
    t->us_total = now_us() - t0;
    LOGF("ps5wl rammap: self-test PASSED in %llu us (one 16 KiB segment, nothing stays mapped)\n", t->us_total);
    return 0;
}

/* ---- per-resource windows ----------------------------------------------------------------------------------------------------------------------------- */

/* Map one call's segments at the first free arena VA.  A -EEXIST (something else of the process lives there) blocks those granules for good and the next free range is tried. */
static int attach_call(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, const struct lkl_rammap_seg *seg, unsigned n, unsigned long long bytes, unsigned long long *va_out)
{
    unsigned long gn = (unsigned long)(bytes / 0x4000ull);
    int tries, e = -ENOMEM;

    for (tries = 0; tries < 8; tries++) {
        struct lkl_ctl_rammap_args a;
        long g0 = arena_find(b, gn);
        unsigned long long va;
        unsigned long i;

        if (g0 < 0)
            return -ENOMEM;
        if (b->pt_pages + arena_new_windows(b, (unsigned long)g0, gn) > PS5WL_RAMMAP_MAX_PT_PAGES)
            return -ENOMEM;
        va = b->arena + (unsigned long long)g0 * 0x4000ull;
        e = rm_map(ops, LKL_RAMMAP_F_WRITE, va, seg, n, &a);
        if (e == 0) {
            arena_charge(b, (unsigned long)g0, gn);
            *va_out = va;
            return 0;
        }
        if (e != -EEXIST)
            return e;
        for (i = (unsigned long)g0; i < (unsigned long)g0 + gn; i++)
            BIT_SET(b->blocked, i);
        LOGF("ps5wl rammap: arena granules %ld..%ld are occupied: blocked, trying the next free range\n", g0, g0 + (long)gn - 1);
    }
    return e;
}

int ps5wl_rammap_attach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long ram_bytes, const struct ps5wl_run *runs, unsigned nruns,
                        struct ps5wl_rammap_res *res, void **iov)
{
    struct lkl_rammap_seg *seg = NULL;
    unsigned long long *segva = NULL, total = 0;
    unsigned nseg = 0, ncalls, i, c;
    int rc = 0;

    if (res->live)
        return -EBUSY;
    memset(res, 0, sizeof(*res));
    if (ops->ctl == NULL || runs == NULL || iov == NULL || nruns == 0 || nruns > PS5WL_RAMMAP_MAX_RUNS || ram_bytes == 0)
        return -EINVAL;
    if (b->nstuck != 0)
        (void)ps5wl_rammap_reap(ops, b);
    if (b->poisoned)
        return -EIO;                                    /* a mapping was lost: fail closed, the guest's resources are refused */
    seg = malloc(sizeof(*seg) * (size_t)(nruns < PS5WL_RAMMAP_MAX_SEGS + 1u ? nruns : PS5WL_RAMMAP_MAX_SEGS + 1u));
    segva = malloc(sizeof(*segva) * (size_t)(nruns < PS5WL_RAMMAP_MAX_SEGS + 1u ? nruns : PS5WL_RAMMAP_MAX_SEGS + 1u));
    if (seg == NULL || segva == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    /* 1: validate and coalesce, in resource order; a segment is a 16 KiB-group aligned range of frame offsets */
    for (i = 0; i < nruns; i++) {
        unsigned long long s, e2;

        if (runs[i].len == 0 || runs[i].off > ram_bytes || runs[i].len > ram_bytes - runs[i].off) {
            rc = -EINVAL;
            goto out;
        }
        s = runs[i].off & ~(GROUP - 1);
        e2 = (runs[i].off + runs[i].len + GROUP - 1) & ~(GROUP - 1);
        if (nseg != 0 && s >= seg[nseg - 1].frame_off && s <= seg[nseg - 1].frame_off + seg[nseg - 1].len) {
            if (e2 > seg[nseg - 1].frame_off + seg[nseg - 1].len)
                seg[nseg - 1].len = e2 - seg[nseg - 1].frame_off;
        } else {
            if (nseg == PS5WL_RAMMAP_MAX_SEGS) {
                rc = -E2BIG;
                goto out;
            }
            seg[nseg].frame_off = s;
            seg[nseg].len = e2 - s;
            nseg++;
        }
        iov[i] = (void *)(unsigned long)(nseg - 1);     /* the segment of run i, until the VAs are known */
    }
    for (i = 0; i < nseg; i++)
        total += seg[i].len;
    ncalls = (nseg + PS5WL_RAMMAP_CALL_SEGS - 1u) / PS5WL_RAMMAP_CALL_SEGS;
    if (total > PS5WL_RAMMAP_MAX_BYTES - b->bytes || b->bytes > PS5WL_RAMMAP_MAX_BYTES || b->maps + ncalls > PS5WL_RAMMAP_MAX_LIVE_MAPS) {
        LOGF("ps5wl rammap: refuse attach: %u segments %llu bytes (live %llu bytes %u maps; budget %llu bytes %u maps)\n", nseg, total, b->bytes, b->maps,
             PS5WL_RAMMAP_MAX_BYTES, PS5WL_RAMMAP_MAX_LIVE_MAPS);
        rc = -ENOMEM;
        goto out;
    }
    if (arena_init(ops, b) != 0) {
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
            LOGF("ps5wl rammap: attach call %u/%u failed rc=%d (%llu bytes): undone, the resource is refused\n", c + 1, ncalls, e, bytes);
            while (c-- > 0) {
                if (rm_unmap(ops, res->call[c].va) == 0) {
                    arena_release(b, res->call[c].va, res->call[c].bytes);
                } else {
                    b->bytes += res->call[c].bytes;
                    b->maps++;
                    rm_retain(ops, b, res->call[c].va, res->call[c].bytes, 0);     /* may still alias guest pages: tracked and charged (arena granules stay busy), not forgotten */
                }
            }
            free(res->call);
            memset(res, 0, sizeof(*res));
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
    LOGF("ps5wl rammap: attach %u runs -> %u segments %llu bytes in %u calls (live now %llu bytes %u maps %u pt pages)\n", nruns, nseg, total, ncalls, b->bytes, b->maps, b->pt_pages);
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
    if (b->nstuck != 0)
        (void)ps5wl_rammap_reap(ops, b);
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
