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

/* A plain (unstriped) disk has the read lanes too: with every read held in the host for 30 ms, the five workers and DEV_BLK_READ_LANES lanes all run a read at once (before: five). */
static void t_read_lanes_plain_disk(void)
{
    enum { READS = 40, DISK = 32 << 20 };
    struct drv d;
    struct blkreq reads[READS];
    uint32_t small = 4096;
    void *page;
    long until;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, DISK, DISK, &d, 1), 0);
    atomic_store(&g_host_reads_peak, 0);
    atomic_store(&g_read_delay_all_us, 30000);
    for (int i = 0; i < READS; i++) {
        page = arena_alloc(small);
        reads[i] = blk_submit_q(&d, 0, 0, (uint64_t)(i + 1) * 128, 1, &page, &small, 1);
    }
    drv_notify(&d, 0);
    until = now_ms() + 5000;
    for (int i = 0; i < READS; i++)
        while (*reads[i].status == 0xaa && now_ms() < until)
            usleep(1000);
    for (int i = 0; i < READS; i++)
        CHECK_EQ(*reads[i].status, 0);
    CHECK_EQ(g_host_reads_peak, 5 + DEV_BLK_READ_LANES);
    atomic_store(&g_read_delay_all_us, 0);
    end();
}

/* A read-lane thread (and the short-read worker) that parents a read crossing a stripe boundary must never run a piece of a WRITE.  Nine part files of 8 GiB (the part count is
 * fixed by the set size; sparse files), 256 KiB stripes.  Six plain writes on parts 3..8 plus one wide write over stripes 0..2 (parts 0..2) fill the seven writer lanes, all held in
 * the host.  Two small reads that cross the stripe 9 / stripe 10 boundary then become fan-out parents: stripe 9 is part 0, whose piece owner is the wide write's first piece, so their
 * own next piece is blocked.  The parent loop used to take the next piece of ANY job in the fan-out list, i.e. the wide write's pieces, and run them on the read threads: a
 * second and third write call beyond the seven, and the call-area pool (FILE_CALLS = 8) ran dry for the ninth -> ENOMEM (errno 12) -> the whole wide write failed with no host
 * error.  Now: exactly the seven writer lanes write while the reads wait, every request is OK, and the wide write lands on parts 0..2. */
static void t_read_parents_never_run_write_pieces(void)
{
    enum { PARTS = 9 };
    const uint32_t stripe = 262144, plain = 131072;
    lkl_s32 fds[PARTS];
    struct lkl_boot_stripe_set set = { .size = (uint64_t)PARTS * (8ull << 30), .part_count = PARTS, .stripe_bytes = stripe, .fds = fds };
    struct lkl_boot_disk disk = { .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED, .size = set.size, .stripe_sets = &set, .stripe_set_count = 1 };
    char path[] = "/tmp/lkl-lane-piece-XXXXXX";
    struct drv d;
    struct blkreq wide, w[6], r[2];
    struct lkl_dev_stats st0, st1;
    uint8_t *wbuf, *pbuf, *rbuf[2], *check = malloc(stripe);
    void *data[3];
    uint32_t len[3];
    long until;
    int id = -1;

    reset_mocks();
    for (int i = 0; i < PARTS; i++) {
        int fd = mkstemp(path);

        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, (off_t)(8ull << 30)), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-lane-piece-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 2, &id), 0);
    drv_probe(&d, 0, 2, 1024);
    wbuf = arena_alloc(stripe);                             /* the wide write is three descriptors over this one buffer: stripes 0, 1 and 2 */
    pbuf = arena_alloc(plain);
    memset(wbuf, 0x6a, stripe);
    memset(pbuf, 0x5a, plain);
    lkl_dev_stats(&st0);
    atomic_store(&g_write_gate_strict, 1);
    atomic_store(&g_write_gate_off, -2);                    /* every host write is held until released */
    for (int i = 0; i < 6; i++) {
        data[0] = pbuf;
        len[0] = plain;
        w[i] = blk_submit(&d, 1, (uint64_t)(3 + i) * stripe / 512, 1, data, len, 0);   /* one plain write per part 3..8: six writer lanes */
    }
    drv_notify(&d, 0);
    until = now_ms() + 3000;
    while (atomic_load(&g_host_writes_active) < 6 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_host_writes_active, 6);
    for (int i = 0; i < 3; i++) {
        data[i] = wbuf;
        len[i] = stripe;
    }
    wide = blk_submit(&d, 1, 0, 3, data, len, 0);           /* the wide write comes last: the seventh writer lane, so no idle worker may borrow its pieces (7 + 1 is not < 8) */
    drv_notify(&d, 0);
    until = now_ms() + 3000;
    while (atomic_load(&g_host_writes_active) < 7 && now_ms() < until)
        usleep(1000);
    usleep(50000);
    CHECK_EQ(g_host_writes_active, 7);                      /* six plain writers and the wide write's first piece: the seven writer lanes, pieces 2 and 3 waiting */
    for (int i = 0; i < 2; i++) {
        rbuf[i] = arena_alloc(16384);
        data[0] = rbuf[i];
        len[0] = i == 0 ? 16384 : 8192;
        r[i] = blk_submit_q(&d, 1, 0, (10ull * stripe - len[0] / 2) / 512, 1, data, len, 1);   /* crosses stripe 9 (part 0) / stripe 10 (part 1) */
    }
    drv_notify(&d, 1);
    until = now_ms() + 600;
    while (atomic_load(&g_host_writes_active) < 8 && now_ms() < until)
        usleep(1000);                                       /* before the fix a read parent took the wide write's second piece here */
    usleep(100000);                                         /* ... and the third one, with no call area left */
    CHECK_EQ(g_host_writes_active, 7);                      /* the reads wait for their part; they never run a write piece */
    CHECK_EQ(g_host_writes_peak, 7);
    CHECK_EQ(*wide.status, 0xaa);
    atomic_store(&g_write_gate_off, -1);
    until = now_ms() + 8000;
    while ((*wide.status == 0xaa || *r[0].status == 0xaa || *r[1].status == 0xaa) && now_ms() < until)
        usleep(1000);
    for (int i = 0; i < 6; i++)
        while (*w[i].status == 0xaa && now_ms() < until)
            usleep(1000);
    CHECK_EQ(*wide.status, 0);                              /* was 1: DEV_B_ENOMEM from file_call_get, no host error */
    for (int i = 0; i < 6; i++)
        CHECK_EQ(*w[i].status, 0);
    CHECK_EQ(*r[0].status, 0);
    CHECK_EQ(*r[1].status, 0);
    CHECK(g_host_writes_peak <= 8);
    lkl_dev_stats(&st1);
    CHECK_EQ(st1.blk_errors, st0.blk_errors);
    CHECK_EQ(st1.blk_last_errno, st0.blk_last_errno);
    for (int i = 0; i < 3; i++) {                           /* the wide write landed: stripe i is the first 256 KiB of part i */
        CHECK_EQ(pread(g_files[4 + i].real_fd, check, stripe, 0), (ssize_t)stripe);
        CHECK(memcmp(check, wbuf, stripe) == 0);
    }
    for (int i = 3; i < PARTS; i++) {
        CHECK_EQ(pread(g_files[4 + i].real_fd, check, plain, 0), (ssize_t)plain);
        CHECK(memcmp(check, pbuf, plain) == 0);
    }
    free(check);
    end();
    for (int i = 0; i < PARTS; i++) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(g_files[4 + i].real_fd);
        g_files[4 + i].real_fd = -1;
    }
}

