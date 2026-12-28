/*
 * dev_blk_fixes_host.inc - the gate each disk has, which gives a stuck call's share back, the reads held behind a file's write or map load,
 * FLUSH without a barrier and syncing only filled holes, the teardown join, the write retry, the raised BFS file limit and the swap layout (dev_blk_swap.inc).
 * Included by dev_blk_host.c after the lanes tests.
 */

/* ---- what the host tier stands in for ------------------------------------------------------------------------------------------------------------------------ */

static unsigned long g_fx_map_shift;                    /* the BFS map window of the gate (0 = as shipped, 1 GiB) */
unsigned long lkl_core_user_option(const char *key, unsigned long dflt)
{
    return g_fx_map_shift != 0 && strcmp(key, "blk_bfs_map_shift") == 0 ? g_fx_map_shift : dflt;
}

static unsigned g_fx_d0[4];                             /* free, cached, reserve, threshold of the console's pool; reserve 0 = unknown */
int lkl_target_host_d0(unsigned int v[4])
{
    for (int i = 0; i < 4; i++)
        v[i] = __atomic_load_n(&g_fx_d0[i], __ATOMIC_SEQ_CST);
    return v[2] != 0;
}

static volatile int g_fx_map_list[2] = { 3, 128 };      /* files with maps, the most there may be */
volatile int *lkl_target_bfs_map_list(void) { return g_fx_map_list; }

extern unsigned dev_blk_file_test_read_blocks, dev_blk_file_test_write_blocks;
#define FX_PART_BYTES (256u << 10)

/* Eight part files, 64 KiB stripes: logical block 8*row + part.  Part i is mock file 4 + i. */
static void fx_striped(struct drv *d, lkl_u32 flags)
{
    static lkl_s32 fds[8];
    static struct lkl_boot_stripe_set set;
    static struct lkl_boot_disk disk;
    int id = -1;

    reset_mocks();
    for (int i = 0; i < 8; i++) {
        char path[] = "/tmp/lkl-fx-stripe-XXXXXX";
        int fd = mkstemp(path);

        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, FX_PART_BYTES), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
    }
    set = (struct lkl_boot_stripe_set){ .size = 8 * FX_PART_BYTES, .part_count = 8, .stripe_bytes = 65536, .fds = fds };
    disk = (struct lkl_boot_disk){ .fd = 4, .flags = flags | LKL_BOOT_F_DISK_STRIPED, .size = 8 * FX_PART_BYTES, .stripe_sets = &set, .stripe_set_count = 1 };
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(d, 0, 1, 1024);
    g_booted = 1;
}

/* A plain 1 MiB disk (mock file 3) and, beside it, another on mock file 4. */
static void fx_two_disks(struct drv *d, struct drv *d2, lkl_u32 flags2)
{
    static struct lkl_boot_disk disk2;
    char path[] = "/tmp/lkl-fx-disk2-XXXXXX";
    int fd, id = -1;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, d), 0);
    fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK_EQ(unlink(path), 0);
    CHECK_EQ(ftruncate(fd, CAP_SECTORS * 512), 0);
    g_files[4] = (struct mock_file){ .real_fd = fd, .refs = 1 };
    disk2 = (struct lkl_boot_disk){ .fd = 4, .flags = flags2, .size = (size_t)CAP_SECTORS * 512 };
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk2, 1, &id), 0);
    drv_probe(d2, 1, 1, 1024);
}

static unsigned fx_used(struct drv *d) { return __atomic_load_n(&d->q[0].used->idx, __ATOMIC_ACQUIRE); }

static int fx_until(_Atomic long *v, long want, int ms)
{
    for (long until = now_ms() + ms; atomic_load(v) < want;) {
        if (now_ms() > until)
            return 0;
        usleep(500);
    }
    return 1;
}

static struct blkreq fx_req(struct drv *d, uint32_t type, uint64_t sector, uint32_t bytes, void **page)
{
    uint32_t len = bytes;
    struct blkreq r;

    *page = bytes != 0 ? arena_alloc(bytes) : NULL;
    r = blk_submit(d, type, sector, bytes != 0, page, &len, type == 0);
    drv_notify(d, 0);
    return r;
}

static void fx_read_now(struct drv *d, uint64_t sector, uint32_t bytes)
{
    void *p;
    const unsigned used = fx_used(d);
    struct blkreq r = fx_req(d, 0, sector, bytes, &p);

    CHECK(drv_wait_used(d, 0, used + 1, 5000));
    CHECK_EQ(*r.status, 0);
}

/* ---- the gate (some tests give it a small budget, which a few calls fill) ---------------------------------------------------------------------------------- */

