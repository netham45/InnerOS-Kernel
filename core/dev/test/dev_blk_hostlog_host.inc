/* Host write log (`ps5: blk wlog`, dev_blk_file.c file_wlog_*) and `blkdiag dur`: every host write/fsync call is one record of a packed base64 line; a decoder rebuilds the calls, a missing
 * line shows as a jump of the sequence number, and the volume at 480 calls/s stays small.  Included by dev_blk_host.c after hole_write(). */

struct hl_rec {
    int disk, fsync, hole, err;
    unsigned part;
    uint64_t blk, cnt;
    uint32_t seq, ms;
};
struct hl_line {
    int disk;
    uint32_t seq, ms, n;
    int len;                                         /* characters of the whole line, newline included */
};

static int hl_b64(const char *s, uint8_t *out, int max)
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int n = 0, acc = 0, bits = 0;

    for (; *s && *s != '\n'; s++) {
        const char *p = strchr(a, *s);

        if (p == NULL || *s == 0)
            return -1;
        acc = (acc << 6) | (int)(p - a);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= max)
                return -1;
            out[n++] = (uint8_t)(acc >> bits);
            acc &= (1 << bits) - 1;
        }
    }
    return n;
}

static const uint8_t *hl_varint(const uint8_t *p, const uint8_t *end, uint64_t *v)
{
    int sh = 0;

    *v = 0;
    while (p < end) {
        const uint8_t b = *p++;

        *v |= (uint64_t)(b & 0x7f) << sh;
        if (!(b & 0x80))
            return p;
        sh += 7;
    }
    return NULL;
}

/* Decode one "ps5: blk wlog ..." line; returns the record count or -1. */
static int hl_decode(const char *line, struct hl_rec *out, int max, struct hl_line *hdr)
{
    static const char pre[] = "ps5: blk wlog ";
    char disk = 0, b64[256];
    unsigned seq, ms, n;
    uint8_t raw[160];
    const uint8_t *p, *end;
    uint32_t end_blk[64] = { 0 };
    uint64_t prev_ms;
    int len;

    if (strncmp(line, pre, sizeof(pre) - 1) != 0)
        return -1;
    if (sscanf(line + sizeof(pre) - 1, "d=%c s=%u t=%u n=%u %255s", &disk, &seq, &ms, &n, b64) != 5)
        return -1;
    len = hl_b64(b64, raw, sizeof(raw));
    if (len < 0 || n > (unsigned)max)
        return -1;
    hdr->disk = disk; hdr->seq = seq; hdr->ms = ms; hdr->n = n; hdr->len = (int)strlen(line) + 1;
    p = raw; end = raw + len; prev_ms = ms;
    for (unsigned i = 0; i < n; i++) {
        struct hl_rec *r = &out[i];
        uint64_t v;
        uint8_t f;

        if (p >= end)
            return -1;
        f = *p++;
        memset(r, 0, sizeof(*r));
        r->disk = disk; r->seq = seq + i;
        r->fsync = f & 1; r->hole = (f >> 1) & 1;
        r->part = f >> 4;
        if (r->part == 15) {
            if ((p = hl_varint(p, end, &v)) == NULL) return -1;
            r->part = (unsigned)v;
        }
        if ((p = hl_varint(p, end, &v)) == NULL) return -1;
        prev_ms += v;
        r->ms = (uint32_t)prev_ms;
        if (!r->fsync) {
            int64_t d;

            if ((p = hl_varint(p, end, &v)) == NULL) return -1;
            d = (int64_t)(v >> 1) ^ -(int64_t)(v & 1);
            r->blk = (uint64_t)((int64_t)end_blk[r->part] + d);
            r->cnt = 1;
            if (!(f & 8)) {
                if ((p = hl_varint(p, end, &v)) == NULL) return -1;
                r->cnt = v + 2;
            }
            end_blk[r->part] = (uint32_t)(r->blk + r->cnt);
        }
        if (f & 4) {
            if ((p = hl_varint(p, end, &v)) == NULL) return -1;
            r->err = (int)v;
        }
    }
    return (int)n;
}

