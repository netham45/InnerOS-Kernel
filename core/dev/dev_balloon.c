/* Stock virtio-balloon: Linux PFNs are 4 KiB, owner loans are 16 KiB. */
#include "dev_internal.h"
#include "lkl_balloon.h"
extern int lkl_printf(const char *fmt, ...);

#define BALLOON_QUEUE_INFLATE 0
#define BALLOON_QUEUE_DEFLATE 1
#define BALLOON_QUEUE_STATS   2
#define BALLOON_MAX_PFNS      512u        /* 256 for a stock driver; 512 with F_RUNS (one 2 MiB block per request) */
#define BALLOON_F_RUNS        20u         /* vendor: the guest inflates 2 MiB blocks and may send 512 PFNs (kernel/drivers/virtio/virtio_balloon.c) */
#define BALLOON_F_GTT         21u         /* vendor: the guest's inflation is GPU memory (reclaims, counts as used RAM); see VIRTIO_BALLOON_F_LKL_GTT in the driver */
#define BALLOON_F_STATS_VQ    1u
#define BALLOON_STATS_MAX    32u
#define BALLOON_STAT_BYTES   10u   /* virtio_balloon_stat: le16 tag, le64 value */
/* virtio_balloon_stat tags the guest-pressure policy reads (include/uapi/linux/virtio_balloon.h); values are bytes except the counts. */
#define BALLOON_S_SWAP_IN     0u   /* bytes swapped in (pages_to_bytes of pswpin) */
#define BALLOON_S_SWAP_OUT    1u
#define BALLOON_S_MEMTOT      5u
#define BALLOON_S_AVAIL       6u
#define BALLOON_S_OOM_KILL   10u
#define BALLOON_S_ALLOC_STALL 11u  /* direct-reclaim stalls (a count) */
#define BALLOON_S_REFAULT    16u  /* vendor (kernel/drivers/virtio/virtio_balloon.c): page-cache refaults, a page count */
#define BALLOON_S_SWAPFREE   17u  /* vendor: free swap, bytes.  What the guest can give without losing a process is MemAvailable (free + page cache) plus the swap its anonymous memory can go to */
/* While the GPU is starved the guest's protections yield, but not past losing a process: the balloon may take what the guest can give (MemAvailable) down to this floor, the larger of
 * BALLOON_STARVED_FLOOR_MIN_BYTES and BALLOON_STARVED_FLOOR_PCT percent of MemTotal.  A target above that is paced (the worker raises toward it as the guest reclaims); an inflation that reaches it
 * pauses where it is.  Without this a policy asking for a gigabyte of a guest that had 200 MiB to give ate every free page and the OOM killer took the workload (VM end-to-end test).  The floor was 5 % / 64 MiB
 * and counted free swap as room: SotTR on a 4.7 GiB guest was inflated down to MemAvailable 277 MiB and Steam was OOM-killed (order-3 allocation, 13.7 GiB of swap free).  10 % / 384 MiB keeps the
 * watermarks and the high-order blocks the guest's own kernel allocations need. */
#define BALLOON_STARVED_FLOOR_PCT 10u
#define BALLOON_STARVED_FLOOR_MIN_BYTES (384ull << 20)
/* Guest protection (docs/PS5_GPU_BALLOON.md): the guest always wins.  The balloon holds at most BALLOON_MAX_PCT percent of guest RAM.  The guest is "short of
 * memory" when MemAvailable is under the larger of BALLOON_AVAIL_MIN_BYTES and BALLOON_AVAIL_PCT percent of MemTotal; it keeps a guard above that (the larger of
 * BALLOON_GUARD_MIN_BYTES and BALLOON_GUARD_PCT percent) that no raise may eat into. */
#define BALLOON_MAX_PCT          25u
/* GPU starvation (LKL_BALLOON_F_STARVED): gpud has allocations failing for want of this memory (a game that has taken its direct pool and would otherwise die).  The guest and the GPU draw on the
 * same memory, and a guest that swaps is slow while a game that cannot allocate is dead, so for BALLOON_STARVED_TICKS after the last starved raise: the cap is BALLOON_MAX_PCT_STARVED, a raise is not
 * refused by the hold, the ceiling or the guard, soft pressure (low MemAvailable, swapping, refaults, reclaim stalls, a swap-in) neither shrinks nor holds the balloon, and an inflation the driver
 * cannot move is not abandoned.  Only an OOM kill (the guest losing a process) still gives the memory back at once. */
#define BALLOON_MAX_PCT_STARVED  60u      /* 2 GiB of VRAM on a 12 GiB console is a guest of ~8.5 GiB that gives the GPU ~3.9 GiB (46 %); 512 MiB of VRAM needs 54 %.  amdgpu's default GTT is 50 % of RAM and is tunable */
#ifndef BALLOON_STARVED_TICKS
#define BALLOON_STARVED_TICKS    240u     /* 60 s */
#endif
#define BALLOON_AVAIL_PCT        6u
#define BALLOON_AVAIL_MIN_BYTES  (256ull << 20)
#define BALLOON_GUARD_PCT        15u
#define BALLOON_GUARD_MIN_BYTES  (768ull << 20)
#define BALLOON_SWAPIN_PAGES     8u       /* a snapshot (about a tick) that swapped this many pages in: the guest is waiting on its swap disk */
#define BALLOON_SWAPOUT_PAGES    256u     /* 1 MiB swapped out in a snapshot */
/* Page-cache thrash: pages a second that were evicted from the working set and read back.  A guest that streams a game's assets from a page cache the balloon
 * has squeezed shows it before MemAvailable or swap do (LoadTime: 4-8k pages/s with the balloon holding its reserve).  Soft: the balloon halves; hard: it all
 * goes back. */
#ifndef BALLOON_REFAULT_SOFT
#define BALLOON_REFAULT_SOFT     1024u
#endif
#ifndef BALLOON_REFAULT_HARD
#define BALLOON_REFAULT_HARD     2048u
#endif
#define BALLOON_STALLS           2u       /* direct-reclaim stalls in a snapshot */
#ifndef BALLOON_STALE_STATS_MS
#define BALLOON_STALE_STATS_MS   5000u    /* a snapshot older than this no longer says how the guest is */
#endif
#define BALLOON_REGROW_STEP      16384u   /* the ceiling grows by 64 MiB of pages ... */
#ifndef BALLOON_REGROW_TICKS
#define BALLOON_REGROW_TICKS     120u     /* ... per 30 s without pressure (additive increase; pressure halves it: no oscillation between nothing and the reserve) */
#endif
#ifndef BALLOON_STUCK_TICKS
#define BALLOON_STUCK_TICKS      8u       /* an inflation that has not moved for this many ticks (2 s) gives up: the driver's retries are guest reclaim */
#endif
#ifndef BALLOON_HOLD_SOFT
#define BALLOON_HOLD_SOFT        40u      /* ticks after soft pressure during which no raise is accepted (10 s) */
#endif
#ifndef BALLOON_HOLD_HARD
#define BALLOON_HOLD_HARD        120u     /* ... after hard pressure (30 s, doubling to 4 minutes when it keeps coming back) */
#endif
#ifndef BALLOON_TICK_MS
#define BALLOON_TICK_MS          250u     /* host tests build with a shorter tick (tests/core_balloon_host.py) */
#endif