/* Six stuck reads give their share back after about 50 ms: another file of the same disk is read meanwhile. */
static void t_fx_stuck_reads_age(void)
{
    struct drv d;
    void *p[7];

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_read_blocks = 6;
    fx_striped(&d, 0);
    for (int i = 0; i < 8; i++)
        fx_read_now(&d, (uint64_t)(8 + i) * 128, 4096);         /* each part's map loaded; offset 64 KiB in the part */
    const long reads = atomic_load(&g_read_calls);
    const unsigned used = fx_used(&d);

    atomic_store(&g_read_gate_off, 0);                          /* reads at offset 0 of a part never come back */
    for (int i = 0; i < 6; i++)
        (void)fx_req(&d, 0, (uint64_t)i * 128, 4096, &p[i]);
    CHECK(fx_until(&g_read_calls, reads + 6, 1000));
    struct blkreq r = fx_req(&d, 0, (8 + 6) * 128, 4096, &p[6]);
    CHECK(drv_wait_used(&d, 0, used + 1, 1000));
    CHECK_EQ(*r.status, 0);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 7, 5000));
    end();
    dev_blk_file_test_read_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* Wired console memory no longer cuts the disk to one read at a time. */
static void t_fx_no_wired_levels(void)
{
    extern unsigned dev_blk_file_test_wired __attribute__((weak));
    struct drv d;
    void *p[6];

    dev_blk_file_test_no_cap = 0;
    if (&dev_blk_file_test_wired != NULL)
        dev_blk_file_test_wired = (1700u << 20) >> 14;          /* 1700 MiB of the console's pool wired */
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    fx_read_now(&d, 15 * 128, 4096);
    const unsigned used = fx_used(&d);

    atomic_store(&g_host_reads_peak, 0);
    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < 6; i++)
        (void)fx_req(&d, 0, (uint64_t)i * 2 * 128, 4096, &p[i]);
    usleep(30000);
    CHECK(atomic_load(&g_host_reads_peak) >= 5);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 6, 5000));
    end();
    if (&dev_blk_file_test_wired != NULL)
        dev_blk_file_test_wired = 0;
    dev_blk_file_test_no_cap = 1;
}

/* A disk whose reads are all stuck does not hold up the first read of another, even before the stuck ones age. */
static void t_fx_disk_read_reserve(void)
{
    struct drv d, d2;
    void *p[6], *p2;

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_read_blocks = 6;
    fx_two_disks(&d, &d2, 0);
    fx_read_now(&d, 15 * 128, 4096);
    fx_read_now(&d2, 15 * 128, 4096);
    const long reads = atomic_load(&g_read_calls);
    const unsigned used = fx_used(&d), used2 = fx_used(&d2);

    atomic_store(&g_read_gate_min_bytes, 65536);
    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < 6; i++)
        (void)fx_req(&d, 0, (uint64_t)i * 2 * 128, 65536, &p[i]);
    CHECK(fx_until(&g_read_calls, reads + 6, 1000));
    struct blkreq r = fx_req(&d2, 0, 0, 4096, &p2);
    CHECK(drv_wait_used(&d2, 0, used2 + 1, 35));
    CHECK_EQ(*r.status, 0);
    atomic_store(&g_read_gate_off, -1);
    atomic_store(&g_read_gate_min_bytes, 0);
    CHECK(drv_wait_used(&d, 0, used + 6, 5000));
    end();
    dev_blk_file_test_read_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* A disk that has its whole read budget in the host, or loads a block map, takes nothing from another: the other's reads are in the host at once as well, whichever of
 * the two is the swap disk.  Before, the other had one read at a time, and none that needs a map. */
static void t_fx_disks_apart(void)
{
    enum { READS = 6 };
    struct drv d[2];
    void *p[2 * READS];

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_read_blocks = READS;
    for (int first = 0; first < 2; first++)
        for (int maps = 0; maps < 2; maps++) {
            const int n = maps ? 1 : READS;                     /* one map load at a time is a disk's own limit */
            unsigned used[2];

            g_fx_map_shift = maps ? 16 : 0;                     /* 16: every block its own map window */
            fx_two_disks(&d[0], &d[1], LKL_BOOT_F_DISK_SWAP);
            for (int i = 0; i < 2; i++) {
                fx_read_now(&d[i], 15 * 128, 4096);
                used[i] = fx_used(&d[i]);
            }
            const long reads = atomic_load(&g_read_calls);

            atomic_store(&g_read_gate_off, -2);
            for (int i = 0; i < n; i++)
                (void)fx_req(&d[first], 0, (uint64_t)i * 2 * 128, 4096, &p[i]);
            CHECK(fx_until(&g_read_calls, reads + n, 1000));
            for (int i = 0; i < n; i++)
                (void)fx_req(&d[!first], 0, (uint64_t)i * 2 * 128, 4096, &p[READS + i]);
            CHECK(fx_until(&g_read_calls, reads + 2 * n, 35));  /* before the first ones age */
            atomic_store(&g_read_gate_off, -1);
            for (int i = 0; i < 2; i++)
                CHECK(drv_wait_used(&d[i], 0, used[i] + (unsigned)n, 5000));
            end();
        }
    g_fx_map_shift = 0;
    dev_blk_file_test_read_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* Sony's list of files with block maps is full: a map load may drop another file's maps, and two at once can wait for each other for good.  Then the disks load maps one
 * at a time, but a stuck load keeps the others only until it ages, and reads whose map is there wait for nothing. */
static void t_fx_map_list_full(void)
{
    struct drv d, d2;
    void *p[3];

    dev_blk_file_test_no_cap = 0;
    g_fx_map_shift = 16;
    fx_two_disks(&d, &d2, LKL_BOOT_F_DISK_SWAP);
    g_fx_map_list[0] = g_fx_map_list[1];
    fx_read_now(&d, 15 * 128, 4096);
    fx_read_now(&d2, 15 * 128, 4096);
    const long reads = atomic_load(&g_read_calls);
    const unsigned used = fx_used(&d), used2 = fx_used(&d2);

    atomic_store(&g_read_gate_off, -2);
    (void)fx_req(&d2, 0, 128, 4096, &p[0]);
    CHECK(fx_until(&g_read_calls, reads + 1, 1000));
    (void)fx_req(&d, 0, 15 * 128, 4096, &p[1]);
    CHECK(fx_until(&g_read_calls, reads + 2, 35));
    (void)fx_req(&d, 0, 128, 4096, &p[2]);
    usleep(20000);
    CHECK_EQ(g_read_calls, reads + 2);
    CHECK(fx_until(&g_read_calls, reads + 3, 1000));
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 2, 5000));
    CHECK(drv_wait_used(&d2, 0, used2 + 1, 5000));
    end();
    g_fx_map_list[0] = 3;
    g_fx_map_shift = 0;
    dev_blk_file_test_no_cap = 1;
}

