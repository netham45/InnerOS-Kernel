/*
 * dev_blk_model.inc - test-only model of the host disk, included by dev_blk_file.c in core-test builds (never in a release).
 *
 * Two models, both run on the worker before the host call.
 *
 * Latency / stall (the FreeBSD tiers): the delay of a host call of disk unit `blk_delay_unit=` (default: `blk_read_delay_unit=`, default 3 = vdd; 0 = vda, 98 = every disk,
 * 99 = every disk but vda) is slept before the call:
 *   reads   `blk_read_delay_us=N` + uniform 0..`blk_read_jitter_us=J` us + `blk_read_kib_ns=K` ns per KiB;  The console's host read is 0.5 ms for <= 16 KiB and 1.5 ms near 256 KiB
 *           (docs/PS5_BLK_PATH_ANALYSIS.md section 2b, 7) where the test host's is a few us;
 *   writes  `blk_write_delay_us=` / `blk_write_jitter_us=` / `blk_write_kib_ns=` the same way (BFS: 0.7 ms for a 4 KiB write, 13 ms for a 64 KiB hole, docs/PS5_BLK_WRITEBACK.md);
 *   fsync   `blk_fsync_delay_us=`.
 * `blk_delay_mask=N` selects the disks by a bit per unit instead (12 = vdc and vdd).
 * A STALL is the other failure the console shows (writes asleep in bfstmpbu / BfsClSs2 / nsid1_wa, host calls of 5-93 s): `blk_stall_ms=S` makes every host call of the ops in `blk_stall_ops=`
 * (bit 0 read, 1 write, 2 fsync; default 7) that starts inside a window sleep until the window ends, i.e. the disk answers nothing for S ms.  Windows start `blk_stall_after_ms=` after the model
 * is armed and repeat every `blk_stall_period_ms=` (`blk_stall_repeat=` times, default 1 without a period).  The model is armed by a doorbell: a host read of the unit that covers byte
 * `blk_stall_arm_kib=` KiB (a multiple of 64; offset in the part file, so a plain image disk) arms it, one that covers `blk_stall_arm_kib=` + 1024 KiB disarms it (the probe reads them with
 * O_DIRECT); 0 = armed from the first host call.  `blk_stall_famine=1` couples the window to the host's page famine that goes with it on the console (every sleeping host allocation and
 * every kthread creation of the core waits for the window to end: host.c host_test_stall_remaining_ns), so the lease-holder paths that block on it are exercised as well.
 *
 * Sony's BFS (`blk_bfs=1`, every disk; replaces the latency options): what a host call costs is counted in 64 KiB blocks, whatever its byte count.
 *   - Every block read from the SSD is one command.  After `blk_bfs_ssd_us=` (450) that overlap, BLK_BFS_AT_ONCE commands run side by side: `blk_bfs_block_us=` (150) each,
 *     `blk_bfs_next_us=` (60) for a block that follows the one before it in the same call or read-ahead.  The call takes `blk_bfs_copy_us=` (100) per block on top.
 *   - Read-ahead: a read that starts where the file's previous read ended starts BLK_BFS_AHEAD more block commands.  Such a block stays in Sony's cache (BLK_BFS_CACHE of
 *     them) until it is read; what a read itself asked for does not (O_DIRECT).
 *   - These numbers and the map's are fitted to 56,000 single calls from two recordings of Borderlands 4 on the console: 0.75 ms for a lone 64 KiB, 1.1 for 256 KiB.  Only
 *     reads were recorded.  Long runs in order are rare in them, and there the model is too fast: from the third 256 KiB of a run on the console takes 1.0 to 1.2 ms, the
 *     model 0.5.  So it cannot say what a larger read-ahead gains.
 *     A written block holds all commands for `blk_bfs_write_us=` (300), about 3300 blocks/s.
 *   - Block maps: each file holds the map of one window of 2^`blk_bfs_map_shift=` bytes (30).  A read or write outside it loads another through the volume's single map
 *     buffer, one at a time, `blk_bfs_map_us=` (700) each.  The core's copies work on it (blk_bfs_maps_lock and the rest); a map given back must be the one it was.
 *   - Writes stay in the buffer cache (the caller does not wait) but their blocks take their turns in the serial stage; a write that does not cover a block reads it first.
 */
