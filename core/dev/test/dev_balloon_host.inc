/*
 * dev_balloon_host.inc - tests of the virtio-balloon device (core/dev/dev_balloon.c) and LKL_CTL_BALLOON (docs/PS5_GPU_BALLOON.md), a piece of dev_blk_host.c (#included in place).
 *
 * The real device runs on the real virtio-mmio transport (dev_virtio.c).  Two fakes talk to it:
 *   - a FAKE GUEST: a guest RAM model (every 4 KiB page of the 64 MiB arena is RESERVED / FREE / USED / BALLOON) and a thread that behaves like the stock Linux driver: it follows the config
 *     `num_pages` target, inflates up to 256 pages per buffer taking them from its free pages, deflates the NEWEST ballooned pages first (LIFO), and WAITS for the host to complete every buffer
 *     before it frees (deflate) the pages; it answers statistics requests; it can also deflate on its own (the OOM / misprediction case).  It writes into a page only while the page is its own.
 *   - a FAKE GPUD: calls the ctl entry (lkl_dev_balloon_ctl), keeps a shadow of the windows it owns, writes a pattern into every page of a window it owns and verifies it before it gives the window
 *     back, never touches a window it does not own.
 * Violations are counted where they can be seen: a deflate buffer acknowledged while the controller still owns a window of it (v_ack_owned), a window granted twice (v_double), a granted window
 * with a page the guest does not hold in its balloon (v_not_ballooned), a pattern overwritten (v_corrupt).  Every test ends with the same consistency check.  tests/core_balloon_host.py runs
 * this suite against the real source and against mutants of it (each must make the suite fail).
 */
#include <sys/mman.h>

#define BT_PAGE   4096u
#define BT_WIN    (2u << 20)
#define BT_NPAGES (ARENA_BYTES / BT_PAGE)
#define BT_NWIN   (ARENA_BYTES / BT_WIN)

enum { PG_RESERVED, PG_FREE, PG_USED, PG_BALLOON };

static struct fg {
    struct drv d;
    pthread_mutex_t m;
    uint8_t *st;                    /* PG_* per page */
    uint64_t base_pfn;
    uint32_t *bal;                  /* the guest's balloon list (page indices), newest last */
    uint32_t nbal;
    uint32_t actual;                /* pages the guest counts as ballooned */
    uint32_t cursor;
    pthread_t th;
    int running, stop;
    int scatter, stats_off, no_inflate, paused;
    uint32_t forced_deflate;        /* pages the guest gives back on its own */
    uint32_t keep_free;             /* the allocator hands out nothing when this few pages are free */
    uint32_t cache_pages;           /* reclaimable page cache the guest reports as available */
    volatile int deflating;
    uint64_t deflate_wait_max_us, deflates, inflates;
    uint32_t *pbuf;                 /* PFN array of the buffer in flight (guest RAM) */
    uint8_t *sbuf;                  /* statistics buffer (guest RAM) */
    uint32_t stats_seen;
    unsigned rng;
} fg;

static _Atomic int gp_owned[BT_NWIN + 1];
static _Atomic int v_ack_owned, v_double, v_not_ballooned, v_corrupt, v_touch_unowned, v_misc;
static _Atomic uint32_t gp_epoch;
static uint64_t gp_pat_seed;

static uint64_t bt_pat(uint32_t w, uint32_t p) { return 0x9e3779b97f4a7c15ull * ((uint64_t)w * 1024u + p + 1u) ^ gp_pat_seed; }
static volatile uint64_t *bt_word(uint32_t w, uint32_t p) { return (volatile uint64_t *)(g_arena + (uint64_t)w * BT_WIN + (uint64_t)p * BT_PAGE); }
static uint64_t bt_now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u; }
static uint32_t bt_rnd(unsigned *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }

/* ---- fake guest ---------------------------------------------------------------------------------------------------------------------------------------------------------- */

static uint32_t fg_free_count(void)
{
    uint32_t i, n = 0;

    for (i = 0; i < BT_NPAGES; i++)
        if (fg.st[i] == PG_FREE)
            n++;
    return n;
}

static void fg_stats_post(void)
{
    uint32_t freep;
    uint64_t v[3];
    int i;

    pthread_mutex_lock(&fg.m);
    freep = fg_free_count();
    pthread_mutex_unlock(&fg.m);
    v[0] = (uint64_t)freep * BT_PAGE;                              /* MEMFREE (4) */
    v[1] = (uint64_t)BT_NPAGES * BT_PAGE;                          /* MEMTOT (5) */
    v[2] = ((uint64_t)freep + fg.cache_pages) * BT_PAGE;           /* AVAIL (6) */
    for (i = 0; i < 3; i++) {
        uint16_t tag = (uint16_t)(4 + i);

        memcpy(fg.sbuf + i * 10, &tag, 2);
        memcpy(fg.sbuf + i * 10 + 2, &v[i], 8);
    }
    {
        void *b[1] = { fg.sbuf };
        uint32_t l[1] = { 30 };

        drv_submit(&fg.d, 2, 1, b, l, 0);
        drv_notify(&fg.d, 2);
    }
}

static int fg_pick(void)
{
    uint32_t i, tries;

    if (fg.keep_free != 0 && fg_free_count() <= fg.keep_free)
        return -1;
    if (fg.scatter) {
        for (tries = 0; tries < 4096; tries++) {
            i = bt_rnd(&fg.rng) % BT_NPAGES;
            if (fg.st[i] == PG_FREE)
                return (int)i;
        }
        return -1;
    }
    for (i = 0; i < BT_NPAGES; i++) {
        uint32_t k = (fg.cursor + i) % BT_NPAGES;

        if (fg.st[k] == PG_FREE) {
            fg.cursor = k + 1;
            return (int)k;
        }
    }
    return -1;
}

static void fg_buf_exchange(int q, uint32_t n)
{
    void *b[1] = { fg.pbuf };
    uint32_t l[1] = { n * 4 };
    int before = __atomic_load_n(&fg.d.q[q].used->idx, __ATOMIC_ACQUIRE);
    uint64_t t0 = bt_now_us();

    drv_submit(&fg.d, q, 1, b, l, 0);
    drv_notify(&fg.d, q);
    while (__atomic_load_n(&fg.d.q[q].used->idx, __ATOMIC_ACQUIRE) == (uint16_t)before) {      /* tell_host: the stock driver sleeps until the host used the buffer */
        if (fg.stop)
            return;
        usleep(300);
    }
    if (q == 1) {
        uint64_t w = bt_now_us() - t0;

        if (w > fg.deflate_wait_max_us)
            fg.deflate_wait_max_us = w;
    }
}

static void fg_inflate_batch(uint32_t n)
{
    uint32_t k = 0;

    pthread_mutex_lock(&fg.m);
    while (k < n && k < 256) {
        int i = fg_pick();

        if (i < 0)
            break;
        fg.st[i] = PG_BALLOON;
        fg.bal[fg.nbal++] = (uint32_t)i;
        fg.pbuf[k++] = (uint32_t)(fg.base_pfn + (uint64_t)i);
    }
    fg.actual += k;
    pthread_mutex_unlock(&fg.m);
    if (k == 0) {
        usleep(2000);                                             /* "Out of puff": the driver sleeps and retries */
        return;
    }
    fg_buf_exchange(0, k);
    fg.inflates++;
    mmio_w(&fg.d, 0x104, fg.actual);                              /* config `actual` */
}

