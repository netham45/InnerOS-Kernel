/*
 * dev_blk_readcache_host.inc - the sub-block read cache of the file backend (core/dev/dev_blk_file.c file_cache_read), included by dev_blk_host.c after the BFS batch tests.
 */

static int rd_at(struct drv *d, uint64_t byte, uint32_t n, uint8_t *out)
{
    void *bb[1]; uint32_t bl[1] = { n };
    int st;
    memset(out, 0xee, n);
    bb[0] = arena_alloc(n); memset(bb[0], 0xee, n);
    st = blk_do(d, 0, byte / 512, 1, bb, bl, 1, NULL);
    memcpy(out, bb[0], n);
    return st;
}

static int wr_at(struct drv *d, uint64_t byte, uint32_t n, int fill)
{
    void *bb[1]; uint32_t bl[1] = { n };
    bb[0] = arena_alloc(n); memset(bb[0], fill, n);
    return blk_do(d, 1, byte / 512, 1, bb, bl, 0, NULL);
}

/* n bytes at byte offset `off` of the fresh backing pattern */
static int is_pat(const uint8_t *b, size_t off, size_t n)
{
    for (size_t i = 0; i < n; i++) if (b[i] != pat(off + i)) return 0;
    return 1;
}
static int is_fill(const uint8_t *b, size_t n, int v)
{
    for (size_t i = 0; i < n; i++) if (b[i] != (uint8_t)v) return 0;
    return 1;
}

/* Sub-block reads through the image cache: one host read of the whole block, neighbours from memory, writes keep it coherent, a failed block read falls back to the plain read. */
static void t_read_cache(void)
{
    struct drv d;
    uint8_t *buf = malloc(8192);

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_no_read_cache = 0;
    CHECK_EQ(rd_at(&d, 3 * 65536, 4096, buf), 0);
    CHECK(is_pat(buf, 3 * 65536, 4096));
    CHECK_EQ(g_read_calls, 1);
    CHECK_EQ(rd_at(&d, 3 * 65536 + 8192, 4096, buf), 0);               /* same block: from memory */
    CHECK(is_pat(buf, 3 * 65536 + 8192, 4096));
    CHECK_EQ(g_read_calls, 1);
    CHECK_EQ(wr_at(&d, 3 * 65536 + 16384, 4096, 0x77), 0);             /* partial write: takes its old bytes from the cached image, no read */
    CHECK_EQ(g_read_calls, 1);
    CHECK_EQ(rd_at(&d, 3 * 65536 + 16384, 4096, buf), 0);
    CHECK(is_fill(buf, 4096, 0x77));                                   /* not stale */
    CHECK_EQ(rd_at(&d, 3 * 65536, 4096, buf), 0);
    CHECK(is_pat(buf, 3 * 65536, 4096));
    CHECK_EQ(wr_at(&d, 3 * 65536, 65536, 0x21), 0);                    /* a whole-block write replaces the image */
    CHECK_EQ(rd_at(&d, 3 * 65536 + 4096, 4096, buf), 0);
    CHECK(is_fill(buf, 4096, 0x21));
    g_inj_read.err = 5; g_inj_read.skip = 0; g_inj_read.count = 1;     /* the block read fails: the bytes asked for are read on their own */
    CHECK_EQ(rd_at(&d, 9 * 65536 + 4096, 4096, buf), 0);
    CHECK(is_pat(buf, 9 * 65536 + 4096, 4096));
    CHECK(g_read_calls >= 4);                                          /* the failed block read, its host-error probe reads, and the plain read */
    end();
    free(buf);
}
