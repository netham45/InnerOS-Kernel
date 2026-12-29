/*
 * dev_blk_maps_host.inc - the copies the core keeps of BFS's block maps (blkc_maps in dev_blk_cache.inc), and recorded reads replayed through the disk device
 * (DEV_BLK_REPLAY=file).  Included by dev_blk_host.c after the load bench.
 *
 * The file system here holds one map per file, as Sony's does, and keeps its place for it the way Sony's does (struct bfs_map): a call for another window reads that window's
 * map from the disk, a write to a hole allocates a block in the map it holds and writes the whole map back before it returns.  Somebody else changes the files at the same
 * time.  So a map given back too late sends a call to another block, which `truth` shows.  tests/ps5_bfs_maps_host.c does the same with Sony's own code, one thread at a time.
 */
#include "dev_blk_maps.h"
extern unsigned dev_blk_file_test_maps_bytes __attribute__((weak));

#define FB_WINDOWS 8
#define FB_ENTRIES 64                                       /* 4 MiB windows */
static struct {
    pthread_rwlock_t vnode;
    pthread_mutex_t m;                                      /* the file's map lock */
    struct bfs_map map;                                     /* number: held, or NULL */
    uint32_t held[FB_ENTRIES], disk[FB_WINDOWS][FB_ENTRIES], truth[FB_WINDOWS][FB_ENTRIES];
} fb[MOCK_FILES];
static int g_fb_on;
static _Atomic long g_fb_loads, g_fb_puts, g_fb_wrong, g_fb_next, g_fb_fills, g_fb_changes;

static uint32_t fb_number(void)
{
    return (uint32_t)(atomic_fetch_add(&g_fb_next, 1) & 0xffffff);
}

/* Under the map lock, like BFS's flush, lookup and drop. */
static void fb_flush(int file)
{
    struct bfs_map *m = &fb[file].map;

    if (m->number != NULL && m->changes != m->written)
        memcpy(fb[file].disk[m->first / FB_ENTRIES], fb[file].held, sizeof(fb[file].held));
    m->written = m->changes;
}
static void fb_hold(int file, int w, const uint32_t *number)
{
    fb_flush(file);
    memcpy(fb[file].held, number, sizeof(fb[file].held));
    fb[file].map = (struct bfs_map){ .first = (uint64_t)w * FB_ENTRIES, .blocks = FB_ENTRIES, .number = fb[file].held, .at = file * 100 + w + 1, .type = 1 };
}
static void fb_load(int file, int w, unsigned *seed)
{
    if (fb[file].map.number != NULL && fb[file].map.first == (uint64_t)w * FB_ENTRIES)
        return;
    fb_flush(file);
    atomic_fetch_add(&g_fb_loads, 1);
    usleep(rand_r(seed) % 200);
    fb_hold(file, w, fb[file].disk[w]);
}

static void fb_io(int file, uint64_t off, uint64_t len, int is_write)
{
    unsigned seed = (unsigned)(off >> 16) * 7919u + (unsigned)file;

    if (is_write) pthread_rwlock_wrlock(&fb[file].vnode); else pthread_rwlock_rdlock(&fb[file].vnode);
    for (uint64_t b = off >> 16; b <= (off + len - 1) >> 16; b++) {
        const int w = (int)(b / FB_ENTRIES), i = (int)(b % FB_ENTRIES);

        pthread_mutex_lock(&fb[file].m);
        fb_load(file, w, &seed);
        if (fb[file].held[i] != fb[file].truth[w][i])
            atomic_fetch_add(&g_fb_wrong, 1);
        if (is_write && fb[file].held[i] == 0) {
            fb[file].held[i] = fb[file].truth[w][i] = fb_number();
            fb[file].map.changes++;
            atomic_fetch_add(&g_fb_fills, 1);
        }
        pthread_mutex_unlock(&fb[file].m);
        if (rand_r(&seed) % 4 == 0)
            usleep(rand_r(&seed) % 100);
    }
    if (is_write) {
        pthread_mutex_lock(&fb[file].m);
        fb_flush(file);
        pthread_mutex_unlock(&fb[file].m);
    }
    pthread_rwlock_unlock(&fb[file].vnode);
}