/* Root's writes, however many, leave swap its write slot. */
static void t_fx_write_class_reserve(void)
{
    struct drv d, d2;
    void *p[3];

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_write_blocks = 8;
    fx_two_disks(&d, &d2, LKL_BOOT_F_DISK_SWAP);
    fx_read_now(&d, 15 * 128, 4096);                            /* the maps are loaded: no write waits for the map buffer */
    fx_read_now(&d2, 15 * 128, 4096);
    const unsigned used = fx_used(&d), used2 = fx_used(&d2);

    atomic_store(&g_write_gate_file, 3);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < 2; i++)
        (void)fx_req(&d, 1, (uint64_t)i * 8 * 128, 4 * 65536, &p[i]);
    for (long until = now_ms() + 1000; atomic_load(&g_write_gate_entered) < 2 && now_ms() < until;)
        usleep(500);
    CHECK_EQ(g_write_gate_entered, 2);
    struct blkreq w = fx_req(&d2, 1, 0, 4096, &p[2]);
    CHECK(drv_wait_used(&d2, 0, used2 + 1, 35));
    CHECK_EQ(*w.status, 0);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 2, 5000));
    end();
    dev_blk_file_test_write_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* BFS's read-ahead is charged once per sequential stream, not once per read. */
static void t_fx_read_ahead_once(void)
{
    struct drv d;
    void *p[4];

    dev_blk_file_test_no_cap = 0;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    fx_read_now(&d, 0, 65536);
    const unsigned used = fx_used(&d);

    atomic_store(&g_host_reads_peak, 0);
    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < 4; i++)
        (void)fx_req(&d, 0, (uint64_t)(1 + i) * 128, 65536, &p[i]);
    usleep(30000);
    CHECK(atomic_load(&g_host_reads_peak) >= 3);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 4, 5000));
    end();
    dev_blk_file_test_no_cap = 1;
}

/* While other reads keep the disk busy, a read over three blocks goes to the host as single blocks, the last one first: Sony then reads nothing ahead of it. */
static void t_fx_busy_reads_backwards(void)
{
    struct drv d;
    void *p[2];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_no_read_cache = 0;
    const unsigned used = fx_used(&d);

    atomic_store(&g_read_gate_off, 10 * 65536);
    (void)fx_req(&d, 0, 10 * 128, 3 * 65536, &p[0]);
    for (long until = now_ms() + 1000; atomic_load(&g_read_calls) < 1 && now_ms() < until;)
        usleep(500);
    atomic_store(&g_max_read_len, 0);
    struct blkreq r = fx_req(&d, 0, 2 * 128 + 80, 118784, &p[1]);     /* the end of block 2, block 3, the start of block 4 */
    CHECK(drv_wait_used(&d, 0, used + 1, 2000));
    CHECK_EQ(*r.status, 0);
    CHECK(is_pat(p[1], 2 * 65536 + 40960, 118784));
    CHECK_EQ(g_read_calls, 4);
    CHECK_EQ(g_max_read_len, 65536);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 2, 5000));
    end();
}

/* No host call asks for more than the budget allows: reads eight blocks, writes four. */
static void t_fx_calls_cut(void)
{
    struct drv d;
    void *p;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_no_read_cache = 0;
    fx_read_now(&d, 0, 16 * 65536);
    CHECK_EQ(g_max_read_len, 8 * 65536);
    const unsigned used = fx_used(&d);
    struct blkreq w = fx_req(&d, 1, 8 * 128, 8 * 65536, &p);

    CHECK(drv_wait_used(&d, 0, used + 1, 5000));
    CHECK_EQ(*w.status, 0);
    for (int i = 0; i < atomic_load(&g_wlog_n); i++)
        CHECK(g_wlog[i].len <= 4 * 65536);
    end();
}