static void fg_deflate_batch(uint32_t n)
{
    uint32_t k, i;
    uint32_t idx[256];

    pthread_mutex_lock(&fg.m);
    if (n > fg.nbal)
        n = fg.nbal;
    if (n > 256)
        n = 256;
    for (k = 0; k < n; k++) {                                    /* the newest first */
        idx[k] = fg.bal[--fg.nbal];
        fg.pbuf[k] = (uint32_t)(fg.base_pfn + idx[k]);
    }
    fg.actual -= n;
    pthread_mutex_unlock(&fg.m);
    if (n == 0)
        return;
    fg.deflating = 1;
    fg_buf_exchange(1, n);
    if (fg.stop)
        return;
    pthread_mutex_lock(&fg.m);
    for (i = 0; i < n; i++) {
        uint32_t w = idx[i] / 512;

        if (atomic_load(&gp_owned[w]))                           /* the host acknowledged while the controller still owns the window: the pages are the guest's now */
            atomic_fetch_add(&v_ack_owned, 1);
        fg.st[idx[i]] = PG_FREE;
    }
    pthread_mutex_unlock(&fg.m);
    for (i = 0; i < n; i++)                                      /* the guest uses its pages again */
        *(volatile uint64_t *)(g_arena + (uint64_t)idx[i] * BT_PAGE) = 0xdeadbeef00000000ull | idx[i];
    fg.deflates++;
    fg.deflating = 0;
    mmio_w(&fg.d, 0x104, fg.actual);
}

static void fg_step(void)
{
    uint32_t num;

    if (!fg.stats_off) {
        uint16_t used = __atomic_load_n(&fg.d.q[2].used->idx, __ATOMIC_ACQUIRE);

        if (used != (uint16_t)fg.stats_seen) {
            fg.stats_seen = used;
            fg_stats_post();
        }
    }
    if (fg.forced_deflate != 0) {
        uint32_t n = fg.forced_deflate > 256 ? 256 : fg.forced_deflate;

        fg.forced_deflate -= n;
        fg_deflate_batch(n);
        return;
    }
    if (fg.paused)
        return;
    num = mmio_r(&fg.d, 0x100);
    if (num > fg.actual && !fg.no_inflate)
        fg_inflate_batch(num - fg.actual);
    else if (num < fg.actual)
        fg_deflate_batch(fg.actual - num);
}

static void *fg_thread(void *arg)
{
    (void)arg;
    while (!fg.stop) {
        fg_step();
        usleep(300);
    }
    return NULL;
}

static void fg_start(void)
{
    fg.stop = 0;
    fg.running = 1;
    pthread_create(&fg.th, NULL, fg_thread, NULL);
}

static void fg_halt(void)
{
    if (fg.running) {
        fg.stop = 1;
        pthread_join(fg.th, NULL);
        fg.running = 0;
    }
}

/* ---- fake gpud ------------------------------------------------------------------------------------------------------------------------------------------------------------ */

static int gp_ctl(struct lkl_ctl_balloon_args *a, uint32_t cmd, uint64_t bytes, unsigned timeout_ms, unsigned flags)
{
    int e;

    memset(a, 0, sizeof(*a));
    a->size = sizeof(*a);
    a->cmd = cmd;
    a->flags = flags;
    a->timeout_ms = timeout_ms;
    a->bytes = bytes;
    a->epoch = atomic_load(&gp_epoch);
    e = lkl_dev_balloon_ctl(a);
    if (a->epoch != 0 && e != LKL_ENOENT)
        atomic_store(&gp_epoch, a->epoch);
    return e;
}

static void gp_touch(uint32_t w)
{
    uint32_t p;

    if (!atomic_load(&gp_owned[w])) {
        atomic_fetch_add(&v_touch_unowned, 1);
        return;
    }
    for (p = 0; p < 512; p++)
        *bt_word(w, p) = bt_pat(w, p);
}

static void gp_check(uint32_t w)
{
    uint32_t p;

    for (p = 0; p < 512; p++)
        if (*bt_word(w, p) != bt_pat(w, p)) {
            atomic_fetch_add(&v_corrupt, 1);
            return;
        }
}

/* The controller took what a GET granted: shadow ownership, check what the guest holds, and use the memory. */
static void gp_adopt(const struct lkl_ctl_balloon_args *a)
{
    uint32_t r;
    uint64_t prev_end = 0;

    for (r = 0; r < a->nruns; r++) {
        uint64_t off = a->run[r].off, len = a->run[r].len, b;

        if (off % BT_WIN || len % BT_WIN || len == 0 || (r != 0 && off < prev_end))
            atomic_fetch_add(&v_misc, 1);                         /* runs must be aligned, sorted ascending, disjoint */
        prev_end = off + len;
        for (b = 0; b < len / BT_WIN; b++) {
            uint32_t w = (uint32_t)(off / BT_WIN + b), p;

            if (atomic_exchange(&gp_owned[w], 1))
                atomic_fetch_add(&v_double, 1);
            pthread_mutex_lock(&fg.m);
            for (p = 0; p < 512; p++)
                if (fg.st[w * 512 + p] != PG_BALLOON) {
                    atomic_fetch_add(&v_not_ballooned, 1);
                    break;
                }
            pthread_mutex_unlock(&fg.m);
            gp_touch(w);
        }
    }
}

static int gp_get(struct lkl_ctl_balloon_args *a, uint32_t windows, unsigned timeout_ms, unsigned flags)
{
    int e = gp_ctl(a, LKL_BALLOON_GET, (uint64_t)windows * BT_WIN, timeout_ms, flags);

    if (a->nruns != 0 && e == 0)
        gp_adopt(a);
    return e;
}

/* Give windows back: verify the pattern, drop the ownership (the memory is unmapped) BEFORE the call, restore it when the call fails. */
static int gp_put(const uint32_t *w, uint32_t n)
{
    struct lkl_ctl_balloon_args a;
    uint32_t i, r = 0;
    int e;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_BALLOON_PUT;
    a.epoch = atomic_load(&gp_epoch);
    for (i = 0; i < n; i++) {
        if (atomic_load(&gp_owned[w[i]]))
            gp_check(w[i]);
        if (r != 0 && a.run[r - 1].off + a.run[r - 1].len == (uint64_t)w[i] * BT_WIN)
            a.run[r - 1].len += BT_WIN;
        else {
            a.run[r].off = (uint64_t)w[i] * BT_WIN;
            a.run[r].len = BT_WIN;
            r++;
        }
    }
    a.nruns = r;
    for (i = 0; i < n; i++)
        atomic_store(&gp_owned[w[i]], 0);
    e = lkl_dev_balloon_ctl(&a);
    if (a.epoch != 0 && e != LKL_ENOENT)
        atomic_store(&gp_epoch, a.epoch);
    if (e != 0)
        for (i = 0; i < n; i++)
            atomic_store(&gp_owned[w[i]], 1);
    return e;
}

static uint32_t gp_owned_list(uint32_t *out)
{
    uint32_t w, n = 0;

    for (w = 0; w < BT_NWIN; w++)
        if (atomic_load(&gp_owned[w]))
            out[n++] = w;
    return n;
}

static void gp_put_all_but(uint32_t keep)
{
    uint32_t l[BT_NWIN], n = gp_owned_list(l), i, m = 0;

    for (i = 0; i < n; i++)
        if (l[i] != keep)
            l[m++] = l[i];
    if (m)
        CHECK_EQ(gp_put(l, m), 0);
}

static void gp_put_all(void)
{
    uint32_t l[BT_NWIN], n = gp_owned_list(l);

    if (n)
        CHECK_EQ(gp_put(l, n), 0);
}

/* ---- fixture ---------------------------------------------------------------------------------------------------------------------------------------------------------------- */

struct bt_opts { uint64_t floor, reserve; uint32_t idle_ms, dust, stats_ms; int scatter; int no_fg; };

static int bt_config(const struct bt_opts *o, int enable)
{
    struct lkl_ctl_balloon_args a;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_BALLOON_CONFIG;
    a.cfg_mask = LKL_BALLOON_C_FLOOR | LKL_BALLOON_C_RESERVE | LKL_BALLOON_C_IDLE | LKL_BALLOON_C_DUST | LKL_BALLOON_C_STATS | LKL_BALLOON_C_ENABLE | LKL_BALLOON_C_CONTIG;
    a.floor_bytes = o->floor;
    a.reserve_bytes = o->reserve;
    a.idle_ms = o->idle_ms;
    a.dust_max_pct = o->dust;
    a.stats_max_age_ms = o->stats_ms;
    a.cfg_enable = enable ? 1u : 0u;
    return lkl_dev_balloon_ctl(&a);
}

