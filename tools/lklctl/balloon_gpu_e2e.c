/* `lklctl balloon gpu-e2e ...`: the GPU side of the guest balloon, end to end, against the REAL core balloon device and the REAL guest driver (scripts/core-balloon.py, boot 1).
 *
 * What runs here is the shipped logic, not a model of it: gpud's policy (ps5_balloon_policy.h), gpud's TARGET glue and its nap (ps5_balloon_gpud.h, the header gpud.c uses), RADV's
 * balloon take / map / retire (ps5_balloon_heap.h), RADV's placement order and its bounded wait for the guest (radv_ps5_placement.h, from the patched Mesa tree).  What is mocked is the console:
 * the direct pool (a byte counter that runs dry), the SDK map (a no-op that checks the offsets) and the donor registry (the core's test owner).  The ctl channel is the real `syscall(ctl_number,
 * LKL_CTL_BALLOON)` into the core, exactly what gpud's bound channel does.
 *
 *   game threads:  `threads` of them allocate `bos` buffers of `bo_mib` MiB between them; the mock pool holds `pool_mib` MiB, the rest goes pool -> (scatter: no) -> balloon -> (spill: no), as
 *                  radv_ps5_memory_alloc_bo does
 *   policy thread: gpud's loop: ps5_balloon_policy_poll, then ps5_balloon_gpud_nap (10 ms slices, polling at once on a recorded demand)
 *
 * Then memory goes back in two steps: every other balloon buffer is freed (the loans that stay are spread through the balloon) and the guest must get the rest of its pages back, then all of them.
 *
 * Verdict (one JSON row, action "gpu-e2e"): every buffer placed, the slowest balloon-backed placement under limit_ms, no TARGET above what was needed (over_need), the guest's balloon down to
 * the loans plus the reserve after each step, everything returned at the end.
 */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lkl_core_abi.h"

#if defined(__has_include) && __has_include("gpu_e2e/ps5_balloon_gpud.h") && __has_include("gpu_e2e/radv_ps5_placement.h")
#include "gpu_e2e/ps5_balloon_gpud.h"
#include "gpu_e2e/radv_ps5_placement.h"

_Static_assert(sizeof(struct lkl_ctl_balloon_args) == sizeof(struct ps5_balloon_ctl), "the mirrored ctl ABI");

typedef int (*e2e_ctl_fn)(struct lkl_ctl_balloon_args *);

struct e2e_bo {
    uint64_t bytes;
    bool pool;                          /* served by the mock direct pool */
    struct ps5_balloon_group *groups;
    uint32_t count;
    uint64_t served_ms;                 /* time the placement took */
    bool failed;
};

static struct {
    e2e_ctl_fn ctl;
    struct ps5_balloon_gpud gpud;
    atomic_ullong demand_bytes;         /* ps5wl_radv_balloon_take_starved's counter */
    atomic_ullong waiting_bytes;        /* ps5wl_radv_balloon_waiting_bytes */
    atomic_ullong over_need;            /* TARGETs above both the need and what the guest already held */
    pthread_mutex_t take_lock;          /* radv_ps5_balloon_take_lock */
    struct e2e_bo *list;
    uint64_t bos, bo_bytes, t0;
    atomic_ullong next_bo;
    atomic_ullong lent_bytes;           /* ps5wl_radv_balloon_lent_bytes */
    atomic_bool stop;
    atomic_ullong policy_targets, target_peak_pages, kept_peak_pages;
    atomic_ullong ctl_errors;
    uint64_t pool_free;
    pthread_mutex_t lock;
    atomic_ullong mapped_bytes, mapped_calls;
    uint64_t wait_ms;
} E;

static uint64_t e2e_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void e2e_row(const char *what, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void e2e_row(const char *what, const char *fmt, ...)
{
    char body[1536];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&E.lock);
    printf("{\"operation\":\"balloon\",\"action\":\"gpu-e2e-%s\",%s}\n", what, body);
    fflush(stdout);
    pthread_mutex_unlock(&E.lock);
}

/* gpud's bound channel: 0 or an errno. */
static int e2e_ctl(unsigned op, void *args)
{
    if (op != PS5_BALLOON_CTL_OP)
        return ENOSYS;
    return E.ctl(args);
}