/* A file being written is held back from reads at the gate, not in Sony's file lock; a file loading a map likewise, and a write that needs a map waits for the slot. */
static void t_fx_reads_wait_for_busy_file(void)
{
    struct drv d;
    void *p[3];

    dev_blk_file_test_no_cap = 0;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    fx_read_now(&d, 15 * 128, 4096);
    long reads = atomic_load(&g_read_calls);
    unsigned used = fx_used(&d);

    atomic_store(&g_write_gate_off, -2);
    (void)fx_req(&d, 1, 0, 65536, &p[0]);
    for (long until = now_ms() + 1000; atomic_load(&g_write_gate_entered) < 1 && now_ms() < until;)
        usleep(500);
    (void)fx_req(&d, 0, 5 * 128, 4096, &p[1]);
    usleep(25000);
    CHECK_EQ(g_read_calls, reads);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 2, 5000));
    end();

    g_fx_map_shift = 16;                                        /* every block its own map window */
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    fx_read_now(&d, 0, 4096);
    reads = atomic_load(&g_read_calls);
    const long writes = atomic_load(&g_write_calls);
    used = fx_used(&d);
    atomic_store(&g_read_gate_off, 5 * 65536);
    (void)fx_req(&d, 0, 5 * 128, 4096, &p[0]);
    CHECK(fx_until(&g_read_calls, reads + 1, 1000));
    (void)fx_req(&d, 0, 0, 4096, &p[1]);                        /* its map is loaded, but the file is loading another */
    (void)fx_req(&d, 1, 9 * 128, 65536, &p[2]);                 /* needs the one map buffer */
    usleep(25000);
    CHECK_EQ(g_read_calls, reads + 1);
    CHECK_EQ(g_write_calls, writes);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 3, 5000));
    end();
    g_fx_map_shift = 0;
    dev_blk_file_test_no_cap = 1;
}

/* Without Sony's file system there are no block maps and no such lock.  One big file, written all the time, is read by many threads all over: before, each read waited until no
 * write ran, 50 ms at most, and they went to the disk one by one, so in the desktop check a page fault took up to a second behind the others.  Now eight are in the host at
 * once, beside a write that does not end. */
static void t_fx_no_bfs_no_file_rules(void)
{
    enum { READS = 8 };
    struct drv d;
    void *p[1 + READS];
    long quickest = 1000;

    dev_blk_file_test_no_cap = 0;
    g_ki.bfs_fbc_sync = NULL;
    g_fx_map_shift = 16;                                        /* every block its own map window */
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    const long reads = atomic_load(&g_read_calls);
    const unsigned used = fx_used(&d);

    atomic_store(&g_write_gate_off, -2);
    (void)fx_req(&d, 1, 0, 65536, &p[0]);
    for (long until = now_ms() + 1000; atomic_load(&g_write_gate_entered) < 1 && now_ms() < until;)
        usleep(500);
    atomic_store(&g_read_gate_off, -2);                         /* the reads stay in the host, too */
    for (int i = 0; i < READS; i++)
        (void)fx_req(&d, 0, (uint64_t)(2 + i) * 128, 4096, &p[1 + i]);
    CHECK(fx_until(&g_read_calls, reads + READS, 1000));
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + READS, 1000));
    for (int i = 0; i < 5; i++) {
        const long start = now_ms();

        fx_read_now(&d, (uint64_t)(2 + READS + i) * 128, 4096);
        quickest = now_ms() - start < quickest ? now_ms() - start : quickest;
    }
    CHECK(quickest < 40);
    CHECK_EQ(g_write_gate_entered, 1);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + READS + 6, 5000));
    end();
    g_fx_map_shift = 0;
    g_ki.bfs_fbc_sync = mock_bfs_sync;
    dev_blk_file_test_no_cap = 1;
}

/* An fsync takes a share of the write budget. */
static void t_fx_fsync_counted(void)
{
    struct drv d;
    void *p[3];

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_write_blocks = 8;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    const unsigned used = fx_used(&d);

    atomic_store(&g_fsync_delay_us, 300000);
    atomic_store(&g_write_gate_off, -2);
    (void)fx_req(&d, 4, 0, 0, &p[0]);
    for (long until = now_ms() + 1000; atomic_load(&g_fsync_active) < 1 && now_ms() < until;)
        usleep(500);
    for (int i = 0; i < 2; i++)
        (void)fx_req(&d, 1, (uint64_t)(1 + i * 5) * 128, 4 * 65536, &p[1 + i]);
    usleep(25000);
    CHECK_EQ(g_write_gate_entered, 1);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 3, 5000));
    atomic_store(&g_fsync_delay_us, 0);
    end();
    dev_blk_file_test_write_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* A long write fills the budget and another waits in line: an fsync is in the host at once all the same, not only when the first has given its share back after 50 ms. */
