/*
 * dev_blk_bfs_sync_host.inc - BFS batch writes (LKL_BOOT_F_DISK_BFS_BATCH, the bfs_fbc_sync import), included by dev_blk_host.c after the hole tests.
 *
 * The mock BFS (dev_blk_host.c "mock BFS") turns a host write call that touches >= 2 blocks with a never-mapped one into a ticket; the mock bfs_fbc_sync clears the tickets that completed
 * before it started.  The ordering rule: a thread that completed such a call makes no other host call (read, write, fsync) before its ticket is cleared (g_bfs_viol), and once a request
 * is acknowledged nothing is outstanding (completed == cleared).
 */

static int bfs_begin(struct drv *d, lkl_u32 flags)
{
    int e = begin(flags, (size_t)CAP_SECTORS * 512, d);

    dev_blk_file_test_assume_allocated = 0;
    atomic_store(&g_bfs_model, 1);
    hole_reset_log();
    return e;
}

/* The ordering rule held and nothing is outstanding. */
static void bfs_clean(void)
{
    CHECK_EQ(g_bfs_viol, 0);
    CHECK_EQ(g_bfs_sync_bad, 0);
    CHECK_EQ(g_bfs_completed, g_bfs_cleared);
}

/* Holes are coalesced into one host call and followed by exactly one sync; known blocks and one-block calls need none. */
static void t_bfs_batch_holes(void)
{
    struct drv d; int used;

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    CHECK_EQ(hole_write(&d, 0, 4, 0x71, &used), 0);                      /* four holes: ONE call (split mode: four) */
    CHECK_EQ(g_write_calls, 1);
    CHECK(wlog_index(-1, 0, 262144) >= 0);
    CHECK_EQ(g_bfs_sync_calls, 1);
    CHECK_EQ(g_bfs_completed, 1);
    bfs_clean();
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 0, 4, 0x72, &used), 0);                      /* all known: one call, no sync */
    CHECK_EQ(g_write_calls, 1);
    CHECK_EQ(g_bfs_sync_calls, 1);
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 8, 1, 0x73, &used), 0);                      /* one unknown block: BFS's single-block path syncs itself */
    CHECK_EQ(g_write_calls, 1);
    CHECK_EQ(g_bfs_sync_calls, 1);
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 3, 4, 0x74, &used), 0);                      /* block 3 known, 4..6 holes: one call, one sync */
    CHECK_EQ(g_write_calls, 1);
    CHECK(wlog_index(-1, 3 * 65536, 4 * 65536) >= 0);
    CHECK_EQ(g_bfs_sync_calls, 2);
    CHECK_EQ(flush_now(&d), 0);                                          /* the mock fsync checks the rule too */
    bfs_clean();
    uint8_t *got = file_bytes(0, 8 * 65536);
    CHECK(got[0] == 0x72 && got[3 * 65536 - 1] == 0x72 && got[3 * 65536] == 0x74 && got[7 * 65536 - 1] == 0x74);
    free(got);
    end();
}

/* An unaligned request over two holes: both edge blocks are assembled (their old bytes are read first), one call, one sync, and the old bytes survive. */
static void t_bfs_partial_edges(void)
{
    struct drv d; int used;
    const uint32_t bytes = 71680;                                        /* 70 KiB from 4 KiB into block 0: blocks 0 and 1, both partial */
    uint8_t *buf, *old;
    void *bb[1]; uint32_t bl[1] = { bytes };

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    buf = arena_alloc(bytes); bb[0] = buf;                               /* after begin(): it resets the arena */
    memset(buf, 0x7a, bytes);
    old = file_bytes(0, 2 * 65536);                                      /* the fresh backing pattern */
    CHECK_EQ(blk_do(&d, 1, 8, 1, bb, bl, 0, &used), 0);
    CHECK_EQ(g_write_calls, 1);
    CHECK_EQ(g_bfs_sync_calls, 1);
    bfs_clean();
    uint8_t *got = file_bytes(0, 2 * 65536);
    CHECK(memcmp(got, old, 4096) == 0 && got[4096] == 0x7a && got[4096 + bytes - 1] == 0x7a && memcmp(got + 4096 + bytes, old + 4096 + bytes, 2 * 65536 - 4096 - bytes) == 0);
    free(got); free(old);
    end();
}

/* A failed first sync is retried once and the disk stays in batch mode. */
static void t_bfs_sync_retry(void)
{
    struct drv d; int used;

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    g_inj_sync.err = 5; g_inj_sync.skip = 0; g_inj_sync.count = 1;
    g_log[0] = 0;
    CHECK_EQ(hole_write(&d, 0, 4, 0x75, &used), 0);
    CHECK_EQ(g_bfs_sync_calls, 2);
    CHECK(strstr(g_log, "bfssync FAILED") == NULL);
    bfs_clean();
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 4, 4, 0x76, &used), 0);                      /* still batch mode */
    CHECK_EQ(g_write_calls, 1);
    CHECK_EQ(g_bfs_sync_calls, 3);
    bfs_clean();
    end();
}