static struct bt_opts bt_default(void)
{
    struct bt_opts o = { .floor = 8ull << 20, .reserve = 0, .idle_ms = 100000, .dust = 25, .stats_ms = 150, .scatter = 0, .no_fg = 0 };

    return o;
}

static void bt_begin(const struct bt_opts *o)
{
    uint32_t i, reserved;

    reset_mocks();
    g_ops.mem_alloc = mock_mem_alloc;
    memset(&fg, 0, sizeof(fg));
    pthread_mutex_init(&fg.m, NULL);
    for (i = 0; i <= BT_NWIN; i++)
        atomic_store(&gp_owned[i], 0);
    atomic_store(&v_ack_owned, 0); atomic_store(&v_double, 0); atomic_store(&v_not_ballooned, 0);
    atomic_store(&v_corrupt, 0); atomic_store(&v_touch_unowned, 0); atomic_store(&v_misc, 0);
    gp_pat_seed = 0x1234567890abcdefull;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(bt_config(o, 1), 0);
    CHECK(lkl_dev_balloon_enabled());
    CHECK_EQ(lkl_dev_balloon_add(ARENA_BYTES), 0);
    drv_probe(&fg.d, 0, 3, 128);
    fg.pbuf = arena_alloc(256 * 4);
    fg.sbuf = arena_alloc(64);
    fg.st = calloc(BT_NPAGES, 1);
    fg.bal = calloc(BT_NPAGES, sizeof(uint32_t));
    fg.base_pfn = (uintptr_t)g_arena / BT_PAGE;
    fg.rng = 0x2545f491u;
    fg.scatter = o->scatter;
    reserved = (uint32_t)((g_arena_off + BT_PAGE - 1) / BT_PAGE);
    for (i = 0; i < BT_NPAGES; i++)                              /* window 0 is the guest's kernel: never ballooned */
        fg.st[i] = i < 512 || i < reserved ? PG_RESERVED : PG_FREE;
    fg.cursor = 512;
    fg_stats_post();                                             /* the driver primes the statistics queue at probe */
    atomic_store(&gp_epoch, 0);
    if (!o->no_fg)
        fg_start();
}

static void bt_query(struct lkl_ctl_balloon_args *a)
{
    CHECK_EQ(gp_ctl(a, LKL_BALLOON_QUERY, 0, 0, 0), 0);
}

static int bt_wait(int (*pred)(void), int ms)
{
    int i;

    for (i = 0; i < ms; i++) {
        if (pred())
            return 1;
        usleep(1000);
    }
    return pred();
}

static int p_not_deflating(void) { return !fg.deflating; }
static int p_guest_quiet(void) { return !fg.deflating && fg.actual == mmio_r(&fg.d, 0x100) && fg.actual == mmio_r(&fg.d, 0x104); }

/* The consistency every test ends with: the core's books equal the guest's and the controller's. */
static void bt_consistent(const char *where)
{
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n = gp_owned_list(l);

    (void)where;
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, (uint64_t)n * BT_WIN);
    CHECK_EQ(a.revoke_windows, 0);
    CHECK_EQ(a.pending_deflates, 0);
    CHECK_EQ(a.balloon_bytes, (uint64_t)fg.nbal * BT_PAGE);
    CHECK_EQ(a.actual_bytes, (uint64_t)fg.actual * BT_PAGE);
    CHECK_EQ(atomic_load(&v_ack_owned), 0);
    CHECK_EQ(atomic_load(&v_double), 0);
    CHECK_EQ(atomic_load(&v_not_ballooned), 0);
    CHECK_EQ(atomic_load(&v_corrupt), 0);
    CHECK_EQ(atomic_load(&v_touch_unowned), 0);
    CHECK_EQ(atomic_load(&v_misc), 0);
}

static void bt_end(void)
{
    fg_halt();
    lkl_dev_fini();
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_irq_numbers_used, 0);
    free(fg.st);
    free(fg.bal);
    fg.st = NULL;
    fg.bal = NULL;
}

/* ---- tests ------------------------------------------------------------------------------------------------------------------------------------------------------------------- */

static void t_bl_negotiate(void)
{
    struct bt_opts o = bt_default();
    struct drv d;
    uint64_t f = 0;

    o.no_fg = 1;
    bt_begin(&o);
    CHECK_EQ(fg.d.id, 5);
    mmio_w(&fg.d, 0x014, 0); f |= mmio_r(&fg.d, 0x010);
    mmio_w(&fg.d, 0x014, 1); f |= (uint64_t)mmio_r(&fg.d, 0x010) << 32;
    CHECK(f & (1u << 1));                                         /* STATS_VQ */
    CHECK(f & (1u << 0));                                         /* MUST_TELL_HOST */
    CHECK(!(f & (1u << 2)));                                      /* DEFLATE_ON_OOM: the guest must not take lent pages back on its own */
    CHECK(!(f & (1u << 3)));                                      /* FREE_PAGE_HINT */
    CHECK(!(f & (1u << 4)));                                      /* PAGE_POISON */
    CHECK(!(f & (1u << 5)));                                      /* REPORTING */
    CHECK_EQ(mmio_r(&fg.d, 0x034), 128);
    /* a driver that insists on DEFLATE_ON_OOM does not get FEATURES_OK */
    memset(&d, 0, sizeof(d));
    d = fg.d;
    mmio_w(&d, 0x070, 0);
    mmio_w(&d, 0x070, 1 | 2);
    mmio_w(&d, 0x024, 0); mmio_w(&d, 0x020, (1u << 2) | (1u << 1));
    mmio_w(&d, 0x024, 1); mmio_w(&d, 0x020, 1u);
    mmio_w(&d, 0x070, 1 | 2 | 8);
    CHECK_EQ(mmio_r(&d, 0x070) & 8, 0);
    bt_end();
}

static void t_bl_ctl_without_device(void)
{
    struct lkl_ctl_balloon_args a;
    struct bt_opts o = bt_default();
    int e;

    reset_mocks();
    g_ops.mem_alloc = mock_mem_alloc;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    e = gp_ctl(&a, LKL_BALLOON_QUERY, 0, 0, 0);
    CHECK_EQ(e, LKL_ENXIO);
    CHECK(a.epoch != 0);
    e = gp_ctl(&a, LKL_BALLOON_GET, BT_WIN, 10, 0);
    CHECK_EQ(e, LKL_ENXIO);
    e = gp_ctl(&a, LKL_BALLOON_PUT, 0, 0, 0);
    CHECK_EQ(e, LKL_ENXIO);
    CHECK_EQ(bt_config(&o, 0), 0);                                /* CONFIG works without a device; disabled: BOOT would not add one */
    CHECK(!lkl_dev_balloon_enabled());
    CHECK_EQ(bt_config(&o, 1), 0);
    CHECK(lkl_dev_balloon_enabled());
    CHECK_EQ(bt_config(&o, 0), 0);
    {   /* validation */
        memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_CONFIG; a.cfg_mask = LKL_BALLOON_C_FLOOR; a.floor_bytes = 0;
        CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_EINVAL);
        memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_CONFIG; a.cfg_mask = LKL_BALLOON_C_DUST; a.dust_max_pct = 101;
        CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_EINVAL);
    }
    lkl_dev_fini();
    CHECK_EQ(g_mem_outstanding, 0);
}

