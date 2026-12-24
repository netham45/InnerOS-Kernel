/* ps5_app_donate_host.c - host test of the foreground app's donation library (ps5/app/ps5wl_donate.c) against a fake direct-memory allocator and a fake core.
 * Checks ordering (map before donate, unmap after), rollback on every failure point, that nothing leaks (allocations == releases, maps == unmaps), the core's table
 * protocol (one donation, no return while a guest holds it) and the argument limits. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lkl_core_abi.h"
#include "ps5wl_donate.h"

static long g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- the fake platform ---- */
#define MAXE 260
static struct { int64_t phys; size_t len; int live; int mapped; int donated; void *va; } fa[MAXE];
static int nfa;
static int64_t pool_left, pool_total, next_phys;
static unsigned runs_per_extent;
static size_t last_alloc_align;
static int gap_before_alloc;                     /* test: the allocator skips 1 GiB before this (1-based) allocation */
static int fail_alloc_at, fail_map_at, fail_unmap_at, n_alloc, n_map, n_unmap, n_release, bad_unmap, bad_release;
static unsigned char arena[MAXE * 16];
static int window_mode, window_reserved, fail_reserve_at, n_reserve;
static void *window_va;
static size_t window_len, retained_pt_pages;

static int f_alloc(size_t len, size_t align, int64_t *phys)
{
    if (++n_alloc == fail_alloc_at || (int64_t)len > pool_left || (align & (align - 1)) || len % 0x10000)
        return 0x80020023;
    last_alloc_align = align;
    if (gap_before_alloc != 0 && n_alloc == gap_before_alloc)
        next_phys += 1ll << 30;
    next_phys = (next_phys + (int64_t)align - 1) & ~((int64_t)align - 1);
    fa[nfa].phys = next_phys;
    fa[nfa].len = len;
    fa[nfa].live = 1;
    fa[nfa].mapped = 0;
    *phys = next_phys;
    next_phys += (int64_t)len;
    pool_left -= (int64_t)len;
    nfa++;
    return 0;
}
static int f_map(void **va, size_t len, int64_t phys, size_t align)
{
    int i;

    if (len >= (1ull << 30) && align != PS5WL_DMEM_ALIGN)
        return 0x80020016; /* GiB physical alignment must not force a GiB virtual reservation */
    if (++n_map == fail_map_at)
        return 0x80020016;
    for (i = 0; i < nfa; i++)
        if (fa[i].live && fa[i].phys == phys && fa[i].len == len) {
            fa[i].mapped = 1;
            fa[i].va = arena + (size_t)i * 16; /* distinct fresh VA for each mapping */
            if (window_mode) {
                retained_pt_pages += (len + (2 << 20) - 1) / (2 << 20);
                window_va = fa[i].va;
                window_len = len;
            }
            *va = fa[i].va;
            return 0;
        }
    return 0x80020016;
}
static int f_unmap(void *va, size_t len)
{
    int i;

    n_unmap++;
    if (n_unmap == fail_unmap_at)
        return 0x80020016;
    if (window_mode && window_reserved && va == window_va && len == window_len) {
        window_reserved = 0;
        window_va = NULL;
        return 0;
    }
    for (i = 0; i < nfa; i++)
        if (fa[i].mapped && fa[i].va == va && fa[i].len == len) {
            fa[i].mapped = 0;
            if (window_mode && window_va == va) window_va = NULL;
            return 0;
        }
    bad_unmap++;
    return 0x80020016;
}
static int f_reserve(void **va, size_t len, size_t align)
{
    (void)align;
    n_reserve++;
    if (n_reserve == fail_reserve_at)
        return 0x80020016;
    if (!window_mode || *va != window_va || len != window_len || window_reserved)
        return 0x80020016;
    for (int i = 0; i < nfa; i++)
        if (fa[i].mapped && fa[i].va == *va && fa[i].len == len) {
            fa[i].mapped = 0; /* fixed reservation replaces OUR view */
            window_reserved = 1;
            return 0;
        }
    return 0x80020016;
}

static int f_map_fixed(void **va, size_t len, int64_t phys, size_t align)
{
    (void)align;
    if (!window_mode || !window_reserved || *va != window_va || len != window_len)
        return 0x80020016;
    for (int i = 0; i < nfa; i++)
        if (fa[i].live && fa[i].phys == phys && fa[i].len == len) {
            fa[i].va = window_va;
            fa[i].mapped = 1;
            window_reserved = 0;
            return 0;
        }
    return 0x80020016;
}
static int f_release(int64_t phys, size_t len)
{
    int i;

    n_release++;
    for (i = 0; i < nfa; i++)
        if (fa[i].live && fa[i].phys == phys && fa[i].len == len) {
            fa[i].live = 0;
            pool_left += (int64_t)len;
            return 0;
        }
    bad_release++;
    return 0x80020016;
}