/* Somebody else frees, moves or allocates blocks of a window. */
static void fb_change(int file, int w, unsigned *seed)
{
    const int from = (int)(rand_r(seed) % FB_ENTRIES), to = from + 1 + (int)(rand_r(seed) % (unsigned)(FB_ENTRIES - from)), how = (int)(rand_r(seed) % 3);

    pthread_rwlock_wrlock(&fb[file].vnode);
    pthread_mutex_lock(&fb[file].m);
    fb_load(file, w, seed);
    for (int i = from; i < to; i++)
        if (how == 0 || (how == 1) == (fb[file].held[i] != 0))
            fb[file].held[i] = fb[file].truth[w][i] = how == 0 ? 0 : fb_number();
    fb[file].map.changes++;
    fb_flush(file);
    if (rand_r(seed) % 2 == 0)
        fb[file].map.number = NULL;                         /* dropped, as a release does */
    pthread_mutex_unlock(&fb[file].m);
    pthread_rwlock_unlock(&fb[file].vnode);
    atomic_fetch_add(&g_fb_changes, 1);
}
static _Atomic int g_fb_stop;
static void *fb_somebody(void *arg)
{
    unsigned seed = 99;

    (void)arg;
    while (!atomic_load(&g_fb_stop)) {
        fb_change(4 + (int)(rand_r(&seed) % 8), (int)(rand_r(&seed) % FB_WINDOWS), &seed);
        usleep(rand_r(&seed) % 2000);
    }
    return NULL;
}

static uint32_t rb_number(int file, uint64_t b);
static struct bfs_map *rb_lock(int file);
static void rb_load(int file, uint64_t first), rb_store(int file, uint64_t first, const uint32_t *number, int at);
static int g_rb_on;

void *lkl_target_bfs_file(void *fp) { return g_fb_on || g_rb_on ? fp : NULL; }
static int fb_of(const struct bfs_map *held) { return (int)(((const char *)held - (const char *)fb) / (long)sizeof(fb[0])); }
struct bfs_map *lkl_target_bfs_lock(void *file)
{
    const int f = (int)((struct mock_file *)file - g_files);

    if (g_rb_on)
        return rb_lock(f);
    pthread_rwlock_rdlock(&fb[f].vnode);
    pthread_mutex_lock(&fb[f].m);
    return &fb[f].map;
}
void lkl_target_bfs_unlock(void *file, struct bfs_map *held)
{
    (void)file;
    if (g_rb_on)
        return;
    pthread_mutex_unlock(&fb[fb_of(held)].m);
    pthread_rwlock_unlock(&fb[fb_of(held)].vnode);
}
void lkl_target_bfs_load(struct bfs_map *held, lkl_u64 first)
{
    unsigned seed = (unsigned)first;

    if (g_rb_on) rb_load(held->type, first); else fb_load(fb_of(held), (int)(first / FB_ENTRIES), &seed);
}
void lkl_target_bfs_store(struct bfs_map *held, lkl_u64 first, const lkl_u32 *number, int at)
{
    const int file = g_rb_on ? held->type : fb_of(held), w = (int)(first / FB_ENTRIES);

    if (g_rb_on) {
        rb_store(file, first, number, at);
        return;
    }
    if (at != file * 100 + w + 1 || memcmp(number, fb[file].truth[w], sizeof(fb[file].held)) != 0)
        atomic_fetch_add(&g_fb_wrong, 1);
    fb_hold(file, w, number);
    atomic_fetch_add(&g_fb_puts, 1);
}

