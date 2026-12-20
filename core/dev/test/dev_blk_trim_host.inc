/*
 * dev_blk_trim_host.inc - the host-dirty bound of a swap disk (dev_blk_file.c file_trim_dirty), included by dev_blk_host.c after the BFS sync tests.
 *
 * A swap disk never sees a guest FLUSH, so its host writes stay in Sony's buffer cache until BFS writes them (BL4 load: 370-420 MiB of swap, unsynced for 2+ minutes, beside a
 * ~600 MiB flexible-memory budget).  The writer that takes the disk's host writes past the trim line fsyncs the parts with unsynced writes; a root disk is trimmed the same way (BFS ignores O_DIRECT on writes: 7 GB of shader-replay writes at 30-50 MiB/s between the guest's FLUSHes filled the host's free pages).
 * The line is 3 blocks (192 KiB) here (dev_blk_file_test_trim_bytes); the mock disk is one part.
 */
extern int dev_blk_file_test_trim_bytes;

/* One whole 64 KiB block per request: nothing is synced before the line, one fsync when a write reaches it, the count starts again afterwards. */
static void t_swap_dirty_trim(void)
{
    struct drv d; int used;

    dev_blk_file_test_trim_bytes = 3 * 65536;
    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    CHECK_EQ(hole_write(&d, 0, 1, 0x61, &used), 0);
    CHECK_EQ(hole_write(&d, 1, 1, 0x62, &used), 0);
    CHECK_EQ(g_fsync_calls, 0);                                          /* 128 KiB: under the line */
    CHECK_EQ(hole_write(&d, 2, 1, 0x63, &used), 0);
    CHECK_EQ(g_fsync_calls, 1);                                          /* 192 KiB: the line; the one part is synced */
    CHECK_EQ(hole_write(&d, 3, 1, 0x64, &used), 0);
    CHECK_EQ(hole_write(&d, 4, 1, 0x65, &used), 0);
    CHECK_EQ(g_fsync_calls, 1);                                          /* the count restarted: 128 KiB */
    CHECK_EQ(hole_write(&d, 5, 1, 0x66, &used), 0);
    CHECK_EQ(g_fsync_calls, 2);
    CHECK_EQ(flush_now(&d), 0);                                          /* nothing unsynced: a FLUSH finds the part clean */
    CHECK_EQ(g_fsync_calls, 2);
    uint8_t *got = file_bytes(0, 6 * 65536);
    CHECK(got[0] == 0x61 && got[65536] == 0x62 && got[2 * 65536] == 0x63 && got[5 * 65536 + 65535] == 0x66);
    free(got);
    end();
    dev_blk_file_test_trim_bytes = 0;
}

/* A failed trim fsync never fails a write and leaves the part dirty, so the next trim syncs it again. */
static void t_swap_dirty_trim_error(void)
{
    struct drv d; int used;

    dev_blk_file_test_trim_bytes = 3 * 65536;
    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    g_inj_fsync.err = 5; g_inj_fsync.skip = 0; g_inj_fsync.count = 1;
    CHECK_EQ(hole_write(&d, 0, 1, 0x71, &used), 0);
    CHECK_EQ(hole_write(&d, 1, 1, 0x72, &used), 0);
    CHECK_EQ(hole_write(&d, 2, 1, 0x73, &used), 0);                      /* the trim fsync fails (injected EIO): the write still succeeds */
    CHECK_EQ(g_fsync_calls, 1);
    CHECK_EQ(hole_write(&d, 3, 1, 0x74, &used), 0);
    CHECK_EQ(hole_write(&d, 4, 1, 0x75, &used), 0);
    CHECK_EQ(hole_write(&d, 5, 1, 0x76, &used), 0);
    CHECK_EQ(g_fsync_calls, 2);                                          /* the part was still dirty: synced by the next trim */
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_fsync_calls, 2);                                          /* ... and is clean now */
    end();
    dev_blk_file_test_trim_bytes = 0;
}

/* The host's free pages shrink the line (host op host_dirty_cap): the same eight blocks that cross a six-block line once cross it four times when the op reports an eighth. */
static unsigned long eighth_cap(unsigned long bytes) { return bytes / 8; }
static void t_trim_follows_host_free_pages(void)
{
    struct drv d; int used;

    dev_blk_file_test_trim_bytes = 6 * 65536;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    for (unsigned b = 0; b < 8; b++)
        CHECK_EQ(hole_write(&d, b, 1, 0x80 + (int)b, &used), 0);
    CHECK_EQ(g_fsync_calls, 1);                 /* plenty of free pages (no op): the six-block line, once */
    end();
    g_ops.host_dirty_cap = eighth_cap;          /* a host nearly out of pages: 48 KiB, a block's worth rounds up to every second write */
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    for (unsigned b = 0; b < 8; b++)
        CHECK_EQ(hole_write(&d, b, 1, 0x80 + (int)b, &used), 0);
    CHECK(g_fsync_calls >= 4);
    end();
    g_ops.host_dirty_cap = NULL;
    dev_blk_file_test_trim_bytes = 0;
}

/* A root disk is trimmed like a swap disk, however rarely its guest sends FLUSH: eight blocks cross a three-block line twice. */
static void t_root_trimmed(void)
{
    struct drv d; int used;

    dev_blk_file_test_trim_bytes = 3 * 65536;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    for (unsigned b = 0; b < 8; b++)
        CHECK_EQ(hole_write(&d, b, 1, 0x80 + (int)b, &used), 0);
    CHECK_EQ(g_fsync_calls, 2);
    end();
    dev_blk_file_test_trim_bytes = 0;
}