struct dev_balloon {
    struct dev_vdev dev;
    struct lkl_balloon_owner owner;
    void *lock;
    lkl_thread_t worker;
    u32 wake, stopping;
    u32 config[2];             /* num_pages (device), actual (driver) */
    u64 ram_frames;
    struct dev_vreq *deflate_head, *deflate_tail, *stats;
    u64 reclaim_off;
    u64 stat_values[BALLOON_STATS_MAX];
    u32 stat_seen;
    u32 want_starved;          /* the target the GPU asked for while starved (capped): the worker raises toward it as the guest's headroom allows */
    u32 stats_fresh;           /* a snapshot arrived that the worker has not judged yet */
    u32 hold;                  /* ticks left in which a raise of the target is refused */
    u32 starved;               /* ticks left in which the guest's protections yield to the GPU's demand (BALLOON_STARVED_TICKS after the last LKL_BALLOON_F_STARVED raise) */
    u32 oom_valid;
    u64 oom_seen;
    u64 swapin_seen, swapout_seen, stall_seen;   /* the previous snapshot's counters */
    u32 swapin_valid, swapout_valid, stall_valid;
    u64 refault_seen, refault_ns, refault_rate;   /* the previous snapshot's counter, its time, and the rate (pages/s) it gave */
    u32 refault_valid;
    u32 ceiling;               /* the most a raise may reach now: halved by pressure, regrown 64 MiB per quiet 30 s up to the cap */
    u32 regrow, stuck, last_actual, stuck_gives_up;
    u64 stat_ns;               /* when the last snapshot arrived (0: no clock) */
    u64 regrow_ns;             /* when the ceiling last fell or grew: the next step is one regrow period later (by the clock: an idle balloon has no ticks) */
    u64 last_tick_ns;
    u32 backoff, quiet;        /* hard-pressure hold multiplier (1..8), ticks since the last pressure event */
    u32 pressure_events, hard_events, guard_stops;
    u32 inflate_refused;
    struct dev_balloon *next;
};
static struct dev_balloon *balloons;
static u32 balloon_ceiling_floor(const struct dev_balloon *b);

/* The most PFNs one driver request carries: 512 (a 2 MiB block) once it negotiated the runs feature, else the stock 256. */
static u32 balloon_batch(const struct dev_balloon *b)
{
    return (b->dev.driver_features >> BALLOON_F_RUNS) & 1u ? 512u : 256u;
}

static int balloon_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) ? -LKL_EINVAL : 0;
}

static int balloon_pfn(struct dev_balloon *b, u32 pfn, u64 *idx)
{
    /* PFN is u32 even when LKL RAM lives in high kernel VA: subtract
     * modulo 2^32 (16 TiB), then bound against the actual RAM extent. */
    u32 first = (u32)((u64)lkl_host_ram_base() >> 12);
    u32 off = pfn - first;
    if ((u64)off >= b->ram_frames)
        return 0;
    *idx = off;
    return 1;
}

/* Check the entire chain before touching ownership. The Linux driver sends
 * device-readable u32 PFNs and does not use indirect writable data here. */
static int balloon_pages(struct dev_balloon *b, struct dev_vreq *req, int inflate, u64 *blocked)
{
    u32 pfn[BALLOON_MAX_PFNS], n = 0, i, j;
    u64 index, blocked_index = ~0ull;
    if (req->total_len == 0 || req->total_len % sizeof(u32) ||
        req->total_len > sizeof(pfn) || req->buf_count > DEV_VIRTIO_REQ_MAX_BUFS)
        return -1;
    for (i = 0; i < req->buf_count; i++) {
        const struct dev_iovec *v = &req->buf[i];
        if (req->buf_write[i] || v->iov_len % sizeof(u32))
            return -1;
        dev_memcpy(&pfn[n], v->iov_base, v->iov_len);
        n += (u32)(v->iov_len / sizeof(u32));
    }
    for (i = 0; i < n; i++) {
        if (!balloon_pfn(b, pfn[i], &index))
            return -1;
        for (j = 0; j < i; j++)
            if (pfn[i] == pfn[j])
                return -1;
        int status = b->owner.check(b->owner.ctx, index, inflate);
        if (status == LKL_EBUSY && !inflate) {
            if (blocked_index == ~0ull)
                blocked_index = index;
        } else if (status != 0) {
            return -1;
        }
    }
    if (blocked_index != ~0ull) {
        if (blocked != NULL)
            *blocked = (blocked_index & ~3ull) << 12;
        return 1;
    }
    for (i = 0; i < n; i++) {
        (void)balloon_pfn(b, pfn[i], &index);
        if (b->owner.page(b->owner.ctx, index, inflate) != 0) {
            /* The owner failed after preflight. Undo only the pages this
             * request changed; never lend a partially inflated group. */
            while (i--) {
                (void)balloon_pfn(b, pfn[i], &index);
                (void)b->owner.page(b->owner.ctx, index, !inflate);
            }
            return -1;
        }
    }
    return 0;
}

static void balloon_signal(struct dev_balloon *b)
{
    __atomic_add_fetch(&b->wake, 1u, __ATOMIC_SEQ_CST);
    lkl_host_wake(&b->wake);
}

