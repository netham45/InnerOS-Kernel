/*
 * dev_blk_written_host.inc - the 'written' sidecar and the sub-block read cache of the file backend (core/dev/dev_blk_file.c "The 'written' sidecar"), included by dev_blk_host.c after the BFS
 * tests.  The mock has no BFS: nothing here exercises the allocation ioctl or a real hole; what is modelled is the host file (a plain file whose blocks hold the fresh-backing pattern, so a block
 * the sidecar calls unwritten is recognisable by reading zeros instead of the pattern) and the sidecar file (a second mock file, g_files[SIDE_FD]).
 *
 * The crash table of the design, one test each (t_side_crash_*): a crash is "end the device, put the sidecar file back to what the disk held at that instant, boot again over the same host file".
 *   A  before the data write completes : the bit is not set anywhere; after the crash the block reads zeros (the half-written data is never seen)
 *   B  data complete, bit not persisted: nothing was written to the sidecar before the flush; after the crash zeros (allowed: no flush was acknowledged)
 *   C  during the sidecar write        : any mix of old and new sidecar words (a torn write) is a valid state; a failed sidecar write or fsync fails the flush and the next flush repeats it;
 *                                        a part fsync that fails persists nothing
 *   D  bit persisted, data lost        : a proven block that reads EIO is a real EIO; a legacy-seeded block (written, never proven) that reads EIO is zeroed, logged, and not read again
 *   E  after the flush is acknowledged : both are durable; the next boot reads the data
 */
#define SIDE_FD 5
#define SIDE_CAP ((size_t)4 << 20)                      /* 64 blocks: two sidecar words, one sidecar body block */
#define WB_(b) (1ull << (((b) % 32) * 2))
#define PB_(b) (2ull << (((b) % 32) * 2))

static char g_side_path[] = "/tmp/lkl-dev-side-XXXXXX";
static int g_side_fd = -1;

