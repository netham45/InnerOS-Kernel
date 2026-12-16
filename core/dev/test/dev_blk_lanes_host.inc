/* Striped swap disk (8 parts, 64 KiB stripes): ring writes split at stripe boundaries, the bounded linger, and the read-only lanes.  Included by dev_blk_host.c. */

static unsigned long long ln_time_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

/* Eight 256 KiB part files, one 1 MiB stripe set, 64 KiB stripes: logical block 8*row + part. */
static void ln_begin(struct drv *d, int nq)
{
    static lkl_s32 fds[8];
    static struct lkl_boot_stripe_set set;
    static struct lkl_boot_disk disk;
    char path[] = "/tmp/lkl-stripe-lane-XXXXXX";
    int id = -1;

    reset_mocks();
    for (int i = 0; i < 8; i++) {
        int fd = mkstemp(path);

        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, 256u << 10), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-lane-XXXXXX", sizeof(path));
    }
    set = (struct lkl_boot_stripe_set){ .size = 2u << 20, .part_count = 8, .stripe_bytes = 65536, .fds = fds };
    disk = (struct lkl_boot_disk){ .fd = 4, .flags = LKL_BOOT_F_DISK_SWAP | LKL_BOOT_F_DISK_STRIPED, .size = 2u << 20,
                                   .stripe_sets = &set, .stripe_set_count = 1 };
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, (lkl_u32)nq, &id), 0);
    drv_probe(d, 0, nq, 1024);
}

#ifdef WB_TESTS
/* A 128 KiB swap cluster at 4 KiB into stripe 0 covers stripes 0, 1 and 2: three single-part ring entries, so the three host writes run on three workers at once (one wide
 * write would have walked them one after the other), and every byte lands where the stripe formula puts it. */
static void t_swap_ring_split(void)
{
    struct drv d;
    uint32_t len = 128u << 10;
    uint8_t *payload, *check = malloc(len);
    void *data;
    struct blkreq w;

    ln_begin(&d, 1);
    payload = arena_alloc(len);
    for (uint32_t i = 0; i < len; i++) payload[i] = (uint8_t)(i * 7 + 3);
    atomic_store(&g_write_delay_all_us, 30000);
    data = payload;
    w = blk_submit(&d, 1, 8, 1, &data, &len, 0);            /* byte 4096 */
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 1, 2000));                   /* ACKed from the ring, long before the delayed host writes end */
    CHECK_EQ(*w.status, 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    atomic_store(&g_write_delay_all_us, 0);
    CHECK(g_host_writes_peak >= 2);
    CHECK_EQ(pread(g_files[4].real_fd, check, 61440, 4096), 61440);          /* stripe 0, 4 KiB in */
    CHECK(memcmp(check, payload, 61440) == 0);
    CHECK_EQ(pread(g_files[5].real_fd, check, 65536, 0), 65536);             /* stripe 1 */
    CHECK(memcmp(check, payload + 61440, 65536) == 0);
    CHECK_EQ(pread(g_files[6].real_fd, check, 4096, 0), 4096);               /* the first 4 KiB of stripe 2 */
    CHECK(memcmp(check, payload + 61440 + 65536, 4096) == 0);
    free(check);
    end();
}

/* The linger: two pages of one block arrive together, the block is written once; a lone write still reaches the host without any FLUSH (the timed wake), and a FLUSH
 * does not wait for the linger. */
static void t_swap_linger(void)
{
    struct drv d;
    uint32_t len = 4096;
    uint8_t *payload;
    void *data;
    struct blkreq w[2];
    long until, t0;

    ln_begin(&d, 1);
    g_ops.time = ln_time_ns;
    payload = arena_alloc(len);
    memset(payload, 0x5c, len);
    data = payload;
    w[0] = blk_submit(&d, 1, 0, 1, &data, &len, 0);
    data = payload;
    w[1] = blk_submit(&d, 1, 8, 1, &data, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 2, 2000));
    until = now_ms() + 2000;
    while (atomic_load(&g_write_calls) < 1 && now_ms() < until)
        usleep(500);
    CHECK_EQ(g_write_calls, 1);                             /* no FLUSH: the linger ran out and one call carried both pages */
    usleep(20000);
    CHECK_EQ(g_write_calls, 1);
    data = payload;
    w[0] = blk_submit(&d, 1, 16, 1, &data, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 3, 2000));
    t0 = now_ms();
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);  /* the FLUSH releases the lingering write at once */
    CHECK(now_ms() - t0 < 1500);
    CHECK_EQ(g_write_calls, 2);
    g_ops.time = NULL;
    end();
}
#endif

/* With every writer lane held in the host, several reads still run at once on the read lanes (before: one lane). */
static void t_read_lanes(void)
{
    struct drv d;
    uint32_t len = 4096;
    uint8_t *payload;
    void *data, *rd[4];
    struct blkreq w[8], r[4];
    long until;

    ln_begin(&d, 2);
    payload = arena_alloc(len);
    memset(payload, 0x71, len);
    atomic_store(&g_write_gate_off, 0);
    for (int i = 0; i < 8; i++) {
        data = payload;
        w[i] = blk_submit(&d, 1, i * 128, 1, &data, &len, 0);
    }
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_write_calls) < 7 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 7);                             /* the seven writer lanes are held */
    atomic_store(&g_host_reads_peak, 0);
    atomic_store(&g_read_delay_all_us, 40000);
    for (int i = 0; i < 4; i++) {
        rd[i] = arena_alloc(len);
        data = rd[i];
        r[i] = blk_submit_q(&d, 1, 0, (8 + i) * 128 + 8, 1, &data, &len, 1);
    }
    drv_notify(&d, 1);
    until = now_ms() + 3000;
    for (int i = 0; i < 4; i++)
        while (*r[i].status == 0xaa && now_ms() < until)
            usleep(1000);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(*r[i].status, 0);
    CHECK(g_host_reads_peak >= 3);
    atomic_store(&g_read_delay_all_us, 0);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 8, 5000));
    for (int i = 0; i < 8; i++)
        CHECK_EQ(*w[i].status, 0);
    end();
}