/* Two failures in a row latch the disk back to one block per host call: the write itself succeeds, a line says why, no further syncs. */
static void t_bfs_sync_latch(void)
{
    struct drv d; int used;

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    g_inj_sync.err = 5; g_inj_sync.skip = 0; g_inj_sync.count = 2;
    g_log[0] = 0;
    CHECK_EQ(hole_write(&d, 0, 4, 0x77, &used), 0);                      /* data and map are durable: the write is not failed */
    CHECK_EQ(g_write_calls, 1);
    CHECK_EQ(g_bfs_sync_calls, 2);
    CHECK(strstr(g_log, "bfssync FAILED") != NULL);
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 8, 4, 0x78, &used), 0);                      /* split mode again */
    CHECK_EQ(g_write_calls, 4);
    for (int i = 8; i < 12; i++) CHECK(wlog_index(-1, i * 65536, 65536) >= 0);
    CHECK_EQ(g_bfs_sync_calls, 2);
    uint8_t *got = file_bytes(8 * 65536, 4 * 65536);
    CHECK(got[0] == 0x78 && got[4 * 65536 - 1] == 0x78);
    free(got);
    end();
}

/* Without the import, or without the BOOT flag, the split stays: one block per host call, no sync. */
static void t_bfs_unavailable(void)
{
    struct drv d; int used;

    CHECK_EQ(bfs_begin(&d, 0), 0);                                       /* import present, flag absent */
    CHECK_EQ(hole_write(&d, 0, 4, 0x41, &used), 0);
    CHECK_EQ(g_write_calls, 4);
    CHECK_EQ(g_bfs_sync_calls, 0);
    bfs_clean();
    end();
    g_ki.bfs_fbc_sync = NULL;                                            /* flag present, import absent (every other target, or a failed signature check) */
    g_log[0] = 0;
    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    CHECK(strstr(g_log, "bfsbatch requested but unavailable") != NULL);
    CHECK_EQ(hole_write(&d, 0, 4, 0x42, &used), 0);
    CHECK_EQ(g_write_calls, 4);
    bfs_clean();
    end();
    g_ki.bfs_fbc_sync = mock_bfs_sync;
}

/* A batch call that fails leaves mapped, unwritten blocks in BFS: the core still syncs, then writes the request again one block at a time. */
static void t_bfs_failed_batch_redo(void)
{
    struct drv d; int used;

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 1;
    CHECK_EQ(hole_write(&d, 0, 4, 0x79, &used), 0);
    CHECK_EQ(g_write_calls, 5);                                          /* the failed batch call + four one-block calls */
    CHECK_EQ(g_bfs_sync_calls, 1);                                       /* the failed call's holes were mapped and flushed: synced */
    bfs_clean();
    uint8_t *got = file_bytes(0, 4 * 65536);
    CHECK(got[0] == 0x79 && got[4 * 65536 - 1] == 0x79);
    free(got);
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 0, 4, 0x7b, &used), 0);                      /* the redo marked them known: one plain call, no sync */
    CHECK_EQ(g_write_calls, 1);
    CHECK_EQ(g_bfs_sync_calls, 1);
    end();

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 2;   /* the redo fails too: the real error reaches the guest */
    CHECK_EQ(hole_write(&d, 0, 4, 0x7c, &used), 1);
    CHECK_EQ(g_bfs_sync_calls, 1);
    end();
}

/* Several writers, one sync: every writer's host call is covered by a sync that started after it, the syncs of one disk never overlap, and they are fewer than the writers. */
static void t_bfs_group_commit(void)
{
    struct drv d; struct blkreq r[4]; uint8_t *buf[4];
    const unsigned n = 4;                                                /* regions 2 blocks long with a gap between: the scheduler merges only adjacent requests */

    CHECK_EQ(bfs_begin(&d, LKL_BOOT_F_DISK_BFS_BATCH), 0);
    atomic_store(&g_write_delay_all_us, 3000);
    atomic_store(&g_bfs_sync_delay_us, 30000);
    for (unsigned i = 0; i < n; i++) {
        void *bb[1]; uint32_t bl[1] = { 2 * 65536 };

        buf[i] = arena_alloc(2 * 65536);
        memset(buf[i], 0x80 + (int)i, 2 * 65536);
        bb[0] = buf[i];
        r[i] = blk_submit(&d, 1, (uint64_t)i * 4 * 128, 1, bb, bl, 0);
    }
    drv_notify(&d, 0);
    for (unsigned i = 0; i < n; i++)
        for (int k = 0; k < 5000 && *r[i].status == 0xaa; k++) usleep(1000);
    for (unsigned i = 0; i < n; i++) CHECK_EQ(*r[i].status, 0);
    CHECK_EQ(g_write_calls, 4);
    CHECK_EQ(g_bfs_completed, 4);
    CHECK(g_bfs_sync_calls >= 1 && g_bfs_sync_calls < 4);               /* writers shared syncs */
    CHECK_EQ(g_bfs_sync_peak, 1);                                        /* the group commit lock serialises them */
    bfs_clean();
    atomic_store(&g_write_delay_all_us, 0);
    atomic_store(&g_bfs_sync_delay_us, 0);
    for (unsigned i = 0; i < n; i++) {
        uint8_t *got = file_bytes((size_t)i * 4 * 65536, 2 * 65536);

        CHECK(got[0] == (uint8_t)(0x80 + i) && got[2 * 65536 - 1] == (uint8_t)(0x80 + i));
        free(got);
    }
    end();
}