/* ---- the fake core (LKL_CTL_RAM) ---- */
static int core_donated, core_booted, core_refuse, core_refuse_at, core_calls;
static int core_donate_calls, core_return_calls, core_runs, core_views_at_donate;
static unsigned long long core_total;
static int f_ctl(unsigned op, void *args)
{
    struct lkl_ctl_ram_args *a = args;
    unsigned i;
    int e = 0;

    core_calls++;
    if (op != LKL_CTL_RAM || a->size != sizeof(*a))
        return -EINVAL;
    switch (a->cmd) {
    case LKL_RAM_DONATE:
        core_donate_calls++;
        if (core_refuse || core_donate_calls == core_refuse_at)
            { e = core_refuse ? core_refuse : -EFAULT; a->why = 3; a->why_va = a->ext[0].va; break; }
        if (core_booted) { e = -EBUSY; break; }
        if (a->count == 0 || a->count > 16) { e = -EINVAL; break; }
        if (core_runs + a->count * (int)runs_per_extent > 256) { e = -EFBIG; break; }
        for (i = 0; i < a->count; i++) {
            int k, found = -1;
            for (k = 0; k < nfa; k++)
                if (fa[k].mapped && (uint64_t)(uintptr_t)fa[k].va == a->ext[i].va &&
                    fa[k].len == a->ext[i].len &&
                    a->ext[i].sdk_valid == 1 && a->ext[i].sdk_offset == (uint64_t)fa[k].phys)
                    found = k;
            if (found < 0) { e = -EFAULT; break; }
            if (fa[found].donated) { e = -EEXIST; break; }
        }
        if (e == 0) {
            for (i = 0; i < a->count; i++)
                for (int k = 0; k < nfa; k++)
                    if (fa[k].mapped && (uint64_t)(uintptr_t)fa[k].va == a->ext[i].va &&
                        fa[k].len == a->ext[i].len) {
                        fa[k].donated = 1;
                        core_total += a->ext[i].len;
                        core_runs += (int)runs_per_extent;
                        break;
                    }
            core_donated = 1;
            core_views_at_donate = 0;
            for (i = 0; i < (unsigned)nfa; i++)
                core_views_at_donate += fa[i].mapped;
        }
        break;
    case LKL_RAM_RETURN:
        core_return_calls++;
        if (core_booted) e = -EBUSY;
        else {
            core_donated = core_runs = 0;
            core_total = 0;
            for (int k = 0; k < nfa; k++) fa[k].donated = 0;
        }
        break;
    default:
        break;
    }
    a->donated = core_donated ? core_total : 0;
    a->taken = core_booted ? core_total : 0;
    a->nruns = (unsigned)core_runs;
    return e;
}

static char last_log[256];
static void f_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
}
static const struct ps5wl_dmem_ops ops = { f_alloc, f_map, f_unmap, f_release, f_ctl, f_log, NULL, NULL };
static const struct ps5wl_dmem_ops window_ops =
    { f_alloc, f_map, f_unmap, f_release, f_ctl, f_log, f_reserve, f_map_fixed };

static void reset(int64_t pool)
{
    memset(fa, 0, sizeof(fa));
    last_log[0] = 0;
    nfa = 0;
    pool_total = pool_left = pool;
    next_phys = 0x100000000ll;
    fail_alloc_at = fail_map_at = fail_unmap_at = fail_reserve_at =
        n_alloc = n_map = n_unmap = n_reserve = n_release = bad_unmap = bad_release = 0;
    core_donated = core_booted = core_refuse = core_refuse_at = core_calls =
        core_donate_calls = core_return_calls = core_runs = 0;
    core_total = 0;
    window_mode = window_reserved = 0;
    window_va = NULL;
    last_alloc_align = 0;
    window_len = retained_pt_pages = 0;
    runs_per_extent = 1;
}
static int live_allocs(void) { int i, n = 0; for (i = 0; i < nfa; i++) n += fa[i].live; return n; }
static int live_maps(void) { int i, n = 0; for (i = 0; i < nfa; i++) n += fa[i].mapped; return n; }