enum { FILE_OP_READ = 0, FILE_OP_WRITE = 1, FILE_OP_FSYNC = 2 };
extern u64 host_test_stall_remaining_ns(int alloc) __attribute__((weak));
extern void host_test_stall_arm(int on) __attribute__((weak));

#define BLK_BFS_PARTS 1024u
#define BLK_BFS_CACHE 256u
#define BLK_BFS_AHEAD 5u
#define BLK_BFS_AT_ONCE 2u

static struct {
    u32 lock;
    u64 stage_free[BLK_BFS_AT_ONCE], map_free;      /* ns at which each command slot / the map buffer is free again */
    struct { u64 key, ra_end; u32 win; u32 held; struct bfs_map map; } part[BLK_BFS_PARTS];    /* win: the map it holds + 1; held: by blk_bfs_maps_lock */
    struct { u64 key, ready; } cache[BLK_BFS_CACHE];
    u32 cache_next;
    struct dev_blk_model_stats stats;
} blk_bfs;

void
dev_blk_model_stats(struct dev_blk_model_stats *out)
{
    *out = blk_bfs.stats;
}

void
dev_blk_model_peak_reset(void)
{
    blk_bfs.stats.reading_peak = blk_bfs.stats.reading;
}

void
dev_blk_model_reset(void)
{
    dev_memset(&blk_bfs, 0, sizeof(blk_bfs));
}

static void
blk_bfs_sleep_until(u64 t)
{
    const u64 now = lkl_mw_now();

    if (t > now)
        DK(pause_sbt)("blkbfs", (lkl_s64)(((t - now) << 32) / 1000000000ull), 0, 0);
}

/* One read command, asked for now, in the slot that is free first; returns when it is done. */
static u64
blk_bfs_command(u64 now, u64 block_ns, u64 ssd_ns)
{
    u64 *slot = &blk_bfs.stage_free[0];

    for (u32 i = 1; i < BLK_BFS_AT_ONCE; i++)
        if (blk_bfs.stage_free[i] < *slot)
            slot = &blk_bfs.stage_free[i];
    *slot = (now + ssd_ns > *slot ? now + ssd_ns : *slot) + block_ns;
    return *slot;
}

/* One written block: it waits for every slot and holds them all. */
static void
blk_bfs_write_command(u64 now, u64 block_ns, u64 ssd_ns)
{
    u64 start = now + ssd_ns;

    for (u32 i = 0; i < BLK_BFS_AT_ONCE; i++)
        if (blk_bfs.stage_free[i] > start)
            start = blk_bfs.stage_free[i];
    for (u32 i = 0; i < BLK_BFS_AT_ONCE; i++)
        blk_bfs.stage_free[i] = start + block_ns;
}

static u64
blk_bfs_key(int unit, u32 part)
{
    return (u64)(u32)(unit + 1) << 56 | (u64)part << 40;
}

/* Under blk_bfs.lock: the file's place in blk_bfs.part. */
static u32
blk_bfs_part(u64 key)
{
    u32 p = (u32)((key >> 40) % BLK_BFS_PARTS);

    while (blk_bfs.part[p].key != 0 && blk_bfs.part[p].key != key)
        p = (p + 1) % BLK_BFS_PARTS;
    blk_bfs.part[p].key = key;
    return p;
}

static void
blk_bfs_lock(void)
{
    while (__atomic_exchange_n(&blk_bfs.lock, 1, __ATOMIC_ACQUIRE) != 0)
        ;
}

/* The block number the model gives block `b` of a file: runs of four, as Sony's file system allocates for a write call of the core. */
static u32
blk_bfs_number(u64 key, u64 b)
{
    return (u32)((b / 4 * 96 + (key >> 40) % 96) * 4 + b % 4 + 64);
}

