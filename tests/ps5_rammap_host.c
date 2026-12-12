/* ps5/app/ps5wl_rammap.c against a fake LKL_CTL_RAMMAP: a (sparse) memfd is the guest RAM, MAP = mmap(MAP_FIXED_NOREPLACE) of its pages at the caller's VA (segments back to back), UNMAP =
 * munmap.  Covers the one-16-KiB-segment self-test (nothing stays mapped, every failing ctl call, a lying alias), per-resource attach/detach (coalescing, per-run addresses, budget
 * accounting, all-or-nothing), a 64 MiB fully fragmented resource, and every refusal BEFORE the first ctl call (bad runs, malformed counts, bytes and live-map budgets). */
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
static int g_fd = -1, g_fail_cmd_n, g_calls, g_alias_lie, g_live, g_fail_unmap;      /* g_fail_unmap: the next N UNMAP calls fail with -EIO and unmap nothing */
static unsigned long long g_max_map_bytes;
static unsigned long long g_maps[256][2];

static int fake_ctl(unsigned op, void *arg)
{
    struct lkl_ctl_rammap_args *a = arg;
    int i;

    g_calls++;
    if (op != LKL_CTL_RAMMAP || a->size != sizeof(*a))
        return -EINVAL;
    if (g_fail_cmd_n != 0 && g_calls == g_fail_cmd_n)
        return -ENOMEM;
    if (a->cmd == LKL_RAMMAP_MAP) {
        unsigned long long cur = a->va;
        unsigned k;

        if (a->count == 0 || a->count > LKL_RAMMAP_MAX_SEGS || (a->va & 0x3fff))
            return -EINVAL;
        for (k = 0; k < a->count; k++) {
            if ((a->seg[k].frame_off & 0x3fff) || (a->seg[k].len & 0x3fff) || a->seg[k].len == 0 || a->seg[k].frame_off + a->seg[k].len > RAM)
                return -EINVAL;
            cur += a->seg[k].len;
        }
        for (i = 0; i < 256 && g_maps[i][1]; i++)
            ;
        if (i == 256)
            return -ENOMEM;
        cur = a->va;
        for (k = 0; k < a->count; k++) {
            void *p = mmap((void *)(unsigned long)cur, a->seg[k].len, PROT_READ | ((a->flags & LKL_RAMMAP_F_WRITE) ? PROT_WRITE : 0), MAP_SHARED | MAP_FIXED_NOREPLACE, g_fd, (off_t)a->seg[k].frame_off);
            if (p == MAP_FAILED || (unsigned long long)(unsigned long)p != cur) {
                if (cur > a->va)
                    munmap((void *)(unsigned long)a->va, cur - a->va);
                return -EEXIST;
            }
            cur += a->seg[k].len;
        }
        g_maps[i][0] = a->va;
        g_maps[i][1] = cur - a->va;
        if (g_maps[i][1] > g_max_map_bytes)
            g_max_map_bytes = g_maps[i][1];
        g_live++;
        if (g_alias_lie && g_calls == 4)          /* the second view is a private zero page, not the guest frame: the alias check must notice */
            mmap((void *)(unsigned long)a->va, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    } else if (a->cmd == LKL_RAMMAP_UNMAP) {
        if (g_fail_unmap > 0) {
            g_fail_unmap--;
            return -EIO;
        }
        for (i = 0; i < 256; i++)
            if (g_maps[i][1] && g_maps[i][0] == a->va) {
                munmap((void *)(unsigned long)g_maps[i][0], g_maps[i][1]);
                g_maps[i][1] = 0;
                g_live--;
                return 0;
            }
        return -ENOENT;
    }
    a->nmaps = (unsigned)g_live;
    return 0;
}

static char logbuf[8192];
static void fake_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(logbuf);

    va_start(ap, fmt);
    vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
    va_end(ap);
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "CHECK failed line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static void reset(void)
{
    int i;

    for (i = 0; i < 256; i++)
        if (g_maps[i][1]) {
            munmap((void *)(unsigned long)g_maps[i][0], g_maps[i][1]);
            g_maps[i][1] = 0;
        }
    g_live = g_calls = g_fail_cmd_n = g_alias_lie = g_fail_unmap = 0;
    g_max_map_bytes = 0;
    logbuf[0] = 0;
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
    struct ps5wl_rammap_ops ops = { fake_ctl, NULL, fake_log };
    struct ps5wl_rammap_selftest t;
    struct ps5wl_rammap_budget b = {0};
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
    /* self-test: ONE 16 KiB segment, nothing stays mapped, no call maps more than one segment of 16 KiB */
    reset();
    CHECK(ps5wl_rammap_selftest(&ops, RAM, &t) == 0 && t.ok == 1 && t.step == 0 && g_live == 0);
    CHECK(strstr(logbuf, "step 2 map 16K ro") && strstr(logbuf, "step 7 two views") && strstr(logbuf, "step 8 unmap both") && strstr(logbuf, "self-test PASSED") && !strstr(logbuf, "step 9"));
    CHECK(g_max_map_bytes == 0x4000);
    for (n = 1; n <= 6; n++) {                                    /* every ctl call of the self-test (6) failing in turn */
        reset();
        g_fail_cmd_n = n;
        {
            int rc = ps5wl_rammap_selftest(&ops, RAM, &t);

            CHECK(rc != 0 && t.ok == 0 && t.step != 0 && t.err == rc && g_live == 0);
            CHECK(strstr(logbuf, "FAIL step=") && strstr(logbuf, "FAIL CLOSED"));
        }
    }
    reset();
    g_alias_lie = 1;                                              /* a ctl whose alias view is not the same memory */
    CHECK(ps5wl_rammap_selftest(&ops, RAM, &t) == -EIO && t.ok == 0 && t.step == 7 && g_live == 0);
    reset();
    CHECK(ps5wl_rammap_selftest(&ops, 0, &t) == -EINVAL && ps5wl_rammap_selftest(&ops, 0x4001, &t) == -EINVAL && g_calls == 0);

    /* attach: three runs, the first two in one 16 KiB group (one segment), the third in another: 2 segments in ONE call, addresses are those of the first byte of each run */
    reset();
    memset(&res, 0, sizeof(res));
    fillat(0x10000, 0x8000, 1);
    fillat(0x40000, 0x4000, 2);
    runs[0].off = 0x10800; runs[0].len = 0x800;
    runs[1].off = 0x11000; runs[1].len = 0x1000;
    runs[2].off = 0x40000; runs[2].len = 0x4000;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 3, &res, iov) == 0 && res.live && res.ncalls == 1 && res.bytes == 0x8000 && b.bytes == 0x8000 && b.maps == 1 && g_live == 1);
    CHECK(same_as_file(iov[0], 0x10800, 0x800) && same_as_file(iov[1], 0x11000, 0x1000) && same_as_file(iov[2], 0x40000, 0x4000));
    CHECK((unsigned char *)iov[1] == (unsigned char *)iov[0] + 0x800 && ((unsigned long long)(unsigned long)iov[0] & 0x3fff) == 0x800);
    ((unsigned char *)iov[2])[0] ^= 0xff;                         /* a write through the window is the guest page */
    {
        unsigned char c = 0;
        CHECK(pread(g_fd, &c, 1, 0x40000) == 1 && c == (unsigned char)(2 ^ 0xff));
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 3, &res, iov) == -EBUSY);       /* a live descriptor is never overwritten */
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && !res.live && b.bytes == 0 && b.maps == 0 && g_live == 0);
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.bytes == 0);               /* idempotent */

    /* more than 64 segments = more than one call; calls are back to back inside themselves only */
    reset();
    for (i = 0; i < NSEG; i++) {
        runs[i].off = 0x100000ull + i * 0x10000ull;               /* 12 separate groups */
        runs[i].len = 0x4000;
        fillat(runs[i].off, 16, (unsigned char)i);
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && res.ncalls == 2 && res.bytes == NSEG * 0x4000ull && b.maps == 2 && g_live == 2);
    for (i = 0; i < NSEG; i++)
        CHECK(same_as_file(iov[i], runs[i].off, 16));
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.maps == 0 && b.bytes == 0 && g_live == 0);
    /* the second call fails: the first is undone, the budget is untouched */
    reset();
    g_fail_cmd_n = 2;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -ENOMEM && !res.live && b.bytes == 0 && b.maps == 0 && g_live == 0);
    CHECK(strstr(logbuf, "failed rc=") != NULL);

    /* refusals before the first ctl call */
    reset();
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
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 2, &res, iov) == 0); /* two legitimate sub-page iovs */
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0);
    g_calls = 0;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, PS5WL_RAMMAP_MAX_RUNS + 1u, &res, iov) == -EINVAL); /* reject count before reading descriptors */
    runs[0].off = 0; runs[0].len = PS5WL_RAMMAP_MAX_BYTES + 0x4000;                    /* over the byte budget on its own */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM);
    b.bytes = PS5WL_RAMMAP_MAX_BYTES - 0x4000;                                         /* 16 KiB left, two groups wanted */
    runs[0].off = 0; runs[0].len = 0x8000;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM);
    b.bytes = 0; b.maps = PS5WL_RAMMAP_MAX_LIVE_MAPS;                                   /* no map slot left */
    runs[0].off = 0; runs[0].len = 0x4000;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == -ENOMEM);
    CHECK(g_calls == 0 && g_live == 0 && !res.live);
    b.maps = PS5WL_RAMMAP_MAX_LIVE_MAPS - 1;                                            /* exactly one slot: a 1-call resource fits, a 2-call one does not */
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &res, iov) == 0 && b.maps == PS5WL_RAMMAP_MAX_LIVE_MAPS);
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && b.maps == PS5WL_RAMMAP_MAX_LIVE_MAPS - 1 && g_live == 0);
    b.maps = PS5WL_RAMMAP_MAX_LIVE_MAPS - 1;
    for (i = 0; i < NSEG; i++) {
        runs[i].off = 0x100000ull + i * 0x10000ull;
        runs[i].len = 0x4000;
    }
    {
        int c0 = g_calls;

        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -ENOMEM && g_calls == c0);
    }
    /* ---- the packed arena: 200 tiny resources scattered over guest RAM take consecutive VA, a few page-table windows, not 200 ---- */
    {
        static struct ps5wl_rammap_res rs[200];
        unsigned long long lo = ~0ull, hi = 0;

        memset(&b, 0, sizeof(b));
        reset();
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
        CHECK(b.maps == 200 && b.bytes == 200 * 0x4000ull && g_live == 200 && hi - lo == 199 * 0x4000ull && b.pt_pages == 2);     /* back to back: 3.2 MiB = 2 windows */
        for (i = 0; i < 200; i += 2)                                                    /* free every other one: holes are reused first */
            CHECK(ps5wl_rammap_detach(&ops, &b, &rs[i]) == 0);
        runs[0].off = 0x100000ull; runs[0].len = 0x1000;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == lo && b.pt_pages == 2);
        for (i = 0; i < 200; i++)
            CHECK(ps5wl_rammap_detach(&ops, &b, &rs[i]) == 0);
        CHECK(b.maps == 0 && b.bytes == 0 && b.pt_pages == 0 && g_live == 0);
        /* something else lives in the first free granule: the call fails -EEXIST, the granules are blocked, the next range is used */
        {
            void *p = mmap((void *)(unsigned long)b.arena, 0x4000, PROT_READ, MAP_PRIVATE | MAP_ANON | MAP_FIXED_NOREPLACE, -1, 0);

            CHECK(p != MAP_FAILED);
            logbuf[0] = 0;
            CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == 0 && (unsigned long long)(unsigned long)iov[0] == b.arena + 0x4000ull);
            CHECK(strstr(logbuf, "occupied: blocked") != NULL);
            CHECK(ps5wl_rammap_detach(&ops, &b, &rs[0]) == 0);
            munmap(p, 0x4000);
        }
        /* the page-table cap: a resource that would touch more than PS5WL_RAMMAP_MAX_PT_PAGES windows is refused, nothing stays mapped */
        memset(&b, 0, sizeof(b));
        reset();
        b.arena = ps5wl_rammap_pick_va_mmap(PS5WL_RAMMAP_ARENA_BYTES);
        for (i = 0; i < PS5WL_RAMMAP_MAX_PT_PAGES; i++)                                 /* mark every window up to the cap as touched by fake live mappings */
            b.win[i] = 1;
        b.pt_pages = PS5WL_RAMMAP_MAX_PT_PAGES;
        for (i = 0; i < PS5WL_RAMMAP_MAX_PT_PAGES * 128u; i++)
            b.busy[i >> 3] |= (unsigned char)(1u << (i & 7u));
        runs[0].off = 0x100000ull; runs[0].len = 0x1000;
        CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, 1, &rs[0], iov) == -ENOMEM && g_live == 0 && !rs[0].live);
    }

    /* 64 MiB of distinct 4 KiB guest pages: each lies in a different 16 KiB
     * group, so 16384 segments require 256 ABI calls, not an 8192 cap. */
    {
        const unsigned pages = (64u * 1024u * 1024u) / 4096u;
        struct ps5wl_run *frag = calloc(pages, sizeof(*frag));
        void **addr = calloc(pages, sizeof(*addr));
        CHECK(frag != NULL && addr != NULL);
        if (frag && addr) {
            reset();
            memset(&b, 0, sizeof(b));
            for (i = 0; i < pages; i++) {
                frag[i].off = 0x100000ull + (unsigned long long)i * 0x8000ull;
                frag[i].len = 4096;
            }
            fillat(frag[0].off, 16, 23);
            fillat(frag[pages - 1].off, 16, 47);
            CHECK(ps5wl_rammap_attach(&ops, &b, RAM, frag, pages, &res, addr) == 0 &&
                  res.live && res.ncalls == 256 && res.bytes == 256ull * 1024u * 1024u &&
                  b.maps == 256 && g_live == 256);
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
    memset(&b, 0, sizeof(b));
    reset();
    for (i = 0; i < NSEG; i++) {
        runs[i].off = 0x100000ull + i * 0x10000ull;
        runs[i].len = 0x4000;
        fillat(runs[i].off, 16, (unsigned char)(i + 1));
    }
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && res.ncalls == 2);
    g_fail_unmap = 100;                                                               /* detach: every unmap fails */
    CHECK(ps5wl_rammap_detach(&ops, &b, &res) == -EIO);
    CHECK(res.live && res.ncalls == 2 && res.bytes == NSEG * 0x4000ull && b.maps == 2 && b.bytes == NSEG * 0x4000ull && g_live == 2);     /* windows kept, charged */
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
    reset();
    g_fail_cmd_n = 2;
    g_fail_unmap = 100;
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == -ENOMEM && res.live);
    CHECK(res.ncalls == 1 && b.maps == 1 && b.bytes == res.bytes && res.bytes == 64 * 0x4000ull && g_live == 1);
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
    /* after a confirmed HALT the library forgets without any ctl call */
    reset();
    memset(&b, 0, sizeof(b));
    CHECK(ps5wl_rammap_attach(&ops, &b, RAM, runs, NSEG, &res, iov) == 0 && b.maps == 2);
    {
        int c0 = g_calls;

        ps5wl_rammap_forget_after_halt(&res);
        ps5wl_rammap_budget_reset_after_halt(&b);
        CHECK(g_calls == c0 && !res.live && b.maps == 0 && b.bytes == 0);
        CHECK(ps5wl_rammap_detach(&ops, &b, &res) == 0 && g_calls == c0);              /* nothing left to unmap */
    }
    reset();                                                                            /* (the fake "HALT" is the test's reset: it unmaps what the core would) */
    /* the self-test: an unmap that keeps failing is reported as leaked, the result is not ok */
    reset();
    g_fail_unmap = 1000;
    {
        struct ps5wl_rammap_selftest t;

        CHECK(ps5wl_rammap_selftest(&ops, RAM, &t) != 0 && !t.ok && t.step == 4 && t.leaked_maps == 1);
    }
    g_fail_unmap = 0;
    printf("{\"test\":\"ps5_rammap_host\",\"failures\":%d}\n", failures);
    return failures != 0;
}
