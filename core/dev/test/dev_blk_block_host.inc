/*
 * dev_blk_block_host.inc - whole-block host writes (docs/PS5_BLK_WRITEBACK.md "Whole-block host writes"), included by dev_blk_host.c.
 *
 * Every host write the file backend makes covers whole 64 KiB blocks aligned to 64 KiB in its part file (the last block of a part file may be shorter).  The mock
 * kern_pwritev logs every call (g_wlog) and counts violations (g_bad_writes, checked by end() in every test); these tests pin the rest: writes to one block merge into
 * one host write, a partial block does one aligned read only when bytes are missing, FLUSH and overlap order hold, reads see the newest data, errors fail every merged job.
 */

static struct blkreq put4(struct drv *d, uint64_t sector, uint32_t bytes, int fill)
{
    uint8_t *buf = arena_alloc(bytes); void *bb[1] = { buf }; uint32_t bl[1] = { bytes };
    memset(buf, fill, bytes);
    return blk_submit(d, 1, sector, 1, bb, bl, 0);
}

static void wait_gate(int n)
{
    for (int i = 0; i < 2000 && atomic_load(&g_write_gate_entered) < n; i++)
        usleep(1000);
    CHECK(atomic_load(&g_write_gate_entered) >= n);
}

static int used_now(struct drv *d) { return *(volatile uint16_t *)&d->q[0].used->idx; }

/* A FLUSH, answered when its status byte moves (earlier writes may still be completing, so the used index alone says nothing) and its used entry is published (the
 * device writes the status first, and a test must not carry that late publication into its next count). */
static int flush_now(struct drv *d)
{
    int before = used_now(d);
    struct blkreq f = blk_submit(d, 4, 0, 0, NULL, NULL, 0);

    drv_notify(d, 0);
    for (int i = 0; i < 5000 && *f.status == 0xaa; i++)
        usleep(1000);
    for (int i = 0; i < 5000 && (uint16_t)(used_now(d) - before) < 1; i++)
        usleep(1000);
    return *f.status;
}

/* The old content of `n` bytes of the file at `off`, to build a model on. */
static void model_from_file(uint8_t *model, size_t off, size_t n)
{
    uint8_t *init = file_bytes(off, n);
    memcpy(model, init, n);
    free(init);
}

/* A write to a block that is in a host call waits for it (the block is rewritten whole), keeps its order after it, and the older data comes from the cached block
 * image: one block read in all. */
static void t_overlap_keeps_order(void)
{
    struct drv d; struct blkreq r1, r2;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, BLK_OFF(300));
    r1 = put4(&d, 300, 1024, 0x11);                          /* sectors 300-301 */
    drv_notify(&d, 0);
    wait_gate(1);
    r2 = put4(&d, 301, 512, 0x22);                           /* overlaps r1 */
    drv_notify(&d, 0);
    usleep(30000);
    CHECK_EQ(g_write_calls, 1);                              /* not started while r1's block is in its host call */
    uint8_t *early = file_bytes(301 * 512, 1);
    CHECK_EQ(early[0], pat(301 * 512));
    free(early);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 2, 5000));                    /* a FLUSH no longer waits for write-through writes ahead of it (blk_flush_ready): wait for the two completions themselves */
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(*r1.status, 0); CHECK_EQ(*r2.status, 0);
    uint8_t *got = file_bytes(300 * 512, 1024);
    CHECK(got[0] == 0x11 && got[511] == 0x11 && got[512] == 0x22 && got[1023] == 0x22);   /* r2 landed after r1 on the shared sector */
    free(got);
    CHECK_EQ(g_write_calls, 2);
    CHECK_EQ(g_read_calls, 1);                               /* r2 took the rest of the block from r1's image */
    end();
}