static void t_fx_fsync_goes_first(void)
{
    struct drv d;
    void *p[3];
    long best = 1000;

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_write_blocks = 4;
    for (int round = 0; round < 10 && best >= 30; round++) {       /* a busy machine may be late, but not every time */
        CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
        const unsigned used = fx_used(&d);

        atomic_store(&g_fsync_delay_us, 100000);
        atomic_store(&g_write_gate_off, -2);
        const long t0 = now_ms();
        for (int i = 0; i < 2; i++)
            (void)fx_req(&d, 1, (uint64_t)(1 + i * 5) * 128, 4 * 65536, &p[i]);
        for (long until = now_ms() + 1000; atomic_load(&g_write_gate_entered) < 1 && now_ms() < until;)
            usleep(200);
        (void)fx_req(&d, 4, 0, 0, &p[2]);
        while (atomic_load(&g_fsync_active) < 1 && now_ms() < t0 + 1000)
            usleep(200);
        if (now_ms() - t0 < best)
            best = now_ms() - t0;
        atomic_store(&g_write_gate_off, -1);
        CHECK(drv_wait_used(&d, 0, used + 3, 5000));
        atomic_store(&g_fsync_delay_us, 0);
        end();
    }
    CHECK(best < 30);
    dev_blk_file_test_write_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* A write waiting for a token stays in the queue, where later writes of its block join it. */
static void t_fx_token_before_pick(void)
{
    struct drv d;
    void *p[4];

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_write_blocks = 8;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    fx_read_now(&d, 15 * 128, 4096);
    const unsigned used = fx_used(&d);

    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < 2; i++)
        (void)fx_req(&d, 1, (uint64_t)(1 + i * 5) * 128, 4 * 65536, &p[i]);
    for (long until = now_ms() + 1000; atomic_load(&g_write_gate_entered) < 2 && now_ms() < until;)
        usleep(500);
    (void)fx_req(&d, 1, 12 * 128, 4096, &p[2]);
    usleep(10000);
    (void)fx_req(&d, 1, 12 * 128 + 8, 4096, &p[3]);
    usleep(10000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 4, 5000));
    CHECK_EQ(g_write_calls, 3);
    end();
    dev_blk_file_test_write_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* A read the cache holds is picked and answered while the disk's other reads wait for the host. */
static void t_fx_cached_read_at_pick(void)
{
    struct drv d;
    void *p[15];

    dev_blk_file_test_no_cap = 0;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_no_read_cache = 0;
    fx_read_now(&d, 15 * 128, 4096);
    const unsigned used = fx_used(&d);

    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < 14; i++)
        (void)fx_req(&d, 0, (uint64_t)i * 128, 65536, &p[i]);
    usleep(30000);
    (void)fx_req(&d, 0, 15 * 128 + 8, 4096, &p[14]);
    CHECK(drv_wait_used(&d, 0, used + 1, 500));
    CHECK(is_pat(p[14], 15 * 65536 + 4096, 4096));
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 15, 10000));
    end();
    dev_blk_file_test_no_cap = 1;
}

/* A read-back gets ahead of the younger urgent reads once a read waits for its block.  Striped disk: logical block i is in part i % 8 at 64 KiB * (i / 8). */
static void t_fx_readback_boost(void)
{
    struct drv d;
    void *p[10];
    int rb = -1, other = -1;

    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_read_blocks = 6;
    fx_striped(&d, 0);
    dev_blk_file_test_no_read_cache = 0;
    for (int i = 0; i < 8; i++)
        fx_read_now(&d, (uint64_t)(16 + i) * 128, 4096);        /* the maps */
    const unsigned used = fx_used(&d);
    const long reads = atomic_load(&g_read_calls);
    const int logged = atomic_load(&g_rlog_n);

    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < 5; i++)
        (void)fx_req(&d, 0, (uint64_t)i * 128, 4096, &p[i]);    /* offset 0 of parts 0..4 */
    (void)fx_req(&d, 0, 13 * 128, 4096, &p[5]);                 /* offset 64 KiB of part 5 */
    CHECK(fx_until(&g_read_calls, reads + 6, 1000));
    (void)fx_req(&d, 1, 15 * 128 + 8, 4096, &p[6]);             /* reads block 15 (part 7) back */
    usleep(5000);
    (void)fx_req(&d, 0, 14 * 128, 4096, &p[7]);                 /* part 6 */
    usleep(2000);
    (void)fx_req(&d, 0, 15 * 128 + 16, 4096, &p[8]);            /* waits for block 15 */
    usleep(5000);
    atomic_store(&g_read_gate_off, 0);                          /* only part 5's read returns: one block of the budget */
    CHECK(fx_until(&g_read_calls, reads + 8, 1000));
    for (int i = logged; i < atomic_load(&g_rlog_n); i++) {
        if (g_rlog[i] == (65536 | (long)(4 + 7) << 40) && rb < 0) rb = i;
        if (g_rlog[i] == (65536 | (long)(4 + 6) << 40) && other < 0) other = i;
    }
    CHECK(rb >= 0 && other >= 0 && rb < other);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 9, 5000));
    end();
    dev_blk_file_test_read_blocks = 0;
    dev_blk_file_test_no_cap = 1;
}