/* All records of the captured wlog lines, in line order; *gap = records missing between consecutive lines of one disk (sequence jumps), *maxlen = the longest line. */
static uint32_t hl_ln[256];                                              /* records of each line of the last hl_all, skipped ones included */
static int hl_all(struct hl_rec *recs, int max, uint32_t *gap, int *maxlen, int skip_line, int *nlines)
{
    int total = 0, li = 0;
    uint32_t next[2] = { 0, 0 };
    int have[2] = { 0, 0 };
    char *s = g_hl, *e;

    if (gap) *gap = 0;
    if (maxlen) *maxlen = 0;
    while ((e = strchr(s, '\n')) != NULL) {
        char line[512];
        struct hl_line h;
        int n;

        snprintf(line, sizeof(line), "%.*s", (int)(e - s), s);
        s = e + 1;
        n = hl_decode(line, recs + total, max - total, &h);
        CHECK(n >= 0);
        if (n < 0)
            continue;
        if (maxlen && h.len > *maxlen) *maxlen = h.len;
        hl_ln[li & 255] = h.n;
        if (li++ == skip_line)
            continue;
        if (h.disk >= 'a' && h.disk <= 'b') {
            const int k = h.disk - 'a';

            if (have[k] && gap) *gap += h.seq - next[k];
            have[k] = 1; next[k] = h.seq + h.n;
        }
        total += n;
    }
    if (nlines) *nlines = li;
    return total;
}

static void hl_reset_capture(void)
{
    g_hl[0] = 0; g_hl_n = 0; g_hl_lines = 0; g_hl_bytes = 0; g_pr_trunc = 0;
}

static void hl_expect(const struct hl_rec *r, int fsync, int hole, unsigned part, uint64_t blk, uint64_t cnt, int err, uint32_t ms)
{
    CHECK_EQ(r->fsync, fsync);
    CHECK_EQ(r->hole, hole);
    CHECK_EQ(r->part, part);
    if (!fsync) {
        CHECK_EQ(r->blk, blk);
        CHECK_EQ(r->cnt, cnt);
    }
    CHECK_EQ(r->err, err);
    CHECK_EQ(r->ms, ms);
}

/* The record stream of a run that has holes, a coalesced run, a failed write and an fsync decodes to exactly those host calls, with their completion times. */
static void t_hostlog_roundtrip(void)
{
    struct drv d; struct hl_rec *rec = calloc(256, sizeof(*rec)); int used, k = 0, total;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_assume_allocated = 0;
    hl_reset_capture();
    atomic_store(&g_fake_ns, 1000ull * 1000000ull);                       /* 1000 ms */
    CHECK_EQ(hole_write(&d, 0, 4, 0x41, &used), 0);                      /* four unknown blocks: four one-block calls, each a hole fill */
    atomic_store(&g_fake_ns, 1005ull * 1000000ull);
    CHECK_EQ(hole_write(&d, 0, 4, 0x42, &used), 0);                      /* known now: one call of four blocks */
    atomic_store(&g_fake_ns, 1009ull * 1000000ull);
    for (int b = 8; b < 11; b++) CHECK_EQ(hole_write(&d, (uint64_t)b, 1, 0x43, &used), 0);
    atomic_store(&g_fake_ns, 1200ull * 1000000ull);
    CHECK_EQ(hole_write(&d, 7, 5, 0x44, &used), 0);                      /* 7 alone (hole), 8..10 together, 11 alone (hole) */
    atomic_store(&g_fake_ns, 1300ull * 1000000ull);
    g_inj_write.err = 28; g_inj_write.skip = 0; g_inj_write.count = 1;
    CHECK_EQ(hole_write(&d, 12, 1, 0x45, &used), 1);                     /* ENOSPC on a hole: recorded with errno 28 */
    atomic_store(&g_fake_ns, 1400ull * 1000000ull);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);               /* FLUSH: one host fsync of the dirty part */
    end();
    total = hl_all(rec, 256, NULL, NULL, -1, NULL);
    CHECK_EQ(total, 1 + 1 + 3 + 1 + 1 + 1);
    hl_expect(&rec[k++], 0, 1, 0, 0, 4, 0, 1000);
    hl_expect(&rec[k++], 0, 0, 0, 0, 4, 0, 1005);
    for (int b = 8; b < 11; b++) hl_expect(&rec[k++], 0, 1, 0, (uint64_t)b, 1, 0, 1009);
    hl_expect(&rec[k++], 0, 1, 0, 7, 5, 0, 1200);
    hl_expect(&rec[k++], 0, 1, 0, 12, 1, 28, 1300);
    hl_expect(&rec[k++], 1, 0, 0, 0, 0, 0, 1400);
    CHECK_EQ(rec[0].seq, 0);
    for (int i = 1; i < total; i++) CHECK_EQ(rec[i].seq, rec[i - 1].seq + 1);   /* gapless */
    CHECK_EQ(g_pr_trunc, 0);
    free(rec);
    atomic_store(&g_fake_ns, 0);
}

