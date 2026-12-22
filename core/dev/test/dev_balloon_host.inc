/* Focused virtio-mmio balloon test using the existing host/device fixture. */
#include "lkl_balloon.h"
static uint8_t b_pages[64];
static lkl_u64 b_loan, b_epoch;
static lkl_u64 b_fail_page = ~0ull;
static int b_bound(void *ctx, void *td) { (void)ctx; return td == &g_main_td; }
static int b_check(void *ctx, lkl_u64 frame, int inflate)
{
    (void)ctx;
    if (frame >= 64 || b_pages[frame] == !!inflate) return LKL_EINVAL;
    if (!inflate && b_loan == (frame & ~3ull)) return LKL_EBUSY;
    return 0;
}
static int b_page(void *ctx, lkl_u64 frame, int inflate)
{
    if (inflate && frame == b_fail_page) return LKL_ENOMEM;
    int e = b_check(ctx, frame, inflate);
    if (!e) b_pages[frame] = !!inflate;
    return e;
}
static int b_get(void *ctx, lkl_u64 request, lkl_u64 *off,
                 lkl_u64 *epoch, lkl_u64 *sdk, lkl_u64 *pa)
{
    unsigned i, j;
    (void)ctx;
    for (i = 0; i < 64; i += 4) {
        if (request != ~0ull && request != (uint64_t)i << 12) continue;
        if (b_loan == i) continue;
        for (j = 0; j < 4 && b_pages[i + j]; j++);
        if (j == 4) {
            b_loan = i; *off = (uint64_t)i << 12; *epoch = ++b_epoch;
            *sdk = 0x100000 + *off; *pa = 0x200000 + *off;
            return 0;
        }
    }
    return LKL_EBUSY;
}
static int b_put(void *ctx, lkl_u64 off, lkl_u64 epoch)
{
    (void)ctx;
    if ((off >> 12) != b_loan || epoch != b_epoch) return LKL_EINVAL;
    b_loan = ~0ull;
    return 0;
}
static const struct lkl_balloon_owner b_owner = {
    .check = b_check, .page = b_page, .get = b_get,
    .put = b_put, .bound = b_bound,
};
static void b_post(struct drv *d, unsigned queue, const uint32_t *frame, unsigned n)
{
    uint32_t *p = arena_alloc(n * sizeof(*p));
    void *v[1] = { p };
    uint32_t len[1] = { n * sizeof(*p) };
    unsigned first = (uint32_t)((uintptr_t)g_arena >> 12);
    for (unsigned i = 0; i < n; i++) p[i] = first + frame[i];
    drv_submit(d, queue, 1, v, len, 0);
    drv_notify(d, queue);
}
/* A deflate as the driver posts it: the PFNs, then the writable bitmap the device marks the lent ones in (F_LKL_KEEP). */
static const uint8_t *b_deflate(struct drv *d, const uint32_t *frame, unsigned n)
{
    uint32_t *p = arena_alloc(n * sizeof(*p));
    uint8_t *kept = arena_alloc(64);
    void *v[2] = { p, kept };
    uint32_t len[2] = { n * sizeof(*p), 64 };
    unsigned first = (uint32_t)((uintptr_t)g_arena >> 12);
    for (unsigned i = 0; i < n; i++) p[i] = first + frame[i];
    memset(kept, 0, 64);
    drv_submit(d, 1, 2, v, len, 2);
    drv_notify(d, 1);
    return kept;
}
static void t_balloon_protocol(void)
{
    struct drv d;
    struct lkl_ctl_balloon_args a = { .size = sizeof(a) };
    uint32_t first[] = { 0, 2, 3 }, fourth[] = { 1 };
    uint32_t deflate[] = { 0, 1, 2, 3 };
    uint64_t epoch;
    const uint8_t *kept;
    int id = -1;
    memset(b_pages, 0, sizeof(b_pages)); b_loan = ~0ull; b_epoch = 0;
    reset_mocks();
    g_log[0] = '\0';
    b_fail_page = ~0ull;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add(&b_owner, 64, &id), 0);
    CHECK_EQ(id, 0);
    drv_probe(&d, 0, 3, 128);
    CHECK_EQ(d.id, 5);
    CHECK_EQ(mmio_w(&d, 0x014, 0), 0);
    CHECK((mmio_r(&d, 0x010) & (1u << 2)) == 0); /* no OOM-time synchronous deflation */
    CHECK((mmio_r(&d, 0x010) & (1u << 20)) != 0); /* F_LKL_RUNS */
    CHECK((mmio_r(&d, 0x010) & (1u << 21)) != 0); /* F_LKL_GTT: the guest's inflation is GPU memory (reclaims, counts as used RAM) */
    a.cmd = LKL_BALLOON_TARGET; a.target_pages = 12;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(mmio_r(&d, 0x100), 12);
    CHECK(mmio_r(&d, 0x0fc) != 0); /* target changed config generation */
    CHECK((mmio_r(&d, 0x060) & 2u) != 0); /* config-change IRQ */
    CHECK(mmio_w(&d, 0x100, 7) != 0); /* num_pages is device-owned */
    {
        uint16_t bad = 0;
        CHECK(lkl_dev_iomem_access((void *)(d.base + 0x103), &bad, 2, 1) != 0);
        CHECK(lkl_dev_iomem_access((void *)(d.base + 0x107), &bad, 2, 1) != 0);
    }
    CHECK_EQ(mmio_r(&d, 0x100), 12);
    CHECK_EQ(mmio_w(&d, 0x104, 3), 0);
    CHECK_EQ(mmio_r(&d, 0x104), 3);
    a.cmd = LKL_BALLOON_QUERY;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.actual_pages, 3);
    b_post(&d, 0, first, 3);
    CHECK(drv_wait_used(&d, 0, 1, 100));
    a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY); /* partial 16 KiB */
    b_post(&d, 0, fourth, 1);
    CHECK(drv_wait_used(&d, 0, 2, 100));
    /* Dropping only one of four pages makes the whole group ineligible. */
    b_deflate(&d, fourth, 1);
    CHECK(drv_wait_used(&d, 1, 1, 100));
    a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);
    b_post(&d, 0, fourth, 1);
    CHECK(drv_wait_used(&d, 0, 3, 100));
    a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.guest_off, 0);
    CHECK_EQ(a.sdk_offset, 0x100000);
    CHECK_EQ(a.pa, 0x200000);
    epoch = a.epoch;
    kept = b_deflate(&d, deflate, 4);
    CHECK(drv_wait_used(&d, 1, 2, 100));  /* a deflate never waits for a loan ... */
    CHECK_EQ(kept[0], 0x0f);              /* ... and the guest must not take GPU-owned pages back */
    for (unsigned i = 0; i < 4; i++) CHECK_EQ(b_pages[i], 1);
    a.cmd = LKL_BALLOON_PUT; a.guest_off = 0; a.epoch = epoch + 1;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EINVAL);
    a.epoch = epoch;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    kept = b_deflate(&d, deflate, 4);
    CHECK(drv_wait_used(&d, 1, 3, 100));
    CHECK_EQ(kept[0], 0);
    for (unsigned i = 0; i < 4; i++) CHECK_EQ(b_pages[i], 0);
    a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);
    /* One request over a lent and an unlent group: the bits name the lent PFNs, the others are released. */
    {
        const uint32_t both[] = { 0, 1, 2, 3, 4, 5, 6, 7 }, mixed[] = { 4, 0, 5, 1 };

        b_post(&d, 0, both, 8);
        CHECK(drv_wait_used(&d, 0, 4, 100));
        a.cmd = LKL_BALLOON_GET; a.guest_off = 0;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        epoch = a.epoch;
        kept = b_deflate(&d, mixed, 4);
        CHECK(drv_wait_used(&d, 1, 4, 100));
        CHECK_EQ(kept[0], 0x0a);
        CHECK_EQ(b_pages[0], 1);
        CHECK_EQ(b_pages[1], 1);
        CHECK_EQ(b_pages[4], 0);
        CHECK_EQ(b_pages[5], 0);
        a.cmd = LKL_BALLOON_PUT; a.guest_off = 0; a.epoch = epoch;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        const uint32_t rest[] = { 0, 1, 2, 3, 6, 7 };
        b_deflate(&d, rest, 6);
        CHECK(drv_wait_used(&d, 1, 5, 100));
        for (unsigned i = 0; i < 8; i++) CHECK_EQ(b_pages[i], 0);
    }
    /* A duplicate inside one guest descriptor is rejected atomically. */
    {
        const uint32_t duplicate[] = { 4, 4 };
        b_post(&d, 0, duplicate, 2);
        CHECK(drv_wait_used(&d, 0, 5, 100));
        CHECK_EQ(b_pages[4], 0);
    }
    /* A valid frame followed by an out-of-RAM PFN changes no owner bit. */
    {
        const uint32_t invalid[] = { 4, 64 };
        b_post(&d, 0, invalid, 2);
        CHECK(drv_wait_used(&d, 0, 6, 100));
        CHECK_EQ(b_pages[4], 0);
    }
    CHECK_EQ(lkl_dev_balloon_inflate_refused(), 2);
    /* An owner failure halfway through commit rolls back the first PFN. */
    {
        const uint32_t fail[] = { 4, 5 };
        b_fail_page = 5;
        b_post(&d, 0, fail, 2);
        CHECK(drv_wait_used(&d, 0, 7, 100));
        CHECK_EQ(b_pages[4], 0);
        CHECK_EQ(b_pages[5], 0);
        CHECK_EQ(lkl_dev_balloon_inflate_refused(), 3);
        b_fail_page = ~0ull;
    }
    {
        const char *line = strstr(g_log, "core: balloon inflate refused");
        CHECK(line != NULL);
        if (line != NULL)
            CHECK(strstr(line + 1, "core: balloon inflate refused") == NULL);
    }
    /* The stats buffer remains pending until a changed target, and reset
     * drops an outstanding descriptor without touching its stale ring. */
    {
        uint8_t *stats = arena_alloc(10);
        uint16_t tag = 4; /* VIRTIO_BALLOON_S_MEMFREE */
        lkl_u64 value = 0x1122334455667788ull, observed = 0;
        void *v[] = { stats }; uint32_t len[] = { 10 };
        memcpy(stats, &tag, sizeof(tag));
        memcpy(stats + sizeof(tag), &value, sizeof(value));
        drv_submit(&d, 2, 1, v, len, 0); drv_notify(&d, 2);
        CHECK_EQ(lkl_dev_balloon_stat(tag, &observed), 0);
        CHECK_EQ(observed, value);
        CHECK(!drv_wait_used(&d, 2, 1, 20));
        a.cmd = LKL_BALLOON_TARGET; a.target_pages = 8;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        CHECK(drv_wait_used(&d, 2, 1, 100));
        value = 0x8877665544332211ull;
        memcpy(stats + sizeof(tag), &value, sizeof(value));
        {
            void *split[] = { stats, stats + 3 };
            uint32_t sizes[] = { 3, 7 };
            drv_submit(&d, 2, 2, split, sizes, 0); drv_notify(&d, 2);
        }
        CHECK_EQ(lkl_dev_balloon_stat(tag, &observed), 0);
        CHECK_EQ(observed, value);
        CHECK_EQ(mmio_w(&d, 0x070, 0), 0);
        a.target_pages = 4;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        CHECK(!drv_wait_used(&d, 2, 2, 20));
        CHECK_EQ(lkl_dev_balloon_stat(tag, &observed), LKL_ENXIO);
    }
    /* A reset keeps the inflated pages; the new driver deflates them as usual. */
    drv_probe(&d, 0, 3, 128);
    b_post(&d, 0, deflate, 4);
    CHECK(drv_wait_used(&d, 0, 1, 100));
    CHECK_EQ(mmio_w(&d, 0x070, 0), 0);
    drv_probe(&d, 0, 3, 128);
    b_deflate(&d, deflate, 4);
    CHECK(drv_wait_used(&d, 1, 1, 100));
    for (unsigned i = 0; i < 4; i++) CHECK_EQ(b_pages[i], 0);
    end();
}