/* ---- the policy thread (gpud's balloon_policy_main over the mock pool) ------------------------------------------------------------------------------------- */
static int pol_query(void *ctx, uint64_t *target, uint64_t *actual)
{
    struct ps5_balloon_ctl q = {.size = sizeof(q), .cmd = PS5_BALLOON_QUERY};
    int rc;

    (void)ctx;
    rc = e2e_ctl(PS5_BALLOON_CTL_OP, &q);
    *target = q.target_pages;
    *actual = q.actual_pages;
    return rc;
}

static int pol_set_target(void *ctx, uint64_t want, uint64_t *kept)
{
    const int rc = ps5_balloon_gpud_set_target(ctx, want, kept);

    if (rc)
        atomic_fetch_add(&E.ctl_errors, 1);
    return rc;
}

static uint64_t pol_lent(void *ctx) { (void)ctx; return atomic_load(&E.lent_bytes); }
static uint64_t pol_waiting(void *ctx) { (void)ctx; return atomic_load(&E.waiting_bytes); }
static uint64_t pol_demand(void *ctx) { (void)ctx; return atomic_exchange(&E.demand_bytes, 0); }
static uint64_t pol_now(void *ctx) { (void)ctx; return e2e_now_ms(); }

static void pol_note(void *ctx, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in)
{
    (void)ctx;
    if (what[0] == 'q')
        return;
    atomic_fetch_add(&E.policy_targets, 1);
    if (a > atomic_load(&E.target_peak_pages))
        atomic_store(&E.target_peak_pages, a);
    if (b > atomic_load(&E.kept_peak_pages))
        atomic_store(&E.kept_peak_pages, b);
    if (a > ps5_balloon_policy_pages(in->lent_bytes, in->waiting_bytes) && a > in->actual_pages)
        atomic_fetch_add(&E.over_need, 1);
    e2e_row("policy-target", "\"rc\":%d,\"asked_pages\":%llu,\"kept_pages\":%llu,\"actual_pages\":%llu,\"target_pages\":%llu,\"lent_mib\":%llu,\"waiting_kib\":%llu",
            rc, (unsigned long long)a, (unsigned long long)b, (unsigned long long)in->actual_pages, (unsigned long long)in->target_pages,
            (unsigned long long)(in->lent_bytes >> 20), (unsigned long long)(in->waiting_bytes >> 10));
}

static bool nap_stopped(void *ctx) { (void)ctx; return atomic_load(&E.stop); }
static uint64_t nap_pending(void *ctx) { (void)ctx; return atomic_load(&E.demand_bytes); }

static void nap_sleep(void *ctx, unsigned ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};

    (void)ctx;
    nanosleep(&ts, NULL);
}

static void *policy_main(void *unused)
{
    static const struct ps5_balloon_nap nap = {.stopped = nap_stopped, .pending = nap_pending, .sleep_ms = nap_sleep};
    struct ps5_balloon_io io = {
        .ctx = &E.gpud, .query = pol_query, .set_target = pol_set_target, .lent_bytes = pol_lent, .waiting_bytes = pol_waiting, .demand_bytes = pol_demand,
        .now_ms = pol_now, .note = pol_note,
    };
    struct ps5_balloon_policy policy;
    int last_rc = 1;

    (void)unused;
    memset(&policy, 0, sizeof(policy));
    while (!atomic_load(&E.stop)) {
        ps5_balloon_policy_poll(&policy, &io, &last_rc);
        ps5_balloon_gpud_nap(&nap, last_rc);
    }
    return NULL;
}

/* ---- RADV's balloon placement over the real core (radv_ps5_balloon_alloc without the VA bookkeeping the SDK needs) ---------------------------------------------- */
static int ops_take(void *opaque, struct ps5_balloon_group *group)
{
    struct ps5_balloon_ctl a = {.size = sizeof(a), .cmd = PS5_BALLOON_GET, .guest_off = UINT64_MAX};
    int rc;

    (void)opaque;
    rc = e2e_ctl(PS5_BALLOON_CTL_OP, &a);
    if (rc == 0)
        *group = (struct ps5_balloon_group){.guest_off = a.guest_off, .epoch = a.epoch, .sdk_offset = a.sdk_offset, .pa = a.pa};
    return rc ? -rc : 0;
}

static int ops_map(void *opaque, void *va, uint64_t bytes, uint64_t sdk_offset)
{
    (void)opaque; (void)va;
    if (bytes % PS5_BALLOON_GROUP_BYTES || sdk_offset % PS5_BALLOON_GROUP_BYTES)
        return -EINVAL;
    atomic_fetch_add(&E.mapped_bytes, bytes);
    atomic_fetch_add(&E.mapped_calls, 1);
    return 0;
}