/* Hold W1 in its host call.  W2 overlaps W1 and W3 overlaps only W2 (all three in one block); neither may pass.  W4 is in another block and runs at once. */
static void t_disjoint_blocks_run_together(void)
{
    struct drv d; struct blkreq w1, w2, w3, w4;
    uint8_t live = 0;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, BLK_OFF(300));
    w1 = put4(&d, 300, 1024, 0x60);
    drv_notify(&d, 0);
    wait_gate(1);
    w2 = put4(&d, 301, 1024, 0x61);
    w3 = put4(&d, 302, 512, 0x62);
    w4 = put4(&d, 640, 512, 0x63);
    drv_notify(&d, 0);
    long until = now_ms() + 1500;
    do {
        CHECK_EQ(pread(g_backing_fd, &live, 1, 640 * 512), 1);
        if (live == 0x63)
            break;
        usleep(1000);
    } while (now_ms() < until);
    CHECK_EQ(live, 0x63);
    CHECK_EQ(g_write_calls, 2);                              /* W1 (held) and W4; W2 and W3 wait for W1's block */
    uint8_t *got = file_bytes(300 * 512, 3 * 512);
    for (int i = 0; i < 3 * 512; i++)
        if (got[i] != pat(300 * 512 + i)) {
            CHECK_EQ(got[i], pat(300 * 512 + i));
            break;
        }
    free(got);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 4, 5000));                    /* a FLUSH does not wait for write-through writes ahead of it (blk_flush_ready): wait for the completions */
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(*w1.status, 0); CHECK_EQ(*w2.status, 0); CHECK_EQ(*w3.status, 0); CHECK_EQ(*w4.status, 0);
    got = file_bytes(300 * 512, 3 * 512);
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(got[i * 512], 0x60 + i);
        CHECK_EQ(got[(i + 1) * 512 - 1], 0x60 + i);
    }
    free(got);
    CHECK_EQ(g_write_calls, 3);                              /* W2 and W3, queued together, are one block write */
    end();
}

/* Writes queued for one block while it is busy go out as ONE host write of the whole 64 KiB block, in issue order, the older bytes coming from the block image. */
static void t_same_block_writes_merge(void)
{
    struct drv d; struct blkreq hold, r[10];
    static uint8_t model[65536];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    model_from_file(model, 0, sizeof(model));
    atomic_store(&g_write_gate_off, 0);
    hold = put4(&d, 10, 512, 0x31);
    memset(model + 10 * 512, 0x31, 512);
    drv_notify(&d, 0);
    wait_gate(1);
    for (int i = 0; i < 8; i++) {
        r[i] = put4(&d, 16 + 8 * i, 4096, 0x40 + i);
        memset(model + (16 + 8 * i) * 512, 0x40 + i, 4096);
    }
    r[8] = put4(&d, 24, 4096, 0x90);                         /* rewrites r[1] */
    memset(model + 24 * 512, 0x90, 4096);
    r[9] = put4(&d, 20, 1024, 0x91);                         /* sectors 20-21: inside r[0], newest */
    memset(model + 20 * 512, 0x91, 1024);
    drv_notify(&d, 0);
    usleep(30000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 11, 5000));                   /* the held write and the ten merged ones: a FLUSH does not wait for write-through writes (blk_flush_ready) */
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(*hold.status, 0);
    for (int i = 0; i < 10; i++)
        CHECK_EQ(*r[i].status, 0);
    CHECK_EQ(g_write_calls, 2);                              /* the held write, then the ten merged ones as one */
    CHECK_EQ(g_read_calls, 1);                               /* only the held write read its block */
    CHECK(g_wlog[0].off == 0 && g_wlog[0].len == 65536);
    CHECK(g_wlog[1].off == 0 && g_wlog[1].len == 65536);
    uint8_t *got = file_bytes(0, 65536);
    CHECK(memcmp(got, model, 65536) == 0);
    free(got);
    end();
}