static uint32_t t_crc32(const uint8_t *p, uint32_t n, uint32_t lo, uint32_t hi)
{
    uint32_t crc = 0xffffffffu;
    for (uint32_t i = 0; i < n; i++) {
        crc ^= (i >= lo && i < hi) ? 0u : p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* The image of a one-part, 64-block disk: header block, then the two words.  `crc_bad` corrupts the checksum field. */
static uint8_t *side_image(uint64_t w0, uint64_t w1, int complete, int crc_bad, size_t *bytes)
{
    const uint32_t nwords = 2, total = 131072, hdr_len = 64 + 48;
    uint8_t *img = calloc(1, total);
    uint32_t v;
    uint64_t q;

    memcpy(img, "INOSWRT1", 8);
    v = 1; memcpy(img + 8, &v, 4);                      /* version */
    v = 1; memcpy(img + 16, &v, 4);                     /* nparts */
    v = 65536; memcpy(img + 20, &v, 4);                 /* block_bytes */
    q = total; memcpy(img + 24, &q, 8);                 /* file_bytes */
    v = hdr_len; memcpy(img + 32, &v, 4);
    q = 777; memcpy(img + 64, &q, 8);                   /* rec.ino */
    q = SIDE_CAP; memcpy(img + 72, &q, 8);              /* rec.size */
    q = 64; memcpy(img + 80, &q, 8);                    /* rec.nblk */
    q = 65536; memcpy(img + 88, &q, 8);                 /* rec.woff */
    v = complete ? 1u : 0u; memcpy(img + 96, &v, 4);    /* rec.flags */
    memcpy(img + 65536, &w0, 8);
    memcpy(img + 65536 + 8, &w1, 8);
    (void)nwords;
    v = t_crc32(img, hdr_len, 12, 16) ^ (crc_bad ? 1u : 0u);
    memcpy(img + 12, &v, 4);
    *bytes = total;
    return img;
}

static void side_put(uint64_t w0, uint64_t w1, int complete)
{
    size_t n;
    uint8_t *img = side_image(w0, w1, complete, 0, &n);

    if (g_side_fd < 0) { g_side_fd = mkstemp(g_side_path); assert(g_side_fd >= 0); }
    assert(ftruncate(g_side_fd, 0) == 0);
    assert(pwrite(g_side_fd, img, n, 0) == (ssize_t)n);
    free(img);
}

static uint64_t side_word(int i)
{
    uint64_t w = 0;
    assert(pread(g_side_fd, &w, 8, 65536 + 8 * i) == 8);
    return w;
}

static uint8_t *side_snapshot(size_t *n)
{
    struct stat st;
    uint8_t *b;
    assert(fstat(g_side_fd, &st) == 0);
    b = malloc((size_t)st.st_size);
    assert(pread(g_side_fd, b, (size_t)st.st_size, 0) == st.st_size);
    *n = (size_t)st.st_size;
    return b;
}

static void side_restore(const uint8_t *b, size_t n)
{
    assert(ftruncate(g_side_fd, 0) == 0);
    assert(pwrite(g_side_fd, b, n, 0) == (ssize_t)n);
}

/* Boot the disk with the sidecar descriptor; keep = the host file keeps what the last boot left (a restart), else it is the fresh pattern. */
static int side_begin(struct drv *d, int keep)
{
    int id = -1, err;
    struct lkl_boot_disk disk = { .fd = 3, .flags = 0, .size = SIDE_CAP, .written_fd1 = SIDE_FD + 1 };

    reset_mocks();
    if (!keep) fresh_backing(SIDE_CAP); else g_files[3].real_fd = g_backing_fd;
    g_files[3].refs = 1;
    g_files[SIDE_FD].real_fd = g_side_fd; g_files[SIDE_FD].refs = 1;
    g_ops.mem_alloc = mock_mem_alloc;
    g_log[0] = 0;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    err = lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id);
    CHECK_EQ(err, 0);
    if (err) return err;
    drv_probe(d, 0, 1, 1024);
    g_booted = 1;
    return 0;
}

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

/* Blocks the sidecar does not list are zeros without a host read; listed ones come from the host file in runs; a partial write into an unwritten block starts from zeros. */
static void t_side_zero_reads(void)
{
    struct drv d;
    uint8_t *buf = malloc(4 * 65536);
    long base;

    side_put(WB_(0) | PB_(0) | WB_(2) | PB_(2), 0, 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK(strstr(g_log, "written sidecar loaded") != NULL);
    base = g_read_calls;                                               /* the load itself read the sidecar */
    CHECK_EQ(rd_at(&d, 0, 4 * 65536, buf), 0);
    CHECK(is_pat(buf, 0, 65536) && is_fill(buf + 65536, 65536, 0) && is_pat(buf + 2 * 65536, 2 * 65536, 65536) && is_fill(buf + 3 * 65536, 65536, 0));
    CHECK_EQ(g_read_calls, base + 2);                                  /* blocks 1 and 3 never reached the host */
    CHECK_EQ(rd_at(&d, 65536, 65536, buf), 0);
    CHECK_EQ(g_read_calls, base + 2);                                  /* a whole unwritten block: no host read at all */
    CHECK(is_fill(buf, 65536, 0));
    CHECK_EQ(wr_at(&d, 65536 + 4096, 4096, 0x5a), 0);                  /* RMW of unwritten block 1: from zeros, no host read */
    CHECK_EQ(g_read_calls, base + 2);
    CHECK_EQ(rd_at(&d, 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 4096, 0) && is_fill(buf + 4096, 4096, 0x5a) && is_fill(buf + 8192, 65536 - 8192, 0));
    uint8_t *h = file_bytes(65536, 65536);                             /* what the host file got: the whole block, zeros around the guest bytes (the old pattern is gone) */
    CHECK(is_fill(h, 4096, 0) && is_fill(h + 4096, 4096, 0x5a) && is_fill(h + 8192, 65536 - 8192, 0));
    free(h);
    end();
    free(buf);
}

/* A: the data write fails before it completes: no bit, and after the "crash" the block still reads zeros although the host file holds the old pattern. */
static void t_side_crash_a_before_write_completes(void)
{
    struct drv d;
    uint8_t *buf = malloc(65536);

    side_put(0, 0, 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 1;
    CHECK(wr_at(&d, 5 * 65536 + 100, 512, 0x66) != 0);                 /* the host write fails */
    CHECK_EQ(flush_now(&d), 0);
    end();
    CHECK_EQ((long long)(side_word(0) & (WB_(5) | PB_(5))), 0);       /* nothing persisted for block 5 */
    CHECK_EQ(side_begin(&d, 1), 0);
    CHECK_EQ(rd_at(&d, 5 * 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 65536, 0));
    end();
    free(buf);
}

/* B: the data write completed but no flush: the sidecar file is untouched until the flush; a crash then (the file as it was) reads zeros.  E: after the flush both are durable. */
static void t_side_crash_b_unflushed_and_e_flushed(void)
{
    struct drv d;
    uint8_t *buf = malloc(65536), *snap, *now;
    size_t sn, nn;

    side_put(0, 0, 0);
    snap = side_snapshot(&sn);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK_EQ(wr_at(&d, 6 * 65536, 65536, 0x66), 0);
    now = side_snapshot(&nn);
    CHECK(nn == sn && memcmp(now, snap, sn) == 0);                     /* write acknowledged, sidecar not touched */
    free(now);
    CHECK_EQ(rd_at(&d, 6 * 65536, 65536, buf), 0);                     /* the running device reads its own data */
    CHECK(is_fill(buf, 65536, 0x66));
    CHECK_EQ(flush_now(&d), 0);
    CHECK((side_word(0) & (WB_(6) | PB_(6))) == (WB_(6) | PB_(6)));    /* E: persisted before the flush was acknowledged */
    side_restore(snap, sn);                                            /* B: the crash happened before the flush: the disk still held the old sidecar */
    end();
    side_restore(snap, sn);
    CHECK_EQ(side_begin(&d, 1), 0);
    CHECK_EQ(rd_at(&d, 6 * 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 65536, 0));                                     /* unflushed data may be lost (virtio allows it) */
    CHECK_EQ(wr_at(&d, 12 * 65536, 65536, 0x77), 0);
    CHECK_EQ(wr_at(&d, 13 * 65536, 65536, 0x78), 0);
    CHECK_EQ(flush_now(&d), 0);
    end();                                                             /* E: a normal restart after an acknowledged flush */
    CHECK_EQ(side_begin(&d, 1), 0);
    CHECK_EQ(rd_at(&d, 12 * 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 65536, 0x77));
    CHECK_EQ(rd_at(&d, 13 * 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 65536, 0x78));
    end();
    free(snap); free(buf);
}

/* C: torn sidecar.  Any mix of old and new words is a valid sidecar; a torn header (checksum) disables it; failures of the sidecar write or fsync fail the flush and the next flush repeats it;
 * a failed part fsync persists nothing. */
static void t_side_crash_c_torn_and_failed_persist(void)
{
    struct drv d;
    uint8_t *buf = malloc(65536);
    uint8_t *old, *img;
    size_t on, in;

    /* new word 0 on disk, old word 1 (a write torn between the two words) */
    side_put(WB_(1) | PB_(1) | WB_(2) | PB_(2), 0, 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK_EQ(rd_at(&d, 1 * 65536, 65536, buf), 0); CHECK(is_pat(buf, 65536, 65536));
    CHECK_EQ(rd_at(&d, 33 * 65536, 65536, buf), 0); CHECK(is_fill(buf, 65536, 0));      /* word 1's blocks: not yet persisted, zeros */
    end();
    /* the other tear: old word 0, new word 1 */
    side_put(0, WB_(33) | PB_(33), 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK_EQ(rd_at(&d, 1 * 65536, 65536, buf), 0); CHECK(is_fill(buf, 65536, 0));
    CHECK_EQ(rd_at(&d, 33 * 65536, 65536, buf), 0); CHECK(is_pat(buf, 33 * 65536, 65536));
    end();
    /* a torn header: the checksum fails, the sidecar is ignored, every block comes from the host (today's behaviour) */
    img = side_image(0, 0, 0, 1, &in);
    if (g_side_fd < 0) g_side_fd = mkstemp(g_side_path);
    assert(ftruncate(g_side_fd, 0) == 0 && pwrite(g_side_fd, img, in, 0) == (ssize_t)in);
    free(img);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK(strstr(g_log, "written sidecar disabled") != NULL && strstr(g_log, "header checksum") != NULL);
    CHECK_EQ(rd_at(&d, 1 * 65536, 65536, buf), 0); CHECK(is_pat(buf, 65536, 65536));    /* never-written block read from the host */
    end();
    /* a sidecar that is all zeros (never initialised), and one of the wrong size */
    assert(ftruncate(g_side_fd, 0) == 0 && ftruncate(g_side_fd, 131072) == 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK(strstr(g_log, "bad magic") != NULL);
    CHECK_EQ(rd_at(&d, 2 * 65536, 65536, buf), 0); CHECK(is_pat(buf, 2 * 65536, 65536));
    end();
    assert(ftruncate(g_side_fd, 4096) == 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK(strstr(g_log, "read failed or file too short") != NULL);
    end();

    /* a failed part fsync persists nothing: the bit must not get ahead of the data's durability */
    side_put(0, 0, 0);
    old = side_snapshot(&on);
    CHECK_EQ(side_begin(&d, 0), 0);
    CHECK_EQ(wr_at(&d, 9 * 65536, 65536, 0x99), 0);
    g_inj_fsync.err = 5; g_inj_fsync.skip = 0; g_inj_fsync.count = 1;
    CHECK(flush_now(&d) != 0);
    img = side_snapshot(&in);
    CHECK(in == on && memcmp(img, old, on) == 0);
    free(img);
    CHECK_EQ(flush_now(&d), 0);                                        /* retried: now durable */
    CHECK((side_word(0) & WB_(9)) != 0);
    /* a failed sidecar write fails the flush, the sidecar stays old, the next flush writes it */
    CHECK_EQ(wr_at(&d, 10 * 65536, 65536, 0x9a), 0);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 1;  /* the next host write is the sidecar block */
    CHECK(flush_now(&d) != 0);
    CHECK((side_word(0) & WB_(10)) == 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK((side_word(0) & WB_(10)) != 0);
    /* a failed sidecar fsync likewise */
    CHECK_EQ(wr_at(&d, 11 * 65536, 65536, 0x9b), 0);
    g_inj_fsync.err = 5; g_inj_fsync.skip = 1; g_inj_fsync.count = 1;  /* the part's fsync passes, the sidecar's fails */
    CHECK(flush_now(&d) != 0);
    CHECK_EQ(flush_now(&d), 0);
    CHECK((side_word(0) & WB_(11)) != 0);
    end();
    free(old); free(buf);
}

/* D: bit persisted, data lost.  A proven block that reads EIO is a real EIO; a legacy-seeded block (written, never proven) is zeroed, logged, and not read from the host again; the next write
 * of it starts from zeros and proves it. */
static void t_side_crash_d_data_lost(void)
{
    struct drv d;
    uint8_t *buf = malloc(65536);
    long reads;

    side_put(WB_(10) | WB_(11) | PB_(11), 0, 0);                       /* 10: seeded by the manager's extent query; 11: written by a core */
    CHECK_EQ(side_begin(&d, 0), 0);
    g_rf[3] = (struct rfail){ .err = 5, .lo = 10 * 65536, .hi = 12 * 65536 };
    CHECK_EQ(rd_at(&d, 10 * 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 65536, 0));
    CHECK(strstr(g_log, "LEGACY block unreadable") != NULL && strstr(g_log, "blk=10:") != NULL);
    reads = g_read_calls;
    CHECK_EQ(rd_at(&d, 10 * 65536, 65536, buf), 0);
    CHECK_EQ(g_read_calls, reads);                                     /* dropped: not read again */
    CHECK(rd_at(&d, 11 * 65536, 65536, buf) != 0);                     /* proven: a real EIO */
    /* a read spanning a good block, the legacy block and the bad proven block fails as a whole only because of the proven one */
    { uint8_t *big = malloc(3 * 65536); CHECK(rd_at(&d, 9 * 65536, 3 * 65536, big) != 0); free(big); }
    CHECK_EQ(wr_at(&d, 10 * 65536 + 8192, 4096, 0x3c), 0);             /* RMW of the dropped block: zeros, no host read of it */
    memset(g_rf, 0, sizeof(g_rf));
    CHECK_EQ(rd_at(&d, 10 * 65536, 65536, buf), 0);
    CHECK(is_fill(buf, 8192, 0) && is_fill(buf + 8192, 4096, 0x3c) && is_fill(buf + 12288, 65536 - 12288, 0));
    end();
    free(buf);
}

/* prealloc_complete: the part is all-allocated, so the split rule (one block per host call over unknown blocks) does not apply; without the flag the same write is split. */
static void t_side_complete_part(void)
{
    struct drv d; int used;

    side_put(0, 0, 1);
    CHECK_EQ(side_begin(&d, 0), 0);
    dev_blk_file_test_assume_allocated = 0;
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 0, 4, 0x41, &used), 0);
    CHECK_EQ(g_write_calls, 1);                                        /* one 256 KiB call */
    end();
    side_put(0, 0, 0);
    CHECK_EQ(side_begin(&d, 0), 0);
    dev_blk_file_test_assume_allocated = 0;
    hole_reset_log();
    CHECK_EQ(hole_write(&d, 0, 4, 0x41, &used), 0);
    CHECK_EQ(g_write_calls, 4);                                        /* control: four unknown blocks, four calls */
    end();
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

static void t_side_all(void)
{
    t_side_zero_reads();
    t_side_crash_a_before_write_completes();
    t_side_crash_b_unflushed_and_e_flushed();
    t_side_crash_c_torn_and_failed_persist();
    t_side_crash_d_data_lost();
    t_side_complete_part();
    t_read_cache();
    if (g_side_fd >= 0) { close(g_side_fd); unlink(g_side_path); g_side_fd = -1; }
}