static int ops_unmap(void *opaque, void *va, uint64_t bytes)
{
    (void)opaque; (void)va;
    atomic_fetch_sub(&E.mapped_bytes, bytes);
    return 0;
}

static int ops_put(void *opaque, uint64_t guest_off, uint64_t epoch)
{
    struct ps5_balloon_ctl a = {.size = sizeof(a), .cmd = PS5_BALLOON_PUT, .guest_off = guest_off, .epoch = epoch};

    (void)opaque;
    return e2e_ctl(PS5_BALLOON_CTL_OP, &a);
}

static int ops_take_run(void *opaque, struct ps5_balloon_group *group, uint32_t groups)
{
    struct ps5_balloon_ctl a = {.size = sizeof(a), .cmd = PS5_BALLOON_GET_RUN, .target_pages = groups, .guest_off = UINT64_MAX};
    int rc;

    (void)opaque;
    rc = e2e_ctl(PS5_BALLOON_CTL_OP, &a);
    if (rc == 0) {
        group->guest_off = a.guest_off;
        group->epoch = a.epoch;
        group->sdk_offset = a.sdk_offset;
        group->pa = a.pa;
    }
    return rc ? -rc : 0;
}

static int ops_put_run(void *opaque, uint64_t guest_off, uint32_t groups, uint64_t epoch)
{
    struct ps5_balloon_ctl a = {.size = sizeof(a), .cmd = PS5_BALLOON_PUT_RUN, .target_pages = groups, .guest_off = guest_off, .epoch = epoch};

    (void)opaque;
    return e2e_ctl(PS5_BALLOON_CTL_OP, &a);
}

static const struct ps5_balloon_ops BALLOON_OPS = {.take = ops_take, .map = ops_map, .unmap = ops_unmap, .put = ops_put, .take_run = ops_take_run, .put_run = ops_put_run};

static bool wait_query(void *ctx, uint64_t *held, uint64_t *target)
{
    struct ps5_balloon_ctl q = {.size = sizeof(q), .cmd = PS5_BALLOON_QUERY};

    (void)ctx;
    if (e2e_ctl(PS5_BALLOON_CTL_OP, &q) != 0)
        return false;
    *held = q.actual_pages * UINT64_C(4096);
    *target = q.target_pages * UINT64_C(4096);
    return true;
}

static bool wait_runs(void *ctx, uint64_t *stretch) { (void)ctx; (void)stretch; return false; }
static uint64_t wait_lent(void *ctx) { (void)ctx; return atomic_load(&E.lent_bytes); }
static uint64_t wait_now(void *ctx) { (void)ctx; return e2e_now_ms(); }
static void wait_sleep(void *ctx, unsigned us) { struct timespec ts = {us / 1000000, (long)(us % 1000000) * 1000L}; (void)ctx; nanosleep(&ts, NULL); }
static void wait_demand(void *ctx, uint64_t bytes) { (void)ctx; atomic_fetch_add(&E.waiting_bytes, bytes); atomic_fetch_add(&E.demand_bytes, bytes); }
static void wait_settle(void *ctx, uint64_t bytes) { (void)ctx; atomic_fetch_sub(&E.waiting_bytes, bytes); }
static void wait_lock(void *ctx) { (void)ctx; pthread_mutex_lock(&E.take_lock); }
static void wait_unlock(void *ctx) { (void)ctx; pthread_mutex_unlock(&E.take_lock); }

static void wait_note(void *ctx, bool gave_up, uint64_t waited_ms, uint64_t have, uint64_t target, uint64_t lent)
{
    (void)ctx;
    e2e_row("wait", "\"gave_up\":%d,\"waited_ms\":%llu,\"can_lend_mib\":%llu,\"target_mib\":%llu,\"lent_mib\":%llu", (int)gave_up, (unsigned long long)waited_ms,
            (unsigned long long)(have >> 20), (unsigned long long)(target >> 20), (unsigned long long)(lent >> 20));
}

struct fallback {
    struct e2e_bo *bo;
};

static bool fb_scatter(void *ctx) { (void)ctx; return false; }
static bool fb_spill(void *ctx) { (void)ctx; return false; }

