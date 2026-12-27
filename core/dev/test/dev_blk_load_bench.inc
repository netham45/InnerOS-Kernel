/*
 * dev_blk_load_bench.inc - a game's loading reads replayed against a model of Sony's disk (DEV_BLK_LOAD_BENCH=1), included by dev_blk_host.c.
 *
 * The request sizes and the reads in flight are those of Shadow of the Tomb Raider's load on the console (20 to 116 KiB, 0.4 to 3.5 on average, bursts deeper).  It runs on
 * the virtual clock (vt in dev_blk_host.c), so only the disk and the order of the calls count: computing costs nothing.  Names
 * the harness of kernel pf202 lacks are weak, so that the same file measures both.
 *
 * The disk: every 64 KiB block of a call is one command.  Commands overlap for DEV_BLK_LOAD_SSD_US (500) and then pass, one at a time, a stage of DEV_BLK_LOAD_BLOCK_US (200).
 * Fitted to the console's logs: 0.65 ms a read alone, 1.3 ms at 5.5 in flight (4200 reads/s).  A read of several blocks, or one that continues the file's last, starts three
 * blocks more, which Sony keeps.  A write holds its file against reads.
 */
extern int dev_blk_file_test_no_cap __attribute__((weak));
extern int dev_blk_test_no_layout __attribute__((weak));
extern unsigned dev_blk_file_test_cache_blocks __attribute__((weak));
extern unsigned dev_blk_file_test_read_blocks __attribute__((weak));

#define LB_FILES 36
#define LB_CACHE 512
#define LB_SLOTS 32
#define LB_SLOT_DESCS 32

static unsigned long g_lb_ssd_ns, g_lb_block_ns;
static struct {
    pthread_mutex_t m;
    uint64_t stage_free, read_end[LB_FILES], write_end[LB_FILES], seq_end[LB_FILES];
    struct { uint64_t key, ready; } cache[LB_CACHE];
    unsigned next;
    long calls, bytes, cmds, ahead, wcalls, wcmds;
    int active, peak;
    uint64_t busy_ns, since;
} lb = { .m = PTHREAD_MUTEX_INITIALIZER };

static uint64_t lb_command(uint64_t now)
{
    const uint64_t start = now + g_lb_ssd_ns > lb.stage_free ? now + g_lb_ssd_ns : lb.stage_free;

    lb.stage_free = start + g_lb_block_ns;
    return lb.stage_free;
}

static void lb_count(uint64_t now, int d)
{
    lb.busy_ns += (uint64_t)lb.active * (now - lb.since);
    lb.since = now;
    lb.active += d;
    if (lb.active > lb.peak)
        lb.peak = lb.active;
}