static void t_bl_get_put_cycle(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n;

    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 4, 3000, 0), 0);
    if (getenv("BLDBG")) fprintf(stderr, "dbg bytes=%llu bal=%llu idle=%llu dust=%llu tgt=%llu act=%llu st=%x age=%u gets=%llu raises=%llu\n", (unsigned long long)a.bytes, (unsigned long long)a.balloon_bytes, (unsigned long long)a.idle_bytes, (unsigned long long)a.dust_bytes, (unsigned long long)a.target_bytes, (unsigned long long)a.actual_bytes, a.state, a.stats_age_ms, (unsigned long long)a.stat[0], (unsigned long long)a.stat[LKL_BALLOON_ST_TARGET_RAISES]);
    CHECK_EQ(a.bytes, 4ull * BT_WIN);
    CHECK(a.nruns >= 1);
    CHECK(a.epoch != 0);
    for (uint32_t r = 0; r < a.nruns; r++)
        CHECK(a.run[r].off >= BT_WIN);                           /* window 0 is the guest's kernel */
    n = gp_owned_list(l);
    CHECK_EQ(n, 4);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 4ull * BT_WIN);
    CHECK(a.balloon_bytes >= 4ull * BT_WIN);
    CHECK(a.state & LKL_BALLOON_S_DEVICE);
    CHECK(a.state & LKL_BALLOON_S_READY);
    CHECK(a.state & LKL_BALLOON_S_STATS);
    CHECK(a.guest_total_bytes == ARENA_BYTES);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_GETS], 1);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_GRANTED_BYTES], 4ull * BT_WIN);
    for (uint32_t i = 0; i < n; i++)
        gp_check(l[i]);
    CHECK_EQ(gp_put(l, n), 0);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 0);
    CHECK_EQ(a.idle_bytes, 4ull * BT_WIN);                        /* held by the core, idle, not freed to the guest */
    CHECK_EQ(a.stat[LKL_BALLOON_ST_RETURNED_BYTES], 4ull * BT_WIN);
    /* the same windows come back from the idle pool without asking the guest */
    {
        uint64_t raises = a.stat[LKL_BALLOON_ST_TARGET_RAISES];

        CHECK_EQ(gp_get(&a, 4, 3000, LKL_BALLOON_F_NO_RAISE), 0);
        CHECK_EQ(a.bytes, 4ull * BT_WIN);
        CHECK_EQ(a.stat[LKL_BALLOON_ST_TARGET_RAISES], raises);
    }
    gp_put_all();
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("cycle");
    bt_end();
}

/* Idle relaxation: after PUT the core lowers the target (reserve 0, idle_ms 20) and the guest deflates; nothing is left over. */
static void t_bl_relax_deflate(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    int i;

    o.idle_ms = 20;
    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 6, 3000, 0), 0);
    CHECK_EQ(a.bytes, 6ull * BT_WIN);
    gp_put_all();
    for (i = 0; i < 100; i++) {
        usleep(10000);
        bt_query(&a);                                            /* the controller's timer drives the policy */
        if (a.balloon_bytes == 0)
            break;
    }
    CHECK_EQ(a.balloon_bytes, 0);
    CHECK_EQ(a.target_bytes, 0);
    CHECK(a.stat[LKL_BALLOON_ST_TARGET_LOWERS] >= 1);
    CHECK(bt_wait(p_guest_quiet, 2000));
    CHECK_EQ(fg.nbal, 0);
    bt_consistent("relax");
    bt_end();
}

/* The guest deflates pages of a LENT window on its own: the buffer is not acknowledged until the controller gives the window back, however long (and however often the policy runs) it takes. */
static void t_bl_deflate_waits_for_put(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n, top, i;

    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 4, 3000, 0), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 4);
    top = l[n - 1];                                              /* the newest ballooned pages are the last window's */
    fg.no_inflate = 1;
    fg.forced_deflate = 512;
    for (i = 0; i < 300 && !fg.deflating; i++)
        usleep(1000);
    CHECK(fg.deflating);
    for (i = 0; i < 5; i++) {                                    /* the policy runs: still not acknowledged */
        usleep(80000);
        bt_query(&a);
        CHECK(fg.deflating);
        CHECK_EQ(a.revoke_windows, 1);
        CHECK_EQ(a.nruns, 1);
        CHECK_EQ(a.run[0].off, (uint64_t)top * BT_WIN);
        CHECK_EQ(a.pending_deflates, 1);
    }
    gp_check(top);                                               /* the window is still the controller's, intact */
    CHECK_EQ(gp_put(&top, 1), 0);
    CHECK(bt_wait(p_not_deflating, 3000));
    CHECK(!fg.deflating);
    bt_query(&a);
    CHECK_EQ(a.pending_deflates, 0);
    CHECK_EQ(a.revoke_windows, 0);
    CHECK(a.stat[LKL_BALLOON_ST_DEFLATE_WAIT_MS_MAX] >= 300);
    CHECK_EQ(a.lent_bytes, 3ull * BT_WIN);
    gp_put_all();
    fg.no_inflate = 0;                                          /* the target is still four windows: the guest takes the deflated one again */
    CHECK(bt_wait(p_guest_quiet, 3000));
    bt_consistent("revoke");
    bt_end();
}

/* The target is lowered only by what the guest's LIFO deflate can give without reaching a lent window: the newest idle windows go, a buried idle window stays. */
static void t_bl_lifo_safe_relax(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n, i;

    o.idle_ms = 20;
    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 8, 3000, 0), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 8);
    /* idle = the oldest window only: the newest are lent, nothing may be asked back */
    CHECK_EQ(gp_put(&l[0], 1), 0);
    for (i = 0; i < 10; i++) {
        usleep(30000);
        bt_query(&a);
    }
    CHECK_EQ(a.target_bytes, a.balloon_bytes);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_TARGET_LOWERS], 0);
    CHECK(!fg.deflating);
    /* the NEWEST four become idle: exactly they can be asked back and the guest deflates them at once */
    CHECK_EQ(gp_put(&l[4], 4), 0);
    for (i = 0; i < 100; i++) {
        usleep(10000);
        bt_query(&a);
        if (a.balloon_bytes <= 4ull * BT_WIN)
            break;
    }
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_query(&a);
    CHECK_EQ(a.balloon_bytes, 4ull * BT_WIN);                    /* the three lent windows and the buried idle one stay */
    CHECK(fg.deflate_wait_max_us < 100000);                      /* the guest never waited on the controller */
    CHECK_EQ(a.pending_deflates, 0);
    for (i = 1; i < 4; i++)
        gp_check(l[i]);
    gp_put_all();
    bt_end();
}

/* The floor: statistics below it refuse GET without raising anything; relief admits it again. */
static void t_bl_floor_and_pressure(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t i, hog = 0;

    o.stats_ms = 50;
    bt_begin(&o);
    pthread_mutex_lock(&fg.m);                                    /* leave 8.6 MiB available: less than one window above the 8 MiB floor */
    for (i = 512; i < BT_NPAGES && fg_free_count() > 2200; i++)
        if (fg.st[i] == PG_FREE) {
            fg.st[i] = PG_USED;
            hog++;
        }
    pthread_mutex_unlock(&fg.m);
    usleep(200000);                                               /* the snapshot is stale: GET asks for a new one */
    CHECK_EQ(gp_get(&a, 4, 1500, 0), LKL_EAGAIN);                /* the floor leaves no whole window for 4 windows ... */
    CHECK_EQ(a.bytes, 0);
    CHECK(a.stat[LKL_BALLOON_ST_FLOOR_REFUSED] >= 1);
    CHECK_EQ(a.target_bytes, 0);                                  /* ... and nothing was asked of the guest */
    /* pressure: availability below the floor is reported and asks for memory back */
    pthread_mutex_lock(&fg.m);
    for (i = 512; i < BT_NPAGES && fg_free_count() > 1000; i++)
        if (fg.st[i] == PG_FREE)
            fg.st[i] = PG_USED;
    pthread_mutex_unlock(&fg.m);
    usleep(150000);
    CHECK_EQ(gp_get(&a, 1, 600, LKL_BALLOON_F_NO_RAISE), LKL_EAGAIN);
    bt_query(&a);
    usleep(100000);
    bt_query(&a);
    CHECK(a.state & LKL_BALLOON_S_PRESSURE);
    CHECK(a.reclaim_bytes > 0);
    /* relief */
    pthread_mutex_lock(&fg.m);
    for (i = 512; i < BT_NPAGES; i++)
        if (fg.st[i] == PG_USED)
            fg.st[i] = PG_FREE;
    pthread_mutex_unlock(&fg.m);
    usleep(150000);
    CHECK_EQ(gp_get(&a, 4, 3000, 0), 0);
    CHECK_EQ(a.bytes, 4ull * BT_WIN);
    gp_put_all();
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("floor");
    bt_end();
}

