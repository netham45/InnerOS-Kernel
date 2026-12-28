/*
 * dev_blk_stripe_batch_host.inc - multi-block host writes on striped disks (docs/PS5_BLK_WRITEBACK.md "Multi-block host writes"), included by dev_blk_host.c.
 *
 * BFS allocates a hole of a sparse part file per host call, so a call that carries several 64 KiB blocks of one part file is far cheaper than the same blocks in
 * separate calls.  These tests hold one write of a part inside its host call (the gate), queue writes behind it and release it: the picked write must then take every
 * queued write that is file-adjacent in its part (a 1 MiB stripe: blocks of one stripe; a 64 KiB stripe: stripe k and k+parts) in one pwritev, never across a FLUSH,
 * never past an older conflicting write it left behind, never mixing FUA with non-FUA, and with the newest data winning.  The mock logs every host write in g_wlog.
 */

#define SB_PARTS 8

struct sb {
    struct drv d;
    int fd[SB_PARTS];
    uint64_t part_bytes;
};

static void sb_open_queues(struct sb *s, uint64_t set_bytes, uint32_t stripe, int queues)
{
    lkl_s32 fds[SB_PARTS];
    struct lkl_boot_stripe_set set = { .size = set_bytes, .part_count = SB_PARTS, .stripe_bytes = stripe, .fds = fds };
    struct lkl_boot_disk disk = { .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED, .size = set_bytes, .stripe_sets = &set, .stripe_set_count = 1 };
    char path[] = "/tmp/lkl-stripe-batch-XXXXXX";
    int id = -1;

    reset_mocks();
    s->part_bytes = set_bytes / SB_PARTS;
    for (int i = 0; i < SB_PARTS; i++) {
        int fd = mkstemp(path);

        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, (off_t)s->part_bytes), 0);              /* sparse, like a launcher part file */
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        s->fd[i] = fd;
        memcpy(path, "/tmp/lkl-stripe-batch-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, (lkl_u32)queues, &id), 0);
    g_drv_decline = 0;                                              /* negotiate FUA: the order test sends a FUA write */
    drv_probe(&s->d, 0, queues, 1024);
    g_drv_decline = T_DECLINE_VENDOR;
    g_booted = 1;
}

static void sb_open(struct sb *s, uint64_t set_bytes, uint32_t stripe)
{
    sb_open_queues(s, set_bytes, stripe, 1);
}

static void sb_close(struct sb *s)
{
    end();
    for (int i = 0; i < SB_PARTS; i++) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(s->fd[i]);
        g_files[4 + i].real_fd = -1;
    }
}

/* A write of `bytes` at byte `at` of the disk, every byte `fill`. */
static struct blkreq sb_put(struct sb *s, uint64_t at, uint32_t bytes, int fill, int fua)
{
    uint8_t *buf = arena_alloc(bytes);
    void *bb[1] = { buf };
    uint32_t bl[1] = { bytes };

    memset(buf, fill, bytes);
    return blk_submit(&s->d, 1 | (fua ? 1u << 30 : 0), at / 512, 1, bb, bl, 0);
}

/* Wait until the host write of `off` in part file `file` is held in its call, with the other writes of the part queued behind it. */
static void sb_hold(struct sb *s, int file, long off, uint64_t at)
{
    atomic_store(&g_write_gate_file, 4 + file);
    atomic_store(&g_write_gate_off, off);
    (void)sb_put(s, at, 65536, 0x5a, 0);
    drv_notify(&s->d, 0);
    wait_gate(1);
}

static void sb_wait(struct blkreq *r, int n)
{
    for (int i = 0; i < n; i++) {
        for (int w = 0; w < 5000 && *r[i].status == 0xaa; w++)
            usleep(1000);
        CHECK_EQ(*r[i].status, 0);
    }
}

static int wlog_index(int file, long off, long len)
{
    int n = atomic_load(&g_wlog_n);

    for (int i = 0; i < n && i < WLOG_MAX; i++)
        if (g_wlog[i].file == 4 + file && g_wlog[i].off == off && g_wlog[i].len == len)
            return i;
    return -1;
}