/* A lost line shows as a jump of the sequence number; the number of missing records is exact. */
static void t_hostlog_seq_gap(void)
{
    struct drv d; struct hl_rec *rec = calloc(1024, sizeof(*rec)); uint32_t gap = 99; int used, n, lines, full, maxlen;
    uint8_t *buf = arena_alloc(65536); void *bb[1] = { buf }; uint32_t bl[1] = { 65536 };

    (void)used;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    hl_reset_capture();
    atomic_store(&g_fake_ns, 5000ull * 1000000ull);
    for (int i = 0; i < 100; i++) {
        atomic_fetch_add(&g_fake_ns, 3000000ull);
        CHECK_EQ(blk_do(&d, 1, (uint64_t)(i % 16) * 128, 1, bb, bl, 0, NULL), 0);
    }
    end();
    full = hl_all(rec, 1024, &gap, &maxlen, -1, &lines);
    CHECK_EQ(full, 101);                                                  /* 100 writes and the teardown's fsync */
    CHECK_EQ(gap, 0);
    CHECK(lines >= 4);                                                    /* 32 records at most per line */
    CHECK(maxlen <= 199);
    n = hl_all(rec, 1024, &gap, NULL, 1, NULL);                           /* drop the second line */
    CHECK_EQ(gap, hl_ln[1]);
    CHECK_EQ(n, 101 - (int)hl_ln[1]);
    n = hl_all(rec, 1024, &gap, NULL, 0, NULL);                           /* a lost first line leaves no jump to see: the decoder reports the first seq it has */
    CHECK_EQ(gap, 0);
    CHECK_EQ(rec[0].seq, hl_ln[0]);
    free(rec);
    atomic_store(&g_fake_ns, 0);
}

/* A pending line is printed once it is a second old (the sampler's tick), not before, and the teardown flushes the rest. */
static void t_hostlog_flush_age(void)
{
    struct drv d; int used;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    hl_reset_capture();
    atomic_store(&g_fake_ns, 7000ull * 1000000ull);
    CHECK_EQ(hole_write(&d, 0, 1, 0x51, &used), 0);
    dev_blk_wlog_tick();
    CHECK_EQ(g_hl_lines, 0);                                              /* 0 ms old */
    atomic_store(&g_fake_ns, 7900ull * 1000000ull);
    dev_blk_wlog_tick();
    CHECK_EQ(g_hl_lines, 0);                                              /* 900 ms old */
    atomic_store(&g_fake_ns, 8000ull * 1000000ull);
    dev_blk_wlog_tick();
    CHECK_EQ(g_hl_lines, 1);                                              /* 1000 ms */
    dev_blk_wlog_tick();
    CHECK_EQ(g_hl_lines, 1);                                              /* nothing pending */
    CHECK_EQ(hole_write(&d, 1, 1, 0x52, &used), 0);
    end();
    CHECK_EQ(g_hl_lines, 2);                                              /* teardown */
    atomic_store(&g_fake_ns, 0);
}

/* 480 host calls/s at saturation (every 40th call a FLUSH, the others a part-file write of one 64 KiB block of a 64 GiB disk: at a random block, or the next one): lines, characters and
 * core-ring entries (118 payload bytes each) per second of the log. */
