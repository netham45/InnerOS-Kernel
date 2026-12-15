/* ps5/app/ps5wl_rammap.c against a fake LKL_CTL_RAMMAP: a (sparse) memfd is the guest RAM, WINDOW_OPEN opens a 1 GiB window of the library's reserved arena, MAP = mmap(MAP_FIXED) of its 4 KiB pages at the
 * caller's VA inside an open window (segments back to back, nothing mapped there yet), UNMAP = the reservation put back.  Covers the two-scattered-pages self-test (nothing stays mapped, every failing ctl call, a
 * lying alias), per-resource attach/detach (4 KiB coalescing, per-run addresses, REAL-byte accounting, all-or-nothing), windows opened once and reused, a refused window skipped, a call never straddling two windows,
 * a 64 MiB fully fragmented resource, and every refusal BEFORE the first ctl call (bad runs, malformed counts, bytes and live-map budgets). */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../ps5/app/ps5wl_rammap.h"

#define RAM (2ull << 30)
#define NSEG 70u          /* > PS5WL_RAMMAP_CALL_SEGS (64): two RAMMAP calls */
#define NMAPS 512
static int g_fd = -1, g_fail_cmd_n, g_calls, g_alias_lie, g_live, g_fail_unmap;      /* g_fail_unmap: the next N UNMAP calls fail with -EIO and unmap nothing */
static int g_open_calls, g_eexist_open_n, g_enoent_open;                              /* OPEN calls seen; the Nth OPEN is refused with -EEXIST; every OPEN is refused with -ENOENT while set */
static unsigned long long g_max_map_bytes, g_anchor_va, g_wins[8];
static unsigned g_rel_mask;                                                            /* windows whose range the library gave back (bit = window index) */
static int g_rel_calls;
static unsigned g_nwins;
static unsigned long long g_maps[NMAPS][2];
static unsigned long long g_last_seg[2][2];

static int fake_anchor(unsigned long long va, unsigned long long bytes)
{
    g_anchor_va = va;
    return ps5wl_rammap_anchor_mmap(va, bytes);
}

/* the library gives up one window's GiB of its reservation just before that window's first OPEN (the core then owns the range's vm entry) */
static int fake_release(unsigned long long va, unsigned long long bytes)
{
    if (g_anchor_va == 0 || va < g_anchor_va - 2 * LKL_RAMMAP_WINDOW_BYTES || va >= g_anchor_va || bytes != LKL_RAMMAP_WINDOW_BYTES)
        return -EINVAL;
    g_rel_calls++;
    g_rel_mask |= 1u << ((va - (g_anchor_va - 2 * LKL_RAMMAP_WINDOW_BYTES)) / LKL_RAMMAP_WINDOW_BYTES);
    return ps5wl_rammap_release_munmap(va, bytes);
}