static void sb_check(struct sb *s, int file, long off, uint32_t bytes, int fill)
{
    uint8_t *got = malloc(bytes);

    CHECK_EQ(pread(s->fd[file], got, bytes, off), (ssize_t)bytes);
    for (uint32_t i = 0; i < bytes; i++)
        if (got[i] != (uint8_t)fill) {
            CHECK_EQ(got[i], (uint8_t)fill);
            break;
        }
    free(got);
}

/* 1 MiB stripe: four consecutive 64 KiB blocks of one stripe, queued behind a busy part, are one 256 KiB host write of four vectors. */
static void t_stripe_1m_blocks_share_a_call(void)
{
    struct sb s;
    struct blkreq w[5];

    sb_open(&s, 16u << 20, 1u << 20);               /* 8 parts of 2 MiB: stripe 8 is part 0 at file offset 1 MiB */
    sb_hold(&s, 0, 1l << 20, 8ull << 20);
    for (int i = 0; i < 4; i++)
        w[i] = sb_put(&s, (uint64_t)i * 65536, 65536, 0xa0 + i, 0);
    w[4] = sb_put(&s, 1ull << 20, 65536, 0xb1, 0);  /* part 1: its own call, unaffected */
    drv_notify(&s.d, 0);
    usleep(50000);
    atomic_store(&g_write_gate_off, -1);
    sb_wait(w, 5);
    CHECK_EQ(flush_now(&s.d), 0);
    CHECK_EQ(g_write_calls, 3);                     /* the held write, the four-block call, part 1 */
    CHECK(wlog_index(0, 0, 262144) >= 0);
    CHECK_EQ(wlog_index(0, 65536, 65536), -1);
    CHECK_EQ(g_max_write_iovs, 4);
    for (int i = 0; i < 4; i++)
        sb_check(&s, 0, i * 65536, 65536, 0xa0 + i);
    sb_check(&s, 1, 0, 65536, 0xb1);
    sb_close(&s);
}

/* A FLUSH between adjacent writes splits them: nothing batches across it. */
static void t_stripe_1m_flush_splits_calls(void)
{
    struct sb s;
    struct blkreq w[3], f;

    sb_open(&s, 16u << 20, 1u << 20);
    sb_hold(&s, 0, 1l << 20, 8ull << 20);
    w[0] = sb_put(&s, 0, 65536, 0x11, 0);
    w[1] = sb_put(&s, 65536, 65536, 0x12, 0);
    f = blk_submit(&s.d, 4, 0, 0, NULL, NULL, 0);
    w[2] = sb_put(&s, 131072, 65536, 0x13, 0);
    drv_notify(&s.d, 0);
    usleep(50000);
    atomic_store(&g_write_gate_off, -1);
    sb_wait(w, 3);
    sb_wait(&f, 1);
    CHECK_EQ(g_write_calls, 3);
    CHECK(wlog_index(0, 0, 131072) >= 0);
    CHECK(wlog_index(0, 131072, 65536) >= 0);
    CHECK(wlog_index(0, 0, 131072) < wlog_index(0, 131072, 65536));
    sb_check(&s, 0, 0, 65536, 0x11);
    sb_check(&s, 0, 65536, 65536, 0x12);
    sb_check(&s, 0, 131072, 65536, 0x13);
    sb_close(&s);
}

/* 64 KiB stripes (an existing install): stripes k, k+8, k+16 and k+24 are file-adjacent in part 0, whatever order they were queued in; a gap ends the call. */
static void t_stripe_64k_same_part_adjacent(void)
{
    struct sb s;
    struct blkreq w[6];
    const uint64_t K = 65536;

    sb_open(&s, 8u << 20, 65536);                   /* 128 stripes, part p holds stripes p, p+8, ...: stripe 64 is part 0 at 512 KiB */
    sb_hold(&s, 0, 512l << 10, 64 * K);
    w[0] = sb_put(&s, 0 * K, 65536, 0xc0, 0);       /* part 0 file offset 0 */
    w[1] = sb_put(&s, 24 * K, 65536, 0xc3, 0);      /* offset 192 KiB: not touching yet */
    w[2] = sb_put(&s, 8 * K, 65536, 0xc1, 0);       /* 64 KiB */
    w[3] = sb_put(&s, 16 * K, 65536, 0xc2, 0);      /* 128 KiB */
    w[4] = sb_put(&s, 40 * K, 65536, 0xc5, 0);      /* 320 KiB: a block is missing between, so its own call */
    w[5] = sb_put(&s, 1 * K, 65536, 0xd1, 0);       /* part 1 */
    drv_notify(&s.d, 0);
    usleep(50000);
    atomic_store(&g_write_gate_off, -1);
    sb_wait(w, 6);
    CHECK_EQ(flush_now(&s.d), 0);
    CHECK_EQ(g_write_calls, 4);                     /* held write, the four-block call, offset 320 KiB, part 1 */
    CHECK(wlog_index(0, 0, 262144) >= 0);
    CHECK(wlog_index(0, 327680, 65536) >= 0);
    CHECK_EQ(g_max_write_iovs, 4);
    sb_check(&s, 0, 0, 65536, 0xc0);
    sb_check(&s, 0, 65536, 65536, 0xc1);
    sb_check(&s, 0, 131072, 65536, 0xc2);
    sb_check(&s, 0, 196608, 65536, 0xc3);
    sb_check(&s, 0, 327680, 65536, 0xc5);
    sb_check(&s, 1, 0, 65536, 0xd1);
    sb_close(&s);
}