static void t_hostlog_rate_run(int sequential)
{
    enum { SECONDS = 20, RATE = 480, CALLS = SECONDS * RATE };
    struct drv d; struct hl_rec *rec = calloc(CALLS + 1024, sizeof(*rec)); uint64_t x = 88172645463325252ull, next = 1u << 19;
    uint8_t *buf = arena_alloc(65536); void *bb[1] = { buf }; uint32_t bl[1] = { 65536 };
    uint32_t gap; int total, lines, maxlen;
    const uint64_t base = 20000ull * 1000000ull;

    extern int dev_blk_file_test_trim_bytes;

    dev_blk_file_test_trim_bytes = 0x7fffffff;                           /* this counts the log's records of writes and FLUSH fsyncs: no host-dirty trim in it (t_root_trimmed covers that) */
    CHECK_EQ(begin_queues(0, 1u << 20, 64ull << 30, &d, 1), 0);
    dev_blk_file_test_assume_allocated = 0;
    hl_reset_capture();
    for (int i = 0; i < CALLS; i++) {
        atomic_store(&g_fake_ns, base + (uint64_t)i * 1000000000ull / RATE);
        if (i % 40 == 39) {
            CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
        } else {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            CHECK_EQ(blk_do(&d, 1, (sequential ? next++ : x % (1u << 20)) * 128, 1, bb, bl, 0, NULL), 0);
        }
        dev_blk_wlog_tick();
    }
    atomic_store(&g_fake_ns, base + (uint64_t)(SECONDS + 2) * 1000000000ull);
    dev_blk_wlog_tick();
    end();
    dev_blk_file_test_trim_bytes = 0;
    total = hl_all(rec, CALLS + 1024, &gap, &maxlen, -1, &lines);
    CHECK_EQ(total, CALLS);                                              /* every call is one record: a write, or the one fsync of a FLUSH (the dirty part) */
    CHECK_EQ(gap, 0);
    CHECK_EQ(g_pr_trunc, 0);
    CHECK(maxlen <= 199);
    printf("HOSTLOG_RATE %s calls_per_s=%d seconds=%d records=%d lines=%d lines_per_s=%.2f bytes=%u bytes_per_s=%.0f ring_entries_per_s=%.1f avg_records_per_line=%.1f max_line=%d\n",
           sequential ? "sequential" : "random", RATE, SECONDS, total, lines, (double)lines / SECONDS, g_hl_bytes, (double)g_hl_bytes / SECONDS,
           (double)lines * (((double)g_hl_bytes / lines + 117) / 118 > 1 ? (int)(((double)g_hl_bytes / lines + 117) / 118) : 1) / SECONDS, (double)total / lines, maxlen);
    CHECK(g_hl_bytes / SECONDS < 8000);
    free(rec);
    atomic_store(&g_fake_ns, 0);
}

static void t_hostlog_rate(void)
{
    t_hostlog_rate_run(0);
    t_hostlog_rate_run(1);
}

/* Dump the decoded calls of a run of known shape for ps5/pf/pfview tests (DEV_BLK_HOSTLOG_DUMP=path): the wlog lines, then one "call" line per host call. */
static void t_hostlog_dump(const char *path)
{
    struct drv d; struct hl_rec *rec = calloc(256, sizeof(*rec)); int used, total;
    FILE *f;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    dev_blk_file_test_assume_allocated = 0;
    hl_reset_capture();
    atomic_store(&g_fake_ns, 1000ull * 1000000ull);
    CHECK_EQ(hole_write(&d, 0, 4, 0x41, &used), 0);
    atomic_store(&g_fake_ns, 1005ull * 1000000ull);
    CHECK_EQ(hole_write(&d, 0, 4, 0x42, &used), 0);
    atomic_store(&g_fake_ns, 1200ull * 1000000ull);
    CHECK_EQ(hole_write(&d, 7, 5, 0x44, &used), 0);
    for (int b = 0; b < 6; b++)                                          /* single-block hole fills: 4, 5, 6, 13, 14, 15 */
        CHECK_EQ(hole_write(&d, (uint64_t)(b < 3 ? 4 + b : 10 + b), 1, 0x46, &used), 0);
    atomic_store(&g_fake_ns, 1300ull * 1000000ull);
    g_inj_write.err = 28; g_inj_write.skip = 0; g_inj_write.count = 1;
    CHECK_EQ(hole_write(&d, 12, 1, 0x45, &used), 1);
    atomic_store(&g_fake_ns, 1400ull * 1000000ull);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    end();
    total = hl_all(rec, 256, NULL, NULL, -1, NULL);
    f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(g_hl, f);
        for (int i = 0; i < total; i++)
            fprintf(f, "call seq=%u d=%c op=%s part=%u blk=%llu cnt=%llu hole=%d err=%d ms=%u\n", rec[i].seq, rec[i].disk, rec[i].fsync ? "fsync" : "write", rec[i].part,
                    (unsigned long long)rec[i].blk, (unsigned long long)rec[i].cnt, rec[i].hole, rec[i].err, rec[i].ms);
        fclose(f);
    }
    free(rec);
    atomic_store(&g_fake_ns, 0);
}