/* Pressure while windows are idle: the core lowers the target on its own (idle windows first), ahead of any idle timer. */
static void t_bl_pressure_deflates_idle(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t i;

    o.idle_ms = 100000;                                           /* the idle timer would never fire */
    o.stats_ms = 50;
    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 6, 3000, 0), 0);
    gp_put_all();
    pthread_mutex_lock(&fg.m);
    for (i = 512; i < BT_NPAGES; i++)                              /* the guest's own demand eats what is free: below the floor */
        if (fg.st[i] == PG_FREE)
            fg.st[i] = PG_USED;
    pthread_mutex_unlock(&fg.m);
    for (i = 0; i < 200; i++) {
        usleep(10000);
        bt_query(&a);
        if (a.balloon_bytes == 0)
            break;
    }
    CHECK_EQ(a.balloon_bytes, 0);
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("pressure");
    bt_end();
}

/* A guest that stops answering statistics requests: the snapshot goes stale and the core refuses to admit anything on it (and asks the guest for nothing). */
static void t_bl_stale_stats(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;

    o.stats_ms = 100;
    bt_begin(&o);
    usleep(50000);
    fg.stats_off = 1;
    usleep(400000);                                               /* the snapshot is older than the allowed age and nobody refreshes it */
    CHECK_EQ(gp_get(&a, 2, 700, 0), LKL_EAGAIN);
    CHECK_EQ(a.bytes, 0);
    CHECK_EQ(a.nruns, 0);
    bt_query(&a);
    CHECK_EQ(a.target_bytes, 0);                                  /* nothing was raised on a stale snapshot */
    CHECK_EQ(a.stat[LKL_BALLOON_ST_TARGET_RAISES], 0);
    fg.stats_off = 0;
    CHECK_EQ(gp_get(&a, 2, 3000, 0), 0);                          /* the guest answers again */
    gp_put_all();
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("stale");
    bt_end();
}

/* A window with one page the guest cannot give (kernel-pinned) is dust: never lent, however many pages of it are in the balloon. */
static void t_bl_dust_never_lent(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n, i;

    o.dust = 60;
    bt_begin(&o);
    fg.st[3 * 512 + 100] = PG_USED;                               /* a pinned page inside window 3 */
    CHECK_EQ(gp_get(&a, 4, 4000, 0), 0);
    CHECK_EQ(a.bytes, 4ull * BT_WIN);
    n = gp_owned_list(l);
    CHECK_EQ(n, 4);
    for (i = 0; i < n; i++)
        CHECK(l[i] != 3);
    bt_query(&a);
    CHECK(a.dust_bytes >= 511ull * BT_PAGE && a.dust_bytes <= 512ull * BT_PAGE);
    CHECK(!atomic_load(&gp_owned[3]));
    gp_put_all();
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("dust");
    bt_end();
}

/* A guest that hands over scattered pages: the dust cap stops the raising, nothing is lent. */
static void t_bl_scattered_guest(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;

    o.scatter = 1;
    o.floor = 2ull << 20;
    bt_begin(&o);
    CHECK(gp_get(&a, 2, 3000, 0) != 0);
    CHECK_EQ(a.bytes, 0);
    CHECK_EQ(a.nruns, 0);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 0);
    CHECK(a.dust_bytes > 0);
    CHECK_EQ(a.idle_bytes, 0);
    CHECK(bt_wait(p_guest_quiet, 3000));
    bt_consistent("scatter");
    bt_end();
}

/* PUT validation: all or nothing, EINVAL / ENOENT without side effects. */
static void t_bl_put_validation(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a, b;
    uint32_t l[BT_NWIN], n;

    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 2, 3000, 0), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 2);
    bt_query(&a);
    uint64_t lent = a.lent_bytes;
    /* a window the controller never held */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = 20ull * BT_WIN; b.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_ENOENT);
    /* one valid and one foreign run: neither is released */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 2;
    b.run[0].off = (uint64_t)l[0] * BT_WIN; b.run[0].len = BT_WIN; b.run[1].off = 21ull * BT_WIN; b.run[1].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_ENOENT);
    /* misaligned, zero length, beyond RAM, no runs, too many runs */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = (uint64_t)l[0] * BT_WIN + 4096; b.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EINVAL);
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = (uint64_t)l[0] * BT_WIN; b.run[0].len = 0;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EINVAL);
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = (uint64_t)BT_NWIN * BT_WIN; b.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EINVAL);
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 0;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EINVAL);
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = LKL_BALLOON_MAX_RUNS + 1;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EINVAL);
    /* the same window twice in one call */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 2;
    b.run[0].off = (uint64_t)l[0] * BT_WIN; b.run[0].len = BT_WIN; b.run[1].off = (uint64_t)l[0] * BT_WIN; b.run[1].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EINVAL);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, lent);                                 /* nothing changed */
    CHECK_EQ(a.stat[LKL_BALLOON_ST_PUTS], 0);
    /* a PUT of a window already returned */
    CHECK_EQ(gp_put(&l[0], 1), 0);
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = (uint64_t)l[0] * BT_WIN; b.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_ENOENT);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, lent - BT_WIN);
    gp_put_all();
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("put");
    bt_end();
}

/* Hostile / broken buffers: counted and ignored, the books stay equal to what the guest really holds. */
static void t_bl_hostile_buffers(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t *buf, pfn1;
    void *b[1];
    uint32_t len[1], i, before;
    int u;

    o.no_fg = 1;
    bt_begin(&o);
    buf = arena_alloc(512 * 4);
    pfn1 = (uint32_t)(fg.base_pfn + 2 * 512 + 7);
    /* inflate: [out of range, valid, the same again, below RAM] */
    buf[0] = (uint32_t)(fg.base_pfn + BT_NPAGES);
    buf[1] = pfn1;
    buf[2] = pfn1;
    buf[3] = (uint32_t)(fg.base_pfn - 1);
    b[0] = buf; len[0] = 16;
    u = __atomic_load_n(&fg.d.q[0].used->idx, __ATOMIC_ACQUIRE);
    drv_submit(&fg.d, 0, 1, b, len, 0);
    drv_notify(&fg.d, 0);
    CHECK(drv_wait_used(&fg.d, 0, u + 1, 2000));                  /* the buffer is completed whatever it holds */
    bt_query(&a);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_BAD_PFN], 2);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_BAD_INFLATE], 1);
    CHECK_EQ(a.balloon_bytes, BT_PAGE);                           /* exactly one page counted */
    /* deflate: [never inflated, valid, valid again in the same buffer, out of range] */
    buf[0] = (uint32_t)(fg.base_pfn + 5 * 512);
    buf[1] = pfn1;
    buf[2] = pfn1;
    buf[3] = (uint32_t)(fg.base_pfn + BT_NPAGES + 9);
    len[0] = 16;
    u = __atomic_load_n(&fg.d.q[1].used->idx, __ATOMIC_ACQUIRE);
    drv_submit(&fg.d, 1, 1, b, len, 0);
    drv_notify(&fg.d, 1);
    CHECK(drv_wait_used(&fg.d, 1, u + 1, 2000));
    bt_query(&a);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_BAD_DEFLATE], 2);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_BAD_PFN], 3);
    CHECK_EQ(a.balloon_bytes, 0);
    /* an oversized array (400 entries, 1600 bytes): only the first 256 are looked at, no overrun */
    before = (uint32_t)a.stat[LKL_BALLOON_ST_BAD_PFN];
    for (i = 0; i < 400; i++)
        buf[i] = (uint32_t)(fg.base_pfn + 3 * 512 + i);
    len[0] = 1600;
    u = __atomic_load_n(&fg.d.q[0].used->idx, __ATOMIC_ACQUIRE);
    drv_submit(&fg.d, 0, 1, b, len, 0);
    drv_notify(&fg.d, 0);
    CHECK(drv_wait_used(&fg.d, 0, u + 1, 2000));
    bt_query(&a);
    CHECK_EQ(a.balloon_bytes, 256ull * BT_PAGE);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_BAD_PFN], before);
    /* a GET cannot be served with that: dust only */
    CHECK_EQ(gp_get(&a, 1, 0, LKL_BALLOON_F_NO_RAISE), LKL_EAGAIN);
    bt_end();
}