/* Ordering.  A FUA write cannot share a non-FUA call, so it is left behind by the first call; the newer non-FUA write to its block (same sectors) must then stay behind it
 * (blocks 0 and 1 go first, then the FUA write alone, then the newer write with the writes file-adjacent to it).  Two small writes to one block that are taken together
 * keep issue order, the newest data winning. */
static void t_stripe_64k_order_and_newest_wins(void)
{
    struct sb s;
    struct blkreq w[7];
    const uint64_t K = 65536;

    sb_open(&s, 8u << 20, 65536);
    sb_hold(&s, 0, 512l << 10, 64 * K);
    w[0] = sb_put(&s, 0 * K, 65536, 0x21, 0);
    w[1] = sb_put(&s, 16 * K, 65536, 0x22, 1);      /* FUA: left behind by the non-FUA call */
    w[2] = sb_put(&s, 16 * K, 65536, 0x23, 0);      /* newer, same block: must stay behind w[1] */
    w[3] = sb_put(&s, 8 * K, 65536, 0x24, 0);       /* taken */
    w[4] = sb_put(&s, 32 * K, 4096, 0x25, 0);       /* offset 256 KiB: older of two writes to one block... */
    w[5] = sb_put(&s, 32 * K, 4096, 0x26, 0);       /* ...newer, same sectors */
    w[6] = sb_put(&s, 24 * K, 65536, 0x27, 0);      /* offset 192 KiB: makes 256 KiB touch (not 128: w[1] stays) */
    drv_notify(&s.d, 0);
    usleep(50000);
    atomic_store(&g_write_gate_off, -1);
    sb_wait(w, 7);
    CHECK_EQ(flush_now(&s.d), 0);
    CHECK_EQ(g_write_calls, 4);                     /* held write, blocks 0-1, the FUA write, then blocks 2-4 */
    CHECK(wlog_index(0, 0, 131072) >= 0);
    CHECK(wlog_index(0, 131072, 65536) >= 0);       /* the FUA write alone */
    CHECK(wlog_index(0, 131072, 196608) >= 0);      /* the newer write took 192 KiB and the block at 256 KiB */
    CHECK(wlog_index(0, 0, 131072) < wlog_index(0, 131072, 65536));
    CHECK(wlog_index(0, 131072, 65536) < wlog_index(0, 131072, 196608));
    sb_check(&s, 0, 0, 65536, 0x21);
    sb_check(&s, 0, 65536, 65536, 0x24);
    sb_check(&s, 0, 131072, 65536, 0x23);           /* the newer write won the block */
    sb_check(&s, 0, 196608, 65536, 0x27);
    {
        uint8_t got[4096];

        CHECK_EQ(pread(s.fd[0], got, sizeof(got), 262144), (ssize_t)sizeof(got));
        CHECK_EQ(got[0], 0x26);                     /* newest of the two small writes won */
        CHECK_EQ(got[4095], 0x26);
    }
    sb_close(&s);
}

/* Host call shape of a sequential 64 KiB write stream (DEV_BLK_STRIPE_BENCH=<MiB>): calls and average size per MiB with a 64 KiB and a 1 MiB stripe, 32 writes in
 * flight, every host write 2 ms long.  This run is the call-count evidence; it asserts nothing. */
