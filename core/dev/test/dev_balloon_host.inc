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
#define P_FRAMES 2048u                         /* 8 MiB of "guest RAM" at the bottom of the arena; cap = 60 % = 1228 pages */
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

    /* The cap: the balloon never holds more than 60 % of RAM. */
    CHECK_EQ(p_target(&d, 100000, &eff), 0);
    CHECK_EQ(eff, 1228);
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
    CHECK_EQ(lkl_dev_balloon_distress_events(), 1);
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
    CHECK_EQ(lkl_dev_balloon_distress_events(), 1);
    CHECK(drv_wait_used(&d, 2, 2, 1500));
    p_stats(&d, 4ull << 30, 3ull << 30, 1);              /* oom_kill 0 -> 1 */
    CHECK(p_wait_target(&d, 8, 1500));
    CHECK_EQ(lkl_dev_balloon_distress_events(), 2);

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


/* ---- a thrashing guest: the GPU gets nothing more and everything not on loan goes back, starved or not ------------------------------------------------------- */
/* ---- the arbiter: what gpud asks is kept unless the guest is in distress ----------------------------------------------------------------------------------- */
static long b_pool_headroom;
static int b_host_pool_headroom(long *pages) { *pages = b_pool_headroom; return 0; }
/* A snapshot with PSI "memory full" (hundredths of a percent). */
static void g_stats_psi(struct drv *d, int *posted, uint64_t full)
{
    uint8_t *s = arena_alloc(30);
    const uint16_t tags[3] = { 5, 6, 19 };
    const uint64_t vals[3] = { 4 * GIB, 3 * GIB, full };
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
static void t_balloon_arbiter(void)
{
    struct lkl_ctl_balloon_args q = { .size = sizeof(q), .cmd = LKL_BALLOON_QUERY };
    struct drv d;
    int posted = 0;
    uint32_t eff = 0;
    uint64_t c = 1000;

    r_setup(&d);                                                  /* 512 of 2048 pages held */
    /* A guest with little free above the distress line, reading assets (300 refaults a second): the whole ask is kept, up to 60 % of RAM; no guard, halving or ceiling. */
    c = r_run(&d, &posted, c, 300, 700, 200 * MIB_, 0);
    CHECK_EQ(mmio_r(&d, 0x100), 512);
    CHECK_EQ(p_target(&d, 100000, &eff), 0);
    CHECK_EQ(eff, 1228);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(lkl_dev_balloon_distress_events(), 0);
    /* Refaulting 5000 pages a second: the guest waits on its disk.  Everything not on loan goes back, nothing is raised, QUERY reports no room. */
    c = r_run(&d, &posted, c, 5000, 1500, 3 * GIB, 1);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_distress_events(), 1);
    mmio_w(&d, 0x104, 0);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 0);
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK_EQ(q.room_pages, 0);
    /* After the hold the next ask is kept in full at once. */
    usleep(900000);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 512);
    /* MemAvailable under 128 MiB (something is taking memory faster than reclaim gives it back): distress. */
    c = r_run(&d, &posted, c, 0, 400, 100 * MIB_, 1);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_distress_events(), 2);
    (void)c;
    end();

    /* Time lost: a quarter of the last 10 s with every task stalled on memory is distress; less is not. */
    posted = 0;
    r_setup(&d);
    g_stats_psi(&d, &posted, 2499);
    CHECK(drv_wait_used(&d, 2, posted, 3000));
    CHECK_EQ(lkl_dev_balloon_distress_events(), 0);
    g_stats_psi(&d, &posted, 2500);
    CHECK(g_wait_target(&d, 0, 1500));
    CHECK_EQ(lkl_dev_balloon_distress_events(), 1);
    end();

    /* The console's own pool is short: nothing grows and nothing new is lent; what is inflated stays (deflating guest pages frees none of it). */
    g_ops.host_pool_headroom = b_host_pool_headroom;
    b_pool_headroom = 100000;
    r_setup(&d);
    b_pool_headroom = 693;
    CHECK_EQ(p_target(&d, 1000, &eff), 0);
    CHECK_EQ(eff, 512);
    {
        struct lkl_ctl_balloon_args g = { .size = sizeof(g), .cmd = LKL_BALLOON_GET, .guest_off = ~0ull };

        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &g), LKL_EBUSY);
        b_pool_headroom = 694;
        g.guest_off = ~0ull;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &g), 0);
        CHECK_EQ(p_target(&d, 1000, &eff), 0);
        CHECK_EQ(eff, 1000);
        g.cmd = LKL_BALLOON_PUT;
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &g), 0);
    }
    end();
    g_ops.host_pool_headroom = NULL;

    /* QUERY with a balloon that has not ticked: the stale snapshot is not reported, and the QUERY asks the driver for a new one. */
    posted = 0;
    r_setup(&d);
    CHECK_EQ(p_target(&d, 0, &eff), 0);
    mmio_w(&d, 0x104, 0);                                         /* the driver deflated: nothing held, the worker stops ticking */
    usleep(300000);
    g_stats_swap(&d, &posted, 4 * GIB, 2 * GIB, 0);
    usleep(700000);                                               /* past BALLOON_STALE_STATS_MS */
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK_EQ(q.room_pages, ~0ull);
    CHECK(drv_wait_used(&d, 2, posted, 3000));                    /* the QUERY completed the held buffer */
    g_stats_swap(&d, &posted, 4 * GIB, 2 * GIB, 0);
    usleep(50000);
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK_EQ(q.room_pages, (1228 - 0));                           /* 2 GiB free: the cap bounds it */
    end();
}

static void t_balloon_thrash(void)
{
    struct lkl_ctl_balloon_args q = { .size = sizeof(q), .cmd = LKL_BALLOON_QUERY };
    struct drv d;
    int posted = 0;
    uint32_t eff = 0;

    r_setup(&d);                                                  /* 512 pages held */
    g_stats(&d, &posted, 4 * GIB, 2 * GIB, 0, 0, 0);
    usleep(50000);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 512);
    g_stats_disk(&d, &posted, 4 * GIB, 2 * GIB, 0, 0);
    usleep(400000);                                               /* past BALLOON_THRASH_WINDOW_MS */
    g_stats_disk(&d, &posted, 4 * GIB, 2 * GIB, 4000 * 4096, 0);  /* 4000 pages back from zram: decompressions, nobody waits on a disk */
    usleep(150000);
    CHECK_EQ(p_target(&d, 512, &eff), 0);
    CHECK_EQ(eff, 512);
    usleep(400000);
    g_stats_disk(&d, &posted, 4 * GIB, 2 * GIB, 8000 * 4096, 4000 * 4096);    /* 4000 pages read back from the swap disk in under half a second */
    CHECK(g_wait_target(&d, 0, 1500));                            /* nothing is on loan: the whole balloon goes back */
    mmio_w(&d, 0x104, 0);                                         /* the driver deflated */
    CHECK_EQ(p_target(&d, 1024, &eff), 0);
    CHECK_EQ(eff, 0);                                             /* and a raise is refused */
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &q), 0);
    CHECK_EQ(q.room_pages, 0);
    usleep(900000);                                               /* past BALLOON_THRASH_HOLD_MS with no swap-in */
    CHECK_EQ(p_target(&d, 1024, &eff), 0);
    CHECK_EQ(eff, 1024);
    end();
}