/* ---- policy: the tracker's oldest-first lending and deflate floor, the guest-pressure worker, the test owner's pattern checks ---------------------------
 * Needs -DBALLOON_TICK_MS=100u -DBALLOON_HOLD_TICKS=3u (tests/core_balloon_host.py). */
#define P_FRAMES 2048u                         /* 8 MiB of "guest RAM" at the bottom of the arena; cap = 25 % = 512 pages */
static void p_inflate(struct drv *d, unsigned first, unsigned n)
{
    uint32_t frames[256];

    for (unsigned done = 0; done < n;) {
        unsigned k = n - done < 256 ? n - done : 256;

        for (unsigned i = 0; i < k; i++)
            frames[i] = first + done + i;
        b_post(d, 0, frames, k);
        done += k;
    }
}
static void p_stats(struct drv *d, uint64_t total, uint64_t avail, uint64_t oom)
{
    uint8_t *s = arena_alloc(30);
    const uint16_t tags[3] = { 5, 6, 10 };
    const uint64_t vals[3] = { total, avail, oom };
    void *v[1] = { s };
    uint32_t len[1] = { 30 };

    for (int i = 0; i < 3; i++) {
        memcpy(s + i * 10, &tags[i], 2);
        memcpy(s + i * 10 + 2, &vals[i], 8);
    }
    drv_submit(d, 2, 1, v, len, 0);
    drv_notify(d, 2);
}
static int p_target(struct drv *d, uint64_t want, uint32_t *effective)
{
    struct lkl_ctl_balloon_args a = { .size = sizeof(a), .cmd = LKL_BALLOON_TARGET, .target_pages = want };
    int e = lkl_dev_balloon_ctl(&g_main_td, &a);

    *effective = mmio_r(d, 0x100);
    return e;
}
static int p_wait_target(struct drv *d, uint32_t value, int ms)
{
    for (int i = 0; i < ms * 10; i++) {
        if (mmio_r(d, 0x100) == value)
            return 1;
        usleep(100);
    }
    return 0;
}
static void t_balloon_policy(void)
{
    struct drv d;
    struct lkl_ctl_balloon_args a = { .size = sizeof(a) };
    uint32_t eff;
    uint64_t epoch0, epoch1;
    volatile uint64_t *ram;
    int id = -1, used2 = 0;

    g_drv_decline |= 1ull << 20;                         /* a driver without the runs feature: 256 PFNs per request */
    reset_mocks();
    ram = (volatile uint64_t *)arena_alloc((uint64_t)P_FRAMES * 4096);   /* the test owner's pages: the arena bottom, lkl_host_ram_base() */
    CHECK_EQ((uintptr_t)ram, (uintptr_t)g_arena);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    CHECK_EQ(d.id, 5);

    /* The cap: the balloon never holds more than a quarter of RAM. */
    CHECK_EQ(p_target(&d, 100000, &eff), 0);
    CHECK_EQ(eff, 512);
    CHECK_EQ(p_target(&d, 0, &eff), 0);
    CHECK_EQ(eff, 0);

    /* Inflate 512 pages: every page is pattern-filled by the owner. */
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    mmio_w(&d, 0x104, 512);
    p_inflate(&d, 0, 512);
    CHECK(drv_wait_used(&d, 0, 2, 200));
    CHECK(ram[0] != 0 && ram[2048 * 0 + 511] != 0);
    CHECK_EQ(lkl_dev_balloon_test_corrupt(), 0);

    /* Oldest first: groups 0 then 1 (pos 4 and 8), a second GET never repeats one. */
    a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.guest_off, 0);
    epoch0 = a.epoch;
    a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.guest_off, 16384);
    epoch1 = a.epoch;
    CHECK(epoch1 != epoch0);
    CHECK_EQ(lkl_dev_balloon_test_corrupt(), 0);

    /* The floor: the two groups on loan. A shrink to 0 stops there. */
    CHECK_EQ(p_target(&d, 0, &eff), 0);
    CHECK_EQ(eff, 8);
    CHECK_EQ(p_target(&d, 400, &eff), 0);
    CHECK_EQ(eff, 400);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 512);

    /* Guest pressure: MemAvailable 100 MiB of 4 GiB. The worker shrinks to the floor, no raise is accepted for a few ticks, then it is. */
    p_stats(&d, 4ull << 30, 100ull << 20, 0);
    CHECK(p_wait_target(&d, 8, 1500));
    CHECK_EQ(lkl_dev_balloon_pressure_events(), 1);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 8);                                    /* held */
    {
        int raised = 0;

        for (int i = 0; i < 300 && !raised; i++) {
            usleep(20000);
            p_target(&d, 512, &eff);
            raised = eff == 512;
        }
        CHECK(raised);                                   /* the hold ran out */
    }
    used2 = 1;
    (void)used2;

    /* An OOM kill is pressure at any amount of free memory. */
    CHECK(drv_wait_used(&d, 2, 1, 1500));                 /* the held snapshot was completed (by the target changes / ticks) */
    p_stats(&d, 4ull << 30, 3ull << 30, 0);               /* healthy: oom counter 0 seeds the baseline */
    usleep(300000);
    CHECK_EQ(lkl_dev_balloon_pressure_events(), 1);
    CHECK(drv_wait_used(&d, 2, 2, 1500));
    p_stats(&d, 4ull << 30, 3ull << 30, 1);              /* oom_kill 0 -> 1 */
    CHECK(p_wait_target(&d, 8, 1500));
    CHECK_EQ(lkl_dev_balloon_pressure_events(), 2);

    /* A guest that writes into a page it gave away is caught on deflate (unlent) and on PUT (lent). */
    {
        uint32_t one[] = { 300 }, grp[] = { 4, 5, 6, 7 };
        uint32_t u = (uint32_t)lkl_dev_balloon_test_corrupt();

        ram[300 * 512 + 17] ^= 0x1;                          /* frame 300, unlent */
        b_deflate(&d, one, 1);
        CHECK(drv_wait_used(&d, 1, 1, 200));
        CHECK_EQ(lkl_dev_balloon_test_corrupt(), u + 1);
        b_post(&d, 0, one, 1);                               /* give it back to the balloon */
        CHECK(drv_wait_used(&d, 0, 3, 200));
        ram[5 * 512 + 3] ^= 0x1;                             /* frame 5: group 1, lent */
        a.cmd = LKL_BALLOON_PUT; a.guest_off = 16384; a.epoch = epoch1;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        CHECK_EQ(lkl_dev_balloon_test_corrupt(), u + 2);
        (void)grp;
    }

    /* A deflate of a lent group keeps it. HALT with a loan out is refused until it comes back. */
    {
        uint32_t g0[] = { 0, 1, 2, 3 };
        const uint8_t *kept;

        CHECK_EQ(lkl_dev_balloon_test_quiesce(), 1);
        kept = b_deflate(&d, g0, 4);
        CHECK(drv_wait_used(&d, 1, 2, 200));
        CHECK_EQ(kept[0], 0x0f);
        a.cmd = LKL_BALLOON_PUT; a.guest_off = 0; a.epoch = epoch0;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        CHECK_EQ(lkl_dev_balloon_test_quiesce(), 0);
        a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);   /* draining: no new loans */
    }
    g_drv_decline &= ~(1ull << 20);
    end();
}