/* Under blk_bfs.lock: the file loads another map; when it has it. */
static u64
blk_bfs_load(u32 p, u32 win, u64 now)
{
    const u64 start = now > blk_bfs.map_free ? now : blk_bfs.map_free;

    blk_bfs.stats.map_reads++;
    blk_bfs.stats.map_waits += start > now;
    blk_bfs.part[p].win = win;
    blk_bfs.part[p].map.changes = blk_bfs.part[p].map.written = 0;
    return blk_bfs.map_free = start + lkl_core_user_option("blk_bfs_map_us", 700) * 1000ull;
}

/* The file's place for a map as BFS has it, for the core's copies.  The numbers are written down only for as long as it is locked. */
static void *
blk_bfs_file(int unit, u32 part)
{
    return (void *)(unsigned long)blk_bfs_key(unit, part);
}

static void
blk_bfs_fill(struct bfs_map *held, u64 key, u32 win, u32 shift)
{
    held->blocks = 1ull << shift;
    held->first = (u64)(win - 1) << shift;
    held->at = 1;
    for (u32 i = 0; i < 1u << shift; i++)
        held->number[i] = blk_bfs_number(key, held->first + i);
}

static struct bfs_map *
blk_bfs_maps_lock(void *file)
{
    const u32 shift = (u32)lkl_core_user_option("blk_bfs_map_shift", 30) - 16;
    const u64 key = (u64)(unsigned long)file;
    u32 *number = dev_blk_alloc(4ul << shift), p, win;
    struct bfs_map *held;

    if (number == NULL)
        return NULL;
    for (;;) {
        blk_bfs_lock();
        p = blk_bfs_part(key);
        if (!blk_bfs.part[p].held)
            break;
        __atomic_store_n(&blk_bfs.lock, 0, __ATOMIC_RELEASE);
        DK(pause_sbt)("blkbfs", (lkl_s64)((50000ull << 32) / 1000000000ull), 0, 0);
    }
    blk_bfs.part[p].held = 1;
    win = blk_bfs.part[p].win;
    __atomic_store_n(&blk_bfs.lock, 0, __ATOMIC_RELEASE);
    held = &blk_bfs.part[p].map;
    held->number = number;
    if (win != 0)
        blk_bfs_fill(held, key, win, shift);
    else
        held->changes = ~0u, held->first = ~0ull;
    return held;
}

static void
blk_bfs_maps_unlock(struct bfs_map *held)
{
    dev_blk_free(held->number);
    held->number = NULL;
    blk_bfs_lock();
    ((__typeof__(&blk_bfs.part[0]))(void *)((u8 *)held - __builtin_offsetof(__typeof__(blk_bfs.part[0]), map)))->held = 0;
    __atomic_store_n(&blk_bfs.lock, 0, __ATOMIC_RELEASE);
}

static void
blk_bfs_maps_load(struct bfs_map *held, u64 first)
{
    const u32 shift = (u32)lkl_core_user_option("blk_bfs_map_shift", 30) - 16;
    const u32 p = (u32)((__typeof__(&blk_bfs.part[0]))(void *)((u8 *)held - __builtin_offsetof(__typeof__(blk_bfs.part[0]), map)) - blk_bfs.part);
    u64 done;

    blk_bfs_lock();
    done = blk_bfs_load(p, (u32)(first >> shift) + 1, lkl_mw_now());
    __atomic_store_n(&blk_bfs.lock, 0, __ATOMIC_RELEASE);
    blk_bfs_sleep_until(done);
    blk_bfs_fill(held, blk_bfs.part[p].key, (u32)(first >> shift) + 1, shift);
}

static void
blk_bfs_maps_store(struct bfs_map *held, u64 first, const u32 *number, int at)
{
    const u32 shift = (u32)lkl_core_user_option("blk_bfs_map_shift", 30) - 16;
    __typeof__(&blk_bfs.part[0]) p = (void *)((u8 *)held - __builtin_offsetof(__typeof__(blk_bfs.part[0]), map));
    u32 wrong = at != 1;

    for (u32 i = 0; i < 1u << shift; i++)
        wrong += (held->number[i] = number[i]) != blk_bfs_number(p->key, first + i);
    held->first = first;
    held->changes = held->written = 0;
    blk_bfs_lock();
    p->win = (u32)(first >> shift) + 1;
    blk_bfs.stats.map_puts++;
    blk_bfs.stats.map_wrong += wrong != 0;
    __atomic_store_n(&blk_bfs.lock, 0, __ATOMIC_RELEASE);
    if (wrong != 0)
        lkl_printf("ps5: blk model: a WRONG map was given back, %u entries\n", wrong);
}