/* A hostile guest names the same page of a lent window in two deflate buffers: both wait, PUT releases the window, both are acknowledged, and the books stay exact (the page is cleared once). */
static void t_bl_same_page_two_buffers(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t *buf, l[BT_NWIN], n, w;
    void *b[1];
    uint32_t len[1];
    int u0, u1;

    o.no_fg = 1;
    bt_begin(&o);
    buf = arena_alloc(64 * 4);
    CHECK_EQ(gp_get(&a, 2, 0, LKL_BALLOON_F_NO_RAISE), LKL_EAGAIN);
    /* inflate two whole windows by hand (window 1 and 2) */
    for (w = 1; w <= 2; w++) {
        uint32_t p;

        for (p = 0; p < 512; p += 256) {
            uint32_t k;

            for (k = 0; k < 256; k++)
                buf[k] = (uint32_t)(fg.base_pfn + w * 512 + p + k);
            b[0] = buf; len[0] = 256 * 4;
            u0 = __atomic_load_n(&fg.d.q[0].used->idx, __ATOMIC_ACQUIRE);
            drv_submit(&fg.d, 0, 1, b, len, 0);
            drv_notify(&fg.d, 0);
            CHECK(drv_wait_used(&fg.d, 0, u0 + 1, 2000));
        }
    }
    CHECK_EQ(gp_get(&a, 2, 0, LKL_BALLOON_F_NO_RAISE), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 2);
    /* two buffers, both naming page 5 of window 1 */
    buf[0] = (uint32_t)(fg.base_pfn + 512 + 5);
    b[0] = buf; len[0] = 4;
    u0 = __atomic_load_n(&fg.d.q[1].used->idx, __ATOMIC_ACQUIRE);
    drv_submit(&fg.d, 1, 1, b, len, 0);
    drv_notify(&fg.d, 1);
    {
        uint32_t *buf2 = arena_alloc(8);

        buf2[0] = (uint32_t)(fg.base_pfn + 512 + 5);
        b[0] = buf2;
        drv_submit(&fg.d, 1, 1, b, len, 0);
        drv_notify(&fg.d, 1);
    }
    usleep(50000);
    u1 = __atomic_load_n(&fg.d.q[1].used->idx, __ATOMIC_ACQUIRE);
    CHECK_EQ(u1, u0);                                             /* neither is acknowledged while the window is lent */
    bt_query(&a);
    CHECK_EQ(a.pending_deflates, 2);
    CHECK_EQ(a.revoke_windows, 1);
    CHECK_EQ(gp_put(&l[0], 1), 0);
    CHECK(drv_wait_used(&fg.d, 1, u0 + 2, 2000));
    bt_query(&a);
    CHECK_EQ(a.pending_deflates, 0);
    CHECK_EQ(a.balloon_bytes, (2ull * 512 - 1) * BT_PAGE);        /* exactly one page left the books */
    CHECK_EQ(a.lent_bytes, 1ull * BT_WIN);
    gp_put_all();
    bt_end();
}

/* Dust older than a lent window is not "newest": lowering the target by it would make the guest's LIFO deflate take pages of the lent window.  (Real guest, 2026-11-23: a 2 MiB dust window left by an
 * inflation made the core lower the target by 512 pages while 384 MiB were lent; the guest deflated 512 pages of a lent window and the controller was asked to give it back.) */
static void t_bl_old_dust_is_not_safe(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t i;

    o.idle_ms = 20;
    o.dust = 60;
    bt_begin(&o);
    fg.st[2 * 512 + 100] = PG_USED;                               /* window 2 can never be whole: 511 pages of dust, inflated BEFORE the windows after it */
    CHECK_EQ(gp_get(&a, 4, 4000, 0), 0);
    CHECK(!atomic_load(&gp_owned[2]));
    CHECK(bt_wait(p_guest_quiet, 2000));
    for (i = 0; i < 20; i++) {                                    /* idle for much longer than idle_ms, the controller's timer running */
        usleep(25000);
        bt_query(&a);
    }
    CHECK(!fg.deflating);                                         /* the guest was never asked to deflate (it would have reached a lent window) */
    CHECK_EQ(a.target_bytes, a.balloon_bytes);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_TARGET_LOWERS], 0);
    CHECK_EQ(a.pending_deflates, 0);
    CHECK_EQ(a.revoke_windows, 0);
    for (i = 0; i < BT_NWIN; i++)
        if (atomic_load(&gp_owned[i]))
            gp_check(i);
    gp_put_all();
    /* everything returned: now the dust is the top of nothing lent and everything may go back */
    for (i = 0; i < 200; i++) {
        usleep(10000);
        bt_query(&a);
        if (a.balloon_bytes == 0)
            break;
    }
    CHECK_EQ(a.balloon_bytes, 0);
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("old dust");
    bt_end();
}