static void wait_no_demand(void *ctx, uint64_t bytes) { (void)ctx; (void)bytes; }
static void wait_no_note(void *ctx, bool gave_up, uint64_t waited_ms, uint64_t have, uint64_t target, uint64_t lent) { (void)ctx; (void)gave_up; (void)waited_ms; (void)have; (void)target; (void)lent; }

/* radv_ps5_balloon_alloc: `wait` false takes only what is ready and records nothing. */
static bool fb_balloon(void *ctx, bool wait)
{
    struct e2e_bo *bo = ((struct fallback *)ctx)->bo;
    static const struct radv_ps5_balloon_wait_ops ready_ops = {
        .query = wait_query, .runs = wait_runs, .lent = wait_lent, .now_ms = wait_now, .sleep_us = wait_sleep, .demand = wait_no_demand, .settle = wait_no_demand,
        .note = wait_no_note, .lock = wait_lock, .unlock = wait_unlock};
    static const struct radv_ps5_balloon_wait_ops wait_ops = {
        .query = wait_query, .runs = wait_runs, .lent = wait_lent, .now_ms = wait_now, .sleep_us = wait_sleep, .demand = wait_demand, .settle = wait_settle,
        .note = wait_note, .lock = wait_lock, .unlock = wait_unlock};
    const uint64_t groups_needed = ps5_balloon_group_count(bo->bytes);
    uint32_t taken = 0, need = 0;
    int rc;

    if (!radv_ps5_balloon_wait_claim(wait ? &wait_ops : &ready_ops, groups_needed * PS5_BALLOON_GROUP_BYTES, false, wait ? E.wait_ms : 0))
        return false;
    bo->count = (uint32_t)groups_needed;
    bo->groups = calloc(bo->count, sizeof(*bo->groups));
    if (!bo->groups) {
        wait_unlock(NULL);
        return false;
    }
    {
        uint32_t entries = 0;
        rc = ps5_balloon_take_blocks(&BALLOON_OPS, bo->groups, bo->count, (void *)(uintptr_t)0x100000000ull, &entries, &taken);
        need = bo->count;
        bo->count = entries;
    }
    atomic_fetch_add(&E.lent_bytes, (uint64_t)taken * PS5_BALLOON_GROUP_BYTES);
    wait_unlock(NULL);
    if (rc && taken < need)
        atomic_fetch_add(&E.demand_bytes, (uint64_t)(need - taken) * PS5_BALLOON_GROUP_BYTES);
    if (!rc)
        rc = ps5_balloon_map_many(&BALLOON_OPS, bo->groups, bo->count);
    if (rc) {
        const int back = ps5_balloon_retire_many(&BALLOON_OPS, bo->groups, bo->count, true);
        (void)back;
        atomic_fetch_sub(&E.lent_bytes, (uint64_t)taken * PS5_BALLOON_GROUP_BYTES);
        free(bo->groups);
        bo->groups = NULL;
        return false;
    }
    return true;
}

static bool bo_alloc(struct e2e_bo *bo, uint64_t bytes)
{
    struct fallback fb = {.bo = bo};
    const struct radv_ps5_fallback_ops fops = {.ctx = &fb, .scatter = fb_scatter, .balloon = fb_balloon, .spill = fb_spill};
    const uint64_t t0 = e2e_now_ms();
    bool pool = false;

    memset(bo, 0, sizeof(*bo));
    bo->bytes = bytes;
    pthread_mutex_lock(&E.lock);
    if (E.pool_free >= bytes) {
        E.pool_free -= bytes;
        pool = true;
    }
    pthread_mutex_unlock(&E.lock);
    if (pool) {
        bo->pool = true;
        return true;
    }
    if (radv_ps5_place_fallbacks(&fops, false, true) != RADV_PS5_PLACED_BALLOON)
        return false;
    bo->served_ms = e2e_now_ms() - t0;
    return true;
}

static void bo_free(struct e2e_bo *bo)
{
    if (bo->pool) {
        pthread_mutex_lock(&E.lock);
        E.pool_free += bo->bytes;
        pthread_mutex_unlock(&E.lock);
    } else if (bo->groups) {
        const int rc = ps5_balloon_retire_many(&BALLOON_OPS, bo->groups, bo->count, true);

        if (rc)
            e2e_row("retire-failed", "\"rc\":%d", rc);
        else
            atomic_fetch_sub(&E.lent_bytes, ps5_balloon_group_count(bo->bytes) * (uint64_t)PS5_BALLOON_GROUP_BYTES);
        free(bo->groups);
        bo->groups = NULL;
    }
    bo->pool = false;
}