static void
blk_bfs_model(int op, int unit, u32 part, u64 bytes, u64 off)
{
    const u64 block_ns = lkl_core_user_option("blk_bfs_block_us", 150) * 1000ull;
    const u64 next_ns = lkl_core_user_option("blk_bfs_next_us", 60) * 1000ull;
    const u64 copy_ns = lkl_core_user_option("blk_bfs_copy_us", 100) * 1000ull;
    const u64 ssd_ns = lkl_core_user_option("blk_bfs_ssd_us", 450) * 1000ull;
    const u64 write_ns = lkl_core_user_option("blk_bfs_write_us", 300) * 1000ull;
    const u32 shift = (u32)lkl_core_user_option("blk_bfs_map_shift", 30);
    const u64 key = blk_bfs_key(unit, part);
    const u64 b0 = off / DEV_BLK_BFS_BLOCK_BYTES, b1 = (off + bytes - 1) / DEV_BLK_BFS_BLOCK_BYTES;
    const u32 win = (u32)(off >> shift) + 1;
    u64 now, done = 0, map_done = 0, reading = 0;
    int run = 0;                        /* the block before this one went to the SSD too */
    u32 p;

    if (op == FILE_OP_FSYNC || bytes == 0)
        return;
    blk_bfs_lock();
    now = lkl_mw_now();
    p = blk_bfs_part(key);
    if (blk_bfs.part[p].win != win)
        map_done = blk_bfs_load(p, win, now);
    if (op == FILE_OP_READ) {
        const int ahead = off == blk_bfs.part[p].ra_end && off != 0;

        done = map_done;
        reading = b1 - b0 + 1 + (ahead ? BLK_BFS_AHEAD : 0);
        blk_bfs.stats.reading += reading;
        if (blk_bfs.stats.reading > blk_bfs.stats.reading_peak)
            blk_bfs.stats.reading_peak = blk_bfs.stats.reading;
        for (u64 b = b0; b <= b1; b++) {
            u64 ready = 0;

            for (u32 i = 0; i < BLK_BFS_CACHE && ready == 0; i++)
                if (blk_bfs.cache[i].key == (key | b)) {
                    ready = blk_bfs.cache[i].ready;
                    blk_bfs.cache[i].key = 0;
                }
            if (ready == 0) {
                ready = blk_bfs_command(map_done != 0 ? map_done : now, run ? next_ns : block_ns, ssd_ns);
                blk_bfs.stats.read_cmds++;
                run = 1;
            } else {
                run = 0;
            }
            if (ready > done)
                done = ready;
        }
        if (ahead)
            for (u64 b = b1 + 1; b <= b1 + BLK_BFS_AHEAD; b++) {
                u32 i = 0;

                while (i < BLK_BFS_CACHE && blk_bfs.cache[i].key != (key | b))
                    i++;
                if (i != BLK_BFS_CACHE)
                    continue;
                i = blk_bfs.cache_next++ % BLK_BFS_CACHE;
                blk_bfs.cache[i].key = key | b;
                blk_bfs.cache[i].ready = blk_bfs_command(now, run ? next_ns : block_ns, ssd_ns);
                blk_bfs.stats.ahead_cmds++;
                run = 1;
            }
        done = (done > now ? done : now) + (b1 - b0 + 1) * copy_ns;
        blk_bfs.part[p].ra_end = off + bytes;
    } else {
        done = map_done;
        for (u64 b = b0; b <= b1; b++) {
            const int partial = (b == b0 && off % DEV_BLK_BFS_BLOCK_BYTES != 0) || (b == b1 && (off + bytes) % DEV_BLK_BFS_BLOCK_BYTES != 0);

            if (partial) {
                const u64 ready = blk_bfs_command(map_done != 0 ? map_done : now, block_ns, ssd_ns);

                blk_bfs.stats.read_cmds++;
                if (ready > done)
                    done = ready;
            }
            for (u32 i = 0; i < BLK_BFS_CACHE; i++)
                if (blk_bfs.cache[i].key == (key | b))
                    blk_bfs.cache[i].key = 0;
            blk_bfs_write_command(now, write_ns, ssd_ns);
            blk_bfs.stats.write_cmds++;
        }
    }
    __atomic_store_n(&blk_bfs.lock, 0, __ATOMIC_RELEASE);
    blk_bfs_sleep_until(done);
    if (reading != 0)
        (void)__atomic_fetch_sub(&blk_bfs.stats.reading, reading, __ATOMIC_RELAXED);
}