/* A pool export over lent windows pins them (core/target/ps5/ps5_ram.c): PUT is refused (EBUSY, nothing changes) while a pin is held; pins nest; only lent windows can be pinned, all or nothing. */
static void t_bl_pin(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a, b;
    uint32_t l[BT_NWIN], n;
    uint64_t w0, w1;

    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 3, 4000, 0), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 3);
    CHECK(l[1] == l[0] + 1 && l[2] == l[1] + 1);
    w0 = (uint64_t)l[0] * BT_WIN;
    w1 = (uint64_t)l[1] * BT_WIN;
    /* not lent / out of RAM / not even in a window: refused, nothing pinned */
    CHECK_EQ(lkl_dev_balloon_pin(30ull * BT_WIN, BT_WIN), LKL_ENOENT);
    CHECK_EQ(lkl_dev_balloon_pin((uint64_t)BT_NWIN * BT_WIN, BT_WIN), LKL_EINVAL);
    CHECK_EQ(lkl_dev_balloon_pin(w0 + 1, 4096), LKL_EINVAL == 22 ? LKL_EINVAL : 0);   /* not 4 KiB aligned */
    /* a range that covers a lent and a not-lent window pins neither */
    CHECK_EQ(lkl_dev_balloon_pin((uint64_t)l[2] * BT_WIN, 2ull * BT_WIN), LKL_ENOENT);
    CHECK_EQ(gp_put(&l[2], 1), 0);                               /* l[2] was not pinned: it goes back */
    /* pin a sub-range of window 0 and the whole of window 1 (a pool maps pieces of windows) */
    CHECK_EQ(lkl_dev_balloon_pin(w0 + 0x4000, 0x8000), 0);
    CHECK_EQ(lkl_dev_balloon_pin(w1, BT_WIN), 0);
    CHECK_EQ(lkl_dev_balloon_pin(w1 + BT_PAGE, BT_PAGE), 0);     /* nests */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = w0; b.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EBUSY);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 2ull * BT_WIN);                       /* nothing changed */
    /* a PUT of a pinned and a free window together: nothing is released */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = w0; b.run[0].len = 2ull * BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EBUSY);
    lkl_dev_balloon_unpin(w0 + 0x4000, 0x8000);
    lkl_dev_balloon_unpin(w1 + BT_PAGE, BT_PAGE);               /* window 1 still has one pin */
    memset(&b, 0, sizeof(b)); b.size = sizeof(b); b.cmd = LKL_BALLOON_PUT; b.nruns = 1; b.run[0].off = w1; b.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&b), LKL_EBUSY);
    lkl_dev_balloon_unpin(w1, BT_WIN);
    CHECK_EQ(gp_put(&l[0], 2), 0);                               /* every pin is released: both go back */
    /* a window that is being revoked cannot be pinned (the guest wants it back) */
    CHECK_EQ(gp_get(&a, 3, 0, LKL_BALLOON_F_NO_RAISE), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 3);
    fg.no_inflate = 1;
    fg.forced_deflate = 512;
    {
        int i;

        for (i = 0; i < 300 && !fg.deflating; i++)
            usleep(1000);
    }
    CHECK(fg.deflating);
    CHECK_EQ(lkl_dev_balloon_pin((uint64_t)l[2] * BT_WIN, BT_WIN), LKL_ENOENT);     /* the newest window is the one the guest is taking back */
    CHECK_EQ(lkl_dev_balloon_pin((uint64_t)l[0] * BT_WIN, BT_WIN), 0);              /* an ordinary lent window can still be pinned ... */
    gp_put_all_but(l[0]);
    lkl_dev_balloon_unpin((uint64_t)l[0] * BT_WIN, BT_WIN);
    gp_put_all();
    CHECK(bt_wait(p_not_deflating, 3000));
    fg.no_inflate = 0;
    CHECK(bt_wait(p_guest_quiet, 3000));
    bt_consistent("pin");
    bt_end();
}

static void t_bl_epoch(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t e0, e1, e2;

    bt_begin(&o);
    bt_query(&a);
    e0 = a.epoch;
    CHECK(e0 != 0);
    CHECK_EQ(gp_get(&a, 2, 3000, 0), 0);
    CHECK_EQ(a.epoch, e0);
    /* a stale epoch: ENOENT, nothing changes, the reply carries the current one */
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_QUERY; a.epoch = e0 + 7;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_ENOENT);
    CHECK_EQ(a.epoch, e0);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_GET; a.epoch = e0 + 7; a.bytes = BT_WIN; a.flags = LKL_BALLOON_F_NO_RAISE;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_ENOENT);
    CHECK_EQ(a.bytes, 0);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_PUT; a.epoch = e0 + 7; a.nruns = 1; a.run[0].off = BT_WIN; a.run[0].len = BT_WIN;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_ENOENT);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 2ull * BT_WIN);
    /* HALT: the epoch changes at once (the controller must drop its mappings without PUT), and again at the next BOOT */
    gp_put_all();
    fg_halt();
    lkl_dev_fini();
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_QUERY; a.epoch = e0;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_ENXIO);                 /* no device */
    e1 = a.epoch;
    CHECK(e1 != e0);
    reset_mocks();
    g_ops.mem_alloc = mock_mem_alloc;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(bt_config(&o, 1), 0);
    CHECK_EQ(lkl_dev_balloon_add(ARENA_BYTES), 0);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_QUERY; a.epoch = e0;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_ENOENT);
    e2 = a.epoch;
    CHECK(e2 != e1);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_QUERY; a.epoch = e2;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), 0);
    lkl_dev_fini();
    CHECK_EQ(g_mem_outstanding, 0);
    free(fg.st);
    free(fg.bal);
    fg.st = NULL; fg.bal = NULL;
}

static void t_bl_no_raise(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;

    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 2, 0, LKL_BALLOON_F_NO_RAISE), LKL_EAGAIN);
    CHECK_EQ(a.bytes, 0);
    bt_query(&a);
    CHECK_EQ(a.target_bytes, 0);                                  /* never raised, never waited */
    CHECK_EQ(a.stat[LKL_BALLOON_ST_TARGET_RAISES], 0);
    /* the parameters of GET */
    CHECK_EQ(gp_get(&a, 0, 10, 0), LKL_EINVAL);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_GET; a.bytes = BT_WIN + 4096; a.timeout_ms = 10;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), LKL_EINVAL);
    bt_end();
}

/* The controller takes far more than a fixed pool would hold, in several grants, and returns it in another order. */
static void t_bl_past_the_old_cap(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n, i, j, g;
    uint64_t total = 0;
    const uint64_t old_cap = 16ull << 20;

    o.floor = 1ull << 20;
    bt_begin(&o);
    for (g = 0; g < 4; g++) {
        CHECK_EQ(gp_get(&a, 7, 6000, 0), 0);
        total += a.bytes;
        CHECK_EQ(a.bytes, 7ull * BT_WIN);
    }
    CHECK(total > 3 * old_cap);
    n = gp_owned_list(l);
    CHECK_EQ(n, 28);
    for (i = 0; i < n; i++)
        gp_check(l[i]);
    for (i = n - 1; i > 0; i--) {                                 /* return in a shuffled order, in odd chunks */
        j = bt_rnd(&fg.rng) % (i + 1);
        uint32_t t = l[i]; l[i] = l[j]; l[j] = t;
    }
    for (i = 0; i < n; i += 3)
        CHECK_EQ(gp_put(&l[i], n - i < 3 ? n - i : 3), 0);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 0);
    CHECK_EQ(a.idle_bytes, 28ull * BT_WIN);
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("cap");
    bt_end();
}

/* The driver resets the device while windows are lent (guest teardown): counted, lent windows stay lent until PUT and then go straight back to the guest. */
static void t_bl_reset_while_lent(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n;

    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 2, 3000, 0), 0);
    CHECK(bt_wait(p_guest_quiet, 2000));
    fg_halt();
    n = gp_owned_list(l);
    CHECK_EQ(n, 2);
    mmio_w(&fg.d, 0x070, 0);                                      /* reset */
    bt_query(&a);
    CHECK_EQ(a.stat[LKL_BALLOON_ST_RESET_LENT], 2);
    CHECK_EQ(a.lent_bytes, 2ull * BT_WIN);
    CHECK_EQ(a.balloon_bytes, 2ull * 512 * BT_PAGE);              /* the lent windows' pages are still accounted: they are not the guest's until PUT */
    CHECK_EQ(a.target_bytes, 0);
    CHECK_EQ(gp_get(&a, 1, 0, LKL_BALLOON_F_NO_RAISE), LKL_ENXIO); /* the driver is gone: nothing is lent any more */
    CHECK_EQ(gp_put(l, n), 0);
    bt_query(&a);
    CHECK_EQ(a.lent_bytes, 0);
    CHECK_EQ(a.balloon_bytes, 0);
    CHECK_EQ(a.idle_bytes, 0);
    bt_end();
}

struct bt_cw { uint32_t seed; int iters; pthread_t th; };

static void *bt_gpud_thread(void *p)
{
    struct bt_cw *c = p;
    unsigned rng = c->seed;
    int i;

    for (i = 0; i < c->iters; i++) {
        struct lkl_ctl_balloon_args a;
        uint32_t held[8], nheld = 0, k;
        int e = gp_get(&a, 1 + bt_rnd(&rng) % 3, 300, bt_rnd(&rng) % 4 == 0 ? LKL_BALLOON_F_NO_RAISE : 0);

        if (e != 0 || a.nruns == 0)
            continue;
        for (k = 0; k < a.nruns && nheld < 8; k++) {
            uint64_t b;

            for (b = 0; b < a.run[k].len / BT_WIN && nheld < 8; b++)
                held[nheld++] = (uint32_t)(a.run[k].off / BT_WIN + b);
        }
        usleep(bt_rnd(&rng) % 1500);
        for (k = 0; k < nheld; k++)
            gp_check(held[k]);
        for (k = 0; k < nheld; k++) {
            if (gp_put(&held[k], 1) != 0)
                atomic_fetch_add(&v_misc, 1);
            if (bt_rnd(&rng) % 3 == 0)
                usleep(bt_rnd(&rng) % 500);
        }
    }
    return NULL;
}