/* ---- the guest always wins: hard / soft pressure from the stats the Linux driver reports, the raise guard, the inflation guard, the response time ------------- */
static void g_stats(struct drv *d, int *posted, uint64_t total, uint64_t avail, uint64_t swapin_bytes, uint64_t swapout_bytes, uint64_t stalls)
{
    uint8_t *s = arena_alloc(60);
    const uint16_t tags[6] = { 0, 1, 5, 6, 10, 11 };
    const uint64_t vals[6] = { swapin_bytes, swapout_bytes, total, avail, 0, stalls };
    void *v[1] = { s };
    uint32_t len[1] = { 60 };

    for (int i = 0; i < 6; i++) {
        memcpy(s + i * 10, &tags[i], 2);
        memcpy(s + i * 10 + 2, &vals[i], 8);
    }
    CHECK(*posted == 0 || drv_wait_used(d, 2, *posted, 3000));     /* the previous snapshot was completed: the driver may post the next */
    drv_submit(d, 2, 1, v, len, 0);
    drv_notify(d, 2);
    (*posted)++;
}
/* The same snapshot with the vendor free-swap statistic (tag 17) added. */
static void g_stats_swap(struct drv *d, int *posted, uint64_t total, uint64_t avail, uint64_t swapfree)
{
    uint8_t *s = arena_alloc(70);
    const uint16_t tags[7] = { 0, 1, 5, 6, 10, 11, 17 };
    const uint64_t vals[7] = { 0, 0, total, avail, 0, 0, swapfree };
    void *v[1] = { s };
    uint32_t len[1] = { 70 };

    for (int i = 0; i < 7; i++) {
        memcpy(s + i * 10, &tags[i], 2);
        memcpy(s + i * 10 + 2, &vals[i], 8);
    }
    CHECK(*posted == 0 || drv_wait_used(d, 2, *posted, 3000));
    drv_submit(d, 2, 1, v, len, 0);
    drv_notify(d, 2);
    (*posted)++;
}
/* The same with both swap-in counters: everything (tag 0) and the swap disk's (vendor tag 18). */
static void g_stats_disk(struct drv *d, int *posted, uint64_t total, uint64_t avail, uint64_t swapin, uint64_t disk_swapin)
{
    uint8_t *s = arena_alloc(70);
    const uint16_t tags[7] = { 0, 1, 5, 6, 10, 11, 18 };
    const uint64_t vals[7] = { swapin, 0, total, avail, 0, 0, disk_swapin };
    void *v[1] = { s };
    uint32_t len[1] = { 70 };

    for (int i = 0; i < 7; i++) {
        memcpy(s + i * 10, &tags[i], 2);
        memcpy(s + i * 10 + 2, &vals[i], 8);
    }
    CHECK(*posted == 0 || drv_wait_used(d, 2, *posted, 3000));
    drv_submit(d, 2, 1, v, len, 0);
    drv_notify(d, 2);
    (*posted)++;
}
static long g_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int g_wait_target(struct drv *d, uint32_t value, int ms)
{
    return p_wait_target(d, value, ms);
}
#define GIB (1ull << 30)
#define MIB_ (1ull << 20)
static void t_balloon_guest_wins(void)
{
    struct drv d;
    int posted = 0, id = -1;
    uint32_t eff;
    long t0;
    volatile uint64_t *ram;

    reset_mocks();
    ram = (volatile uint64_t *)arena_alloc((uint64_t)P_FRAMES * 4096);
    (void)ram;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    mmio_w(&d, 0x104, 512);
    p_inflate(&d, 0, 512);
    CHECK(drv_wait_used(&d, 0, 2, 200));
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 0, 0, 0);                     /* a healthy baseline */
    usleep(300000);
    CHECK_EQ(mmio_r(&d, 0x100), 512);
    CHECK_EQ(lkl_dev_balloon_pressure_events(), 0);

    /* The guest swaps IN (16 pages in one snapshot) with plenty of MemAvailable: hard pressure, the whole balloon goes back at once. */
    t0 = g_ms();
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 16 * 4096, 0, 0);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK(g_ms() - t0 < 600);                                              /* a snapshot or two (a tick is 100 ms here), not a 64 MiB step a second */
    CHECK_EQ(lkl_dev_balloon_hard_events(), 1);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 0);                                                      /* held */
    /* The hold is 6 ticks (600 ms); a raise after it is accepted when the guest is healthy. */
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 16 * 4096, 0, 0);
    for (int i = 0; i < 150 && eff != 512; i++) { usleep(50000); p_target(&d, 512, &eff); }
    CHECK_EQ(eff, 512);

    /* Direct-reclaim stalls (3 in a snapshot), soon after: hard again, and the hold is twice as long. */
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 16 * 4096, 0, 3);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_hard_events(), 2);
    usleep(900000);                                                        /* 9 ticks: past the first hold (6), inside the doubled one (12) */
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 0);
    for (int i = 0; i < 200 && eff != 512; i++) { usleep(50000); p_target(&d, 512, &eff); }
    CHECK_EQ(eff, 512);

    /* Soft pressure: MemAvailable under its floor (256 MiB) but not under half of it: the balloon halves. */
    g_stats(&d, &posted, 4 * GIB, 200 * MIB_, 16 * 4096, 0, 3);
    CHECK(g_wait_target(&d, 256, 1500));
    CHECK_EQ(lkl_dev_balloon_hard_events(), 2);

    /* The raise guard: above the guard (768 MiB) a raise takes half the excess, never more. */
    mmio_w(&d, 0x104, 0);
    for (int i = 0; i < 80 && eff != 0; i++) { usleep(50000); p_target(&d, 0, &eff); }
    CHECK_EQ(eff, 0);
    g_stats(&d, &posted, 4 * GIB, 768 * MIB_ + 800 * 1024, 16 * 4096, 0, 3);   /* excess 800 KiB: half is 100 pages */
    usleep(300000);
    for (int i = 0; i < 100; i++) { p_target(&d, 400, &eff); if (eff) break; usleep(50000); }
    CHECK_EQ(eff, 100);
    /* The inflation guard: still inflating (target 100, the guest holds 0) and MemAvailable falls under the guard: stop where it is. */
    g_stats(&d, &posted, 4 * GIB, 700 * MIB_, 16 * 4096, 0, 3);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_guard_stops(), 1);
    CHECK_EQ(lkl_dev_balloon_hard_events(), 2);
    end();
}