/* Below the pool's reserve no host call starts (it would sleep in Sony's vm_wait until far more pages are free). */
static void t_fx_pool_short_waits(void)
{
    struct drv d;
    void *p;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    const long reads = atomic_load(&g_read_calls);
    const unsigned used = fx_used(&d);

    __atomic_store_n(&g_fx_d0[0], 100, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_fx_d0[3], 899, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_fx_d0[2], 206, __ATOMIC_SEQ_CST);
    struct blkreq r = fx_req(&d, 0, 0, 4096, &p);
    usleep(100000);
    CHECK_EQ(g_read_calls, reads);
    __atomic_store_n(&g_fx_d0[0], 400, __ATOMIC_SEQ_CST);
    CHECK(drv_wait_used(&d, 0, used + 1, 1000));
    CHECK_EQ(*r.status, 0);
    memset(g_fx_d0, 0, sizeof(g_fx_d0));
    end();
}

/* A failed read is answered after a bounded probe, not one read of every part. */
static void t_fx_probe_bounded(void)
{
    struct drv d;
    void *p;

    fx_striped(&d, 0);
    const long reads = atomic_load(&g_read_calls);
    const unsigned used = fx_used(&d);

    g_inj_read = (struct inject){ .err = 5, .count = 1000 };
    struct blkreq r = fx_req(&d, 0, 0, 4096, &p);
    CHECK(drv_wait_used(&d, 0, used + 1, 5000));
    CHECK_EQ(*r.status, 1);
    CHECK(atomic_load(&g_read_calls) - reads <= 10);
    g_inj_read = (struct inject){ 0 };
    end();
}

/* ---- FLUSH and durability -------------------------------------------------------------------------------------------------------------------------------- */

/* No write is followed by an fsync of its own: BFS writes are on the drive when they return. */
static void t_fx_no_trim(void)
{
    extern int dev_blk_file_test_trim_bytes __attribute__((weak));
    struct drv d;
    void *p;

    if (&dev_blk_file_test_trim_bytes != NULL)
        dev_blk_file_test_trim_bytes = 3 * 65536;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    for (int i = 0; i < 10; i++) {
        const unsigned used = fx_used(&d);

        (void)fx_req(&d, 1, (uint64_t)i * 128, 65536, &p);
        CHECK(drv_wait_used(&d, 0, used + 1, 5000));
    }
    CHECK_EQ(g_fsync_calls, 0);
    end();
    if (&dev_blk_file_test_trim_bytes != NULL)
        dev_blk_file_test_trim_bytes = 0;
}

/* A FLUSH syncs the parts where a write may have filled a hole, and flushes the drive once for the rest. */
static void t_fx_flush_syncs_holes_only(void)
{
    struct drv d;
    void *p;

    fx_striped(&d, 0);
    dev_blk_file_test_assume_allocated = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 4; i++) {
            const unsigned used = fx_used(&d);

            (void)fx_req(&d, 1, (uint64_t)i * 128, 65536, &p);
            CHECK(drv_wait_used(&d, 0, used + 1, 5000));
        }
        const long fsyncs = atomic_load(&g_fsync_calls);

        CHECK_EQ(flush_now(&d), 0);
        if (pass == 1)
            CHECK_EQ(atomic_load(&g_fsync_calls) - fsyncs, 1);
    }
    end();
}

/* A write issued after a FLUSH is not held behind it. */
static void t_fx_writes_pass_flush(void)
{
    struct drv d;
    void *p[3];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    const unsigned used = fx_used(&d);

    atomic_store(&g_fsync_delay_us, 400000);
    struct blkreq f = fx_req(&d, 4, 0, 0, &p[0]);
    for (long until = now_ms() + 1000; atomic_load(&g_fsync_active) < 1 && now_ms() < until;)
        usleep(500);
    struct blkreq w = fx_req(&d, 1, 4 * 128, 65536, &p[1]);
    CHECK(drv_wait_used(&d, 0, used + 1, 150));
    CHECK_EQ(*w.status, 0);
    CHECK(drv_wait_used(&d, 0, used + 2, 5000));
    CHECK_EQ(*f.status, 0);
    atomic_store(&g_fsync_delay_us, 0);
    end();
}

/* ---- teardown, locks, BFS limit, reset --------------------------------------------------------------------------------------------------------------------- */

static _Atomic int g_fx_join_fails, g_fx_joined;
static int fx_join_times_out(lkl_thread_t t)
{
    if (atomic_fetch_add(&g_fx_join_fails, 1) < 3)
        return -1;                                              /* the host gave up waiting: the thread still runs */
    int r = mock_thread_join(t);
    atomic_fetch_add(&g_fx_joined, 1);
    return r;
}

/* Teardown waits for every worker, however often a join gives up. */
static void t_fx_join_until_gone(void)
{
    struct drv d;

    g_ops.thread_join = fx_join_times_out;
    atomic_store(&g_fx_join_fails, 0);
    atomic_store(&g_fx_joined, 0);
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    const long workers = atomic_load(&g_threads_live);
    fx_read_now(&d, 0, 4096);
    end();
    CHECK(atomic_load(&g_fx_joined) >= workers - 1);            /* all of the disk's workers (one of the threads is the irq thread's) */
    g_ops.thread_join = mock_thread_join;
}

