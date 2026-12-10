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
static void t_balloon_protocol(void)
{
    struct drv d;
    struct lkl_ctl_balloon_args a = { .size = sizeof(a) };
    uint32_t first[] = { 0, 2, 3 }, fourth[] = { 1 };
    uint32_t deflate[] = { 0, 1, 2, 3 };
    uint64_t epoch;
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
    b_post(&d, 1, fourth, 1);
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
    b_post(&d, 1, deflate, 4);
    CHECK(!drv_wait_used(&d, 1, 2, 20)); /* the guest must not reclaim GPU-owned pages */
    for (unsigned i = 0; i < 4; i++) CHECK_EQ(b_pages[i], 1);
    a.cmd = LKL_BALLOON_QUERY;
    for (int i = 0; i < 100 && a.reclaim_off == ~0ull; i++) {
        CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
        usleep(1000);
    }
    CHECK_EQ(a.reclaim_off, 0);
    a.cmd = LKL_BALLOON_PUT; a.guest_off = 0; a.epoch = epoch + 1;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EINVAL);
    CHECK(!drv_wait_used(&d, 1, 2, 20));
    a.epoch = epoch;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK(drv_wait_used(&d, 1, 2, 100));
    a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), LKL_EBUSY);
    for (unsigned i = 0; i < 4; i++) CHECK_EQ(b_pages[i], 0);
    a.cmd = LKL_BALLOON_QUERY;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK_EQ(a.reclaim_off, ~0ull);
    /* A duplicate inside one guest descriptor is rejected atomically. */
    {
        const uint32_t duplicate[] = { 4, 4 };
        b_post(&d, 0, duplicate, 2);
        CHECK(drv_wait_used(&d, 0, 4, 100));
        CHECK_EQ(b_pages[4], 0);
    }
    /* A valid frame followed by an out-of-RAM PFN changes no owner bit. */
    {
        const uint32_t invalid[] = { 4, 64 };
        b_post(&d, 0, invalid, 2);
        CHECK(drv_wait_used(&d, 0, 5, 100));
        CHECK_EQ(b_pages[4], 0);
    }
    CHECK_EQ(lkl_dev_balloon_inflate_refused(), 2);
    /* An owner failure halfway through commit rolls back the first PFN. */
    {
        const uint32_t fail[] = { 4, 5 };
        b_fail_page = 5;
        b_post(&d, 0, fail, 2);
        CHECK(drv_wait_used(&d, 0, 6, 100));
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
    /* Reset while a GPU-owned deflate is outstanding must void that head;
     * PUT afterwards cannot publish a completion into the old used ring. */
    drv_probe(&d, 0, 3, 128);
    b_post(&d, 0, deflate, 4);
    CHECK(drv_wait_used(&d, 0, 1, 100));
    a.cmd = LKL_BALLOON_GET; a.guest_off = ~0ull;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    epoch = a.epoch;
    b_post(&d, 1, deflate, 4);
    CHECK(!drv_wait_used(&d, 1, 1, 20));
    CHECK_EQ(mmio_w(&d, 0x070, 0), 0);
    a.cmd = LKL_BALLOON_PUT; a.guest_off = 0; a.epoch = epoch;
    CHECK_EQ(lkl_dev_balloon_ctl(&g_main_td, &a), 0);
    CHECK(!drv_wait_used(&d, 1, 1, 20));
    drv_probe(&d, 0, 3, 128);
    b_post(&d, 1, deflate, 4);
    CHECK(drv_wait_used(&d, 1, 1, 100));
    for (unsigned i = 0; i < 4; i++) CHECK_EQ(b_pages[i], 0);
    end();
}