/* ---- the two threads of the balloon -------------------------------------------------------------------------------------------------------------------------
 * gpud's policy thread RAISES the target (host GPU-memory pressure, LKL_BALLOON_TARGET).  This worker LOWERS it, and the guest always wins: it asks the guest
 * for a fresh statistics snapshot every BALLOON_TICK_MS while the balloon is in use and reads them the way Linux's own reclaim signals would be read.
 *   hard pressure  an OOM kill, MemAvailable under half its floor, the guest swapping IN (BALLOON_SWAPIN_PAGES a sample: a page fault waiting on the swap
 *                  disk is the stutter), or direct reclaim stalls (BALLOON_STALLS a sample), or the page cache refaulting at BALLOON_REFAULT_HARD pages/s (a guest
 *                  thrashing the cache the balloon squeezed): the whole balloon but what is on loan goes back NOW, and no raise is
 *                  accepted for BALLOON_HOLD_HARD ticks, doubling (up to 8x) when it happens again soon.  This is what DEFLATE_ON_OOM would do, from the host's side:
 *                  the guest's OOM notifier cannot wait for the GPU to retire a loan, so the feature stays unoffered.
 *   soft pressure  MemAvailable under its floor, the guest swapping out, or refaults at BALLOON_REFAULT_SOFT pages/s: the balloon halves, hold BALLOON_HOLD_SOFT ticks.
 *   inflation guard  a balloon still inflating (target above what the guest holds) stops where it is when MemAvailable is under the guard: inflating into a tight
 *                  guest is itself reclaim (the driver's allocations run the guest's reclaim).
 * Nothing here takes more than the owner's floor allows: a lent group is not deflated. */

/* Complete the held snapshot: the driver posts a fresh one. */
static void balloon_stats_kick_locked(struct dev_balloon *b)
{
    struct dev_vreq *req = b->stats;

    if (req != NULL) {
        b->stats = NULL;
        dev_virtio_req_complete(req, 0);
    }
}

static void balloon_set_target_locked(struct dev_balloon *b, u32 want)
{
    if (b->config[0] == want)
        return;
    __atomic_store_n(&b->config[0], want, __ATOMIC_RELEASE);
    dev_virtio_config_changed(&b->dev);
    balloon_stats_kick_locked(b);
}

static int balloon_stat_get(const struct dev_balloon *b, u32 tag, u64 *value)
{
    if (!(b->stat_seen & (1u << tag)))
        return 0;
    *value = b->stat_values[tag];
    return 1;
}

/* The guest's guard: the headroom it keeps for itself, the larger of BALLOON_GUARD_MIN_BYTES and BALLOON_GUARD_PCT percent of MemTotal. */
static u64 balloon_guard_bytes(u64 total)
{
    const u64 pct = total / 100u * BALLOON_GUARD_PCT;

    return pct > BALLOON_GUARD_MIN_BYTES ? pct : BALLOON_GUARD_MIN_BYTES;
}

/* The largest target a raise may reach now: what the guest holds plus half of its MemAvailable above the guard (the driver's allocations reclaim page cache, which
 * is what a guest streaming a game's assets reads from).  Without a snapshot there is no limit (the driver is not up, or the host test has none). */
static u64 balloon_raise_limit_locked(const struct dev_balloon *b)
{
    u64 avail, total;
    const u32 actual = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);

    if (!balloon_stat_get(b, BALLOON_S_MEMTOT, &total) || !balloon_stat_get(b, BALLOON_S_AVAIL, &avail))
        return ~0ull;
    /* Snapshots arrive only while the balloon is in use: one taken under a guest hog is still the last word long after the hog ended, and an empty balloon would never
     * get a newer one (it stayed shut for minutes).  A stale snapshot allows one probing step (64 MiB); the inflation then ticks, snapshots flow, and the inflation guard
     * and the pressure inputs judge the guest as it is. */
    if (b->stat_ns != 0 && dev_ops->time != NULL && dev_ops->time() - b->stat_ns > BALLOON_STALE_STATS_MS * 1000000ull)
        return (u64)actual + BALLOON_REGROW_STEP;
    if (avail <= balloon_guard_bytes(total))
        return actual;
    return (u64)actual + (avail - balloon_guard_bytes(total)) / 2 / 4096u;
}

/* What the guest can give right now, in bytes above the starved floor: MemAvailable minus the floor.  0 when there is none; *known = 0 without a snapshot (no limit applies: the driver is not up, or the host
 * test posts none).  Free swap is NOT counted: the guest can only move anonymous memory out as fast as its swap disk takes it, and the balloon takes the pages as they are freed, which leaves the guest at its
 * min watermark with no free blocks above order 1 (the SotTR OOM report: order-3 GFP_KERNEL failed with 13 GiB of swap free and Steam was killed). */
static u64 balloon_starved_room_locked(const struct dev_balloon *b, int *known)
{
    u64 avail, total, floor;

    *known = 0;
    if (!balloon_stat_get(b, BALLOON_S_MEMTOT, &total) || !balloon_stat_get(b, BALLOON_S_AVAIL, &avail))
        return 0;
    *known = 1;
    floor = total / 100u * BALLOON_STARVED_FLOOR_PCT;
    if (floor < BALLOON_STARVED_FLOOR_MIN_BYTES)
        floor = BALLOON_STARVED_FLOOR_MIN_BYTES;
    return avail > floor ? avail - floor : 0;
}

/* The largest target a STARVED raise may reach now: what the guest holds plus what it can give.  A stale snapshot (none flow while the balloon is empty and idle) allows one probing step, as the plain
 * raise limit does; the paced raise in the worker takes over once the inflation ticks and snapshots flow. */
static u64 balloon_starved_limit_locked(const struct dev_balloon *b)
{
    const u32 actual = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    int known;
    const u64 room = balloon_starved_room_locked(b, &known);

    if (!known)
        return ~0ull;
    if (b->stat_ns != 0 && dev_ops->time != NULL && dev_ops->time() - b->stat_ns > BALLOON_STALE_STATS_MS * 1000000ull)
        return (u64)actual + BALLOON_REGROW_STEP;
    return (u64)actual + room / 4096u;
}

/* One counter's increase since the previous snapshot, in pages (the stat is bytes for swap, a count for stalls). */
static u64 balloon_delta(const struct dev_balloon *b, u32 tag, u64 *prev, u32 *valid, u64 unit)
{
    u64 now, d = 0;

    if (!balloon_stat_get(b, tag, &now))
        return 0;
    if (*valid && now > *prev)
        d = (now - *prev) / unit;
    *prev = now;
    *valid = 1;
    return d;
}

/* Page-cache refaults a second between the last two snapshots (their own clock; a snapshot closer than 50 ms to the last one keeps its rate). */
static u64 balloon_refault_rate_locked(struct dev_balloon *b)
{
    u64 now_v, t, dt, dp;

    if (!balloon_stat_get(b, BALLOON_S_REFAULT, &now_v))
        return 0;                                  /* a driver without the statistic */
    t = dev_ops->time != NULL ? dev_ops->time() : 0;
    if (!b->refault_valid) {
        b->refault_valid = 1;
        b->refault_seen = now_v;
        b->refault_ns = t;
        return b->refault_rate = 0;
    }
    dt = t != 0 ? t - b->refault_ns : (u64)BALLOON_TICK_MS * 1000000ull;   /* no clock: one tick per snapshot */
    if (dt < 50ull * 1000000ull)
        return b->refault_rate;
    dp = now_v > b->refault_seen ? now_v - b->refault_seen : 0;
    b->refault_seen = now_v;
    b->refault_ns = t;
    return b->refault_rate = dp * 1000000000ull / dt;
}