/* "synced" is printed only once the last fsync has returned, however long it takes. */
static void t_fx_synced_after_fsync(void)
{
    struct drv d;
    void *p;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    (void)fx_req(&d, 1, 0, 65536, &p);
    CHECK(drv_wait_used(&d, 0, 1, 5000));
    g_log[0] = 0;
    atomic_store(&g_synced_early, 0);
    atomic_store(&g_fsync_delay_us, 10500000);
    end();
    atomic_store(&g_fsync_delay_us, 0);
    CHECK_EQ(g_synced_early, 0);
    CHECK(strstr(g_log, "ps5: blk shutdown synced") != NULL);
}

/* The sync locks cannot unwind their holder when the core dies. */
static void t_fx_sync_locks_nounwind(void)
{
    struct drv d;

    atomic_store(&g_mutex_nounwind, 0);
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    CHECK(atomic_load(&g_mutex_nounwind) >= 2);                 /* the part's fsync lock and the bitmap-sync lock */
    end();
}

/* BFS's 128-file limit is raised to 256 while a disk exists. */
static void t_fx_bfs_map_limit(void)
{
    struct drv d;

    CHECK_EQ(g_fx_map_list[1], 128);
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    CHECK_EQ(g_fx_map_list[1], 256);
    end();
    CHECK_EQ(g_fx_map_list[1], 128);
    CHECK_EQ(g_fx_map_list[0], 3);
}

/* A reset device forgets the live-page bitmap of the driver that is gone. */
static void t_fx_reset_forgets_swapmap(void)
{
    struct drv d;
    uint64_t *map;
    uint32_t maplen = 8 * ((CAP_SECTORS / 8 + 63) / 64);
    void *mb, *p;
    uint8_t *got;

    g_drv_decline = T_DECLINE_VENDOR & ~(1ull << T_BLK_F_SWAPMAP);
    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    map = arena_alloc(maplen);
    memset(map, 0, maplen);
    mb = map;
    CHECK_EQ(blk_do(&d, T_BLK_TYPE_SWAPMAP, 0, 1, &mb, &maplen, 0, NULL), 0);
    CHECK_EQ(mmio_w(&d, 0x070, 0), 0);
    drv_probe(&d, 0, 1, 1024);
    const unsigned used = fx_used(&d);
    struct blkreq w = fx_req(&d, 1, 7 * 128, 4096, &p);

    CHECK(drv_wait_used(&d, 0, used + 1, 5000));
    CHECK_EQ(*w.status, 0);
    got = file_bytes(7 * 65536 + 4096, 4096);
    CHECK(got[0] == pat(7 * 65536 + 4096) && got[4095] == pat(7 * 65536 + 8191));
    free(got);
    end();
    g_drv_decline = T_DECLINE_VENDOR;
}

#ifdef WB_TESTS
extern int dev_blk_test_no_layout;

/* ---- the swap layout and write retries ------------------------------------------------------------------------------------------------------------------- */

static uint8_t fx_fill(unsigned page, unsigned gen) { return (uint8_t)(page * 37 + gen * 11 + 1); }

static void fx_swap_write(struct drv *d, unsigned page, unsigned pages, const unsigned *gen)
{
    void *p = arena_alloc(pages * 4096);
    uint32_t len = pages * 4096;

    for (unsigned i = 0; i < pages; i++)
        memset((uint8_t *)p + i * 4096, fx_fill(page + i, gen[page + i]), 4096);
    CHECK_EQ(blk_do(d, 1, (uint64_t)page * 8, 1, &p, &len, 0, NULL), 0);
}

static int fx_swap_check(struct drv *d, unsigned page, unsigned gen)
{
    void *p = arena_alloc(4096);
    uint32_t len = 4096;
    int st = blk_do(d, 0, (uint64_t)page * 8, 1, &p, &len, 1, NULL);

    if (st == 0)
        CHECK(is_fill(p, 4096, fx_fill(page, gen)));
    return st;
}

/* Scattered swap pages are appended into whole 64 KiB blocks: two host writes for 32 pages, none read back. */
static void t_fx_swap_appends(void)
{
    dev_blk_test_no_layout = 0;
    static unsigned gen[256];
    struct drv d;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    memset(gen, 0, sizeof(gen));
    for (unsigned i = 0; i < 32; i++)
        fx_swap_write(&d, (i * 37) % 256, 1, gen);
    for (long until = now_ms() + 2000; atomic_load(&g_write_calls) < 2 && now_ms() < until;)
        usleep(500);
    usleep(20000);
    CHECK_EQ(g_write_calls, 2);
    CHECK(g_wlog[0].len == 65536 && g_wlog[1].len == 65536);
    for (unsigned i = 0; i < 32; i++)
        CHECK_EQ(fx_swap_check(&d, (i * 37) % 256, 0), 0);
    end();
    dev_blk_test_no_layout = 1;
}