/* A partial block with bytes missing does one aligned block read and one block write; the block image then answers the next partial write; whole blocks need no read. */
static void t_partial_block_reads_once(void)
{
    struct drv d;
    static uint8_t model[256 * 1024];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    model_from_file(model, 0, sizeof(model));
    put4(&d, 8, 4096, 0xaa);
    memset(model + 8 * 512, 0xaa, 4096);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 1);
    CHECK_EQ(g_write_calls, 1);
    CHECK(g_wlog[0].off == 0 && g_wlog[0].len == 65536);
    put4(&d, 24, 4096, 0xbb);                                /* the same block: from the image, no read */
    memset(model + 24 * 512, 0xbb, 4096);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 1);
    CHECK_EQ(g_write_calls, 2);
    CHECK(g_wlog[1].off == 0 && g_wlog[1].len == 65536);
    put4(&d, 200, 512, 0xcc);                                /* another block: one read of that block */
    memset(model + 200 * 512, 0xcc, 512);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 2);
    CHECK_EQ(g_write_calls, 3);
    CHECK(g_wlog[2].off == 65536 && g_wlog[2].len == 65536);
    put4(&d, 256, 65536, 0xdd);                              /* a whole block: no read */
    memset(model + 256 * 512, 0xdd, 65536);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 2);
    CHECK_EQ(g_write_calls, 4);
    CHECK(g_wlog[3].off == 131072 && g_wlog[3].len == 65536);
    uint8_t *got = file_bytes(0, sizeof(model));
    CHECK(memcmp(got, model, sizeof(model)) == 0);
    free(got);
    end();
}

/* A part file whose size is not a whole number of blocks ends in a shorter last block, written whole (the only unaligned length allowed). */
static void t_short_last_block(void)
{
    struct drv d;
    const size_t size = 65536 + 5120;
    static uint8_t model[65536 + 5120];

    CHECK_EQ(begin_queues(0, size, size, &d, 1), 0);
    model_from_file(model, 0, size);
    put4(&d, 129, 512, 0x5a);                                /* block 1 is 5120 bytes long */
    memset(model + 129 * 512, 0x5a, 512);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 1);
    CHECK(g_wlog[0].off == 65536 && g_wlog[0].len == 5120);
    put4(&d, 120, 8192, 0x5b);                               /* sectors 120-135: crosses into the short block */
    memset(model + 120 * 512, 0x5b, 8192);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_write_calls, 2);
    CHECK(g_wlog[1].off == 0 && g_wlog[1].len == (long)size);
    uint8_t *got = file_bytes(0, size);
    CHECK(memcmp(got, model, size) == 0);
    free(got);
    end();
}

/* A wide write unaligned at both ends: its two edge blocks are read once each and everything goes out in one call of whole blocks; a later wide write finds block 0 in the
 * image cache and its whole middle blocks go straight from the guest buffers. */
static void t_wide_write_edges(void)
{
    struct drv d;
    static uint8_t model[256 * 1024];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    int done = 0;
    model_from_file(model, 0, sizeof(model));
    put4(&d, 8, 102400, 0x77);                               /* bytes 4096..106495: blocks 0 and 1, both partial */
    memset(model + 4096, 0x77, 102400);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, done + 1, 5000));              /* a FLUSH covers completed writes only */
    done += 2;
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 2);
    CHECK_EQ(g_write_calls, 1);
    CHECK(g_wlog[0].off == 0 && g_wlog[0].len == 131072);
    put4(&d, 64, 196608, 0x78);                              /* bytes 32768..229375: blocks 0 (image) 1 2 (whole) 3 (read) */
    memset(model + 32768, 0x78, 196608);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, done + 1, 5000));              /* a FLUSH covers completed writes only */
    done += 2;
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 3);
    CHECK_EQ(g_write_calls, 2);
    CHECK(g_wlog[1].off == 0 && g_wlog[1].len == 262144);
    uint8_t *got = file_bytes(0, sizeof(model));
    CHECK(memcmp(got, model, sizeof(model)) == 0);
    free(got);
    end();
}