static void balloon_pressure_locked(struct dev_balloon *b)
{
    u64 avail, total, oom = 0, min_avail, floor = 0;
    u32 cur = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE), actual = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    int oom_up = 0, hard, soft;
    u64 swapped_in, swapped_out, stalls, refaults;

    if (!balloon_stat_get(b, BALLOON_S_MEMTOT, &total) || !balloon_stat_get(b, BALLOON_S_AVAIL, &avail))
        return;
    if (balloon_stat_get(b, BALLOON_S_OOM_KILL, &oom)) {
        oom_up = b->oom_valid && oom > b->oom_seen;
        b->oom_seen = oom;
        b->oom_valid = 1;
    }
    swapped_in = balloon_delta(b, BALLOON_S_SWAP_IN, &b->swapin_seen, &b->swapin_valid, 4096u);
    swapped_out = balloon_delta(b, BALLOON_S_SWAP_OUT, &b->swapout_seen, &b->swapout_valid, 4096u);
    stalls = balloon_delta(b, BALLOON_S_ALLOC_STALL, &b->stall_seen, &b->stall_valid, 1u);
    refaults = balloon_refault_rate_locked(b);
    min_avail = total / 100u * BALLOON_AVAIL_PCT;
    if (min_avail < BALLOON_AVAIL_MIN_BYTES)
        min_avail = BALLOON_AVAIL_MIN_BYTES;
    hard = oom_up || avail < min_avail / 2 || swapped_in >= BALLOON_SWAPIN_PAGES || stalls >= BALLOON_STALLS ||
           refaults >= BALLOON_REFAULT_HARD;
    soft = avail < min_avail || swapped_out >= BALLOON_SWAPOUT_PAGES || refaults >= BALLOON_REFAULT_SOFT;
    if (b->starved != 0) {            /* the GPU is short: only the guest losing a process takes the memory back */
        hard = oom_up;
        soft = 0;
    }
    if (b->owner.floor != NULL)
        floor = b->owner.floor(b->owner.ctx, balloon_batch(b));
    if (hard || soft) {
        /* Mid-inflate the guest holds less than the target: start from what it holds. */
        const u32 basis = cur < actual ? cur : actual;
        u64 want = hard ? 0 : basis / 2;
        u32 hold = hard ? BALLOON_HOLD_HARD : BALLOON_HOLD_SOFT;

        if (want < floor)
            want = floor;
        /* Multiplicative decrease of the ceiling: the next raise cannot take back what the guest just needed (hard: half of what it held; soft: three quarters). */
        {
            u32 held = hard ? basis / 2 : basis / 4 * 3;

            const u32 lowest = balloon_ceiling_floor(b);

            if (held < lowest)
                held = lowest;
            if (held < b->ceiling)
                b->ceiling = held;
            b->regrow = 0;
            b->regrow_ns = dev_ops->time != NULL ? dev_ops->time() : 0;
        }
        if (want < cur) {
            b->pressure_events++;
            if (hard)
                b->hard_events++;
            balloon_set_target_locked(b, (u32)want);
        }
        if (hard) {                      /* a new episode soon after the last one: hold longer, up to 8x.  Pressure that simply continues (a hold still running) is the same episode: no escalation */
            if (b->hold == 0) {
                if (b->quiet < 4u * BALLOON_HOLD_HARD)
                    b->backoff = b->backoff < 8u ? b->backoff * 2u : 8u;
                else
                    b->backoff = 1u;
            }
            hold *= b->backoff;
        }
        b->quiet = 0;
        if (hold > b->hold)
            b->hold = hold;
        return;
    }
    if (b->starved == 0 && cur > actual && avail < balloon_guard_bytes(total)) {          /* inflation guard */
        b->guard_stops++;
        balloon_set_target_locked(b, actual > floor ? actual : (u32)floor);
    } else if (b->starved != 0) {
        /* The GPU is starved: raise toward what it asked for as fast as the guest can give (MemAvailable + free swap above the starved floor), and where the guest has nothing more to give the
         * inflation pauses at what it holds: not abandoned, not deflated, just not eating the free memory the guest's own kernel needs. */
        int known;
        const u64 room = balloon_starved_room_locked(b, &known);

        if (known && cur > actual && room == 0) {
            b->guard_stops++;
            balloon_set_target_locked(b, actual > floor ? actual : (u32)floor);
        } else if (known && b->want_starved > cur) {
            u64 next = (u64)actual + room / 4096u;

            if (next > b->want_starved)
                next = b->want_starved;
            if (next > cur)
                balloon_set_target_locked(b, (u32)next);
        }
    }
}

/* Additive increase of the ceiling: one step per BALLOON_REGROW_TICKS ticks of quiet.  By the clock when there is one: the worker sleeps a minute while the balloon is empty
 * and idle, so a tick count would leave a ceiling that pressure drove to its floor shut for as long as nothing runs (a raise is refused, the balloon stays empty, nothing ticks). */
static void balloon_regrow_locked(struct dev_balloon *b)
{
    const u32 cap = (u32)(b->ram_frames * BALLOON_MAX_PCT / 100u);

    if (b->ceiling >= cap)
        return;
    if (dev_ops->time != NULL) {
        const u64 now = dev_ops->time(), period = (u64)BALLOON_REGROW_TICKS * BALLOON_TICK_MS * 1000000ull;

        if (b->regrow_ns == 0) {
            b->regrow_ns = now;
            return;
        }
        while (now - b->regrow_ns >= period && b->ceiling < cap) {
            b->ceiling = cap - b->ceiling > BALLOON_REGROW_STEP ? b->ceiling + BALLOON_REGROW_STEP : cap;
            b->regrow_ns += period;
        }
        return;
    }
    if (b->quiet >= BALLOON_REGROW_TICKS && ++b->regrow >= BALLOON_REGROW_TICKS) {
        b->regrow = 0;
        b->ceiling = cap - b->ceiling > BALLOON_REGROW_STEP ? b->ceiling + BALLOON_REGROW_STEP : cap;
    }
}

/* The ceiling never closes completely: a raise must always be able to reach this much (64 MiB, a quarter of a small cap). */
static u32 balloon_ceiling_floor(const struct dev_balloon *b)
{
    const u32 cap = (u32)(b->ram_frames * BALLOON_MAX_PCT / 100u);

    return BALLOON_REGROW_STEP < cap / 4u ? BALLOON_REGROW_STEP : cap / 4u;
}

