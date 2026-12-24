/*
 * dev_blk_diskpath_host.inc - what keeps the console's disk from stalling (core/dev/dev_blk_cache.inc and the swap page map), included by dev_blk_host.c after the read
 * cache tests.
 */
extern int dev_blk_file_test_no_cap;
extern unsigned dev_blk_file_test_cache_blocks, dev_blk_file_test_wired;

#define T_BLK_F_SWAPMAP 61
#define T_BLK_TYPE_SWAPMAP 0x20000001u

/* Two reads of one block that is not cached make one host read. */
static void t_cache_join(void)
{
    struct drv d;
    struct blkreq a, b;
    uint32_t len = 4096;
    void *pa, *pb;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_no_read_cache = 0;
    pa = arena_alloc(len);
    pb = arena_alloc(len);
    atomic_store(&g_read_gate_off, -2);
    a = blk_submit(&d, 0, 5 * 128, 1, &pa, &len, 1);
    drv_notify(&d, 0);
    for (long until = now_ms() + 1000; atomic_load(&g_read_calls) < 1 && now_ms() < until;)
        usleep(1000);
    b = blk_submit(&d, 0, 5 * 128 + 64, 1, &pb, &len, 1);
    drv_notify(&d, 0);
    usleep(20000);
    CHECK_EQ(g_read_calls, 1);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 2, 5000));
    CHECK_EQ(*a.status, 0);
    CHECK_EQ(*b.status, 0);
    CHECK_EQ(g_read_calls, 1);
    CHECK(is_pat(pa, 5 * 65536, 4096));
    CHECK(is_pat(pb, 5 * 65536 + 32768, 4096));
    end();
}

/* At most six blocks of reads and two writes are at the host, three and one with the console's pool filling, one and one near the end.  One read at a time loads a map. */
static void t_gate(void)
{
    enum { READS = 12, WRITES = 6 };
    static const struct { unsigned wired_mib; int reads, writes; } level[] = { { 1000, 6, 2 }, { 1500, 3, 1 }, { 1700, 1, 1 } };

    for (unsigned l = 0; l < 3; l++) {
        struct drv d;
        struct blkreq r[READS], w[WRITES];
        uint32_t len = 65536, small = 4096;
        void *page;

        dev_blk_file_test_no_cap = 0;
        dev_blk_file_test_wired = (level[l].wired_mib << 20) >> 14;
        CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
        /* No map is loaded: the first read loads it, alone, and the rest wait for it. */
        atomic_store(&g_read_gate_off, -2);
        for (int i = 0; i < READS; i++) {
            page = arena_alloc(len);
            r[i] = blk_submit(&d, 0, (uint64_t)(i * 2) * 128, 1, &page, &len, 1);
        }
        drv_notify(&d, 0);
        for (long until = now_ms() + 1000; atomic_load(&g_read_calls) < 1 && now_ms() < until;)
            usleep(1000);
        usleep(20000);
        CHECK_EQ(g_host_reads_peak, 1);
        atomic_store(&g_read_gate_off, -1);
        CHECK(drv_wait_used(&d, 0, READS, 5000));
        /* Mapped now. */
        atomic_store(&g_host_reads_peak, 0);
        atomic_store(&g_read_gate_off, -2);
        for (int i = 0; i < READS; i++) {
            page = arena_alloc(len);
            r[i] = blk_submit(&d, 0, (uint64_t)(i * 2 % 15) * 128, 1, &page, &len, 1);
        }
        drv_notify(&d, 0);
        for (long until = now_ms() + 1000; atomic_load(&g_host_reads_peak) < level[l].reads && now_ms() < until;)
            usleep(1000);
        usleep(20000);
        CHECK(atomic_load(&g_host_reads_peak) <= level[l].reads);
        CHECK(atomic_load(&g_host_reads_peak) >= (level[l].reads > 1 ? level[l].reads - 1 : 1));
        atomic_store(&g_read_gate_off, -1);
        CHECK(drv_wait_used(&d, 0, 2 * READS, 5000));
        for (int i = 0; i < READS; i++)
            CHECK_EQ(*r[i].status, 0);
        atomic_store(&g_write_gate_off, -2);
        for (int i = 0; i < WRITES; i++) {
            page = arena_alloc(small);
            memset(page, 0x20 + i, small);
            w[i] = blk_submit(&d, 1, (uint64_t)(i * 2) * 128, 1, &page, &small, 0);
            drv_notify(&d, 0);
        }
        usleep(50000);
        CHECK_EQ(g_host_writes_peak, level[l].writes);
        atomic_store(&g_write_gate_off, -1);
        CHECK(drv_wait_used(&d, 0, 2 * READS + WRITES, 5000));
        for (int i = 0; i < WRITES; i++)
            CHECK_EQ(*w[i].status, 0);
        end();
    }
    dev_blk_file_test_no_cap = 1;
    dev_blk_file_test_wired = 0;
}

static void swap_free_page(uint64_t *map, unsigned page)
{
    __atomic_fetch_and(&map[page / 64], ~(1ull << (page % 64)), __ATOMIC_SEQ_CST);
}