/* The image cache is bounded (64 blocks): the 65th most recent block is read again, a recent one is not. */
static void t_block_cache_bounded(void)
{
    struct drv d;
    const size_t size = 8u << 20;

    CHECK_EQ(begin_queues(0, size, size, &d, 1), 0);
    for (int i = 0; i < 80; i++) {
        put4(&d, (uint64_t)i * 128 + 8, 4096, i + 1);
        drv_notify(&d, 0);
        CHECK_EQ(flush_now(&d), 0);
    }
    CHECK_EQ(g_read_calls, 80);
    put4(&d, 79 * 128 + 16, 4096, 0xe1);                     /* recent: from its image */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 80);
    put4(&d, 40 * 128 + 16, 4096, 0xe2);                     /* 40 is among the 64 newest */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 80);
    put4(&d, 0 * 128 + 16, 4096, 0xe3);                      /* evicted long ago */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 81);
    for (int i = 0; i < 80; i++) {
        uint8_t *got = file_bytes((size_t)i * 65536 + 4096, 4096);
        CHECK_EQ(got[0], i + 1);
        CHECK_EQ(got[4095], i + 1);
        free(got);
    }
    end();
}

/* A block that is rewritten whole straight from the guest has no valid image any more: the next partial write must not bring back the old bytes. */
static void t_block_cache_not_stale(void)
{
    struct drv d;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    put4(&d, 8, 4096, 0xaa);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    put4(&d, 0, 65536, 0xbb);                                /* the whole block, no image used or kept */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    put4(&d, 24, 4096, 0xcc);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 2);                               /* the second partial write read the block again */
    uint8_t *got = file_bytes(0, 65536);
    CHECK_EQ(got[8 * 512], 0xbb);                            /* not 0xaa */
    CHECK_EQ(got[24 * 512], 0xcc);
    CHECK_EQ(got[65535], 0xbb);
    free(got);
    end();
}

/* The block read of a partial write meets the end of a file that is shorter than the disk: the missing bytes are zeros, not an I/O error, and the old bytes survive. */
static void t_block_read_past_eof_is_zeros(void)
{
    struct drv d;
    static uint8_t model[65536];

    CHECK_EQ(begin_queues(0, 512 * 100, (size_t)CAP_SECTORS * 512, &d, 1), 0);    /* the file ends at sector 100; the disk is 1 MiB */
    model_from_file(model, 0, 512 * 100);
    memset(model + 512 * 100, 0, sizeof(model) - 512 * 100);
    g_log[0] = 0;
    put4(&d, 120, 512, 0x5c);                                /* block 0, past the end of the file */
    memset(model + 120 * 512, 0x5c, 512);
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK(strstr(g_log, "blk host-error") == NULL);
    CHECK(g_read_calls >= 1);
    CHECK(g_wlog[0].off == 0 && g_wlog[0].len == 65536);
    uint8_t *got = file_bytes(0, 65536);
    CHECK(memcmp(got, model, 65536) == 0);
    free(got);
    end();
}

/* A FLUSH is a barrier for merged writes: W1 W2 | F | W3 W4 (one block) make one host write before the fsync and one after it. */
static void t_flush_orders_block_writes(void)
{
    struct drv d; struct blkreq hold, r[4], f;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, 0);
    hold = put4(&d, 0, 512, 0x30);
    drv_notify(&d, 0);
    wait_gate(1);
    atomic_store(&g_log_events, 1);
    atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_event_seq, 0);
    r[0] = put4(&d, 8, 4096, 0x41);
    r[1] = put4(&d, 16, 4096, 0x42);
    f = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    r[2] = put4(&d, 24, 4096, 0x43);
    r[3] = put4(&d, 32, 4096, 0x44);
    drv_notify(&d, 0);
    usleep(30000);
    atomic_store(&g_write_delay_all_us, 20000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 6, 5000));
    CHECK_EQ(flush_now(&d), 0);
    atomic_store(&g_write_delay_all_us, 0);
    CHECK_EQ(*hold.status, 0); CHECK_EQ(*f.status, 0);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(*r[i].status, 0);
    CHECK(g_ev_n_write >= 1);                                /* W1..W4, merged as the FLUSH allows */
    CHECK(g_ev_n_fsync >= 1);                                /* our final flush always syncs; the guest's may find the parts clean */
    atomic_store(&g_log_events, 0);
    uint8_t *got = file_bytes(8 * 512, 4 * 4096);
    for (int i = 0; i < 4; i++)
        CHECK(got[i * 4096] == 0x41 + i && got[i * 4096 + 4095] == 0x41 + i);
    free(got);
    CHECK_EQ(g_write_calls, 3);                              /* the held write and the two merged ones */
    end();
}