static void balloon_tick_locked(struct dev_balloon *b)
{
    struct dev_vreq *req = b->stats;

    if (b->hold != 0)
        b->hold--;
    if (b->starved != 0 && --b->starved == 0)
        b->want_starved = 0;
    if (b->quiet < 0xffffu)
        b->quiet++;
    {
        const u32 cap = (u32)(b->ram_frames * BALLOON_MAX_PCT / 100u);
        const u32 cur = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE), actual = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);

        balloon_regrow_locked(b);
        /* An inflation that is not moving: the driver retries every 200 ms ("Out of puff"), each try is reclaim in a guest that has nothing to give.  Give up at
         * what it holds, and treat it as soft pressure (the ceiling does not grow back for a while). */
        if (cur > actual && actual <= b->last_actual && b->starved == 0) {
            if (++b->stuck >= BALLOON_STUCK_TICKS) {
                u64 floor = b->owner.floor != NULL ? b->owner.floor(b->owner.ctx, balloon_batch(b)) : 0;

                b->stuck = 0;
                b->stuck_gives_up++;
                if (actual < b->ceiling)
                    b->ceiling = actual > balloon_ceiling_floor(b) ? actual : balloon_ceiling_floor(b);
                b->regrow_ns = dev_ops->time != NULL ? dev_ops->time() : 0;
                b->quiet = 0;
                b->regrow = 0;
                if (b->hold < BALLOON_HOLD_SOFT)
                    b->hold = BALLOON_HOLD_SOFT;
                balloon_set_target_locked(b, actual > floor ? actual : (u32)floor);
            }
        } else {
            b->stuck = 0;
        }
        b->last_actual = actual;
    }
    if (req != NULL && (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) != 0 ||
                        __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE) != 0)) {
        b->stats = NULL;
        dev_virtio_req_complete(req, 0);   /* "refresh please": the next snapshot arrives through balloon_enqueue */
    }
}

static void balloon_worker(void *arg)
{
    struct dev_balloon *b = arg;
    int tick = 0;
    for (;;) {
        struct dev_vreq *req;
        u32 seq, wait_ms;
        int ret;
        u64 blocked = ~0ull;
        dev_ops->mutex_lock(b->lock);
        if (b->stopping) {
            dev_ops->mutex_unlock(b->lock);
            break;
        }
        if (b->stats_fresh) {
            b->stats_fresh = 0;
            balloon_pressure_locked(b);
        }
        if (tick) {
            tick = 0;
            balloon_tick_locked(b);
        }
        req = b->deflate_head;
        if (req != NULL) {
            ret = balloon_pages(b, req, 0, &blocked);
            b->reclaim_off = ret == 1 ? blocked : ~0ull;
            if (ret != 1) {
                b->deflate_head = req->next;
                if (b->deflate_head == NULL)
                    b->deflate_tail = NULL;
                req->next = NULL;
                if (!b->stopping)
                    dev_virtio_req_complete(req, 0);
                dev_ops->mutex_unlock(b->lock);
                continue;
            }
        }
        seq = __atomic_load_n(&b->wake, __ATOMIC_ACQUIRE);
        wait_ms = (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) != 0 ||
                   __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE) != 0 || b->hold != 0 || b->starved != 0) ? BALLOON_TICK_MS : 60000u;
        dev_ops->mutex_unlock(b->lock);
        ret = lkl_host_wait_ms_teardown(&b->wake, seq, wait_ms);
        /* A tick is BALLOON_TICK_MS of the clock, not "a wait that timed out": the guest's own traffic (a stats snapshot, its `actual`) wakes this thread more
         * often than that while an inflation is moving, and then no wait would ever time out. */
        if (dev_ops->time != NULL) {
            const u64 now = dev_ops->time();

            tick = now - b->last_tick_ns >= (u64)BALLOON_TICK_MS * 1000000ull;
            if (tick)
                b->last_tick_ns = now;
        } else {
            tick = ret == 2;
        }
    }
}

/* A stats buffer is device-readable. Linux posts its most recent counters,
 * waits for the device to use the buffer (used len 0), then refreshes and
 * reposts it. Entries may straddle descriptors, so read the byte stream. */
static int balloon_stats_read(struct dev_balloon *b, struct dev_vreq *req)
{
    u8 entry[BALLOON_STAT_BYTES];
    u32 i, pos = 0;

    if (req->buf_count > DEV_VIRTIO_REQ_MAX_BUFS ||
        req->total_len == 0 || req->total_len > BALLOON_STATS_MAX * BALLOON_STAT_BYTES ||
        req->total_len % BALLOON_STAT_BYTES)
        return -1;
    for (i = 0; i < req->buf_count; i++)
        if (req->buf_write[i])
            return -1;
    b->stat_seen = 0;
    for (i = 0; i < req->buf_count; i++) {
        const u8 *src = req->buf[i].iov_base;
        u32 j, len = (u32)req->buf[i].iov_len;
        for (j = 0; j < len; j++) {
            entry[pos++] = src[j];
            if (pos == BALLOON_STAT_BYTES) {
                u16 tag;
                u64 value;

                dev_memcpy(&tag, entry, sizeof(tag));
                dev_memcpy(&value, entry + sizeof(tag), sizeof(value));
                if (tag < BALLOON_STATS_MAX) {
                    b->stat_values[tag] = value;
                    b->stat_seen |= 1u << tag;
                }
                pos = 0;
            }
        }
    }
    return 0;
}

static int balloon_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    if (q == BALLOON_QUEUE_STATS) {
        dev_ops->mutex_lock(b->lock);
        if (b->stats != NULL) {
            dev_ops->mutex_unlock(b->lock);
            return -1;
        }
        if (balloon_stats_read(b, req) != 0) {
            dev_virtio_req_complete(req, 0);
            dev_ops->mutex_unlock(b->lock);
        } else {
            b->stats = req;     /* held until the worker's tick or a target change asks for a refresh */
            b->stats_fresh = 1;
            b->stat_ns = dev_ops->time != NULL ? dev_ops->time() : 0;
            dev_ops->mutex_unlock(b->lock);
            balloon_signal(b);  /* the worker judges the guest's memory (guest pressure) */
        }
        return 0;
    }
    if (q == BALLOON_QUEUE_INFLATE) {
        dev_ops->mutex_lock(b->lock);
        if (balloon_pages(b, req, 1, NULL) != 0) {
            if (b->inflate_refused++ == 0)
                lkl_printf("core: balloon inflate refused (invalid PFN or owner failure)\n");
        }
        dev_virtio_req_complete(req, 0);
        dev_ops->mutex_unlock(b->lock);
        return 0;
    }
    dev_ops->mutex_lock(b->lock);
    req->next = NULL;
    if (b->deflate_tail != NULL)
        b->deflate_tail->next = req;
    else
        b->deflate_head = req;
    b->deflate_tail = req;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
    return 0;
}