static void put_back(unsigned long long va, unsigned long long bytes)
{
    mmap((void *)(unsigned long)va, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
}

/* the window of this process that holds [va, va + bytes), or -1 */
static int win_of(unsigned long long va, unsigned long long bytes)
{
    unsigned w;

    for (w = 0; w < g_nwins; w++)
        if (va >= g_wins[w] && va - g_wins[w] < LKL_RAMMAP_WINDOW_BYTES && bytes <= LKL_RAMMAP_WINDOW_BYTES - (va - g_wins[w]))
            return (int)w;
    return -1;
}

static int fake_ctl(unsigned op, void *arg)
{
    struct lkl_ctl_rammap_args *a = arg;
    int i;

    g_calls++;
    if (op != LKL_CTL_RAMMAP || a->size != sizeof(*a))
        return -EINVAL;
    if (g_fail_cmd_n != 0 && g_calls == g_fail_cmd_n)
        return -ENOMEM;
    if (a->cmd == LKL_RAMMAP_WINDOW_OPEN) {
        g_open_calls++;
        if ((a->va & (LKL_RAMMAP_WINDOW_BYTES - 1)) != 0)
            return -EINVAL;
        if (g_enoent_open || g_anchor_va == 0)                  /* the core refuses a window whose PDP page has no live neighbour */
            return -ENOENT;
        if (g_eexist_open_n == g_open_calls)
            return -EEXIST;                                     /* its PDPE is not empty */
        if (g_anchor_va != 0 && !(g_rel_mask & (1u << ((a->va - (g_anchor_va - 2 * LKL_RAMMAP_WINDOW_BYTES)) / LKL_RAMMAP_WINDOW_BYTES))))
            return -EEXIST;                                     /* the caller still holds the range: the core's vm_map_insert finds no space (a window that was released, then parked across a HALT, opens again) */
        if (win_of(a->va, 1) >= 0)
            return -EEXIST;
        if (g_nwins == 8)
            return -ENOMEM;
        g_wins[g_nwins++] = a->va;
    } else if (a->cmd == LKL_RAMMAP_MAP) {
        unsigned long long cur = a->va, total = 0;
        unsigned k;

        if (a->count == 0 || a->count > LKL_RAMMAP_MAX_SEGS || (a->va & 0xfff))
            return -EINVAL;
        for (k = 0; k < a->count; k++) {
            if ((a->seg[k].frame_off & 0xfff) || (a->seg[k].len & 0xfff) || a->seg[k].len == 0 || a->seg[k].frame_off + a->seg[k].len > RAM)
                return -EINVAL;
            total += a->seg[k].len;
        }
        if (win_of(a->va, total) < 0)
            return -ENOENT;                                     /* no open window holds the range */
        for (i = 0; i < NMAPS; i++)
            if (g_maps[i][1] && a->va < g_maps[i][0] + g_maps[i][1] && g_maps[i][0] < a->va + total)
                return -EEXIST;
        for (i = 0; i < NMAPS && g_maps[i][1]; i++)
            ;
        if (i == NMAPS)
            return -ENOMEM;
        for (k = 0; k < a->count; k++) {
            void *p = mmap((void *)(unsigned long)cur, a->seg[k].len, PROT_READ | ((a->flags & LKL_RAMMAP_F_WRITE) ? PROT_WRITE : 0), MAP_SHARED | MAP_FIXED, g_fd, (off_t)a->seg[k].frame_off);

            if (p == MAP_FAILED || (unsigned long long)(unsigned long)p != cur) {
                if (cur > a->va)
                    put_back(a->va, cur - a->va);
                return -EEXIST;
            }
            cur += a->seg[k].len;
        }
        g_maps[i][0] = a->va;
        g_maps[i][1] = cur - a->va;
        if (g_maps[i][1] > g_max_map_bytes)
            g_max_map_bytes = g_maps[i][1];
        g_last_seg[0][0] = a->seg[0].frame_off;
        g_last_seg[0][1] = a->seg[0].len;
        g_last_seg[1][0] = a->count > 1 ? a->seg[1].frame_off : 0;
        g_last_seg[1][1] = a->count > 1 ? a->seg[1].len : 0;
        g_live++;
        if (g_alias_lie && g_calls == 5)          /* the second view is a private zero page, not the guest frame: the alias check must notice */
            mmap((void *)(unsigned long)a->va, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    } else if (a->cmd == LKL_RAMMAP_UNMAP) {
        if (g_fail_unmap > 0) {
            g_fail_unmap--;
            return -EIO;
        }
        for (i = 0; i < NMAPS; i++)
            if (g_maps[i][1] && g_maps[i][0] == a->va) {
                put_back(g_maps[i][0], g_maps[i][1]);
                g_maps[i][1] = 0;
                g_live--;
                return 0;
            }
        return -ENOENT;
    }
    a->nmaps = (unsigned)g_live;
    return 0;
}

static char logbuf[16384];
static void fake_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(logbuf);

    if (n > sizeof(logbuf) - 512)
        return;
    va_start(ap, fmt);
    vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
    va_end(ap);
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "CHECK failed line %d: %s\n", __LINE__, #c); failures++; } } while (0)

/* What HALT does in the core: every mapping revoked, every window closed.  The library's reservation and anchor stay (they are the process's). */
static void halt(void)
{
    int i;

    for (i = 0; i < NMAPS; i++)
        if (g_maps[i][1]) {
            put_back(g_maps[i][0], g_maps[i][1]);
            g_maps[i][1] = 0;
        }
    g_live = 0;
    g_nwins = 0;
}

static void reset(void)
{
    halt();
    g_calls = g_fail_cmd_n = g_alias_lie = g_fail_unmap = 0;
    g_open_calls = g_eexist_open_n = g_enoent_open = 0;
    g_max_map_bytes = 0;
    logbuf[0] = 0;
}

/* a budget that has never reserved anything (the previous arena's address range is given back: it is only a test process) */
static void fresh(struct ps5wl_rammap_budget *b)
{
    if (b->arena != 0)
        munmap((void *)(unsigned long)b->arena, PS5WL_RAMMAP_RESERVE_BYTES);
    memset(b, 0, sizeof(*b));
    g_anchor_va = 0;
    g_rel_mask = 0;
    g_rel_calls = 0;
}

static void fillat(unsigned long long off, unsigned len, unsigned char seed)
{
    unsigned char buf[0x8000];
    unsigned i;

    for (i = 0; i < len; i++)
        buf[i] = (unsigned char)(seed + i * 7u + (unsigned)off);
    if (pwrite(g_fd, buf, len, (off_t)off) != (ssize_t)len)
        exit(2);
}

static int same_as_file(const void *p, unsigned long long off, unsigned len)
{
    unsigned char buf[0x8000];

    return pread(g_fd, buf, len, (off_t)off) == (ssize_t)len && memcmp(buf, p, len) == 0;
}

int main(void)
{
    struct ps5wl_rammap_ops ops = { .ctl = fake_ctl, .anchor = fake_anchor, .release = fake_release, .log = fake_log };
    struct ps5wl_rammap_selftest t;
    static struct ps5wl_rammap_budget b;
    struct ps5wl_rammap_res res;
    struct ps5wl_run runs[NSEG + 8];
    void *iov[NSEG + 8];
    unsigned i;
    int n;

    g_fd = memfd_create("guestram", 0);
    if (g_fd < 0 || ftruncate(g_fd, RAM) != 0) {
        perror("memfd");
        return 2;
    }
    {
        static unsigned char fill[0x4000];

        memset(fill, 0x5a, sizeof(fill));             /* nonzero guest words in the first 16 KiB: an alias that is a fresh zero page differs */
        if (pwrite(g_fd, fill, sizeof(fill), 0) != (ssize_t)sizeof(fill))
            return 2;
    }
    /* self-test: ONE call of two scattered 4 KiB pages, nothing stays mapped, no call maps more than two pages */
    reset();
    fresh(&b);
    CHECK(ps5wl_rammap_selftest(&ops, &b, RAM, &t) == 0 && t.ok == 1 && t.step == 0 && g_live == 0);
    CHECK(strstr(logbuf, "open window 0") && strstr(logbuf, "step 3 map 2 scattered 4K pages ro") && strstr(logbuf, "step 8 two views") && strstr(logbuf, "step 9 unmap both") && strstr(logbuf, "self-test PASSED"));
    CHECK(g_max_map_bytes == 0x2000 && g_last_seg[0][0] == 0 && g_last_seg[0][1] == 0x1000 && g_nwins == 1 && b.win_open == 1u && b.anchored == 1 && g_anchor_va == b.arena + PS5WL_RAMMAP_ARENA_BYTES);
    CHECK(b.bytes == 0 && b.maps == 0 && b.busy[0] == 0);          /* the test's pages are given back, nothing was charged */
    CHECK((b.arena & (LKL_RAMMAP_WINDOW_BYTES - 1)) == 0);
    for (n = 1; n <= 7; n++) {                                    /* every ctl call of the self-test (7: open, 2 maps, 3 unmaps, alias map) failing in turn */
        reset();
        fresh(&b);
        g_fail_cmd_n = n;
        {
            int rc = ps5wl_rammap_selftest(&ops, &b, RAM, &t);

            CHECK(rc != 0 && t.ok == 0 && t.step != 0 && t.err == rc && g_live == 0 && b.busy[0] == 0);
            CHECK(strstr(logbuf, "FAIL step=") && strstr(logbuf, "FAIL CLOSED"));
        }
    }
    reset();
    fresh(&b);
    g_alias_lie = 1;                                              /* a ctl whose alias view is not the same memory */
    CHECK(ps5wl_rammap_selftest(&ops, &b, RAM, &t) == -EIO && t.ok == 0 && t.step == 8 && g_live == 0);
    reset();
    fresh(&b);
    CHECK(ps5wl_rammap_selftest(&ops, &b, 0, &t) == -EINVAL && ps5wl_rammap_selftest(&ops, &b, 0x2001, &t) == -EINVAL && ps5wl_rammap_selftest(&ops, &b, 0x1000, &t) == -EINVAL && g_calls == 0 && b.arena == 0);
    /* no anchor possible (the reservation could not be touched): the window is never opened, the test fails closed */
    {
        struct ps5wl_rammap_ops noanchor = { .ctl = fake_ctl, .log = fake_log };

        reset();
        fresh(&b);
        g_enoent_open = 1;                                        /* what the core says to a window without an anchor */
        CHECK(ps5wl_rammap_selftest(&noanchor, &b, RAM, &t) == -ENOENT && t.step == 2 && g_nwins == 0 && b.win_open == 0 && b.win_bad == 0);
    }

    /* attach: three runs, the first two adjacent (one segment of two pages), the third elsewhere: 2 segments in ONE call, REAL bytes charged, addresses are those of the first byte of each run */
    reset();
    fresh(&b);
    memset(&res, 0, sizeof(res));
    fillat(0x10000, 0x8000, 1);
    fillat(0x40000, 0x4000, 2);
    runs[0].off = 0x10800; runs[0].len = 0x800;
    runs[1].off = 0x11000; runs[1].len = 0x1000;
    runs[2].off = 0x40000; runs[2].len = 0x4000;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 3, &res, iov) == 0 && res.live && res.ncalls == 1 && res.bytes == 0x6000 && b.bytes == 0x6000 && b.maps == 1 && g_live == 1);
    CHECK(g_open_calls == 1 && b.win_open == 1u);
    CHECK(same_as_file(iov[0], 0x10800, 0x800) && same_as_file(iov[1], 0x11000, 0x1000) && same_as_file(iov[2], 0x40000, 0x4000));
    CHECK((unsigned char *)iov[1] == (unsigned char *)iov[0] + 0x800 && ((unsigned long long)(unsigned long)iov[0] & 0xfff) == 0x800);
    ((unsigned char *)iov[2])[0] ^= 0xff;                         /* a write through the window is the guest page */
    {
        unsigned char c = 0;
        CHECK(pread(g_fd, &c, 1, 0x40000) == 1 && c == (unsigned char)(2 ^ 0xff));
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 3, &res, iov) == -EBUSY);       /* a live descriptor is never overwritten */
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && !res.live && b.bytes == 0 && b.maps == 0 && g_live == 0);
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.bytes == 0);               /* idempotent */
    CHECK(b.win_open == 1u && g_nwins == 1);                                       /* the window stays open for reuse */

    /* scattered single pages, none aligned to a 16 KiB group and none adjacent: each costs exactly 4 KiB, three segments, one call */
    {
        const unsigned long long pg[3] = { 5, 9, 3 };

        for (i = 0; i < 3; i++) {
            runs[i].off = pg[i] * 0x1000ull;
            runs[i].len = 0x1000;
            fillat(runs[i].off, 16, (unsigned char)(10 + i));
        }
        g_calls = 0;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 3, &res, iov) == 0 && res.ncalls == 1 && res.bytes == 0x3000 && b.bytes == 0x3000 && g_calls == 1 && g_open_calls == 1);
        for (i = 0; i < 3; i++)
            CHECK(same_as_file(iov[i], runs[i].off, 16) && (i == 0 || (unsigned char *)iov[i] == (unsigned char *)iov[i - 1] + 0x1000));
        CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.bytes == 0);
    }

    /* more than 64 segments = more than one call; calls are back to back inside themselves only */
    reset();
    fresh(&b);
    for (i = 0; i < NSEG; i++) {
        runs[i].off = 0x100000ull + i * 0x10000ull;               /* 70 separate pages */
        runs[i].len = 0x1000;
        fillat(runs[i].off, 16, (unsigned char)i);
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && res.ncalls == 2 && res.bytes == NSEG * 0x1000ull && b.maps == 2 && g_live == 2);
    for (i = 0; i < NSEG; i++)
        CHECK(same_as_file(iov[i], runs[i].off, 16));
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.maps == 0 && b.bytes == 0 && g_live == 0);
    /* the second call fails: the first is undone, the budget is untouched */
    g_calls = 0;
    g_fail_cmd_n = 2;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -ENOMEM && !res.live && b.bytes == 0 && b.maps == 0 && g_live == 0);
    CHECK(strstr(logbuf, "failed rc=") != NULL);

    /* refusals before the first ctl call */
    reset();
    fresh(&b);
    runs[0].off = 0; runs[0].len = 0;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -EINVAL);
    runs[0].off = RAM; runs[0].len = 1;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -EINVAL);
    runs[0].off = ~0ull - 4; runs[0].len = 16;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -EINVAL);
    runs[0].off = 8; runs[0].len = ~0ull;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -EINVAL);
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 0, &res, iov) == -EINVAL && ps5wl_rammap_attach(&ops, &b, RAM, NULL, 1, &res, iov) == -EINVAL);
    for (i = 0; i < NSEG; i++) {
        runs[i].off = (i + 1ull) * 0x10000ull;
        runs[i].len = 1;
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -E2BIG); /* malformed count for 70 bytes */
    runs[0].off = 0x200000; runs[0].len = 512;
    runs[1].off = 0x300200; runs[1].len = 512;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 2, &res, iov) == 0 && res.bytes == 0x2000); /* two legitimate sub-page iovs: a page each */
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0);
    g_calls = 0;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, PS5WL_RAMMAP_MAX_RUNS + 1u, &res, iov) == -EINVAL && g_calls == 0); /* reject count before reading descriptors */
    runs[0].off = 0; runs[0].len = PS5WL_RAMMAP_MAX_BYTES + 0x1000;                    /* over the byte budget on its own */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM);
    b.bytes = PS5WL_RAMMAP_MAX_BYTES - 0x1000;                                         /* 4 KiB left, two pages wanted */
    runs[0].off = 0; runs[0].len = 0x2000;
    g_calls = 0;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM && g_calls == 0);
    runs[0].off = 0x800; runs[0].len = 0x1000;                                         /* 4 KiB wanted but it straddles two pages: 8 KiB of REAL bytes */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM && g_calls == 0);
    runs[0].off = 0x1000; runs[0].len = 0x1000;                                        /* exactly the 4 KiB that are left: the budget is real bytes */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == 0 && b.bytes == PS5WL_RAMMAP_MAX_BYTES);
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.bytes == PS5WL_RAMMAP_MAX_BYTES - 0x1000 && g_live == 0);
    b.bytes = 0; b.maps = PS5WL_RAMMAP_MAX_LIVE_MAPS;                                   /* no map slot left */
    runs[0].off = 0; runs[0].len = 0x1000;
    g_calls = 0;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM);
    CHECK(g_calls == 0 && g_live == 0 && !res.live);
    b.maps = PS5WL_RAMMAP_MAX_LIVE_MAPS - 1;                                            /* exactly one slot: a 1-call resource fits, a 2-call one does not */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == 0 && b.maps == PS5WL_RAMMAP_MAX_LIVE_MAPS);
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.maps == PS5WL_RAMMAP_MAX_LIVE_MAPS - 1 && g_live == 0);
    b.maps = PS5WL_RAMMAP_MAX_LIVE_MAPS - 1;
    for (i = 0; i < NSEG; i++) {
        runs[i].off = 0x100000ull + i * 0x10000ull;
        runs[i].len = 0x1000;
    }
    {
        int c0 = g_calls;

        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -ENOMEM && g_calls == c0);
    }
    /* ---- the packed arena: 200 one-page resources scattered over guest RAM take consecutive VA and 4 KiB each ---- */
    {
        static struct ps5wl_rammap_res rs[200];
        unsigned long long lo = ~0ull, hi = 0;

        reset();
        fresh(&b);
        for (i = 0; i < 200; i++) {
            runs[0].off = 0x100000ull + (unsigned long long)i * 0x90000ull;            /* far apart in guest RAM */
            runs[0].len = 0x1000;
            fillat(runs[0].off, 16, (unsigned char)i);
            CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[i], iov) == 0 && same_as_file(iov[0], runs[0].off, 16));
            if ((unsigned long long)(unsigned long)iov[0] < lo)
                lo = (unsigned long long)(unsigned long)iov[0];
            if ((unsigned long long)(unsigned long)iov[0] > hi)
                hi = (unsigned long long)(unsigned long)iov[0];
        }
        CHECK(b.maps == 200 && b.bytes == 200 * 0x1000ull && g_live == 200 && hi - lo == 199 * 0x1000ull && g_open_calls == 1 && lo == b.arena);     /* back to back: 800 KiB of real bytes, one window opened once */
        for (i = 0; i < 200; i += 2)                                                    /* free every other one: holes are reused first */
            CHECK(ps5wl_rammap_detach(&ops, &b, &rs[i]) == 0);
        runs[0].off = 0x100000ull; runs[0].len = 0x1000;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == lo);
        for (i = 0; i < 200; i++)
            CHECK(ps5wl_rammap_detach(&ops, &b, &rs[i]) == 0);
        CHECK(b.maps == 0 && b.bytes == 0 && g_live == 0 && b.win_open == 1u && g_open_calls == 1);
        /* the core refuses window 0 (something of Sony's lives in that GiB): it is never used, the next window takes the call */
        reset();
        fresh(&b);
        g_eexist_open_n = 1;
        runs[0].off = 0x100000ull; runs[0].len = 0x1000;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == b.arena + PS5WL_RAMMAP_WINDOW_BYTES);
        CHECK(b.win_bad == 1u && b.win_open == 2u && g_open_calls == 2 && strstr(logbuf, "open window 0") != NULL);
        CHECK(ps5wl_rammap_detach(&ops, &b, &rs[0]) == 0);
        runs[0].off = 0x100000ull; runs[0].len = 0x1000;
        g_calls = 0;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == b.arena + PS5WL_RAMMAP_WINDOW_BYTES && g_calls == 1);   /* window 0 is not tried again */
        CHECK(ps5wl_rammap_detach(&ops, &b, &rs[0]) == 0);
        /* the core refuses any window (no anchor): the attach fails with the core's error and nothing is mapped; the window is tried again later */
        reset();
        fresh(&b);
        g_enoent_open = 1;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == -ENOENT && !rs[0].live && g_live == 0 && b.win_bad == 0 && b.win_open == 0);
        g_enoent_open = 0;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && b.win_open == 1u);
        CHECK(ps5wl_rammap_detach(&ops, &b, &rs[0]) == 0);
        /* a call never straddles two windows: with one free page left at the end of window 0 a two-page call goes to window 1, a one-page call fills the hole */
        reset();
        fresh(&b);
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0);
        CHECK(ps5wl_rammap_detach(&ops, &b, &rs[0]) == 0);
        for (i = 0; i < PS5WL_RAMMAP_WINDOW_PAGES - 1; i++)
            b.busy[i >> 3] |= (unsigned char)(1u << (i & 7u));
        runs[0].off = 0x100000ull; runs[0].len = 0x2000;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == b.arena + PS5WL_RAMMAP_WINDOW_BYTES && b.win_open == 3u);
        runs[1].off = 0x200000ull; runs[1].len = 0x1000;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, &runs[1], 1, &rs[1], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == b.arena + PS5WL_RAMMAP_WINDOW_BYTES - 0x1000);
        CHECK(ps5wl_rammap_detach(&ops, &b, &rs[0]) == 0 && ps5wl_rammap_detach(&ops, &b, &rs[1]) == 0);
        /* both windows full: refused before anything is mapped */
        for (i = 0; i < PS5WL_RAMMAP_PAGES / 8u; i++)
            b.busy[i] = 0xff;
        b.arena_low = PS5WL_RAMMAP_PAGES;
        g_calls = 0;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == -ENOMEM && g_calls == 0 && !rs[0].live);
    }

    /* 64 MiB of distinct 4 KiB guest pages (no two adjacent): 16384 segments need 256 ABI calls and cost exactly 64 MiB of real bytes (16 KiB rounding charged 256 MiB) */
    {
        const unsigned pages = (64u * 1024u * 1024u) / 4096u;
        struct ps5wl_run *frag = calloc(pages, sizeof(*frag));
        void **addr = calloc(pages, sizeof(*addr));
        CHECK(frag != NULL && addr != NULL);
        if (frag && addr) {
            reset();
            fresh(&b);
            for (i = 0; i < pages; i++) {
                frag[i].off = 0x100000ull + (unsigned long long)i * 0x8000ull;
                frag[i].len = 4096;
            }
            fillat(frag[0].off, 16, 23);
            fillat(frag[pages - 1].off, 16, 47);
            CHECK(ps5wl_rammap_attach(&ops, &b, RAM, frag, pages, &res, addr) == 0 &&
                  res.live && res.ncalls == 256 && res.bytes == 64ull * 1024u * 1024u &&
                  b.maps == 256 && b.bytes == 64ull * 1024u * 1024u && g_live == 256);
            if (res.live) {
                CHECK(same_as_file(addr[0], frag[0].off, 16) &&
                      same_as_file(addr[pages - 1], frag[pages - 1].off, 16));
                CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 &&
                      b.maps == 0 && b.bytes == 0 && g_live == 0);
            }
        }
        free(addr);
        free(frag);
    }

    /* ---- fail closed: a failed UNMAP never forgets a mapping ---- */
    reset();
    fresh(&b);
    for (i = 0; i < NSEG; i++) {
        runs[i].off = 0x100000ull + i * 0x10000ull;
        runs[i].len = 0x1000;
        fillat(runs[i].off, 16, (unsigned char)(i + 1));
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && res.ncalls == 2);
    g_fail_unmap = 100;                                                               /* detach: every unmap fails */
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == -EIO);
    CHECK(res.live && res.ncalls == 2 && res.bytes == NSEG * 0x1000ull && b.maps == 2 && b.bytes == NSEG * 0x1000ull && g_live == 2);     /* windows kept, charged */
    CHECK(same_as_file(iov[0], runs[0].off, 16));                                     /* and still mapped */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -EBUSY);         /* the resource is not reusable until it is really detached */
    g_fail_unmap = 0;
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && !res.live && b.maps == 0 && b.bytes == 0 && g_live == 0);
    /* a partial failure: only the failing call stays */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && res.ncalls == 2);
    g_fail_unmap = 1;
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == -EIO && res.live && res.ncalls == 1 && b.maps == 1 && g_live == 1 && res.bytes == b.bytes);
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && !res.live && b.maps == 0 && b.bytes == 0 && g_live == 0);
    /* Partial ATTACH retains the exact failed rollback in its own token. */
    g_calls = 0;
    logbuf[0] = 0;
    g_fail_cmd_n = 2;
    g_fail_unmap = 100;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -ENOMEM && res.live);
    CHECK(res.ncalls == 1 && b.maps == 1 && b.bytes == res.bytes && res.bytes == 64 * 0x1000ull && g_live == 1);
    CHECK(strstr(logbuf, "retained by this resource") != NULL);
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -EBUSY);
    g_fail_cmd_n = 0; g_fail_unmap = 0;
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.maps == 0 && b.bytes == 0 && g_live == 0);
    /* Exceed the old global rollback table without losing or poisoning any
     * record. Retiring one token must not release a different resource. */
    {
        struct ps5wl_rammap_res retained[17] = {0};
        for (i = 0; i < 17; i++) {
            g_fail_cmd_n = g_calls + 2;
            g_fail_unmap = 1;
            CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &retained[i], iov) == -ENOMEM);
            CHECK(retained[i].live && retained[i].ncalls == 1 && b.maps == (unsigned)i + 1);
        }
        CHECK(g_live == 17);
        for (i = 17; i != 0;) {
            --i;
            CHECK(ps5wl_rammap_detach(&ops, &b, &retained[i]) == 0);
            CHECK(!retained[i].live && b.maps == i && g_live == (int)i);
        }
        CHECK(b.bytes == 0);
    }
    /* after a confirmed HALT the library forgets without any ctl call, keeps its reservation and anchor, and opens its windows again at the next attach */
    reset();
    ps5wl_rammap_budget_reset_after_halt(&b);                                           /* (the previous section's reset() closed the fake core's windows) */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && b.maps == 2);
    {
        int c0 = g_calls;
        const unsigned long long arena = b.arena;

        halt();                                                                         /* the core's HALT: windows closed, mappings gone */
        ps5wl_rammap_forget_after_halt(&res);
        ps5wl_rammap_budget_reset_after_halt(&b);
        CHECK(g_calls == c0 && !res.live && b.maps == 0 && b.bytes == 0 && b.win_open == 0 && b.arena == arena && b.anchored == 1);
        CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && g_calls == c0);              /* nothing left to unmap */
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && b.arena == arena && g_nwins == 1 && (unsigned long long)(unsigned long)iov[0] >= arena);
        CHECK(g_rel_calls == __builtin_popcount(b.win_released) && g_rel_calls >= 1);            /* each window's range was given to the core exactly once; the next boot reopened it without giving anything up */
        CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0);
    }
    /* the self-test: an unmap that keeps failing is reported as leaked, the result is not ok */
    reset();
    fresh(&b);
    g_fail_unmap = 1000;
    {
        struct ps5wl_rammap_selftest t2;

        CHECK(ps5wl_rammap_selftest(&ops, &b, RAM, &t2) != 0 && !t2.ok && t2.step == 5 && t2.leaked_maps == 1);
    }
    g_fail_unmap = 0;
    printf("{\"test\":\"ps5_rammap_host\",\"failures\":%d}\n", failures);
    return failures != 0;
}