/* One game thread: the next buffer of the list until there are no more. */
static void *game_main(void *unused)
{
    uint64_t i;

    (void)unused;
    while ((i = atomic_fetch_add(&E.next_bo, 1)) < E.bos) {
        struct e2e_bo *bo = &E.list[i];

        if (!bo_alloc(bo, E.bo_bytes)) {
            bo->failed = true;
            e2e_row("bo", "\"index\":%llu,\"placed\":false,\"elapsed_ms\":%llu", (unsigned long long)i, (unsigned long long)(e2e_now_ms() - E.t0));
            continue;
        }
        e2e_row("bo", "\"index\":%llu,\"placed\":true,\"pool\":%d,\"served_ms\":%llu", (unsigned long long)i, (int)bo->pool, (unsigned long long)bo->served_ms);
    }
    return NULL;
}

/* The guest gets its pages back: wait until the balloon holds no more than the loans and the reserve (2 MiB of slack).  Returns the time, or 0 when `limit_ms` passed. */
static uint64_t wait_returned(uint64_t limit_ms, uint64_t *held_pages)
{
    const uint64_t t0 = e2e_now_ms();

    for (;;) {
        struct ps5_balloon_ctl q = {.size = sizeof(q), .cmd = PS5_BALLOON_QUERY};
        struct timespec ts = {0, 100 * 1000000L};

        (void)e2e_ctl(PS5_BALLOON_CTL_OP, &q);
        *held_pages = q.actual_pages;
        if (q.actual_pages <= ps5_balloon_policy_pages(atomic_load(&E.lent_bytes), 0) + 512)
            return e2e_now_ms() - t0 + 1;
        if (e2e_now_ms() - t0 >= limit_ms)
            return 0;
        nanosleep(&ts, NULL);
    }
}

/* ---- `trace=1`: a game's GPU allocations shaped on the pf276 SotTR console run: a load that ramps to the peak with mostly small buffers and a few large ones, frames' worth of churn, a level change
 * (two thirds freed, then loaded again) and exit.  Single-threaded and seeded, so every run makes the same requests. ------------------------------------------------------------------------ */
#define TRACE_SLOTS 512u
#define TRACE_CHURN 1500u

static struct {
    struct e2e_bo bo[TRACE_SLOTS];
    uint32_t latency_ms[8192];
    uint64_t live, served, failed;
    uint32_t seed;
} T;

static uint32_t trace_random(uint32_t n)
{
    T.seed = T.seed * 1103515245u + 12345u;
    return (T.seed >> 16) % n;
}

/* One allocation into a free slot, never past `peak`: false when the live set is full. */
static bool trace_alloc(uint64_t peak)
{
    static const uint16_t mib[] = {4, 4, 4, 4, 8, 8, 8, 16, 16, 32, 32, 64, 128};
    const uint64_t bytes = (uint64_t)mib[trace_random(sizeof(mib) / sizeof(mib[0]))] << 20;
    struct e2e_bo *bo = NULL;

    if (T.live + bytes > peak)
        return false;
    for (unsigned i = 0; i < TRACE_SLOTS && !bo; i++)
        if (!T.bo[i].bytes)
            bo = &T.bo[i];
    if (!bo)
        return false;
    if (!bo_alloc(bo, bytes)) {
        T.failed++;
        e2e_row("bo", "\"placed\":false,\"mib\":%llu,\"live_mib\":%llu", (unsigned long long)(bytes >> 20), (unsigned long long)(T.live >> 20));
        bo->bytes = 0;
        return false;
    }
    if (!bo->pool && T.served < sizeof(T.latency_ms) / sizeof(T.latency_ms[0]))
        T.latency_ms[T.served++] = (uint32_t)bo->served_ms;
    T.live += bytes;
    return true;
}

static void trace_free(struct e2e_bo *bo)
{
    if (!bo->bytes)
        return;
    bo_free(bo);
    T.live -= bo->bytes;
    bo->bytes = 0;
}

static void trace_free_to(uint64_t bytes)
{
    while (T.live > bytes)
        trace_free(&T.bo[trace_random(TRACE_SLOTS)]);
}

static void trace_load(uint64_t peak)
{
    for (unsigned misses = 0; misses < 64;)
        misses = trace_alloc(peak) ? 0 : misses + 1;
}