#ifdef PROF_TESTS
/* `blkdiag dur`: dirty parts and the age of the oldest unsynced write until an fsync covers it, then the last successful fsync and the fsync counters. */
static void t_blkdiag_dur(void)
{
    struct drv d; int used;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_fake_ns, 1000ull * 1000000000ull);
    CHECK_EQ(hole_write(&d, 0, 1, 0x61, &used), 0);
    atomic_store(&g_fake_ns, 1003ull * 1000000000ull);
    g_log[0] = 0;
    dev_blk_profile_line();
    CHECK(strstr(g_log, "ps5: blkdiag dur disk=vda now_ms=1003000 parts=1 dirty=1 unsynced_ms=3000 fsync_ok_ms=0 fsync_ago_ms=0\n") != NULL);
    CHECK(strstr(g_log, "ps5: blkdiag dur2 disk=vda fsync=0/0/0/0 wb=0/0/0/0 cached=0/0 written_kib=0 wlog=1/0/0\n") != NULL);
    atomic_store(&g_fake_ns, 1004ull * 1000000000ull);
    atomic_store(&g_fsync_delay_us, 20000);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    atomic_store(&g_fsync_delay_us, 0);
    atomic_store(&g_fake_ns, 1005ull * 1000000000ull);
    g_log[0] = 0;
    dev_blk_profile_line();
    CHECK(strstr(g_log, "ps5: blkdiag dur disk=vda now_ms=1005000 parts=1 dirty=0 unsynced_ms=0 fsync_ok_ms=1004000 fsync_ago_ms=1000\n") != NULL);
    CHECK(strstr(g_log, "ps5: blkdiag dur2 disk=vda fsync=1/0/") != NULL);
    CHECK(strstr(g_log, "wlog=2/1/") != NULL);                            /* one write and one fsync; the 5 s old pending line was printed by the fsync's record */
    CHECK(strstr(g_log, "ps5: blkdiag durs rd=") != NULL);
    atomic_store(&g_inj_fsync.err, 5); g_inj_fsync.count = 1;
    CHECK_EQ(hole_write(&d, 1, 1, 0x62, &used), 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 1);                /* the failed fsync leaves the part dirty and counts as an error */
    g_log[0] = 0;
    dev_blk_profile_line();
    CHECK(strstr(g_log, "dirty=1 unsynced_ms=") != NULL);
    CHECK(strstr(g_log, "fsync=2/1/") != NULL);
    end();
    atomic_store(&g_fake_ns, 0);
}
#endif

#ifdef WB_TESTS
/* With the write-back ring the host calls happen after the guest was answered; they are still logged, and the FLUSH's fsync after them. */
static void t_hostlog_wb(void)
{
    struct drv d; struct hl_rec *rec = calloc(64, sizeof(*rec)); int total, writes = 0, fsyncs = 0;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    hl_reset_capture();
    for (int i = 0; i < 3; i++) {
        struct blkreq r;
        int base = *(volatile uint16_t *)&d.q[0].used->idx;

        put_write(&d, &r, 700 + i * 128, 4096, 0x5a + i);
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, base + 1, 5000));
    }
    CHECK_EQ(flush_now(&d), 0);
    end();
    total = hl_all(rec, 64, NULL, NULL, -1, NULL);
    for (int i = 0; i < total; i++) {
        writes += !rec[i].fsync;
        fsyncs += rec[i].fsync;
        CHECK_EQ(rec[i].err, 0);
    }
    CHECK(writes >= 1 && writes <= 3);                                    /* merged or not, every host write call is there */
    CHECK_EQ(writes, g_write_calls);
    CHECK(fsyncs >= 1);
    CHECK_EQ(g_pr_trunc, 0);
    free(rec);
}
#endif