/* One host call: sleeps as long as the disk would take. */
static void lb_model(int file, uint64_t off, uint64_t len, int is_write)
{
    const uint64_t b0 = off >> 16, b1 = (off + len - 1) >> 16;
    uint64_t now, done = 0;

    pthread_mutex_lock(&lb.m);
    now = vt_now();
    if (!is_write)
        lb_count(now, 1);
    /* the file's lock: a write waits for the calls before it, a read for the writes before it */
    while (lb.write_end[file] > now || (is_write && lb.read_end[file] > now)) {
        const uint64_t until = lb.write_end[file] > now ? lb.write_end[file] : lb.read_end[file];

        pthread_mutex_unlock(&lb.m);
        vt_wait(NULL, 0, 0, until);
        pthread_mutex_lock(&lb.m);
        now = vt_now();
    }
    for (uint64_t b = b0; b <= b1; b++) {
        uint64_t ready = 0;

        for (int i = 0; i < LB_CACHE; i++)
            if (lb.cache[i].key == ((uint64_t)(file + 1) << 40 | b)) {
                ready = lb.cache[i].ready;
                if (is_write)
                    lb.cache[i].key = 0;
            }
        if (is_write || ready == 0) {
            ready = lb_command(now) + (is_write ? g_lb_ssd_ns : 0);
            lb.cmds += !is_write;
            lb.wcmds += is_write;
        }
        if (ready > done)
            done = ready;
    }
    if (is_write) {
        lb.wcalls++;
    } else {
        lb.calls++;
        lb.bytes += (long)len;
        if (b1 != b0 || (off != 0 && off == lb.seq_end[file]))
            for (uint64_t b = b1 + 1; b <= b1 + 3; b++) {
                const uint64_t key = (uint64_t)(file + 1) << 40 | b;
                int have = 0;

                for (int i = 0; i < LB_CACHE; i++)
                    have |= lb.cache[i].key == key;
                if (have)
                    continue;
                lb.cache[lb.next % LB_CACHE].key = key;
                lb.cache[lb.next++ % LB_CACHE].ready = lb_command(now);
                lb.ahead++;
            }
        lb.seq_end[file] = off + len;
    }
    if (is_write)
        lb.write_end[file] = done;
    else if (done > lb.read_end[file])
        lb.read_end[file] = done;
    pthread_mutex_unlock(&lb.m);
    vt_wait(NULL, 0, 0, done);
    if (!is_write) {
        pthread_mutex_lock(&lb.m);
        lb_count(vt_now(), -1);
        pthread_mutex_unlock(&lb.m);
    }
}

/* ---- the guest ------------------------------------------------------------------------------------------------------------------------------------------------ */

enum { LB_READ, LB_WRITE };
/* One program thread: a request at a time, `lo`..`hi` KiB in 4 KiB steps, in runs of `run` KiB from random places of the first `span` MiB. */
struct lb_stream {
    int disk, op, n;                                        /* n: this many threads alike */
    unsigned lo, hi, run, span;
};
struct lb_case {
    const char *name;
    struct lb_stream s[4];
};
static const struct lb_case lb_cases[] = {
    { "116 KiB, 1 thread, long runs", { { 0, LB_READ, 1, 104, 128, 4096, 12288 } } },
    { "21 KiB, 4 threads, scattered", { { 0, LB_READ, 4, 8, 32, 96, 12288 } } },
    { "36 KiB, 2 threads", { { 0, LB_READ, 2, 16, 56, 512, 12288 } } },
    { "41 KiB, 3 threads", { { 0, LB_READ, 3, 16, 64, 512, 12288 } } },
    { "116 KiB, 4 threads, short runs", { { 0, LB_READ, 4, 104, 128, 256, 12288 } } },
    { "mixed, burst of 8", { { 0, LB_READ, 4, 16, 56, 512, 12288 }, { 0, LB_READ, 4, 104, 128, 1024, 12288 } } },
    { "mixed, burst of 16", { { 0, LB_READ, 8, 16, 56, 512, 12288 }, { 0, LB_READ, 8, 104, 128, 1024, 12288 } } },
    { "4 KiB, 8 threads, random", { { 0, LB_READ, 8, 4, 4, 4, 12288 } } },
    { "1 MiB, 2 threads", { { 0, LB_READ, 2, 1024, 1024, 16384, 12288 } } },
    { "32 KiB again and again (3 MiB)", { { 0, LB_READ, 4, 32, 32, 256, 3 } } },
    { "32 KiB again and again (48 MiB)", { { 0, LB_READ, 4, 32, 32, 256, 48 } } },
    { "41 KiB, 3 threads, beside writes", { { 0, LB_READ, 3, 16, 64, 512, 12288 }, { 0, LB_WRITE, 4, 64, 128, 1024, 12288 } } },
    { "41 KiB, 3 threads, beside swap", { { 0, LB_READ, 3, 16, 64, 512, 12288 }, { 1, LB_WRITE, 6, 32, 64, 4096, 256 }, { 1, LB_READ, 2, 4, 64, 64, 256 } } },
    /* Borderlands 4 in busy play: few reads of the main disk, dozens of short ones of the swap disk */
    { "main disk, 16-120 KiB, 2 threads", { { 0, LB_READ, 2, 16, 120, 512, 12288 } } },
    { "main disk beside swap-in", { { 0, LB_READ, 2, 16, 120, 512, 12288 }, { 1, LB_READ, 28, 4, 32, 64, 256 } } },
    { "main disk beside wide swap-in", { { 0, LB_READ, 2, 16, 120, 512, 12288 }, { 1, LB_READ, 28, 64, 128, 256, 256 } } },
    { "main disk beside swap-in and -out", { { 0, LB_READ, 2, 16, 120, 512, 12288 }, { 1, LB_READ, 18, 4, 32, 64, 256 }, { 1, LB_WRITE, 10, 32, 64, 4096, 256 } } },
    { "swap-in, 4-32 KiB, 8 threads", { { 1, LB_READ, 8, 4, 32, 64, 256 } } },
    { "swap-in beside the main disk", { { 1, LB_READ, 8, 4, 32, 64, 256 }, { 0, LB_READ, 16, 104, 512, 4096, 12288 } } },
    { "writes alone", { { 0, LB_WRITE, 4, 64, 128, 1024, 12288 } } },
    { "swap-out alone", { { 1, LB_WRITE, 6, 32, 64, 4096, 256 } } },
    { "swap-in alone, 8 threads", { { 1, LB_READ, 8, 64, 64, 64, 256 } } },
};