/* A read behind queued writes of one block sees all of them, newest data winning. */
static void t_read_sees_merged_data(void)
{
    struct drv d; struct blkreq hold, w1, w2, rd;
    uint8_t *buf; void *bb[1]; uint32_t bl[1] = { 8192 };

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, 0);
    hold = put4(&d, 10, 512, 0x31);
    drv_notify(&d, 0);
    wait_gate(1);
    w1 = put4(&d, 16, 4096, 0x51);
    w2 = put4(&d, 24, 4096, 0x52);
    buf = arena_alloc(8192); memset(buf, 0, 8192); bb[0] = buf;
    rd = blk_submit(&d, 0, 16, 1, bb, bl, 1);
    drv_notify(&d, 0);
    usleep(30000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 4, 5000));
    CHECK_EQ(*hold.status, 0); CHECK_EQ(*w1.status, 0); CHECK_EQ(*w2.status, 0); CHECK_EQ(*rd.status, 0);
    CHECK(buf[0] == 0x51 && buf[4095] == 0x51 && buf[4096] == 0x52 && buf[8191] == 0x52);
    end();
}

/* One failing host write fails every write merged into it, leaves the file alone, and drops the block image so the next write reads the block again. */
static void t_merged_write_error_fails_all(void)
{
    struct drv d; struct blkreq hold, r[3];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, 0);
    hold = put4(&d, 10, 512, 0x31);
    drv_notify(&d, 0);
    wait_gate(1);
    for (int i = 0; i < 3; i++)
        r[i] = put4(&d, 16 + 8 * i, 4096, 0x41 + i);
    drv_notify(&d, 0);
    usleep(30000);
#ifdef WB_TESTS
    g_inj_write = (struct inject){ .err = 5, .count = 3 };     /* an acknowledged write is tried three times */
#else
    g_inj_write = (struct inject){ .err = 5, .count = 1 };
#endif
    atomic_store(&g_write_gate_off, -1);
#ifdef WB_TESTS
    CHECK_EQ(flush_now(&d), 1);                              /* acknowledged early: the FLUSH reports the loss */
#else
    CHECK(drv_wait_used(&d, 0, 4, 5000));
    for (int i = 0; i < 3; i++)
        CHECK_EQ(*r[i].status, 1);                           /* each merged job fails */
    CHECK_EQ(*hold.status, 0);
    CHECK_EQ(flush_now(&d), 0);
#endif
#ifdef WB_TESTS
    CHECK_EQ(g_write_calls, 4);
#else
    CHECK_EQ(g_write_calls, 2);
#endif
    uint8_t *got = file_bytes(16 * 512, 3 * 4096);
    for (int i = 0; i < 3 * 4096; i++)
        if (got[i] != pat(16 * 512 + i)) {
            CHECK_EQ(got[i], pat(16 * 512 + i));
            break;
        }
    free(got);
#ifdef WB_TESTS
    CHECK_EQ(g_read_calls, 3);                               /* each try reads the block: a failed write leaves no valid image */
#else
    CHECK_EQ(g_read_calls, 1);
#endif
    put4(&d, 48, 4096, 0x77);                                /* the failed write left no valid image: this reads the block again */
    drv_notify(&d, 0);
#ifdef WB_TESTS
    CHECK_EQ(flush_now(&d), 1);                              /* the deferred-write error is sticky */
    CHECK_EQ(g_read_calls, 4);
#else
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(g_read_calls, 2);
#endif
    (void)hold; (void)r;                                     /* only the write-through build reads the statuses */
    end();
}