/* ---- no oscillation: the ceiling halves under pressure and regrows slowly; an inflation that does not move gives up -------------------------------------------- */
static void t_balloon_no_oscillation(void)
{
    struct drv d;
    int posted = 0, id = -1;
    uint32_t eff;

    reset_mocks();
    (void)arena_alloc((uint64_t)P_FRAMES * 4096);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    CHECK_EQ(lkl_dev_balloon_ceiling(), 512);                              /* the cap: a quarter of 2048 frames */
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    mmio_w(&d, 0x104, 512);
    p_inflate(&d, 0, 512);
    CHECK(drv_wait_used(&d, 0, 2, 200));
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 0, 0, 0);
    usleep(300000);
    /* The guest swaps in: the balloon goes, and the ceiling is half of what it held. */
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 16 * 4096, 0, 0);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_ceiling(), 256);
    mmio_w(&d, 0x104, 0);
    /* After the hold a raise is granted only up to the ceiling, never back to the reserve the guest just needed. */
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 16 * 4096, 0, 0);
    eff = 0;
    for (int i = 0; i < 60 && eff == 0; i++) { usleep(50000); p_target(&d, 512, &eff); }
    CHECK_EQ(eff, 256);                                                    /* the first raise after the hold: the ceiling, not the reserve */
    mmio_w(&d, 0x104, eff);                                                /* the driver inflates to it (a driver that does not is the last case) */
    /* A quiet stretch regrows it (5 ticks quiet, then every 5 ticks, here); it never jumps past what the cap allows. */
    for (int i = 0; i < 160 && eff != 512; i++) { usleep(50000); p_target(&d, 512, &eff); mmio_w(&d, 0x104, eff); }
    CHECK_EQ(eff, 512);
    CHECK_EQ(lkl_dev_balloon_ceiling(), 512);
    mmio_w(&d, 0x104, 512);
    /* An inflation that does not move (the driver cannot get a page: "Out of puff") gives up at what the guest holds, and the ceiling follows it down. */
    p_target(&d, 0, &eff);
    mmio_w(&d, 0x104, 0);
    for (int i = 0; i < 60 && eff != 0; i++) { usleep(50000); p_target(&d, 0, &eff); }
    CHECK_EQ(eff, 0);
    CHECK_EQ(lkl_dev_balloon_stuck_gives_up(), 0);
    for (int i = 0; i < 100 && lkl_dev_balloon_stuck_gives_up() == 0; i++) { usleep(50000); p_target(&d, 300, &eff); }
    CHECK_EQ(p_target(&d, 300, &eff), 0);
    CHECK(lkl_dev_balloon_stuck_gives_up() >= 1);
    CHECK(g_wait_target(&d, 0, 1500));                                     /* back to what it holds (0) */
    CHECK_EQ(lkl_dev_balloon_ceiling(), 128);                              /* never closed completely: a quarter of this small cap (64 MiB of a real one) */
    CHECK_EQ(p_target(&d, 300, &eff), 0);
    CHECK_EQ(eff, 0);                                                      /* held and under the ceiling: refused */
    /* The balloon is empty and idle now (no stats, no ticks once the hold ran out): the ceiling regrows by the CLOCK, so a raise is eventually granted.  (A tick count
     * left it shut for ever: the raise was refused, the balloon stayed empty, nothing ticked.) */
    for (int i = 0; i < 200 && eff != 300; i++) { usleep(50000); p_target(&d, 300, &eff); mmio_w(&d, 0x104, eff); }   /* the driver inflates to what it is granted */
    CHECK_EQ(eff, 300);
    end();
}