static uint64_t swapped_out_pages(void)
{
    char line[128];
    uint64_t pages = 0;
    FILE *f = fopen("/proc/vmstat", "r");

    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, "pswpout ", 8))
            pages = strtoull(line + 8, NULL, 10);
    if (f)
        fclose(f);
    return pages;
}

static int latency_order(const void *a, const void *b)
{
    return (int)*(const uint32_t *)a - (int)*(const uint32_t *)b;
}

static void trace_run(uint64_t peak)
{
    const uint64_t swap0 = swapped_out_pages();
    uint64_t level_ms, level_held = 0, return_ms, after_held = 0, swapped;

    T.seed = 276;
    trace_load(peak);
    for (unsigned i = 0; i < TRACE_CHURN; i++) {
        const struct timespec frame = {0, 4 * 1000000L};

        trace_free(&T.bo[trace_random(TRACE_SLOTS)]);
        (void)trace_alloc(peak);
        (void)trace_alloc(peak);
        nanosleep(&frame, NULL);
    }
    trace_free_to(peak / 3);
    level_ms = wait_returned(60000, &level_held);
    trace_load(peak);
    trace_free_to(0);
    return_ms = wait_returned(60000, &after_held);
    swapped = swapped_out_pages() - swap0;
    atomic_store(&E.stop, true);
    qsort(T.latency_ms, T.served, sizeof(T.latency_ms[0]), latency_order);
    e2e_row("summary",
            "\"peak_mib\":%llu,\"from_balloon\":%llu,\"failed\":%llu,\"p50_ms\":%u,\"p99_ms\":%u,\"max_ms\":%u,\"swapped_out_mib\":%llu,\"level_return_ms\":%llu,\"level_held_mib\":%llu,"
            "\"returned\":%d,\"return_ms\":%llu,\"held_after_mib\":%llu,\"over_need\":%llu,\"ctl_errors\":%llu",
            (unsigned long long)(peak >> 20), (unsigned long long)T.served, (unsigned long long)T.failed, T.served ? T.latency_ms[T.served / 2] : 0,
            T.served ? T.latency_ms[T.served * 99 / 100] : 0, T.served ? T.latency_ms[T.served - 1] : 0, (unsigned long long)(swapped * 4096u >> 20),
            (unsigned long long)level_ms, (unsigned long long)(level_held * 4096u >> 20), (int)(atomic_load(&E.lent_bytes) == 0 && atomic_load(&E.mapped_bytes) == 0),
            (unsigned long long)return_ms, (unsigned long long)(after_held * 4096u >> 20), (unsigned long long)atomic_load(&E.over_need),
            (unsigned long long)atomic_load(&E.ctl_errors));
}

static uint64_t arg_u64(int argc, char **argv, const char *key, uint64_t fallback)
{
    const size_t n = strlen(key);

    for (int i = 0; i < argc; i++)
        if (!strncmp(argv[i], key, n) && argv[i][n] == '=')
            return strtoull(argv[i] + n + 1, NULL, 0);
    return fallback;
}