/* A write caller that outnumbers the backend's call work areas waits for one; it is never failed with ENOMEM.  Only one area is linked (the scheduler never needs this on its
 * own now), three writers run at once on a plain disk: one holds the area inside its host call, the other two wait, then all three complete OK. */
extern int dev_blk_file_test_calls;
static void t_call_areas_wait_not_fail(void)
{
    struct drv d;
    struct blkreq w[3];
    struct lkl_dev_stats st0, st1;
    const uint32_t bytes = 131072;                           /* above the write-back limit: every write goes to the host call by call */
    uint8_t *buf;
    void *data[1];
    uint32_t len[1] = { bytes };
    long until;

    dev_blk_file_test_calls = 1;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_calls = 0;
    buf = arena_alloc(bytes);
    memset(buf, 0x3c, bytes);
    lkl_dev_stats(&st0);
    g_log[0] = 0;
    atomic_store(&g_write_gate_strict, 1);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < 3; i++) {
        data[0] = buf;
        w[i] = blk_submit(&d, 1, (uint64_t)i * 512, 1, data, len, 0);           /* 128 KiB at 0, 256 KiB, 512 KiB: 128 KiB gaps, separate host calls */
    }
    drv_notify(&d, 0);
    until = now_ms() + 3000;
    while ((atomic_load(&g_host_writes_active) < 1 || strstr(g_log, "call areas exhausted") == NULL) && now_ms() < until)
        usleep(1000);
    usleep(100000);
    CHECK_EQ(g_host_writes_active, 1);                      /* the one area is inside its host call, the other two writers wait for it */
    CHECK(strstr(g_log, "call areas exhausted") != NULL);
    atomic_store(&g_write_gate_off, -1);
    until = now_ms() + 8000;
    for (int i = 0; i < 3; i++)
        while (*w[i].status == 0xaa && now_ms() < until)
            usleep(1000);
    for (int i = 0; i < 3; i++)
        CHECK_EQ(*w[i].status, 0);                          /* was 1 with errno 12 (ENOMEM) for the writers beyond the area */
    CHECK_EQ(g_host_writes_peak, 1);
    lkl_dev_stats(&st1);
    CHECK_EQ(st1.blk_errors, st0.blk_errors);
    CHECK_EQ(st1.blk_last_errno, st0.blk_last_errno);
    for (int i = 0; i < 3; i++) {
        uint8_t *got = file_bytes((size_t)i * 512 * 512, bytes);

        CHECK(got[0] == 0x3c && got[bytes - 1] == 0x3c && memcmp(got, buf, bytes) == 0);
        free(got);
    }
    end();
}