/* ---- runs: consecutive groups lent as one unit (the exportable-blob route) ----------------------------------------------------------------------------------- */
static void t_balloon_runs(void)
{
    struct drv d;
    struct lkl_ctl_balloon_args a = { .size = sizeof(a) };
    int id = -1;
    uint64_t epoch;
    uint32_t drop[] = { 130 };

    reset_mocks();
    (void)arena_alloc((uint64_t)P_FRAMES * 4096);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    p_inflate(&d, 0, 512);                                       /* 128 consecutive groups, as a 2 MiB-block inflate completes them */
    CHECK(drv_wait_used(&d, 0, 2, 200));
    a.cmd = LKL_BALLOON_RUNS;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.target_pages, 128);                               /* the longest stretch, in groups */
    CHECK_EQ(a.actual_pages, 128);
    a.cmd = LKL_BALLOON_GET_RUN; a.target_pages = 100;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.guest_off, 0);
    CHECK_EQ(a.actual_pages, 100);                               /* the groups lent */
    CHECK(a.epoch != 0 && a.sdk_offset == 0x100000000ull && a.pa == 0x200000000ull);
    epoch = a.epoch;
    a.cmd = LKL_BALLOON_GET_RUN; a.target_pages = 100;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);   /* only 28 consecutive groups are left */
    a.cmd = LKL_BALLOON_RUNS;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.target_pages, 28);
    /* every page of the run was handed over with the GPU's pattern: a guest write is caught on PUT_RUN */
    CHECK_EQ(lkl_dev_balloon_test_corrupt(), 0);
    /* a registered export pins the run: no PUT_RUN, and a single PUT of one of its groups is refused too */
    CHECK_EQ(lkl_dev_balloon_test_pin(0, 100, 1), 0);
    a.cmd = LKL_BALLOON_PUT_RUN; a.guest_off = 0; a.target_pages = 100; a.epoch = epoch;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);
    a.cmd = LKL_BALLOON_PUT; a.guest_off = 16384; a.epoch = epoch;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);
    CHECK_EQ(lkl_dev_balloon_test_pin(0, 100, 1), LKL_EBUSY);   /* one export per range */
    /* a deflate naming a pinned, lent group keeps it (the guest cannot take it back) */
    uint32_t g0[] = { 0, 1, 2, 3 };
    {
        const uint8_t *kept = b_deflate(&d, g0, 4);

        CHECK(drv_wait_used(&d, 1, 1, 200));
        CHECK_EQ(kept[0], 0x0f);
    }
    CHECK_EQ(lkl_dev_balloon_test_pin(0, 100, 0), 0);
    a.cmd = LKL_BALLOON_PUT_RUN; a.guest_off = 0; a.target_pages = 100; a.epoch = epoch + 1;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EINVAL);  /* a stale epoch */
    a.target_pages = 100; a.epoch = epoch;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    b_deflate(&d, g0, 4);
    CHECK(drv_wait_used(&d, 1, 2, 200));                        /* returned: group 0 goes */
    a.cmd = LKL_BALLOON_RUNS;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.target_pages, 127);                              /* group 0 was deflated: the stretch starts at 1 */
    CHECK_EQ(lkl_dev_balloon_test_corrupt(), 0);
    /* a hole splits the stretch: deflate one page of group 32 */
    b_deflate(&d, drop, 1);
    CHECK(drv_wait_used(&d, 1, 3, 200));
    a.cmd = LKL_BALLOON_RUNS;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.target_pages, 95);                               /* groups 33..127 */
    a.cmd = LKL_BALLOON_GET_RUN; a.target_pages = 96;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);
    a.target_pages = 31;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);           /* groups 1..31, the other stretch */
    CHECK_EQ(a.guest_off, 1 * 16384);
    end();
}