int main(void)
{
    struct ps5wl_donation d;

    /* happy path: 64 MiB in 16 MiB extents */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == 0 && d.n == 4 && d.total == (64ull << 20) && live_allocs() == 4 && live_maps() == 4);
    CHECK(ps5wl_donation_donate(&ops, &d) == 0 && d.donated && core_total == (64ull << 20) && live_maps() == 0 && live_allocs() == 4);   /* views dropped AFTER the core accepted */
    CHECK(core_views_at_donate == 4);                                                                                                      /* ...and the core saw them mapped */
    core_booted = 1;
    CHECK(ps5wl_donation_return(&ops, &d) == -EBUSY && d.donated && live_allocs() == 4);                                                    /* a guest holds it: nothing is given back */
    core_booted = 0;
    CHECK(ps5wl_donation_return(&ops, &d) == 0 && !d.donated && !core_donated);
    CHECK(ps5wl_donation_release(&ops, &d) == 0 && live_allocs() == 0 && pool_left == pool_total && bad_unmap == 0 && bad_release == 0 && d.n == 0);
    CHECK(ps5wl_donation_return(&ops, &d) == 0 && ps5wl_donation_release(&ops, &d) == 0);                                                  /* idempotent on an empty donation */
    /* the 12 GiB desktop donation (docs/PS5_PT_CAPACITY_DESIGN.md L0): twelve GiB extents of one 2 MiB-aligned, physically contiguous run; above 16 GiB refused */
    reset(16ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 12288, 1024) == 0 && d.n == 12 && d.total == (12ull << 30) && live_allocs() == 12 && live_maps() == 12);
    CHECK(fa[11].phys == fa[0].phys + (11ll << 30) && (fa[0].phys & ((2ll << 20) - 1)) == 0);
    CHECK(ps5wl_donation_release(&ops, &d) == 0 && live_allocs() == 0 && pool_left == pool_total);
    /* the DMAP donation is any whole number of 2 MiB: 10 GiB + 736 MiB is ten GiB extents and a 736 MiB tail, back to back; an odd MiB count is refused */
    reset(16ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 10976, 1024) == 0 && d.n == 11 && d.total == (10976ull << 20) && d.ext[10].len == (736ull << 20));
    CHECK(fa[10].phys == fa[0].phys + (10ll << 30));
    CHECK(ps5wl_donation_release(&ops, &d) == 0 && live_allocs() == 0 && pool_left == pool_total);
    CHECK(ps5wl_donation_alloc(&ops, &d, 10977, 1024) == -EINVAL && live_allocs() == 0);
    reset(16ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 12288, 1024) == 0);
    CHECK(ps5wl_donation_release(&ops, &d) == 0 && live_allocs() == 0 && live_maps() == 0 && pool_left == pool_total && bad_release == 0);
    reset(32ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 16385, 1024) == -EINVAL && live_allocs() == 0);
    /* a hole between two extents (the direct-memory allocator skipped a GiB): refused BEFORE anything is donated, everything allocated is released, nothing stays mapped */
    reset(16ll << 30);
    gap_before_alloc = 5;
    CHECK(ps5wl_donation_alloc(&ops, &d, 12288, 1024) == -ENOMEM && live_allocs() == 0 && live_maps() == 0 && pool_left == pool_total && d.n == 0);
    CHECK(strstr(last_log, "not 2 MiB aligned / not contiguous") != NULL || strstr(last_log, "released") != NULL);
    gap_before_alloc = 0;
    /* An unrelated direct allocation can stay live while the donated
     * extents are returned. Only account for this donation's own releases. */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == 0);
    int64_t unrelated = -1;
    CHECK(f_alloc(12ull << 20, PS5WL_DMEM_ALIGN, &unrelated) == 0);
    CHECK(ps5wl_donation_release(&ops, &d) == 0 &&
          live_allocs() == 1 && pool_left == pool_total - (12ll << 20));
    CHECK(strstr(last_log, "released 4 extent(s), 67108864 bytes of this donation") != NULL);
    CHECK(strstr(last_log, "DIFFERS") == NULL);
    CHECK(f_release(unrelated, 12ull << 20) == 0 && pool_left == pool_total);
    /* An unexpected unmap refusal is visible, but neither changes the
     * completed DONATE nor silently calls RAM_RETURN while the core owns it. */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == 0);
    fail_unmap_at = 2;
    CHECK(ps5wl_donation_donate(&ops, &d) == 0 && d.donated && core_donated &&
          live_maps() == 1);
    CHECK(strstr(last_log, "1 unmap failures (first rc=0x80020016)") != NULL);
    CHECK(ps5wl_donation_return(&ops, &d) == 0 &&
          ps5wl_donation_release(&ops, &d) == 0 && live_allocs() == 0);

    /* last extent smaller; extent size larger than the request */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 40, 16) == 0 && d.n == 3 && d.ext[2].len == (8ull << 20) && d.total == (40ull << 20));
    CHECK(ps5wl_donation_donate(&ops, &d) == 0 && ps5wl_donation_return(&ops, &d) == 0 && ps5wl_donation_release(&ops, &d) == 0 && pool_left == pool_total);
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 32, 256) == 0 && d.n == 1 && d.ext[0].len == (32ull << 20));
    CHECK(ps5wl_donation_release(&ops, &d) == 0 && pool_left == pool_total);                                                                /* released without ever donating */

    /* rollback at every allocation / mapping failure point */
    for (int k = 1; k <= 4; k++) {
        reset(12ll << 30);
        fail_alloc_at = k;
        CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == -ENOMEM && live_allocs() == 0 && live_maps() == 0 && pool_left == pool_total && d.n == 0 && bad_unmap == 0 && bad_release == 0);
        reset(12ll << 30);
        fail_map_at = k;
        CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == -ENOMEM && live_allocs() == 0 && live_maps() == 0 && pool_left == pool_total && d.n == 0 && bad_unmap == 0 && bad_release == 0);
    }
    reset(40ll << 20);                                                                                                                       /* the pool runs out in the middle */
    CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == -ENOMEM && live_allocs() == 0 && pool_left == pool_total);

    /* the core refuses: everything is released, the errno comes back */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 64, 16) == 0);
    core_refuse = -EFAULT;
    CHECK(ps5wl_donation_donate(&ops, &d) == -EFAULT && live_allocs() == 0 && live_maps() == 0 && pool_left == pool_total && !d.donated && d.n == 0);
    /* a second donation while the core holds one */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 32, 16) == 0 && ps5wl_donation_donate(&ops, &d) == 0);
    {
        struct ps5wl_donation d2;

        core_booted = 1;
        CHECK(ps5wl_donation_alloc(&ops, &d2, 32, 16) == 0 && ps5wl_donation_donate(&ops, &d2) == -EBUSY && live_allocs() == 2 && d2.n == 0);      /* d2 released while booted, d untouched */
        core_booted = 0;
        CHECK(ps5wl_donation_donate(&ops, &d) == -EINVAL);                                                                                       /* already donated */
    }
    CHECK(ps5wl_donation_return(&ops, &d) == 0 && ps5wl_donation_release(&ops, &d) == 0 && pool_left == pool_total);

    /* arguments */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 16, 16) == -EINVAL && ps5wl_donation_alloc(&ops, &d, 64, 1) == -EINVAL && ps5wl_donation_alloc(&ops, &d, 64, 2048) == -EINVAL);
    CHECK(ps5wl_donation_alloc(&ops, &d, 4096, 16) == -EINVAL);                                                                              /* 256 extents */
    CHECK(ps5wl_donation_alloc(&ops, &d, 4096, 256) == 0 && d.n == 16 && d.total == (4096ull << 20) && ps5wl_donation_release(&ops, &d) == 0 && pool_left == pool_total);
    CHECK(ps5wl_donation_donate(&ops, &d) == -EINVAL);                                                                                       /* nothing allocated */
    CHECK(n_alloc > 0 && live_allocs() == 0 && live_maps() == 0 && bad_unmap == 0 && bad_release == 0);

    /* A second VA for an already donated physical extent is refused
     * atomically; the first table still owns precisely its 12 runs. */
    reset(12ll << 30);
    window_mode = 1;
    CHECK(ps5wl_donation_alloc_window(&window_ops, &d, 3072, 256) == 0 &&
          ps5wl_donation_donate_ex(&window_ops, &d, LKL_RAM_F_KLEAVES) == 0);
    {
        struct lkl_ctl_ram_args a = { .size = sizeof(a), .cmd = LKL_RAM_DONATE,
                                      .count = 1, .flags = LKL_RAM_F_KLEAVES };
        void *alias = NULL;
        CHECK(f_map(&alias, d.ext[0].len, d.ext[0].phys, PS5WL_DMEM_ALIGN) == 0);
        a.ext[0].va = (uint64_t)(uintptr_t)alias;
        a.ext[0].len = d.ext[0].len;
        a.ext[0].sdk_offset = (uint64_t)d.ext[0].phys;
        a.ext[0].sdk_valid = 1;
        CHECK(f_ctl(LKL_CTL_RAM, &a) == -EEXIST &&
              core_total == (3072ull << 20) && core_runs == 12);
        CHECK(f_unmap(alias, d.ext[0].len) == 0);
    }
    CHECK(ps5wl_donation_return(&window_ops, &d) == 0 &&
          ps5wl_donation_release(&window_ops, &d) == 0 && pool_left == pool_total);
    /* The DMAP donation's extents request 2 MiB physical alignment: the core's guest-lifetime write-back switch of the direct map works in 2 MiB units. */
    reset(12ll << 30);
    CHECK(ps5wl_donation_alloc(&ops, &d, 4096, 1024) == 0 &&
          d.n == 4 && last_alloc_align == (2ull << 20));
    for (unsigned i = 0; i < d.n; i++)
        CHECK((d.ext[i].phys % (2ll << 20)) == 0 &&
              d.ext[i].len == (1ull << 30));
    CHECK(ps5wl_donation_donate_ex(&ops, &d, LKL_RAM_F_DMAP) == 0 &&
          core_donate_calls == 1 && core_runs == 4 &&
          core_total == (4096ull << 20) && !live_maps());
    CHECK(ps5wl_donation_return(&ops, &d) == 0 &&
          ps5wl_donation_release(&ops, &d) == 0 &&
          !live_allocs() && pool_left == pool_total);
    /* Fake pmap retains PT pages for every distinct VA even after unmap. */
    reset(12ll << 30);
    window_mode = 1;
    CHECK(ps5wl_donation_alloc_window(&window_ops, &d, 3072, 256) == 0 &&
          d.n == 12 && live_allocs() == 12 && live_maps() == 0);
    CHECK(ps5wl_donation_donate_ex(&window_ops, &d, LKL_RAM_F_KLEAVES) == 0 &&
          core_donate_calls == 12 && core_runs == 12 &&
          core_total == (3072ull << 20) && retained_pt_pages == 128 &&
          n_map == 1 && n_reserve == 11 && !window_reserved && live_maps() == 0);
    CHECK(ps5wl_donation_return(&window_ops, &d) == 0 &&
          ps5wl_donation_release(&window_ops, &d) == 0 &&
          live_allocs() == 0 && pool_left == pool_total && core_return_calls == 1);

    /* A failed reserve followed by failed unmap never reuses the live VA. */
    reset(12ll << 30);
    window_mode = 1;
    fail_reserve_at = fail_unmap_at = 1;
    CHECK(ps5wl_donation_alloc_window(&window_ops, &d, 512, 256) == 0);
    CHECK(ps5wl_donation_donate_ex(&window_ops, &d, LKL_RAM_F_KLEAVES) == 0 &&
          n_map == 2 && retained_pt_pages == 256 && live_maps() == 1 &&
          core_donate_calls == 2);
    CHECK(ps5wl_donation_return(&window_ops, &d) == 0 &&
          ps5wl_donation_release(&window_ops, &d) == 0 && live_allocs() == 0);

    /* A refused later batch returns the WHOLE table before releasing phys. */
    reset(12ll << 30);
    window_mode = 1;
    core_refuse_at = 5;
    CHECK(ps5wl_donation_alloc_window(&window_ops, &d, 3072, 256) == 0);
    CHECK(ps5wl_donation_donate_ex(&window_ops, &d, LKL_RAM_F_KLEAVES) == -EFAULT &&
          core_donate_calls == 5 && core_return_calls == 1 &&
          core_runs == 0 && core_total == 0 && live_allocs() == 0 &&
          pool_left == pool_total && d.n == 0);

    /* Two discontiguous physical runs per extent: aggregate cap 256. */
    reset(12ll << 30);
    window_mode = 1;
    runs_per_extent = 2;
    CHECK(ps5wl_donation_alloc_window(&window_ops, &d, 4096, 16) == 0 &&
          d.n == 256);
    CHECK(ps5wl_donation_donate_ex(&window_ops, &d, LKL_RAM_F_KLEAVES) == -EFBIG &&
          core_donate_calls == 129 && core_return_calls == 1 &&
          core_runs == 0 && live_allocs() == 0 && pool_left == pool_total);
    printf("{\"test\":\"ps5_app_donate_host\",\"checks\":%ld,\"failures\":%ld}\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