static void file_test_model(int op, int unit, u32 part, u64 bytes, u64 off)
{
    static u64 rng = 88172645463325252ull;
    unsigned long us, jitter, kib_ns, arm_kib;
    u64 x, rem;

    if (lkl_core_user_option("blk_bfs", 0) != 0) {
        blk_bfs_model(op, unit, part, bytes, off);
        return;
    }

    const unsigned long want = lkl_core_user_option("blk_delay_unit", lkl_core_user_option("blk_read_delay_unit", 3));
    const unsigned long mask = lkl_core_user_option("blk_delay_mask", 0);

    if (mask != 0 ? (unit < 0 || unit > 31 || !(mask >> unit & 1)) :                  /* blk_delay_mask=N: one bit per unit (12 = vdc and vdd), instead of blk_delay_unit */
        (want != 98 && (want == 99 ? unit == 0 : unit != (int)want)))                /* 98: every disk, 99: every disk but vda (the root) */
        return;
    arm_kib = lkl_core_user_option("blk_stall_arm_kib", 0);
    if (host_test_stall_arm != NULL) {
        const u64 bell = (u64)arm_kib << 10, unbell = ((u64)arm_kib + 1024) << 10;

        if (arm_kib == 0 || (op == FILE_OP_READ && bell >= off && bell < off + bytes))
            host_test_stall_arm(1);
        else if (op == FILE_OP_READ && unbell >= off && unbell < off + bytes)
            host_test_stall_arm(0);
    }
    if (host_test_stall_remaining_ns != NULL && (lkl_core_user_option("blk_stall_ops", 7) >> op & 1)) {
        while ((rem = host_test_stall_remaining_ns(0)) != 0) {
            if (rem > 20000000ull)
                rem = 20000000ull;
            DK(pause_sbt)("blkstl", (lkl_s64)((rem << 32) / 1000000000ull), 0, 0);
        }
    }
    if (op == FILE_OP_FSYNC) {
        us = lkl_core_user_option("blk_fsync_delay_us", 0);
        jitter = 0;
        kib_ns = 0;
    } else if (op == FILE_OP_WRITE) {
        us = lkl_core_user_option("blk_write_delay_us", 0);
        jitter = lkl_core_user_option("blk_write_jitter_us", 0);
        kib_ns = lkl_core_user_option("blk_write_kib_ns", 0);
    } else {
        us = lkl_core_user_option("blk_read_delay_us", 0);
        jitter = lkl_core_user_option("blk_read_jitter_us", 0);
        kib_ns = lkl_core_user_option("blk_read_kib_ns", 0);
    }
    if (us == 0 && jitter == 0 && kib_ns == 0)
        return;
    x = __atomic_load_n(&rng, __ATOMIC_RELAXED) * 6364136223846793005ull + 1442695040888963407ull;
    __atomic_store_n(&rng, x, __ATOMIC_RELAXED);
    if (jitter != 0)
        us += (unsigned long)((x >> 33) % (jitter + 1));
    us += (unsigned long)(((bytes >> 10) * kib_ns) / 1000);
    DK(pause_sbt)("blkdly", (lkl_s64)((((u64)us) << 32) / 1000000ull), 0, 0);
}