/* Eight part files of eight windows, 1 MiB stripes; a third of the blocks are holes. */
static void fb_disk(struct drv *d, unsigned maps_bytes)
{
    static lkl_s32 fds[8];
    static struct lkl_boot_stripe_set set;
    static struct lkl_boot_disk disk;
    const uint64_t part = (uint64_t)FB_WINDOWS * FB_ENTRIES << 16;
    unsigned seed = 1;
    int id = -1;

    reset_mocks();
    dev_blk_file_test_no_read_cache = 0;
    dev_blk_file_test_assume_allocated = 0;
    dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_maps_bytes = maps_bytes;
    g_fx_map_shift = 22;
    g_fb_on = 1;
    atomic_store(&g_fb_loads, 0); atomic_store(&g_fb_puts, 0); atomic_store(&g_fb_wrong, 0); atomic_store(&g_fb_fills, 0); atomic_store(&g_fb_changes, 0); atomic_store(&g_fb_next, 1000);
    for (int i = 0; i < 8; i++) {
        char path[] = "/tmp/lkl-maps-XXXXXX";
        int fd = mkstemp(path);

        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, (off_t)part), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        pthread_rwlock_init(&fb[4 + i].vnode, NULL);
        pthread_mutex_init(&fb[4 + i].m, NULL);
        fb[4 + i].map = (struct bfs_map){ .type = 1 };
        for (int w = 0; w < FB_WINDOWS; w++)
            for (int k = 0; k < FB_ENTRIES; k++)
                fb[4 + i].disk[w][k] = fb[4 + i].truth[w][k] =
                    rand_r(&seed) % 3 == 0 ? 0 : (uint32_t)(atomic_fetch_add(&g_fb_next, rand_r(&seed) % 4 != 0 ? 1 : 1 + rand_r(&seed) % 5000) & 0xffffff);
    }
    set = (struct lkl_boot_stripe_set){ .size = 8 * part, .part_count = 8, .stripe_bytes = 1u << 20, .fds = fds };
    disk = (struct lkl_boot_disk){ .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED, .size = 8 * part, .stripe_sets = &set, .stripe_set_count = 1 };
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(d, 0, 1, 1024);
    g_booted = 1;
    g_io_model = fb_io;
}

static void fb_end(void)
{
    g_io_model = NULL;
    end();
    g_fb_on = 0;
    g_fx_map_shift = 0;
    dev_blk_file_test_no_cap = 1;
    dev_blk_file_test_maps_bytes = 0;
}

/* Sector of block `k` of window `w` of part `p`. */
static uint64_t fb_sector(int p, int w, int k)
{
    const uint64_t b = (uint64_t)w * FB_ENTRIES + (uint64_t)k;

    return ((b / 16 * 8 + (uint64_t)p) * 16 + b % 16) * 128;
}

/* Every map is loaded once: after that the core gives it back.  With room for only a few of them the others are loaded again, and nothing breaks. */
static void t_maps_given_back(void)
{
    for (int small = 0; small < 2; small++) {
        struct drv d;

        fb_disk(&d, small ? 6 * 1024 : 0);
        for (int round = 0; round < 4; round++)
            for (int w = 0; w < FB_WINDOWS; w++)
                for (int p = 0; p < 8; p++)
                    fx_read_now(&d, fb_sector(p, w, round * 5), 4096);
        CHECK_EQ(g_fb_wrong, 0);
        if (small)
            CHECK(g_fb_loads > 64 && g_fb_loads <= 256);
        else {
            CHECK_EQ(g_fb_loads, 64);
            CHECK_EQ(g_fb_puts, 192);
        }
        fb_end();
    }
}

/* Reads and writes all over the disk, 24 at a time, most writes into holes, while somebody else frees, moves and allocates blocks: no call goes to a block that isn't its own. */
static void t_maps_beside_changes(void)
{
    enum { SLOTS = 24, ROUNDS = 6000 };
    struct { void *data; struct blkreq r; int busy; uint64_t at; uint32_t len; } s[SLOTS];
    struct drv d;
    unsigned seed = 7, done = 0, sent = 0;
    unsigned long mark;
    pthread_t other;

    fb_disk(&d, 0);
    atomic_store(&g_fb_stop, 0);
    pthread_create(&other, NULL, fb_somebody, NULL);
    for (int i = 0; i < SLOTS; i++)
        s[i].data = arena_alloc(256u << 10);
    memset(s[0].data, 0x5a, 256u << 10);
    mark = g_arena_off;
    for (int i = 0; i < SLOTS; i++)
        s[i].busy = 0;
    while (done < ROUNDS) {
        int kick = 0;

        for (int i = 0; i < SLOTS; i++) {
            if (s[i].busy && __atomic_load_n(s[i].r.status, __ATOMIC_ACQUIRE) != 0xaa) {
                CHECK_EQ(*s[i].r.status, 0);
                s[i].busy = 0;
                done++;
            }
            if (!s[i].busy && sent < ROUNDS && (g_arena_off < mark + (4u << 20))) {
                const int write = rand_r(&seed) % 3 == 0;
                void *v[1] = { s[i].data };

                s[i].len = write ? 65536u << (rand_r(&seed) % 3) : 4096u << (rand_r(&seed) % 7);
                s[i].at = fb_sector((int)(rand_r(&seed) % 8), (int)(rand_r(&seed) % FB_WINDOWS), (int)(rand_r(&seed) % (FB_ENTRIES - 4)));
                s[i].r = blk_submit(&d, write, s[i].at, 1, v, &s[i].len, !write);
                s[i].busy = kick = 1;
                sent++;
            }
        }
        if (g_arena_off >= mark + (4u << 20)) {             /* the request headers: start over once none is in use */
            int busy = 0;

            for (int i = 0; i < SLOTS; i++) busy |= s[i].busy;
            if (!busy) g_arena_off = mark;
        }
        if (kick) drv_notify(&d, 0);
        usleep(50);
    }
    atomic_store(&g_fb_stop, 1);
    pthread_join(other, NULL);
    CHECK_EQ(g_fb_wrong, 0);
    CHECK(g_fb_puts > 100);
    CHECK(g_fb_fills > 200);
    CHECK(g_fb_changes > 50);
    for (int f = 4; f < 12; f++)
        CHECK(memcmp(fb[f].disk, fb[f].truth, sizeof(fb[f].disk)) == 0);
    fb_end();
}