/* A swap disk reads a partly written block back only for pages the guest still wants: those written and not freed since.  A freed page that is written again is live again. */
static void t_swapmap(void)
{
    enum { BLOCKS = 8 };
    struct drv d;
    uint64_t *map;
    uint32_t maplen = 8 * ((CAP_SECTORS / 8 + 63) / 64), len = 4096;
    void *mb, *buf;
    uint8_t *got;

    g_drv_decline = T_DECLINE_VENDOR & ~(1ull << T_BLK_F_SWAPMAP);
    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    map = arena_alloc(maplen);
    memset(map, 0, maplen);
    mb = map;
    CHECK_EQ(blk_do(&d, T_BLK_TYPE_SWAPMAP, 0, 1, &mb, &maplen, 0, NULL), 0);
    buf = arena_alloc(len);
#define PAGE_WRITE(page, fill) do { memset(buf, (fill), 4096); CHECK_EQ(blk_do(&d, 1, (uint64_t)(page) * 8, 1, &buf, &len, 0, NULL), 0); CHECK_EQ(flush_now(&d), 0); } while (0)
    /* Never written: the block's other pages are dead, nothing is read; they become zeros. */
    PAGE_WRITE(0, 0x11);
    CHECK_EQ(g_read_calls, 0);
    CHECK_EQ(map[0] & 0xffff, 1);
    got = file_bytes(0, 65536);
    CHECK(is_fill(got, 4096, 0x11));
    CHECK(is_fill(got + 4096, 61440, 0));
    free(got);
    /* Push block 0 out of the 64-block cache: blocks 1..7 written whole, then block 0 is rebuilt from the disk. */
    for (unsigned i = 0; i < 80; i++)
        PAGE_WRITE(16 * (1 + i % (BLOCKS - 1)) + i % 16, 0x30);
    dev_blk_file_test_cache_blocks = 4;
    end();
    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    map = arena_alloc(maplen);
    memset(map, 0, maplen);
    mb = map;
    CHECK_EQ(blk_do(&d, T_BLK_TYPE_SWAPMAP, 0, 1, &mb, &maplen, 0, NULL), 0);
    buf = arena_alloc(len);
    PAGE_WRITE(0, 0x11);                                                    /* live */
    PAGE_WRITE(1, 0x12);                                                    /* live: page 0 is in the cached block */
    CHECK_EQ(g_read_calls, 0);
    for (unsigned b = 1; b < BLOCKS; b++)                                   /* evict block 0 */
        PAGE_WRITE(16 * b, 0x40);
    CHECK_EQ(g_read_calls, 0);
    PAGE_WRITE(2, 0x13);                                                    /* pages 0 and 1 are live: read back */
    CHECK_EQ(g_read_calls, 1);
    got = file_bytes(0, 3 * 4096);
    CHECK(is_fill(got, 4096, 0x11) && is_fill(got + 4096, 4096, 0x12) && is_fill(got + 8192, 4096, 0x13));
    free(got);
    for (unsigned b = 1; b < BLOCKS; b++)
        PAGE_WRITE(16 * b, 0x41);
    CHECK_EQ(g_read_calls, 1);
    swap_free_page(map, 0);
    swap_free_page(map, 1);
    swap_free_page(map, 2);
    PAGE_WRITE(3, 0x14);                                                    /* all freed: nothing to read */
    CHECK_EQ(g_read_calls, 1);
    PAGE_WRITE(1, 0x15);                                                    /* the freed slot is used again ... */
    for (unsigned b = 1; b < BLOCKS; b++)
        PAGE_WRITE(16 * b, 0x42);
    swap_free_page(map, 3);
    PAGE_WRITE(2, 0x16);                                                    /* ... and survives the next rebuild of its block */
    CHECK_EQ(g_read_calls, 2);
    got = file_bytes(0, 3 * 4096);
    CHECK(is_fill(got + 4096, 4096, 0x15) && is_fill(got + 8192, 4096, 0x16));
    free(got);
#undef PAGE_WRITE
    /* A read of a live page while its block is being read back for a write, and a neighbour's slot freed under it. */
    for (unsigned b = 1; b < BLOCKS; b++) {
        memset(buf, 0x43, 4096);
        CHECK_EQ(blk_do(&d, 1, (uint64_t)b * 128, 1, &buf, &len, 0, NULL), 0);
    }
    CHECK_EQ(flush_now(&d), 0);
    {
        struct blkreq w, r;
        void *wb = arena_alloc(len), *rb = arena_alloc(len);
        uint16_t used = *(volatile uint16_t *)&d.q[0].used->idx;
        const long reads = atomic_load(&g_read_calls);

        dev_blk_file_test_no_read_cache = 0;
        memset(wb, 0x17, len);
        atomic_store(&g_read_gate_off, 0);
        w = blk_submit(&d, 1, 5 * 8, 1, &wb, &len, 0);                       /* page 5: reads block 0 back for pages 1 and 2 */
        drv_notify(&d, 0);
        for (long until = now_ms() + 1000; atomic_load(&g_read_calls) < reads + 1 && now_ms() < until;)
            usleep(1000);
        r = blk_submit(&d, 0, 1 * 8, 1, &rb, &len, 1);                       /* page 1, live */
        swap_free_page(map, 2);
        drv_notify(&d, 0);
        usleep(10000);
        atomic_store(&g_read_gate_off, -1);
        CHECK(drv_wait_used(&d, 0, used + 2, 5000));
        CHECK_EQ(*w.status, 0);
        CHECK_EQ(*r.status, 0);
        CHECK(is_fill(rb, 4096, 0x15));
        CHECK_EQ(flush_now(&d), 0);
        got = file_bytes(0, 6 * 4096);
        CHECK(is_fill(got + 4096, 4096, 0x15) && is_fill(got + 5 * 4096, 4096, 0x17));
        free(got);
    }
    end();
    dev_blk_file_test_cache_blocks = 64;
    g_drv_decline = T_DECLINE_VENDOR;
}