int balloon_gpu_e2e(int argc, char **argv, e2e_ctl_fn ctl)
{
    const uint64_t pool_mib = arg_u64(argc, argv, "pool_mib", 64), bo_mib = arg_u64(argc, argv, "bo_mib", 32), bos = arg_u64(argc, argv, "bos", 6);
    const uint64_t limit_ms = arg_u64(argc, argv, "limit_ms", 20000), hold_ms = arg_u64(argc, argv, "hold_ms", 2000);
    const uint64_t threads = arg_u64(argc, argv, "threads", 2);
    struct e2e_bo *list;
    pthread_t policy, game[8];
    uint64_t placed = 0, from_pool = 0, from_balloon = 0, failed = 0, max_ms = 0;
    uint64_t partial_ms, partial_held = 0, partial_lent_mib, return_ms, after_held = 0;
    bool returned = false;

    memset(&E, 0, sizeof(E));
    pthread_mutex_init(&E.lock, NULL);
    pthread_mutex_init(&E.take_lock, NULL);
    E.ctl = ctl;
    E.gpud.ctl = e2e_ctl;
    E.pool_free = pool_mib << 20;
    E.wait_ms = limit_ms < RADV_PS5_BALLOON_WAIT_MAX_MS ? limit_ms : RADV_PS5_BALLOON_WAIT_MAX_MS;   /* what the winsys waits at most */
    list = calloc(bos, sizeof(*list));
    if (!list || threads == 0 || threads > sizeof(game) / sizeof(game[0]))
        return 1;
    E.list = list;
    E.bos = bos;
    E.bo_bytes = bo_mib << 20;
    pthread_create(&policy, NULL, policy_main, NULL);
    if (arg_u64(argc, argv, "trace", 0)) {
        trace_run(arg_u64(argc, argv, "peak_mib", 1024) << 20);
        pthread_join(policy, NULL);
        free(list);
        return 0;
    }
    E.t0 = e2e_now_ms();
    for (uint64_t i = 0; i < threads; i++)
        pthread_create(&game[i], NULL, game_main, NULL);
    for (uint64_t i = 0; i < threads; i++)
        pthread_join(game[i], NULL);
    for (uint64_t i = 0; i < bos; i++) {
        if (list[i].failed) {
            failed++;
            continue;
        }
        placed++;
        if (list[i].pool)
            from_pool++;
        else {
            from_balloon++;
            if (list[i].served_ms > max_ms)
                max_ms = list[i].served_ms;
        }
    }
    /* the buffers stay live a while, as a game's do */
    {
        const struct timespec ts = {hold_ms / 1000, (long)(hold_ms % 1000) * 1000000L};

        nanosleep(&ts, NULL);
    }
    /* every other balloon buffer goes: the loans left are spread through the balloon, and the guest still gets everything else back */
    for (uint64_t i = 0, odd = 0; i < bos; i++)
        if (list[i].groups && (odd++ & 1))
            bo_free(&list[i]);
    partial_lent_mib = atomic_load(&E.lent_bytes) >> 20;
    partial_ms = wait_returned(60000, &partial_held);
    for (uint64_t i = 0; i < bos; i++)
        if (list[i].pool || list[i].groups)
            bo_free(&list[i]);
    returned = atomic_load(&E.lent_bytes) == 0 && atomic_load(&E.mapped_bytes) == 0;
    return_ms = wait_returned(60000, &after_held);
    atomic_store(&E.stop, true);
    pthread_join(policy, NULL);
    e2e_row("summary",
            "\"bos\":%llu,\"placed\":%llu,\"failed\":%llu,\"from_pool\":%llu,\"from_balloon\":%llu,\"max_balloon_serve_ms\":%llu,\"limit_ms\":%llu,\"returned\":%d,"
            "\"policy_targets\":%llu,\"target_peak_mib\":%llu,\"kept_peak_mib\":%llu,\"ctl_errors\":%llu,\"map_calls\":%llu,\"total_ms\":%llu,"
            "\"over_need\":%llu,\"partial_lent_mib\":%llu,\"partial_held_mib\":%llu,\"partial_return_ms\":%llu,\"held_after_mib\":%llu,\"return_ms\":%llu",
            (unsigned long long)bos, (unsigned long long)placed, (unsigned long long)failed, (unsigned long long)from_pool, (unsigned long long)from_balloon,
            (unsigned long long)max_ms, (unsigned long long)limit_ms, (int)returned, (unsigned long long)atomic_load(&E.policy_targets),(unsigned long long)(atomic_load(&E.target_peak_pages) * 4096u >> 20),
            (unsigned long long)(atomic_load(&E.kept_peak_pages) * 4096u >> 20), (unsigned long long)atomic_load(&E.ctl_errors),
            (unsigned long long)atomic_load(&E.mapped_calls), (unsigned long long)(e2e_now_ms() - E.t0), (unsigned long long)atomic_load(&E.over_need),
            (unsigned long long)partial_lent_mib, (unsigned long long)(partial_held * 4096u >> 20), (unsigned long long)partial_ms,
            (unsigned long long)(after_held * 4096u >> 20), (unsigned long long)return_ms);
    free(list);
    return 0;
}

#else  /* the headers are staged next to this file by scripts/core-balloon.py (scripts/balloon-gpu-e2e-headers.py); a plain build has no use for the command */

int balloon_gpu_e2e(int argc, char **argv, int (*ctl)(struct lkl_ctl_balloon_args *))
{
    (void)argc; (void)argv; (void)ctl;
    fprintf(stderr, "lklctl: balloon gpu-e2e needs the gpu_e2e headers staged (scripts/balloon-gpu-e2e-headers.py)\n");
    return 1;
}

#endif