static void t_stripe_call_shape_bench(unsigned mib)
{
    static const uint32_t stripes[2] = { 65536, 1u << 20 };

    for (int k = 0; k < 2; k++) {
        struct sb s;
        const unsigned writes = mib * 16;
        uint8_t *payload;

        sb_open(&s, (uint64_t)(mib < 64 ? 64 : mib) << 20, stripes[k]);
        payload = arena_alloc(65536);
        memset(payload, 0x6d, 65536);
        atomic_store(&g_write_delay_all_us, 2000);
        for (unsigned base = 0; base < writes; base += 32) {
            struct blkreq w[32];

            for (unsigned i = 0; i < 32 && base + i < writes; i++) {
                void *bb[1] = { payload };
                uint32_t bl[1] = { 65536 };

                w[i] = blk_submit(&s.d, 1, (uint64_t)(base + i) * 128, 1, bb, bl, 0);
            }
            drv_notify(&s.d, 0);
            sb_wait(w, writes - base < 32 ? (int)(writes - base) : 32);
        }
        CHECK_EQ(flush_now(&s.d), 0);
        {
            long calls = atomic_load(&g_write_calls), bytes = 0;

            for (int i = 0; i < atomic_load(&g_wlog_n) && i < WLOG_MAX; i++)
                bytes += g_wlog[i].len;
            printf("stripe-bench stripe=%uKiB written=%uMiB host_pwritev_calls=%ld calls_per_MiB=%.2f avg_call_KiB=%.1f max_iovs=%d\n",
                   stripes[k] >> 10, mib, calls, (double)calls / mib, calls ? (double)bytes / calls / 1024 : 0.0,
                   atomic_load(&g_max_write_iovs));
        }
        sb_close(&s);
    }
}

/* Eight queues.  Younger writes wait for the oldest one that is not admitted yet: they may not use up what it needs to be admitted, or none of them ever runs.  They wait because it
 * lies ahead of them in the same part file, or (`read`) because the first of them has to wait for a read that has to wait for it. */
static void t_oldest_parked_write_is_admitted(int read)
{
    enum { NQ = 8, HELD = 6 };
    struct sb s;
    struct blkreq held[HELD], oldest, young[NQ - 1], rd;
    const uint64_t first = read ? 16 * 2048 - 512 : 0;               /* 1280 KiB; with a read they end at 17 MiB, where the younger ones begin */
    void *bb[2];
    uint32_t bl[2] = { 1u << 20, 262144 }, half = 524288;

    sb_open_queues(&s, 512u << 20, 1u << 20, NQ);
    bb[0] = bb[1] = arena_alloc(1u << 20);
    memset(bb[0], 0x33, 1u << 20);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < HELD; i++)                                  /* they take the admission budget, in other part files */
        held[i] = blk_submit_q(&s.d, NQ - 1, 1, (uint64_t)(256 + 8 * i + 2 + i % 5) * 2048, 2, bb, bl, 0);
    drv_notify(&s.d, NQ - 1);
    wait_gate(1);
    oldest = blk_submit_q(&s.d, NQ - 1, 1, first, 2, bb, bl, 0);
    drv_notify(&s.d, NQ - 1);
    if (read) {
        void *to = arena_alloc(half);

        rd = blk_submit_q(&s.d, NQ - 1, 0, 16 * 2048 + 1536, 1, &to, &half, 1);
        drv_notify(&s.d, NQ - 1);
        usleep(5000);
    }
    for (int i = 0; i < NQ - 1; i++) {
        young[i] = blk_submit_q(&s.d, i, 1, (uint64_t)(read ? 17 + 8 * i : 8 * (i + 1)) * 2048, 1, bb, bl, 0);
        drv_notify(&s.d, i);
    }
    usleep(20000);
    atomic_store(&g_write_gate_off, -1);
    for (int i = 0; i < 12000 && *oldest.status == 0xaa; i++)
        usleep(1000);
    CHECK_EQ(*oldest.status, 0);
    if (*oldest.status == 0) {
        sb_wait(held, HELD);
        sb_wait(young, NQ - 1);
        if (read)
            sb_wait(&rd, 1);
        sb_close(&s);
    } else {
        printf("the disk has stopped for good\n");
        fflush(stdout);
        _exit(1);
    }
}