/* The block read of a merged write fails: no write is made and every merged job fails. */
static void t_merged_read_error_fails_all(void)
{
    struct drv d; struct blkreq hold, r[3];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, 0);
    hold = put4(&d, 0, 65536, 0x31);                         /* a whole block: no image is kept for it */
    drv_notify(&d, 0);
    wait_gate(1);
    for (int i = 0; i < 3; i++)
        r[i] = put4(&d, 16 + 8 * i, 4096, 0x41 + i);
    drv_notify(&d, 0);
    usleep(30000);
#ifdef WB_TESTS
    g_rf[3] = (struct rfail){ 5, 0, 65536 };                /* the block cannot be read, however often the write is tried */
#else
    g_inj_read = (struct inject){ .err = 5, .count = 1 };
#endif
    atomic_store(&g_write_gate_off, -1);
#ifdef WB_TESTS
    CHECK_EQ(flush_now(&d), 1);
#else
    CHECK(drv_wait_used(&d, 0, 4, 5000));
    for (int i = 0; i < 3; i++)
        CHECK_EQ(*r[i].status, 1);
    CHECK_EQ(flush_now(&d), 0);
#endif
    CHECK_EQ(g_write_calls, 1);                              /* only the whole-block write reached the host */
#ifdef WB_TESTS
    CHECK_EQ(g_read_calls, 6);                               /* three failed block reads; the first one probed: the same block again and the two after it */
#else
    CHECK_EQ(g_read_calls, 4);                               /* the failed block read, then its probe: the same block again and the two blocks after it (block 0 has none before) */
#endif
    CHECK_EQ(*hold.status, 0);
    (void)hold; (void)r;
    end();
}

/* Random writes (many sizes, overlapping, some whole blocks), reads that must see exactly the older writes, and flushes: every read and the final file match the issue-order
 * model.  Runs against write-through and write-back; end() also checks that every host write was aligned whole blocks. */
static void t_random_block_model(void)
{
    enum { SPAN = 1024, BATCH = 12, ROUNDS = 80 };
    struct drv d;
    static uint8_t model[SPAN * 512];
    unsigned seed = 4242;
    unsigned long mark;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    model_from_file(model, 0, sizeof(model));
    mark = g_arena_off;
    atomic_store(&g_write_delay_all_us, 300);
    for (int round = 0; round < ROUNDS; round++) {
        struct blkreq r[BATCH]; uint8_t *expect[BATCH] = { 0 }, *buf[BATCH] = { 0 }; uint32_t len[BATCH] = { 0 };
        int base = used_now(&d);

        g_arena_off = mark;
        for (int i = 0; i < BATCH; i++) {
            unsigned x = rand_r(&seed) % 10, sec, cnt;

            if (x == 0) { r[i] = blk_submit(&d, 4, 0, 0, NULL, NULL, 0); continue; }
            cnt = (x % 3 == 0) ? 1 + rand_r(&seed) % 4 : (x == 5) ? 128 * (1 + rand_r(&seed) % 2) : 1 + rand_r(&seed) % 40;
            sec = (cnt % 128 == 0) ? (unsigned)(rand_r(&seed) % (SPAN / 128 - 2)) * 128 : (unsigned)rand_r(&seed) % (SPAN - cnt);
            buf[i] = arena_alloc(cnt * 512); len[i] = cnt * 512;
            if (x < 3) {                                     /* a read: expects the model as of now */
                void *bb[1] = { buf[i] };
                expect[i] = malloc(len[i]);
                memcpy(expect[i], model + sec * 512, len[i]);
                r[i] = blk_submit(&d, 0, sec, 1, bb, &len[i], 1);
            } else {
                void *bb[1] = { buf[i] };
                memset(buf[i], (int)(rand_r(&seed) & 0xff), len[i]);
                memcpy(model + sec * 512, buf[i], len[i]);
                r[i] = blk_submit(&d, 1, sec, 1, bb, &len[i], 0);
            }
        }
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, base + BATCH, 10000));
        for (int i = 0; i < BATCH; i++) {
            CHECK_EQ(*r[i].status, 0);
            if (expect[i] != NULL) {
                CHECK(memcmp(buf[i], expect[i], len[i]) == 0);
                free(expect[i]);
            }
        }
        CHECK_EQ(flush_now(&d), 0);
        uint8_t *got = file_bytes(0, sizeof(model));
        CHECK(memcmp(got, model, sizeof(model)) == 0);
        free(got);
    }
    atomic_store(&g_write_delay_all_us, 0);
    end();
}