/* A change by somebody else between two reads and between two writes, whichever window BFS holds by then. */
static void t_map_changed_between(void)
{
    struct drv d;
    unsigned seed = 3;
    void *p;

    fb_disk(&d, 0);
    for (int round = 0; round < 60; round++) {
        const int w = round % FB_WINDOWS;
        const unsigned long mark = g_arena_off;

        for (int v = 0; v < FB_WINDOWS; v++) fx_read_now(&d, fb_sector(0, v, 0), 65536);
        for (int k = 0; k <= round % 3; k++) fb_change(4, (w + k) % FB_WINDOWS, &seed);
        if (round & 1) {
            const unsigned used = fx_used(&d);
            struct blkreq r = fx_req(&d, 1, fb_sector(0, w, round % FB_ENTRIES), 65536, &p);

            CHECK(drv_wait_used(&d, 0, used + 1, 5000));
            CHECK_EQ(*r.status, 0);
        }
        for (int b = 0; b < FB_ENTRIES; b += 16) fx_read_now(&d, fb_sector(0, w, b), 65536);
        g_arena_off = mark;
    }
    CHECK_EQ(g_fb_wrong, 0);
    CHECK(g_fb_puts > 50);
    fb_end();
}

/* ---- recorded reads ------------------------------------------------------------------------------------------------------------------------------------------- */

/* One recorded request (little endian).  It is sent `think` us after request `after` (-1: none) was done, and not before `at`, moved by as much as request `after` was. */
struct rb_req { uint64_t at_us, sector; uint32_t bytes; int32_t after; uint32_t think_us; uint8_t kind, game, pad[2]; };
enum { RB_READ, RB_WRITE, RB_BEHIND };                      /* RB_BEHIND: a host call of the swap disk: only the drive's time counts */

#define RB_PARTS 96
#define RB_AHEAD 5
#define RB_ONCE 2
#define RB_CACHE 256
static struct {
    pthread_mutex_t m;
    uint64_t slot[RB_ONCE], map_free, held_until[MOCK_FILES], end[MOCK_FILES], start;
    struct bfs_map map[MOCK_FILES];                         /* type: the file */
    uint32_t number[MOCK_FILES][16384];
    struct { uint64_t key, ready; } cache[RB_CACHE];
    unsigned next;
    long calls, loads, puts, wrong, cmds;
    uint64_t in_calls, in_maps;
    const struct rb_req *behind;
    unsigned nbehind, atbehind;
} rb = { .m = PTHREAD_MUTEX_INITIALIZER };
static uint64_t g_rb_map_ns, g_rb_get_ns, g_rb_put_ns;
static uint32_t g_rb_done;