/* ---- page-cache refaults as pressure (the vendor statistic 16, pages) ------------------------------------------------------------------------------------- */
static void r_stats(struct drv *d, int *posted, uint64_t total, uint64_t avail, uint64_t refaults)
{
    uint8_t *s = arena_alloc(30);
    const uint16_t tags[3] = { 5, 6, 16 };
    const uint64_t vals[3] = { total, avail, refaults };
    void *v[1] = { s };
    uint32_t len[1] = { 30 };

    for (int i = 0; i < 3; i++) {
        memcpy(s + i * 10, &tags[i], 2);
        memcpy(s + i * 10 + 2, &vals[i], 8);
    }
    drv_submit(d, 2, 1, v, len, 0);
    drv_notify(d, 2);
    (*posted)++;
}
/* Post snapshots for `ms` milliseconds with the counter growing at `rate` pages a second (by this test's own clock: the core divides by its own). */
static uint64_t r_run(struct drv *d, int *posted, uint64_t counter, uint64_t rate, int ms, uint64_t avail, int stop_on_target_zero)
{
    long t0 = g_ms(), last = t0;

    while (g_ms() - t0 < ms) {
        long now;

        CHECK(*posted == 0 || drv_wait_used(d, 2, *posted, 3000));   /* the previous snapshot was completed (at a tick): the counter is read now */
        now = g_ms();
        counter += rate * (uint64_t)(now - last) / 1000u;
        last = now;
        r_stats(d, posted, 4 * GIB, avail, counter);
        if (stop_on_target_zero && mmio_r(d, 0x100) == 0)
            break;
    }
    return counter;
}
static void r_setup(struct drv *d)
{
    int id = -1;
    uint32_t eff;

    reset_mocks();
    (void)arena_alloc((uint64_t)P_FRAMES * 4096);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(d, 0, 3, 128);
    CHECK_EQ(p_target(d, 512, &eff), 0);
    mmio_w(d, 0x104, 512);
    p_inflate(d, 0, 512);
    CHECK(drv_wait_used(d, 0, 2, 200));
}
static void t_balloon_refault(void)
{
    struct drv d;
    int posted = 0;
    uint32_t eff = 0;
    uint64_t c = 1000;

    r_setup(&d);
    /* Plenty of MemAvailable throughout: only the refaults speak.  A guest refaulting 300 pages/s (a game reading its assets) is left alone. */
    c = r_run(&d, &posted, c, 300, 800, 3 * GIB, 0);
    CHECK_EQ(mmio_r(&d, 0x100), 512);
    CHECK_EQ(lkl_dev_balloon_pressure_events(), 0);
    /* 5000 pages/s: hard, the whole balloon goes back and the ceiling halves; the raise that follows is clamped by it. */
    c = r_run(&d, &posted, c, 5000, 1500, 3 * GIB, 1);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_hard_events(), 1);
    CHECK(lkl_dev_balloon_ceiling() <= 256);
    mmio_w(&d, 0x104, 0);
    /* The thrash stops: after the hold a raise is accepted, but never above the ceiling (it composes with the AIMD ceiling). */
    for (int i = 0; i < 100 && eff == 0; i++) { p_target(&d, 512, &eff); if (!eff) usleep(50000); }
    CHECK(eff != 0 && eff <= lkl_dev_balloon_ceiling());            /* a raise never exceeds the ceiling (it regrows only after quiet ticks: the hold doubles while the thrash lasts) */
    (void)c;
    end();
}
static void t_balloon_refault_soft(void)
{
    struct drv d;
    int posted = 0;
    uint64_t c = 1000;

    r_setup(&d);
    /* 1500 pages/s (the soft zone, 1024 .. 2048): the balloon halves on each snapshot, never a hard event; the ceiling follows it down. */
    c = r_run(&d, &posted, c, 1500, 500, 3 * GIB, 0);
    CHECK(mmio_r(&d, 0x100) < 512);
    CHECK(lkl_dev_balloon_pressure_events() >= 1);
    CHECK_EQ(lkl_dev_balloon_hard_events(), 0);
    CHECK(lkl_dev_balloon_ceiling() <= 384);
    (void)c;
    end();
}