static void lb_disk(int first, int parts, uint64_t size, uint32_t stripe, lkl_u32 flags)
{
    static lkl_s32 fds[2][32];
    lkl_s32 *f = fds[first != 4];
    struct lkl_boot_stripe_set set = { .size = size, .part_count = (lkl_u32)parts, .stripe_bytes = stripe, .fds = f };
    struct lkl_boot_disk disk = { .fd = first, .flags = LKL_BOOT_F_DISK_STRIPED | flags, .size = size, .stripe_sets = &set, .stripe_set_count = 1 };
    int id = -1;

    for (int i = 0; i < parts; i++) {
        char path[] = "/tmp/lkl-load-XXXXXX";
        int fd = mkstemp(path);

        assert(fd >= 0 && unlink(path) == 0 && ftruncate(fd, (off_t)(size / (unsigned)parts)) == 0);
        g_files[first + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        f[i] = first + i;
    }
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
}

static int lb_cmp(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return x < y ? -1 : x > y;
}

static void lb_case_run(const struct lb_case *c, unsigned ms)
{
    enum { MAX = 400000 };
    struct { const struct lb_stream *s; uint64_t at, left, t0; uint8_t *buf, *status; struct { uint32_t type, prio; uint64_t sector; } *hdr; uint32_t len; int busy; } st[LB_SLOTS];
    static uint64_t lat[MAX];
    struct drv d[2];
    uint64_t bytes = 0, wbytes = 0, start, end_at, now, sum = 0, rng = 88172645463325252ull;
    unsigned n = 0;
    int used = 0;

    reset_mocks();
    vt.busy = 1;                                            /* this thread; no other is left */
    dev_blk_file_test_no_read_cache = 0;
    memset(&lb.stage_free, 0, sizeof(lb) - offsetof(__typeof__(lb), stage_free));
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    lb_disk(4, 16, 128ull << 30, 1u << 20, 0);
    lb_disk(20, 8, 12ull << 30, 65536, LKL_BOOT_F_DISK_SWAP);
    drv_probe(&d[0], 0, 1, 1024);
    drv_probe(&d[1], 1, 1, 1024);
    g_booted = 1;
    for (int k = 0; k < 4 && c->s[k].n != 0; k++)
        for (int i = 0; i < c->s[k].n; i++, used++) {
            memset(&st[used], 0, sizeof(st[0]));
            st[used].s = &c->s[k];
            st[used].buf = arena_alloc(c->s[k].hi << 10);
            st[used].hdr = arena_alloc(16);
            st[used].status = arena_alloc(1);
        }
    /* What is swapped in was swapped out: fill the swap disk's span first, without the clock. */
    for (int k = 0; k < 4 && c->s[k].n != 0; k++)
        if (c->s[k].disk == 1) {
            uint8_t *page = arena_alloc(1u << 20);

            g_io_model = NULL;
            for (unsigned m = 0; m < c->s[k].span; m++) {
                void *v[16]; uint32_t l[16];

                for (int i = 0; i < 16; i++) { v[i] = page + i * 65536; l[i] = 65536; }
                g_arena_off = (g_arena_off + 63) & ~63ul;
                const unsigned long mark = g_arena_off;
                CHECK_EQ(blk_do(&d[1], 1, (uint64_t)m * 2048, 16, v, l, 0, NULL), 0);
                g_arena_off = mark;
            }
            vt_wait(NULL, 0, 100000000, 0);
            break;
        }
    g_io_model = lb_model;
    memset(&lb.stage_free, 0, sizeof(lb) - offsetof(__typeof__(lb), stage_free));
    start = lb.since = now = vt_now();
    end_at = start + ms * 1000000ull;
    for (;;) {
        int running = 0, kicked[2] = { 0, 0 };

        now = vt_now();
        for (int i = 0; i < used; i++) {
            const struct lb_stream *s = st[i].s;

            if (st[i].busy && __atomic_load_n(st[i].status, __ATOMIC_ACQUIRE) != 0xaa) {
                CHECK_EQ(*st[i].status, 0);
                st[i].busy = 0;
                if (now <= end_at) {
                    if (s->op == LB_WRITE)
                        wbytes += st[i].len;
                    else if (s->disk == c->s[0].disk) {
                        bytes += st[i].len;
                        sum += now - st[i].t0;
                        if (n < MAX) lat[n++] = now - st[i].t0;
                    }
                }
            }
            if (!st[i].busy && now < end_at) {
                struct drv *q = &d[s->disk];
                const uint16_t head = (uint16_t)(i * LB_SLOT_DESCS), num = q->q[0].num;
                uint16_t k = head;
                uint32_t len;

                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                if (st[i].left == 0) {
                    st[i].at = (rng >> 20) % ((((uint64_t)s->span << 20) - ((uint64_t)s->run << 10)) / 4096 + 1) * 4096;
                    if (s->run == s->hi)                    /* swap clusters are aligned */
                        st[i].at -= st[i].at % ((uint64_t)s->run << 10);
                    st[i].left = (uint64_t)s->run << 10;
                }
                len = (s->lo + (uint32_t)((rng >> 8) % ((s->hi - s->lo) / 4 + 1)) * 4) << 10;
                if (len > st[i].left)
                    len = (uint32_t)st[i].left;
                st[i].hdr->type = s->op == LB_WRITE;
                st[i].hdr->prio = 0;
                st[i].hdr->sector = st[i].at / 512;
                *st[i].status = 0xaa;
                st[i].len = len;
                st[i].at += len;
                st[i].left -= len;
                q->q[0].desc[k] = (struct vdesc){ (uint64_t)(uintptr_t)st[i].hdr, 16, 1, (uint16_t)(k + 1) };
                for (uint32_t o = 0; o < len;) {            /* folios of 64 KiB at most */
                    const uint32_t part = len - o > 65536 ? 65536 : len - o;

                    k++;
                    q->q[0].desc[k] = (struct vdesc){ (uint64_t)(uintptr_t)st[i].buf + o, part, (uint16_t)(1 | (s->op == LB_READ ? 2 : 0)), (uint16_t)(k + 1) };
                    o += part;
                }
                k++;
                q->q[0].desc[k] = (struct vdesc){ (uint64_t)(uintptr_t)st[i].status, 1, 2, 0 };
                q->q[0].avail->ring[q->q[0].avail_idx % num] = head;
                q->q[0].avail_idx++;
                __atomic_store_n(&q->q[0].avail->idx, q->q[0].avail_idx, __ATOMIC_SEQ_CST);
                st[i].t0 = vt_now();
                st[i].busy = 1;
                kicked[s->disk] = 1;
            }
            running += st[i].busy;
        }
        for (int k = 0; k < 2; k++)
            if (kicked[k])
                drv_notify(&d[k], 0);
        if (running == 0)
            break;
        vt_wait(NULL, 0, 10000, 0);
    }
    pthread_mutex_lock(&lb.m);
    lb_count(vt_now(), 0);
    const double secs = ms / 1000.0, held = (double)lb.busy_ns / 1e9 / secs;
    const long calls = lb.calls, cmds = lb.cmds, ahead = lb.ahead, hbytes = lb.bytes, wcalls = lb.wcalls, wcmds = lb.wcmds;
    const int peak = lb.peak;
    pthread_mutex_unlock(&lb.m);
    g_io_model = NULL;
    qsort(lat, n, sizeof(lat[0]), lb_cmp);
    printf("load|%s|%.1f|%.0f|%.2f|%.2f|%.2f|%.2f|%d|%ld|%.0f|%.2f|%.1f|%ld|%ld\n", c->name, (double)bytes / 1e6 / secs, n / secs, n ? (double)sum / n / 1e6 : 0,
           n ? (double)lat[n / 2] / 1e6 : 0, n ? (double)lat[n * 99ull / 100] / 1e6 : 0, held, peak, calls, calls ? (double)hbytes / (double)calls / 1024 : 0,
           bytes ? (double)(cmds + ahead) * 65536 / (double)bytes : 0, (double)wbytes / 1e6 / secs, wcalls, wcmds);
    fflush(stdout);
    lkl_dev_fini();
    for (int i = 4; i < 28; i++) {
        close(g_files[i].real_fd);
        g_files[i].real_fd = -1;
    }
}

static void t_load_bench(void)
{
    const char *only = getenv("DEV_BLK_LOAD_CASE"), *v;
    const unsigned ms = (v = getenv("DEV_BLK_LOAD_MS")) ? (unsigned)atoi(v) : 1000;

    g_lb_ssd_ns = ((v = getenv("DEV_BLK_LOAD_SSD_US")) ? strtoul(v, NULL, 0) : 500) * 1000;
    g_lb_block_ns = ((v = getenv("DEV_BLK_LOAD_BLOCK_US")) ? strtoul(v, NULL, 0) : 200) * 1000;
    if (&dev_blk_file_test_no_cap != NULL) dev_blk_file_test_no_cap = 0;
    if (&dev_blk_test_no_layout != NULL) dev_blk_test_no_layout = 0;
    if (&dev_blk_file_test_cache_blocks != NULL) dev_blk_file_test_cache_blocks = (v = getenv("DEV_BLK_LOAD_CACHE_MIB")) ? (unsigned)atoi(v) * 16 : 0;
    if (&dev_blk_file_test_read_blocks != NULL) dev_blk_file_test_read_blocks = (v = getenv("DEV_BLK_LOAD_READ_BLOCKS")) ? (unsigned)atoi(v) : 0;
    vt.now = 1000000000ull;
    vt.on = 1;
    g_devbuf = malloc(DEVBUF_BYTES);                        /* the console's donated region: the cache has its shipped size */
    printf("load|case|MB/s|reads/s|mean ms|p50 ms|p99 ms|host reads in flight|peak|host reads|KiB each|SSD bytes per byte|written MB/s|host writes|blocks written\n");
    for (unsigned i = 0; i < sizeof(lb_cases) / sizeof(lb_cases[0]); i++)
        if (only == NULL || atoi(only) == (int)i)
            lb_case_run(&lb_cases[i], ms);
    printf("devbuf %lu KiB used of %lu\n", g_devbuf_off >> 10, DEVBUF_BYTES >> 10);
    free(g_devbuf);
    g_devbuf = NULL;
    vt.on = 0;
}