static uint32_t rb_number(int file, uint64_t b) { return (uint32_t)((b / 4 * 96 + (uint64_t)file) * 4 + b % 4 + 64); }
static void rb_hold(int file, uint64_t first)
{
    for (unsigned i = 0; i < 16384; i++) rb.number[file][i] = rb_number(file, first + i);
    rb.map[file] = (struct bfs_map){ .first = first, .blocks = 16384, .number = rb.number[file], .at = 1, .type = file };
}
static struct bfs_map *rb_lock(int file)                    /* the core sends one call at a time while it loads a map of a file */
{
    if (rb.map[file].number == NULL) rb.map[file].type = file;
    return &rb.map[file];
}
static void rb_load(int file, uint64_t first)
{
    uint64_t done;

    pthread_mutex_lock(&rb.m);
    done = (rb.map_free > vt_now() ? rb.map_free : vt_now()) + g_rb_map_ns;
    rb.map_free = done;
    rb.loads++;
    pthread_mutex_unlock(&rb.m);
    vt_wait(NULL, 0, g_rb_get_ns, done);                    /* a map loaded is copied once */
    rb_hold(file, first);
}
static void rb_store(int file, uint64_t first, const uint32_t *map, int at)
{
    int wrong = at != 1;

    for (unsigned i = 0; i < 16384; i++) wrong |= map[i] != rb_number(file, first + i);
    vt_wait(NULL, 0, g_rb_put_ns, 0);
    rb_hold(file, first);
    pthread_mutex_lock(&rb.m);
    rb.puts++;
    rb.wrong += wrong;
    pthread_mutex_unlock(&rb.m);
}

static uint64_t rb_command(uint64_t now, int run)
{
    uint64_t *s = rb.slot[0] <= rb.slot[1] ? &rb.slot[0] : &rb.slot[1];

    *s = (now + 450000 > *s ? now + 450000 : *s) + (run ? 60000 : 150000);
    rb.cmds++;
    return *s;
}

/* The disk of dev_blk_model.inc with its fitted times; a file's calls wait while one of them loads its map. */
static void rb_model(int file, uint64_t off, uint64_t len, int is_write)
{
    const uint64_t b0 = off >> 16, b1 = (off + len - 1) >> 16;
    const uint64_t first = off >> 30 << 14;
    uint64_t t0, now, done;
    int run = 0;

    pthread_mutex_lock(&rb.m);
    t0 = now = vt_now();
    for (; rb.atbehind < rb.nbehind && rb.start + rb.behind[rb.atbehind].at_us * 1000 <= now; rb.atbehind++)
        for (unsigned k = 0; k < (rb.behind[rb.atbehind].bytes + 65535) >> 16; k++)
            (void)rb_command(rb.start + rb.behind[rb.atbehind].at_us * 1000, k != 0);
    if (rb.held_until[file] > now)
        now = rb.held_until[file];
    if (rb.map[file].number == NULL || rb.map[file].first != first) {
        now = (rb.map_free > now ? rb.map_free : now) + g_rb_map_ns;
        rb.map_free = rb.held_until[file] = now;
        rb_hold(file, first);
        rb.loads++;
    }
    rb.in_maps += now - t0;
    done = now;
    for (uint64_t b = b0; b <= b1; b++) {
        const uint64_t key = (uint64_t)(file + 1) << 40 | b;
        uint64_t ready = 0;

        for (int i = 0; i < RB_CACHE; i++)
            if (rb.cache[i].key == key) { ready = rb.cache[i].ready; rb.cache[i].key = 0; }
        if (is_write) continue;
        if (ready == 0) { ready = rb_command(now, run); run = 1; } else run = 0;
        if (ready > done) done = ready;
    }
    if (!is_write) {
        if (off != 0 && off == rb.end[file])
            for (uint64_t b = b1 + 1; b <= b1 + RB_AHEAD && b <= (b1 | 15); b++) {
                const uint64_t key = (uint64_t)(file + 1) << 40 | b;
                int have = 0;

                for (int i = 0; i < RB_CACHE; i++) have |= rb.cache[i].key == key;
                if (have) continue;
                rb.cache[rb.next % RB_CACHE].key = key;
                rb.cache[rb.next++ % RB_CACHE].ready = rb_command(now, run);
                run = 1;
            }
        rb.end[file] = off + len;
    }
    done += 50000 + len * 100000 / 65536;
    rb.calls++;
    rb.in_calls += done - t0;
    pthread_mutex_unlock(&rb.m);
    vt_wait(NULL, 0, 0, done);
}