/* ---- a stale snapshot must not shut the balloon for ever ----------------------------------------------------------------------------------------------------- */
static void t_balloon_stale_stats(void)
{
    struct drv d;
    int posted = 0;
    uint32_t eff = 0;

    r_setup(&d);
    /* A guest hog: MemAvailable 100 MiB of 4 GiB.  Hard pressure: the balloon goes back. */
    r_stats(&d, &posted, 4 * GIB, 100 * MIB_, 1000);
    CHECK(g_wait_target(&d, 0, 1500));
    mmio_w(&d, 0x104, 0);                                         /* the driver deflated */
    /* The hog is long gone but the balloon is empty: no tick, no new snapshot.  The raise limit would stay "no headroom" for ever on that last word; a stale one
     * allows a probing step, so the inflation starts and snapshots flow again. */
    for (int i = 0; i < 300 && eff == 0; i++) { p_target(&d, 256, &eff); if (!eff) usleep(50000); }
    CHECK(eff != 0);
    end();

    /* The same for QUERY's room_pages: an idle balloon gets no tick, so the owner's QUERY itself must ask the driver for a new snapshot. */
    struct lkl_ctl_balloon_args q = { .size = sizeof(q), .cmd = LKL_BALLOON_QUERY };

    posted = 0;
    r_setup(&d);
    CHECK_EQ(p_target(&d, 0, &eff), 0);
    mmio_w(&d, 0x104, 0);                                         /* the driver deflated: nothing held, the worker stops ticking */
    usleep(300000);                                               /* its last tick has passed */
    g_stats_swap(&d, &posted, 4 * GIB, 2 * GIB, 0);
    usleep(700000);                                               /* past BALLOON_STALE_STATS_MS */
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK_EQ(q.room_pages, ~0ull);
    CHECK(drv_wait_used(&d, 2, posted, 3000));                    /* the QUERY completed the held buffer */
    g_stats_swap(&d, &posted, 4 * GIB, 2 * GIB, 0);
    usleep(50000);
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK(q.room_pages != ~0ull);
    end();
}

/* ---- the GPU's demand wins for a while: LKL_BALLOON_F_STARVED --------------------------------------------------------------------------------------------------
 * The guest is short of memory (MemAvailable far under the guard): a plain raise is refused.  A starved raise is not (cap 60 %, no hold / ceiling / guard), and the target stays what was asked
 * however little the guest has: its driver reclaims to keep its headroom before it takes more.  Soft and hard pressure other than an OOM kill do not take the balloon back while it lasts,
 * an OOM kill does, and after BALLOON_STARVED_TICKS the protections are back. */