/* Random writes, frees and reads on a striped swap disk, far past its size: segments fill holes once none is empty, and every live page reads back byte exact. */
static void t_fx_swap_model(void)
{
    dev_blk_test_no_layout = 0;
    enum { PAGES = 8 * FX_PART_BYTES / 4096, OPS = 6000 };
    static unsigned gen[PAGES], live[PAGES];
    struct drv d;
    uint64_t *map, x = 0x243f6a8885a308d3ull;
    uint32_t maplen = 8 * ((PAGES + 63) / 64);
    void *mb;

    g_drv_decline = T_DECLINE_VENDOR & ~(1ull << T_BLK_F_SWAPMAP);
    fx_striped(&d, LKL_BOOT_F_DISK_SWAP);
    map = arena_alloc(maplen);
    memset(map, 0, maplen);
    mb = map;
    CHECK_EQ(blk_do(&d, T_BLK_TYPE_SWAPMAP, 0, 1, &mb, &maplen, 0, NULL), 0);
    memset(gen, 0, sizeof(gen));
    memset(live, 0, sizeof(live));
    for (unsigned op = 0; op < OPS; op++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        const unsigned page = (unsigned)(x >> 8) % PAGES, n = 1 + (unsigned)(x >> 40) % 16;
        const size_t mark = g_arena_off;

        if (op % 100 < 55) {
            const unsigned pages = page + n <= PAGES ? n : PAGES - page;

            for (unsigned i = 0; i < pages; i++) {
                gen[page + i]++;
                live[page + i] = 1;
            }
            fx_swap_write(&d, page, pages, gen);
        } else if (op % 100 < 75) {
            for (unsigned i = 0; i < 4 * n && page + i < PAGES; i++) {
                swap_free_page(map, page + i);
                live[page + i] = 0;
            }
        } else if (live[page]) {
            CHECK_EQ(fx_swap_check(&d, page, gen[page]), 0);
        }
        g_arena_off = mark;                                     /* every request above has completed */
    }
    for (unsigned i = 0; i < PAGES; i++) {
        const size_t mark = g_arena_off;

        if (live[i])
            CHECK_EQ(fx_swap_check(&d, i, gen[i]), 0);
        g_arena_off = mark;
    }
    end();
    g_drv_decline = T_DECLINE_VENDOR;
    dev_blk_test_no_layout = 1;
}

/* A large swap write does not wait for a part with a read in flight. */
static void t_fx_swap_large_write_not_blocked(void)
{
    dev_blk_test_no_layout = 0;
    static unsigned gen[512];
    struct drv d;
    void *p, *q;

    fx_striped(&d, LKL_BOOT_F_DISK_SWAP);
    memset(gen, 0, sizeof(gen));
    for (unsigned i = 0; i < 4; i++)
        fx_swap_write(&d, i * 16, 16, gen);
    for (long until = now_ms() + 2000; atomic_load(&g_write_calls) < 4 && now_ms() < until;)
        usleep(500);
    const unsigned used = fx_used(&d);

    atomic_store(&g_read_gate_off, -2);
    (void)fx_req(&d, 0, 0, 4096, &p);
    usleep(20000);
    struct blkreq w = fx_req(&d, 1, 128 * 8, 256u << 10, &q);
    CHECK(drv_wait_used(&d, 0, used + 1, 1000));
    CHECK_EQ(*w.status, 0);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, used + 2, 5000));
    end();
    dev_blk_test_no_layout = 1;
}

/* A failed swap write is retried; one that keeps failing loses its own pages alone. */
static void t_fx_swap_write_errors(void)
{
    dev_blk_test_no_layout = 0;
    static unsigned gen[256];
    struct drv d;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    memset(gen, 0, sizeof(gen));
    g_inj_write = (struct inject){ .err = 5, .count = 1 };
    fx_swap_write(&d, 0, 16, gen);
    for (long until = now_ms() + 2000; atomic_load(&g_write_calls) < 2 && now_ms() < until;)
        usleep(500);
    usleep(50000);
    for (unsigned i = 0; i < 16; i++)
        CHECK_EQ(fx_swap_check(&d, i, 0), 0);
    g_inj_write = (struct inject){ .err = 5, .count = 3 };
    fx_swap_write(&d, 32, 16, gen);
    for (long until = now_ms() + 2000; atomic_load(&g_write_calls) < 5 && now_ms() < until;)
        usleep(500);
    usleep(50000);
    CHECK_EQ(fx_swap_check(&d, 32, 0), 1);
    CHECK_EQ(fx_swap_check(&d, 47, 0), 1);
    for (unsigned i = 0; i < 16; i++)
        CHECK_EQ(fx_swap_check(&d, i, 0), 0);
    gen[32] = 1;
    fx_swap_write(&d, 32, 1, gen);
    CHECK_EQ(fx_swap_check(&d, 32, 1), 0);
    end();
    dev_blk_test_no_layout = 1;
}

/* A failed write of data already acknowledged is retried: a transient error loses nothing. */
static void t_fx_root_write_retried(void)
{
    struct drv d;
    void *p;
    uint8_t *got;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    g_inj_write = (struct inject){ .err = 5, .count = 1 };
    struct blkreq w = fx_req(&d, 1, 8, 4096, &p);
    CHECK(drv_wait_used(&d, 0, 1, 5000));
    CHECK_EQ(*w.status, 0);
    CHECK_EQ(flush_now(&d), 0);
    got = file_bytes(4096, 4096);
    CHECK(is_fill(got, 4096, 0));
    free(got);
    end();
}
#endif