static void t_replay(const char *path)
{
    enum { SLOTS = 42, DESCS = 24 };
    static lkl_s32 fds[RB_PARTS];
    const char *v;
    const uint64_t size = (uint64_t)RB_PARTS << 33;
    struct { int req; uint8_t *status; struct { uint32_t type, prio; uint64_t sector; } *hdr; } s[SLOTS];
    struct lkl_boot_stripe_set set = { .size = size, .part_count = RB_PARTS, .stripe_bytes = 1u << 20, .fds = fds };
    struct lkl_boot_disk disk = { .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED, .size = size, .stripe_sets = &set, .stripe_set_count = 1 };
    struct drv d;
    FILE *f = fopen(path, "rb");
    struct rb_req *q;
    uint64_t *sent, *done, sum[2] = { 0 }, last[2] = { 0 };
    long n, count[2] = { 0 }, left, m = 0;
    uint8_t *buf;
    uint16_t taken;
    int id = -1;

    CHECK(f != NULL);
    fseek(f, 0, SEEK_END);
    n = ftell(f) / (long)sizeof(*q);
    rewind(f);
    q = malloc((size_t)n * sizeof(*q));
    CHECK_EQ(fread(q, sizeof(*q), (size_t)n, f), n);
    fclose(f);
    for (long k = 0, pace = (v = getenv("DEV_BLK_REPLAY_PACE")) ? atoi(v) : 100; k < n; k++) {      /* percent of the recorded pauses */
        q[k].at_us = q[k].at_us * (uint64_t)pace / 100;
        q[k].think_us = (uint32_t)(q[k].think_us * (uint64_t)pace / 100);
    }
    while (m < n && q[m].kind != RB_BEHIND) m++;            /* the swap disk's calls come last, in order */
    sent = calloc((size_t)m, sizeof(*sent));
    done = calloc((size_t)m, sizeof(*done));
    g_rb_map_ns = ((v = getenv("DEV_BLK_REPLAY_MAP_US")) ? strtoul(v, NULL, 0) : 700) * 1000;
    g_rb_get_ns = ((v = getenv("DEV_BLK_REPLAY_GET_US")) ? strtoul(v, NULL, 0) : 60) * 1000;
    g_rb_put_ns = ((v = getenv("DEV_BLK_REPLAY_PUT_US")) ? strtoul(v, NULL, 0) : 30) * 1000;
    if (&dev_blk_file_test_maps_bytes != NULL) dev_blk_file_test_maps_bytes = (v = getenv("DEV_BLK_REPLAY_MAPS_KIB")) ? (unsigned)atoi(v) << 10 : 0;
    if (&dev_blk_file_test_no_cap != NULL) dev_blk_file_test_no_cap = 0;
    dev_blk_file_test_cache_blocks = 0;
    vt.now = 1000000000ull;
    vt.on = 1;
    g_devbuf = malloc(DEVBUF_BYTES);
    reset_mocks();
    vt.busy = 1;
    dev_blk_file_test_no_read_cache = 0;
    g_rb_on = getenv("DEV_BLK_REPLAY_NO_COPIES") == NULL;
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    for (int i = 0; i < RB_PARTS; i++) {
        char name[] = "/tmp/lkl-replay-XXXXXX";
        int fd = mkstemp(name);

        assert(fd >= 0 && unlink(name) == 0 && ftruncate(fd, 8ll << 30) == 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
    }
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(&d, 0, 1, 1024);
    g_booted = 1;
    buf = arena_alloc(2u << 20);
    for (int i = 0; i < SLOTS; i++) {
        s[i].req = -1;
        s[i].hdr = arena_alloc(16);
        s[i].status = arena_alloc(1);
    }
    rb.behind = q + m;
    rb.nbehind = (unsigned)(n - m);
    rb.start = vt_now();
    g_io_model = rb_model;
    g_trigger_word = &g_rb_done;
    left = m;
    taken = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_SEQ_CST);
    for (long from = 0; left != 0;) {
        const uint32_t seen = __atomic_load_n(&g_rb_done, __ATOMIC_SEQ_CST);
        const uint64_t now = vt_now();
        uint64_t next = now + 1000000000ull;
        int kick = 0;

        for (int i = 0; i < SLOTS; i++)
            if (s[i].req >= 0 && __atomic_load_n(s[i].status, __ATOMIC_ACQUIRE) != 0xaa) {
                const struct rb_req *r = &q[s[i].req];

                CHECK_EQ(*s[i].status, 0);
                done[s[i].req] = now;
                if (r->kind == RB_READ) {
                    sum[r->game] += now - sent[s[i].req];
                    count[r->game]++;
                    last[r->game] = now;
                }
                s[i].req = -1;
                left--;
                taken++;
            }
        while (from < m && sent[from] != 0) from++;
        for (long k = from, ahead = 0; k < m && ahead < 256; k++) {
            uint64_t due = rb.start + q[k].at_us * 1000;
            int i = 0;

            if (sent[k] != 0) continue;
            ahead++;
            if (q[k].after >= 0) {
                if (done[q[k].after] == 0) continue;
                due = done[q[k].after] + q[k].think_us * 1000ull;
            }
            if (due > now) { if (due < next) next = due; continue; }
            while (i < SLOTS && s[i].req >= 0) i++;
            if (i == SLOTS) break;
            {
                const uint16_t head = (uint16_t)(i * DESCS), num = d.q[0].num;
                uint16_t e = head;

                assert(q[k].bytes <= (DESCS - 2) * 65536u);
                s[i].req = (int)k;
                *s[i].hdr = (__typeof__(*s[i].hdr)){ q[k].kind == RB_WRITE, 0, q[k].sector };
                *s[i].status = 0xaa;
                d.q[0].desc[e] = (struct vdesc){ (uint64_t)(uintptr_t)s[i].hdr, 16, 1, (uint16_t)(e + 1) };
                for (uint32_t o = 0; o < q[k].bytes; o += 65536) {
                    e++;
                    d.q[0].desc[e] = (struct vdesc){ (uint64_t)(uintptr_t)buf + o, q[k].bytes - o < 65536 ? q[k].bytes - o : 65536, (uint16_t)(1 | (q[k].kind == RB_READ ? 2 : 0)), (uint16_t)(e + 1) };
                }
                e++;
                d.q[0].desc[e] = (struct vdesc){ (uint64_t)(uintptr_t)s[i].status, 1, 2, 0 };
                d.q[0].avail->ring[d.q[0].avail_idx % num] = head;
                d.q[0].avail_idx++;
                __atomic_store_n(&d.q[0].avail->idx, d.q[0].avail_idx, __ATOMIC_SEQ_CST);
                sent[k] = now;
                kick = 1;
            }
        }
        if (kick) { drv_notify(&d, 0); continue; }
        if (left != 0) {
            const uint16_t used = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_SEQ_CST);

            __atomic_store_n(&d.q[0].avail->ring[d.q[0].num], used, __ATOMIC_SEQ_CST);      /* used_event: the next completion interrupts */
            if (used == taken && __atomic_load_n(&d.q[0].used->idx, __ATOMIC_SEQ_CST) == used)
                vt_wait(&g_rb_done, seen, next - now, 0);
        }
    }
    printf("replay|%s|game reads %ld, %.3f ms each, the last after %.3f s|others %ld, %.3f ms each|host calls %ld, %.3f ms each, of it %.3f for maps|maps loaded %ld, given back %ld, wrong %ld|64 KiB blocks from the SSD %ld|devbuf %lu KiB\n",
           path, count[1], count[1] ? (double)sum[1] / 1e6 / (double)count[1] : 0, (double)(last[1] - rb.start) / 1e9, count[0], count[0] ? (double)sum[0] / 1e6 / (double)count[0] : 0,
           rb.calls, (double)rb.in_calls / 1e6 / (double)rb.calls, (double)rb.in_maps / 1e6 / (double)rb.calls, rb.loads, rb.puts, rb.wrong, rb.cmds, g_devbuf_off >> 10);
    CHECK_EQ(rb.wrong, 0);
    if ((v = getenv("DEV_BLK_REPLAY_OUT")) != NULL && (f = fopen(v, "w")) != NULL) {
        for (long k = 0; k < m; k++) fprintf(f, "%d %d %.3f %.3f\n", q[k].kind, q[k].game, (double)(sent[k] - rb.start) / 1e3, (double)(done[k] - sent[k]) / 1e3);
        fclose(f);
    }
    g_io_model = NULL;
    g_trigger_word = NULL;
    lkl_dev_fini();
    for (int i = 0; i < RB_PARTS; i++) { close(g_files[4 + i].real_fd); g_files[4 + i].real_fd = -1; }
    free(g_devbuf);
    g_devbuf = NULL;
    vt.on = 0;
    g_rb_on = 0;
    free(q); free(sent); free(done);
}