#ifdef WB_TESTS
/* Ring writes and write-through writes (the ring is full) to one block share a host call; the guest sees every one completed. */
static void t_wb_mixed_merge(void)
{
    struct drv d; struct blkreq hold, r[40];
    static uint8_t model[65536];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    model_from_file(model, 0, sizeof(model));
    atomic_store(&g_write_gate_off, 0);
    hold = put4(&d, 10, 512, 0x31);
    memset(model + 10 * 512, 0x31, 512);
    drv_notify(&d, 0);
    wait_gate(1);
    for (int i = 0; i < 40; i++) {                           /* 160 KiB into a 128 KiB ring: the last ones are write-through */
        r[i] = put4(&d, 16 + 8 * (i % 14), 4096, 0x50 + i);
        memset(model + (16 + 8 * (i % 14)) * 512, 0x50 + i, 4096);
    }
    drv_notify(&d, 0);
    usleep(30000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 41, 5000));
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(*hold.status, 0);
    for (int i = 0; i < 40; i++)
        CHECK_EQ(*r[i].status, 0);
    CHECK_EQ(g_write_calls, 2);                              /* the held write, then cached and write-through writes as one */
    uint8_t *got = file_bytes(0, 65536);
    CHECK(memcmp(got, model, 65536) == 0);
    free(got);
    end();
}
#endif

#ifdef PROF_TESTS
extern void dev_blk_profile_line(void);

/* The blkdiag counters of the block writer: full blocks, assembled blocks with the guest writes merged into them, block reads, image cache hits. */
static void t_blkdiag_block_counters(void)
{
    struct drv d; struct blkreq hold, r[3];

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    put4(&d, 8, 4096, 0x11);                                 /* block 0: read, assembled from 1 write */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    put4(&d, 24, 4096, 0x12);                                /* block 0 again: image hit, 1 write */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    put4(&d, 128, 65536, 0x13);                              /* block 1: whole, written straight from the guest */
    drv_notify(&d, 0);
    CHECK_EQ(flush_now(&d), 0);
    atomic_store(&g_write_gate_off, BLK_OFF(300));
    hold = put4(&d, 300, 512, 0x14);                         /* block 2: read, assembled from 1 write */
    drv_notify(&d, 0);
    wait_gate(1);
    for (int i = 0; i < 3; i++)
        r[i] = put4(&d, 304 + 8 * i, 4096, 0x15 + i);        /* queued behind it: one assembled block, 3 writes, image hit */
    drv_notify(&d, 0);
    usleep(30000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 10, 5000));                   /* the six requests above, the held write and the three behind it (a FLUSH does not wait for write-through writes) */
    CHECK_EQ(flush_now(&d), 0);
    CHECK_EQ(*hold.status, 0);
    for (int i = 0; i < 3; i++)
        CHECK_EQ(*r[i].status, 0);
    g_log[0] = 0;
    dev_blk_profile_line();
    CHECK(strstr(g_log, "ps5: blkdiag disk=vda blocks full=1 assembled=4 guest_writes=6 writes_per_block_x10=15 max_writes=3 rmw_reads=2 cache_hits=2\n") != NULL);
    g_log[0] = 0;
    dev_blk_profile_line();                                  /* the interval counters were reset */
    CHECK(strstr(g_log, "blkdiag disk=vda blocks") == NULL);
    end();
}
#endif