/* ---- a thrashing guest: the GPU gets nothing more and everything not on loan goes back, starved or not ------------------------------------------------------- */
static int s_target(struct drv *d, uint64_t want, uint32_t flags, uint32_t *effective);
static void t_balloon_thrash(void)
{
    struct lkl_ctl_balloon_args q = { .size = sizeof(q), .cmd = LKL_BALLOON_QUERY };
    struct drv d;
    int posted = 0;
    uint32_t eff = 0;

    r_setup(&d);                                                  /* 512 pages held */
    g_stats(&d, &posted, 4 * GIB, 2 * GIB, 0, 0, 0);
    usleep(50000);
    CHECK_EQ(s_target(&d, 512, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 512);
    g_stats_disk(&d, &posted, 4 * GIB, 2 * GIB, 0, 0);
    usleep(400000);                                               /* past BALLOON_THRASH_WINDOW_MS */
    g_stats_disk(&d, &posted, 4 * GIB, 2 * GIB, 4000 * 4096, 0);  /* 4000 pages back from zram: decompressions, nobody waits on a disk */
    usleep(150000);
    CHECK_EQ(s_target(&d, 512, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 512);
    usleep(400000);
    g_stats_disk(&d, &posted, 4 * GIB, 2 * GIB, 8000 * 4096, 4000 * 4096);    /* 4000 pages read back from the swap disk in under half a second */
    CHECK(g_wait_target(&d, 0, 1500));                            /* nothing is on loan: the whole balloon goes back though the GPU is starved */
    mmio_w(&d, 0x104, 0);                                         /* the driver deflated */
    CHECK_EQ(s_target(&d, 1024, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 0);                                             /* and a starved raise is refused */
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK_EQ(q.room_pages, 0);
    usleep(900000);                                               /* past BALLOON_THRASH_HOLD_MS with no swap-in */
    CHECK_EQ(s_target(&d, 1024, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 1024);
    end();
}

static int s_target(struct drv *d, uint64_t want, uint32_t flags, uint32_t *effective)
{
    struct lkl_ctl_balloon_args a = { .size = sizeof(a), .cmd = LKL_BALLOON_TARGET, .flags = flags, .target_pages = want };
    int e = lkl_dev_balloon_ctl(&g_main_td, &a);

    *effective = mmio_r(d, 0x100);
    return e;
}
static void t_balloon_starved(void)
{
    struct drv d;
    int posted = 0, id = -1;
    uint32_t eff;
    volatile uint64_t *ram;

    reset_mocks();
    ram = (volatile uint64_t *)arena_alloc((uint64_t)P_FRAMES * 4096);
    (void)ram;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    CHECK_EQ(p_target(&d, 256, &eff), 0);
    CHECK_EQ(eff, 256);
    g_stats(&d, &posted, 4 * GIB, 3 * GIB, 16 * 4096, 0, 0);                /* hard pressure (a swap-in): the balloon goes back and a hold starts */
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 0);                                                         /* a plain raise is refused */
    CHECK_EQ(s_target(&d, 512, 0, &eff), 0);
    CHECK_EQ(eff, 0);
    /* The guest has nothing free to give: MemAvailable 100 MiB of 4 GiB.  The starved raise is kept in full, up to the starved cap (60 % of 2048 frames, not 25 %). */
    g_stats(&d, &posted, 4 * GIB, 100 * MIB_, 16 * 4096, 1 * MIB_, 3);
    usleep(150000);
    CHECK_EQ(s_target(&d, 4000, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 1228);
    /* QUERY says how much more the guest can give: nothing above the floor (10 % = 409 MiB), plus free swap above that floor, at most an eighth of RAM. */
    {
        struct lkl_ctl_balloon_args q = { .size = sizeof(q), .cmd = LKL_BALLOON_QUERY };

        g_stats_swap(&d, &posted, 4 * GIB, 100 * MIB_, 12 * GIB);
        usleep(150000);
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
        CHECK_EQ(q.room_pages, 0);                                            /* under the floor: free swap is not memory, nothing is promised */
        g_stats_swap(&d, &posted, 4 * GIB, 411 * MIB_, 0);
        usleep(150000);
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
        CHECK_EQ(q.room_pages, (411 * MIB_ - (4 * GIB / 100 * 10)) / 4096);
    }
    /* While it lasts, soft and hard pressure (swap-in, stalls, swap-out, MemAvailable under the floor) do not move the target. */
    g_stats(&d, &posted, 4 * GIB, 100 * MIB_, 32 * 4096, 2 * MIB_, 6);
    usleep(800000);                                                           /* more than BALLOON_STUCK_TICKS (4) ticks of an inflation that does not move: it is not abandoned while starved */
    CHECK_EQ(mmio_r(&d, 0x100), 1228);
    CHECK(lkl_dev_balloon_hard_events() == 0);
    /* An OOM kill in the guest is the one thing that still wins. */
    CHECK(posted == 0 || drv_wait_used(&d, 2, posted, 3000));
    p_stats(&d, 4 * GIB, 100 * MIB_, 1);
    posted++;
    CHECK(posted == 0 || drv_wait_used(&d, 2, posted, 3000));
    p_stats(&d, 4 * GIB, 100 * MIB_, 2);
    posted++;
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK(lkl_dev_balloon_hard_events() == 1);
    end();
}

/* The GPU lets go (gpud's plain TARGET): the target stays released, even with a guest that has all the room in the world. */
static void t_balloon_starved_release(void)
{
    struct drv d;
    int posted = 0, id = -1;
    uint32_t eff;
    volatile uint64_t *ram;

    reset_mocks();
    ram = (volatile uint64_t *)arena_alloc((uint64_t)P_FRAMES * 4096);
    (void)ram;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    g_stats(&d, &posted, 4 * GIB, 1 * GIB, 0, 0, 0);
    usleep(300000);
    CHECK_EQ(s_target(&d, 600, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 600);
    CHECK_EQ(p_target(&d, 0, &eff), 0);
    CHECK_EQ(eff, 0);
    g_stats(&d, &posted, 4 * GIB, 1 * GIB, 0, 0, 0);
    usleep(900000);
    CHECK_EQ(mmio_r(&d, 0x100), 0);
    end();
}

/* The demand lapses: BALLOON_STARVED_TICKS after the last starved raise the guest's protections are back (soft pressure halves the balloon again). */
static void t_balloon_starved_lapses(void)
{
    struct drv d;
    int posted = 0, id = -1;
    uint32_t eff;
    volatile uint64_t *ram;

    reset_mocks();
    ram = (volatile uint64_t *)arena_alloc((uint64_t)P_FRAMES * 4096);
    (void)ram;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_balloon_add_test(P_FRAMES, 0, &id), 0);
    drv_probe(&d, 0, 3, 128);
    CHECK_EQ(s_target(&d, 800, LKL_BALLOON_F_STARVED, &eff), 0);
    CHECK_EQ(eff, 800);
    mmio_w(&d, 0x104, 800);                                                   /* the driver inflated */
    usleep(3500000);                                                          /* BALLOON_STARVED_TICKS = 30 ticks of 100 ms (tests/core_balloon_host.py), and then some */
    g_stats(&d, &posted, 4 * GIB, 200 * MIB_, 0, 0, 0);                       /* soft pressure: MemAvailable under its floor */
    CHECK(g_wait_target(&d, 400, 2000));
    end();
}