static void balloon_reset(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_lock(b->lock);
    /* The transport has invalidated these heads; never complete into old rings.
     * Inflated pages survive a driver reset until Linux explicitly deflates. */
    b->deflate_head = b->deflate_tail = b->stats = NULL;
    b->reclaim_off = ~0ull;
    b->stat_seen = 0;
    b->stats_fresh = 0;
    b->hold = 0;
    b->oom_valid = 0;
    b->swapin_valid = b->swapout_valid = b->stall_valid = b->refault_valid = 0;
    b->refault_rate = 0;
    b->backoff = 1;
    b->quiet = 0xffffu;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
}

static void balloon_shutdown(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_lock(b->lock);
    b->stopping = 1;
    b->deflate_head = b->deflate_tail = b->stats = NULL;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
    if (b->worker != 0) {
        dev_ops->thread_join(b->worker);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
        b->worker = 0;
    }
}

static void balloon_release(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_free(b->lock);
    dev_free(b);
}

static const struct dev_vdev_ops balloon_ops = {
    .check_features = balloon_check_features,
    .enqueue = balloon_enqueue,
    .shutdown = balloon_shutdown,
    .reset = balloon_reset,
};

int lkl_dev_balloon_add(const struct lkl_balloon_owner *owner, u64 ram_frames, int *id_out)
{
    struct dev_balloon *b;
    int e;
    if (!owner || !owner->check || !owner->page || !owner->get || !owner->put ||
        !owner->bound || !ram_frames || ram_frames > 0xffffffffu)
        return LKL_EINVAL;
    b = dev_alloc(sizeof(*b));
    if (!b)
        return LKL_ENOMEM;
    b->lock = dev_ops->mutex_alloc(0);
    if (!b->lock) {
        dev_free(b);
        return LKL_ENOMEM;
    }
    b->owner = *owner;
    b->ram_frames = ram_frames;
    b->reclaim_off = ~0ull;
    b->backoff = 1;
    b->quiet = 0xffffu;
    b->ceiling = (u32)(ram_frames * BALLOON_MAX_PCT / 100u);
    b->dev.device_id = DEV_VIRTIO_ID_BALLOON;
    /* Never advertise VIRTIO_BALLOON_F_DEFLATE_ON_OOM: an OOM-time guest
     * deflation cannot wait for an unrelated live GPU BO to retire, and the
     * guest picks WHICH pages it deflates (newest first).  Ordinary deflate
     * stays asynchronous and waits for gpud's PUT; the guest's own protection
     * is the pressure policy of balloon_worker. */
    b->dev.device_features = (1ull << BALLOON_F_STATS_VQ) | (1ull << BALLOON_F_RUNS) | (1ull << BALLOON_F_GTT);
    b->dev.config_data = b->config;
    b->dev.config_len = sizeof(b->config);
    b->dev.ops = &balloon_ops;
    b->dev.async = 1;
    b->dev.release = balloon_release;
    b->worker = dev_ops->thread_create(balloon_worker, b);
    if (!b->worker) {
        balloon_release(&b->dev);
        return LKL_ENOMEM;
    }
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    e = dev_virtio_setup(&b->dev, 3, 128);
    if (e) {
        balloon_shutdown(&b->dev);
        balloon_release(&b->dev);
        return e;
    }
    b->next = balloons;
    balloons = b;
    if (id_out)
        *id_out = (int)b->dev.mmio_id;
    return 0;
}

/* A PUT may be what a queued deflate was waiting for: retry it (the worker also does, on its next wake). */
static void balloon_retry_deflate_locked(struct dev_balloon *b)
{
    if (b->deflate_head != NULL) {
        struct dev_vreq *req = b->deflate_head;
        u64 blocked = ~0ull;
        int ret = balloon_pages(b, req, 0, &blocked);

        b->reclaim_off = ret == 1 ? blocked : ~0ull;
        if (ret != 1) {
            b->deflate_head = req->next;
            if (b->deflate_head == NULL)
                b->deflate_tail = NULL;
            req->next = NULL;
            dev_virtio_req_complete(req, 0);
        }
    }
    balloon_signal(b);
}