static void t_bl_concurrent(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    struct bt_cw w[3];
    int i;

    o.idle_ms = 5;
    o.stats_ms = 20;
    o.floor = 4ull << 20;
    bt_begin(&o);
    for (i = 0; i < 3; i++) {
        w[i].seed = 0x1234u + (unsigned)i * 7919u;
        w[i].iters = 120;
        pthread_create(&w[i].th, NULL, bt_gpud_thread, &w[i]);
    }
    for (i = 0; i < 300; i++) {                                   /* the controller's timer */
        struct lkl_ctl_balloon_args q;

        usleep(2000);
        gp_ctl(&q, LKL_BALLOON_QUERY, 0, 0, 0);
    }
    for (i = 0; i < 3; i++)
        pthread_join(w[i].th, NULL);
    gp_put_all();
    for (i = 0; i < 200; i++) {                                   /* everything idle: the policy returns it all */
        usleep(10000);
        bt_query(&a);
        if (a.balloon_bytes == 0 && p_guest_quiet())
            break;
    }
    CHECK(bt_wait(p_guest_quiet, 3000));
    bt_query(&a);
    CHECK_EQ(a.balloon_bytes, (uint64_t)fg.nbal * BT_PAGE);
    CHECK_EQ(a.lent_bytes, 0);
    bt_consistent("concurrent");
    bt_end();
}

struct bt_getarg { struct lkl_ctl_balloon_args a; int e; };
static void *bt_get_thread(void *p) { struct bt_getarg *g = p; g->e = gp_ctl(&g->a, LKL_BALLOON_GET, 4ull * BT_WIN, 20000, 0); return NULL; }

/* HALT while a GET waits for a guest that does not inflate: the waiter is woken at once (not at the end of its wait slice) and leaves, nothing dangles.  Several phases of the slice. */
static void t_bl_fini_with_waiter(void)
{
    struct bt_opts o = bt_default();
    int trial;

    for (trial = 0; trial < 8; trial++) {
        struct bt_getarg g;
        pthread_t th;
        uint64_t t0;

        bt_begin(&o);
        fg.no_inflate = 1;
        memset(&g, 0, sizeof(g));
        pthread_create(&th, NULL, bt_get_thread, &g);
        usleep(300000 + (unsigned)trial * 23000);
        fg_halt();
        t0 = bt_now_us();
        lkl_dev_fini();
        CHECK(bt_now_us() - t0 < 100000);
        pthread_join(th, NULL);
        CHECK(g.e != 0);                                          /* nothing was granted by a dying core */
        CHECK_EQ(g.a.bytes, 0);
        CHECK_EQ(g_mem_outstanding, 0);
        free(fg.st);
        free(fg.bal);
        fg.st = NULL; fg.bal = NULL;
    }
}

/* GET hands out the OLDEST idle windows: the newest stay idle and can be asked back from the guest (its deflate takes the newest first) while the controller keeps what it holds. */
static void t_bl_oldest_first(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    uint32_t l[BT_NWIN], n, i;

    o.idle_ms = 20;
    bt_begin(&o);
    CHECK_EQ(gp_get(&a, 8, 3000, 0), 0);
    n = gp_owned_list(l);
    CHECK_EQ(n, 8);
    gp_put_all();                                                 /* eight idle windows, window 1 the oldest */
    CHECK_EQ(gp_get(&a, 4, 0, LKL_BALLOON_F_NO_RAISE), 0);
    for (i = 1; i <= 4; i++)
        CHECK(atomic_load(&gp_owned[l[i - 1]]));                  /* the four oldest */
    for (i = 0; i < 100; i++) {
        usleep(10000);
        bt_query(&a);
        if (a.balloon_bytes <= 4ull * BT_WIN)
            break;
    }
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_query(&a);
    CHECK_EQ(a.balloon_bytes, 4ull * BT_WIN);                     /* the newest four went back to the guest without waiting for anybody */
    CHECK(fg.deflate_wait_max_us < 100000);
    for (i = 1; i <= 4; i++)
        gp_check(l[i - 1]);
    gp_put_all();
    bt_end();
}

/* contig mode: a window whose frames are not physically consecutive is never lent; the physical address of the first byte is reported. */
static void t_bl_contig(void)
{
    struct bt_opts o = bt_default();
    struct lkl_ctl_balloon_args a;
    static struct lkl_ram_frame frames[BT_NPAGES];
    uint32_t i;

    for (i = 0; i < BT_NPAGES; i++)
        frames[i].pa = 0x100000000ull + (uint64_t)i * BT_PAGE;
    frames[2 * 512 + 9].pa += 0x40000000ull;                      /* window 2 is not consecutive */
    for (i = 4 * 512; i < BT_NPAGES; i++)                        /* the frames of window 4 on lie elsewhere: a run never spans windows 3 and 4 */
        frames[i].pa += 0x80000000ull;
    lkl_ram_frame = frames;
    lkl_ram_nframes = BT_NPAGES;
    bt_begin(&o);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.cmd = LKL_BALLOON_CONFIG; a.cfg_mask = LKL_BALLOON_C_CONTIG; a.cfg_enable = 2;
    CHECK_EQ(lkl_dev_balloon_ctl(&a), 0);
    CHECK_EQ(gp_get(&a, 3, 4000, 0), 0);
    CHECK_EQ(a.bytes, 3ull * BT_WIN);
    CHECK(!atomic_load(&gp_owned[2]));
    CHECK(a.nruns >= 3);                                          /* windows 1, 3 and 4: 3 and 4 are adjacent in RAM but not physically */
    for (i = 0; i < a.nruns; i++)
        CHECK_EQ(a.run[i].pa, 0x100000000ull + a.run[i].off + (a.run[i].off >= 4ull * BT_WIN ? 0x80000000ull : 0));
    gp_put_all();
    CHECK(bt_wait(p_guest_quiet, 2000));
    bt_consistent("contig");
    bt_end();
    lkl_ram_frame = NULL;
    lkl_ram_nframes = 0;
}

static void balloon_tests(const char *only)
{
#define BT(f) do { if (only == NULL || strcmp(only, #f) == 0) { long long t0 = bt_now_us(); int f0 = g_failed; f(); \
    fprintf(stderr, "[%s] %s %.2fs\n", g_failed == f0 ? " ok " : "FAIL", #f, (double)(bt_now_us() - t0) / 1e6); } } while (0)
    BT(t_bl_negotiate);
    BT(t_bl_ctl_without_device);
    BT(t_bl_get_put_cycle);
    BT(t_bl_relax_deflate);
    BT(t_bl_deflate_waits_for_put);
    BT(t_bl_lifo_safe_relax);
    BT(t_bl_floor_and_pressure);
    BT(t_bl_pressure_deflates_idle);
    BT(t_bl_stale_stats);
    BT(t_bl_dust_never_lent);
    BT(t_bl_scattered_guest);
    BT(t_bl_put_validation);
    BT(t_bl_hostile_buffers);
    BT(t_bl_same_page_two_buffers);
    BT(t_bl_old_dust_is_not_safe);
    BT(t_bl_pin);
    BT(t_bl_epoch);
    BT(t_bl_no_raise);
    BT(t_bl_past_the_old_cap);
    BT(t_bl_reset_while_lent);
    BT(t_bl_concurrent);
    BT(t_bl_oldest_first);
    BT(t_bl_fini_with_waiter);
    BT(t_bl_contig);
#undef BT
}