int lkl_dev_balloon_ctl(void *td, struct lkl_ctl_balloon_args *a)
{
    struct dev_balloon *b = balloons;
    int e = 0, have_runs = 0;
    u64 run_groups = 0, runs_longest = 0, runs_ready = 0;
    if (!b)
        return LKL_ENXIO;
    if (!b->owner.bound(b->owner.ctx, td))
        return LKL_EPERM;
    dev_ops->mutex_lock(b->lock);
    if (b->stopping) {
        e = LKL_ENXIO;
    } else switch (a->cmd) {
    case LKL_BALLOON_TARGET: {
        /* The host asks; the core keeps the guest alive.  The balloon never holds more than BALLOON_MAX_PCT of RAM; a shrink never goes below the owner's floor (the
         * guest would reach a lent page and block its balloon work item); while the guest is under pressure nothing raises it; and a raise takes at most half of
         * the guest's headroom above its guard (balloon_raise_limit_locked).  The guest always wins. */
        u64 want = a->target_pages, floor = 0, limit;
        const int starved = (a->flags & LKL_BALLOON_F_STARVED) != 0;
        const u64 cap = b->ram_frames * (starved || b->starved != 0 ? BALLOON_MAX_PCT_STARVED : BALLOON_MAX_PCT) / 100u;
        const u32 cur = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE);

        if (starved)
            b->starved = BALLOON_STARVED_TICKS;
        if (want > cap)
            want = cap;
        b->want_starved = starved ? (u32)want : 0;   /* the worker raises toward it as the guest can give; a plain TARGET (the GPU let go: gpud's release) ends it, or the worker would raise the balloon right back */
        if (want > cur && b->hold != 0 && !starved)
            want = cur;
        balloon_regrow_locked(b);
        if (starved && b->ceiling < cap)
            b->ceiling = (u32)cap;
        if (want > cur && want > b->ceiling)
            want = b->ceiling > cur ? b->ceiling : cur;
        limit = starved ? balloon_starved_limit_locked(b) : balloon_raise_limit_locked(b);
        if (want > cur && want > limit)
            want = limit > cur ? limit : cur;
        if (b->owner.floor != NULL)
            floor = b->owner.floor(b->owner.ctx, balloon_batch(b));
        if (want < floor)
            want = floor;
        balloon_set_target_locked(b, (u32)want);
        if (starved)
            balloon_stats_kick_locked(b);      /* the next judgement (the paced raise) wants a current snapshot, not the one taken before the guest started to give */
        balloon_signal(b);        /* the worker's wait depends on the target: an idle balloon sleeps a minute, a raised one ticks */
        break;
    }
    case LKL_BALLOON_GET:
        e = b->owner.get(b->owner.ctx, a->guest_off, &a->guest_off,
                         &a->epoch, &a->sdk_offset, &a->pa);
        break;
    case LKL_BALLOON_PUT:
        e = b->owner.put(b->owner.ctx, a->guest_off, a->epoch);
        if (!e)
            balloon_retry_deflate_locked(b);
        break;
    case LKL_BALLOON_GET_RUN: {
        u64 groups = a->target_pages;

        if (b->owner.get_run == NULL) {
            e = LKL_EINVAL;
            break;
        }
        e = b->owner.get_run(b->owner.ctx, groups, &a->guest_off, &a->epoch, &a->sdk_offset, &a->pa);
        run_groups = e == 0 ? groups : 0;
        break;
    }
    case LKL_BALLOON_PUT_RUN:
        if (b->owner.put_run == NULL) {
            e = LKL_EINVAL;
            break;
        }
        e = b->owner.put_run(b->owner.ctx, a->guest_off, a->target_pages, a->epoch);
        if (!e)
            balloon_retry_deflate_locked(b);
        break;
    case LKL_BALLOON_RUNS:
        if (b->owner.runs == NULL) {
            e = LKL_EINVAL;
            break;
        }
        b->owner.runs(b->owner.ctx, &runs_longest, &runs_ready);
        have_runs = 1;
        break;
    case LKL_BALLOON_QUERY:
        break;
    default:
        e = LKL_EINVAL;
        break;
    }
    a->target_pages = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE);
    a->actual_pages = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    a->reclaim_off = b->reclaim_off;
    if (have_runs) {                           /* RUNS answers in groups, in the two count fields */
        a->target_pages = runs_longest;
        a->actual_pages = runs_ready;
    } else if (run_groups != 0) {
        a->actual_pages = run_groups;
    }
    dev_ops->mutex_unlock(b->lock);
    return e;
}

u32 lkl_dev_balloon_inflate_refused(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->inflate_refused;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

/* Tick shrinks the guest-pressure policy has made (host tests, vitals). */
u32 lkl_dev_balloon_hard_events(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->hard_events;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

u32 lkl_dev_balloon_stuck_gives_up(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->stuck_gives_up;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

u32 lkl_dev_balloon_ceiling(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->ceiling;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

u32 lkl_dev_balloon_guard_stops(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->guard_stops;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

u32 lkl_dev_balloon_pressure_events(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->pressure_events;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

int lkl_dev_balloon_stat(u16 tag, u64 *value)
{
    struct dev_balloon *b = balloons;
    int e = LKL_ENXIO;

    if (!b || !value || tag >= BALLOON_STATS_MAX)
        return LKL_EINVAL;
    dev_ops->mutex_lock(b->lock);
    if (b->stat_seen & (1u << tag)) {
        *value = b->stat_values[tag];
        e = 0;
    }
    dev_ops->mutex_unlock(b->lock);
    return e;
}

static void tst_free(void);

void dev_balloon_fini(void)
{
    struct dev_balloon *b;
    while ((b = balloons) != NULL) {
        balloons = b->next;
        dev_virtio_cleanup(&b->dev);
    }
    tst_free();
}

#if LKL_CORE_TEST
/* ---- test owner (test blobs only) ---------------------------------------------------------------------------------------------------------------------------
 * The FreeBSD tier has no donated RAM, so no authenticated SDK owner.  This owner runs the same tracker (balloon_track.h) over plain guest RAM so the VM tier
 * can bind the stock Linux driver to the device and drive inflate / GET / PUT / deflate end to end.  It also stands in for the GPU's memory: every page the
 * guest inflates is filled with a known pattern, a lent group gets a second pattern, and every deflate, GET and PUT verifies the pattern.  A word that
 * changed means the guest wrote into a page it had given away (counted, logged, reported by lkl_dev_balloon_test_corrupt()). */
#include "balloon_track.h"
static struct { struct bt bt; struct bt_group *g; u32 corrupt, verified; } tst;
#define TST_PAGE(f) ((volatile u64 *)((u8 *)lkl_host_ram_base() + ((u64)(f) << 12)))

static u64 tst_word(u64 frame, u64 salt)
{
    return 0xba11006e00000000ull ^ (frame * 0x9e3779b97f4a7c15ull) ^ (salt * 0xc2b2ae3d27d4eb4full);
}

static void tst_fill(u64 frame, u64 salt)
{
    volatile u64 *p = TST_PAGE(frame);
    const u64 w = tst_word(frame, salt);
    u32 i;

    for (i = 0; i < 512; i++)
        p[i] = w + i;
}

static void tst_verify(u64 frame, u64 salt)
{
    volatile u64 *p = TST_PAGE(frame);
    const u64 w = tst_word(frame, salt);
    u32 i, bad = 0;

    for (i = 0; i < 512; i++)
        bad += p[i] != w + i;
    tst.verified++;
    if (bad != 0 && tst.corrupt++ < 8)
        lkl_printf("core: balloon test: frame %llu changed under the balloon (%u of 512 words, salt %llu)\n",
                   (unsigned long long)frame, bad, (unsigned long long)salt);
}

static int tst_check(void *ctx, u64 frame, int inflate)
{
    (void)ctx;
    return bt_page_check(&tst.bt, frame, inflate);
}

static int tst_page(void *ctx, u64 frame, int inflate)
{
    int e = tst_check(ctx, frame, inflate);

    if (e != 0)
        return e;
    if (!inflate)
        tst_verify(frame, 0);
    e = bt_page(&tst.bt, frame, inflate, 1);
    if (e == 0 && inflate)
        tst_fill(frame, 0);
    return e;
}

static int tst_get(void *ctx, u64 request, u64 *off, u64 *epoch, u64 *sdk, u64 *pa)
{
    u64 at = 0;
    u32 k;
    int e;

    (void)ctx;
    if (request != ~0ull && (request & 0x3fffull) != 0)
        return LKL_EINVAL;
    e = bt_pick(&tst.bt, request == ~0ull ? ~0ull : request >> 14, &at);
    if (e != 0)
        return LKL_EBUSY;
    *epoch = bt_lend(&tst.bt, at);
    for (k = 0; k < BT_GROUP_PAGES; k++) {
        tst_verify(at * BT_GROUP_PAGES + k, 0);
        tst_fill(at * BT_GROUP_PAGES + k, *epoch);   /* the GPU's data */
    }
    *off = at << 14;
    *sdk = 0x100000000ull + (at << 14);
    *pa = 0x200000000ull + (at << 14);
    return 0;
}

static int tst_put(void *ctx, u64 off, u64 epoch)
{
    u64 at = off >> 14;
    u32 k;

    (void)ctx;
    if ((off & 0x3fffull) != 0 || at >= tst.bt.groups || !tst.bt.g[at].lent || tst.bt.g[at].epoch != epoch)
        return LKL_EINVAL;
    if (tst.bt.g[at].pinned)
        return LKL_EBUSY;
    for (k = 0; k < BT_GROUP_PAGES; k++) {
        tst_verify(at * BT_GROUP_PAGES + k, epoch);
        tst_fill(at * BT_GROUP_PAGES + k, 0);
    }
    k = (u32)bt_put(&tst.bt, at, epoch);
    return k == 0 ? 0 : k == BT_E_BUSY ? LKL_EBUSY : LKL_EINVAL;
}

static int tst_bound(void *ctx, void *td)
{
    (void)ctx;
    (void)td;
    return 1;
}

/* `lkl_balloon_test=nofloor`: the owner reports no floor, so the host can shrink the balloon below a lent group and the guest's deflate has to wait for the PUT. */
static int tst_no_floor;

static u64 tst_floor(void *ctx, u32 batch)
{
    (void)ctx;
    return tst_no_floor ? 0 : bt_floor(&tst.bt, batch);
}

static int tst_get_run(void *ctx, u64 groups, u64 *off, u64 *epoch, u64 *sdk, u64 *pa)
{
    u64 first = 0;
    u32 k;

    (void)ctx;
    if (groups == 0 || groups > 0xffffffffu)
        return LKL_EINVAL;
    if (bt_find_run(&tst.bt, (u32)groups, NULL, NULL, &first) != 0)
        return LKL_EBUSY;
    *epoch = bt_lend_run(&tst.bt, first, (u32)groups);
    for (k = 0; k < groups * BT_GROUP_PAGES; k++) {
        tst_verify(first * BT_GROUP_PAGES + k, 0);
        tst_fill(first * BT_GROUP_PAGES + k, *epoch);
    }
    *off = first << 14;
    *sdk = 0x100000000ull + (first << 14);
    *pa = 0x200000000ull + (first << 14);
    return 0;
}

static int tst_put_run(void *ctx, u64 off, u64 groups, u64 epoch)
{
    const u64 first = off >> 14;
    u64 k;

    (void)ctx;
    if ((off & 0x3fffull) != 0 || groups == 0 || groups > 0xffffffffu || bt_run_check(&tst.bt, first, (u32)groups, epoch) != 0)
        return LKL_EINVAL;
    for (k = 0; k < groups; k++) {
        u32 j;

        if (tst.bt.g[first + k].pinned)
            return LKL_EBUSY;
        for (j = 0; j < BT_GROUP_PAGES; j++) {
            tst_verify((first + k) * BT_GROUP_PAGES + j, epoch);
            tst_fill((first + k) * BT_GROUP_PAGES + j, 0);
        }
    }
    return bt_put_run(&tst.bt, first, (u32)groups, epoch) == 0 ? 0 : LKL_EINVAL;
}

static void tst_runs(void *ctx, u64 *longest, u64 *ready)
{
    u32 l = 0, r = 0;

    (void)ctx;
    bt_runs(&tst.bt, &l, &r);
    *longest = l;
    *ready = r;
}

static const struct lkl_balloon_owner tst_owner = {
    .check = tst_check, .page = tst_page, .get = tst_get, .put = tst_put, .bound = tst_bound, .floor = tst_floor,
    .get_run = tst_get_run, .put_run = tst_put_run, .runs = tst_runs,
};

int lkl_dev_balloon_add_test(u64 ram_frames, int no_floor, int *id_out)
{
    const u64 groups = ram_frames / BT_GROUP_PAGES;
    u64 i;
    int e;

    if (groups == 0 || tst.g != NULL)
        return LKL_EINVAL;
    tst_no_floor = no_floor;
    tst.g = dev_alloc(groups * sizeof(*tst.g));
    if (tst.g == NULL)
        return LKL_ENOMEM;
    for (i = 0; i < groups; i++)
        bt_group_clear(&tst.g[i]);
    bt_start(&tst.bt, tst.g, groups);
    tst.corrupt = tst.verified = 0;
    e = lkl_dev_balloon_add(&tst_owner, ram_frames, id_out);
    if (e != 0) {
        dev_free(tst.g);
        tst.g = NULL;
    }
    return e;
}

u32 lkl_dev_balloon_test_corrupt(void)
{
    return tst.corrupt;
}

/* HALT: stop new GETs and report the loans still out (what ps5_ram_balloon_quiesce_begin / lent_count do on the console). */
u32 lkl_dev_balloon_test_quiesce(void)
{
    struct dev_balloon *b = balloons;
    u32 lent;

    if (b == NULL || tst.g == NULL)
        return 0;
    dev_ops->mutex_lock(b->lock);
    tst.bt.draining = 1;
    lent = tst.bt.lent;
    dev_ops->mutex_unlock(b->lock);
    return lent;
}

/* A stand-in for an export of a run's mapping (the PS5 core pins on DMEMPOOL EXPORT_BO): pin / unpin the groups [off, off + groups * 16 KiB). */
int lkl_dev_balloon_test_pin(u64 off, u32 groups, int pin)
{
    struct dev_balloon *b = balloons;
    int e = LKL_EINVAL;

    if (b == NULL || tst.g == NULL)
        return LKL_ENXIO;
    dev_ops->mutex_lock(b->lock);
    if (pin)
        e = bt_pin_range(&tst.bt, off >> 14, groups) == 0 ? 0 : LKL_EBUSY;
    else {
        bt_unpin_range(&tst.bt, off >> 14, groups);
        e = 0;
    }
    dev_ops->mutex_unlock(b->lock);
    return e;
}

u32 lkl_dev_balloon_test_verified(void)
{
    return tst.verified;
}

static void tst_free(void)
{
    if (tst.g != NULL) {
        dev_free(tst.g);
        tst.g = NULL;
    }
}
#else
static void tst_free(void) {}
#endif
