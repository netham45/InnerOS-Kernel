#ifndef PS5_IFACE_FUNCTION_TIME_H
#define PS5_IFACE_FUNCTION_TIME_H
#include "../runtime/callback_wait.h"

struct thread;
struct timespec;
struct ps5_time_sample { int64_t tv_sec, tv_nsec; };
_Static_assert(sizeof(struct ps5_time_sample) == 16, "target timespec ABI");
struct ps5_time_ops {
    int (*clock)(struct thread *, int, struct timespec *);
    void (*uptime)(struct timespec *);
    void (*wall)(struct timespec *);
};

static uint64_t ps5_time_clock_case(const struct ps5_time_ops *ops, void *td)
{
    struct iface_checks checks = {0, 0};
    struct ps5_time_sample before = {0}, sample = {0}, after = {0};
    int error;
    ops->uptime((struct timespec *)(void *)&before);
    error = ops->clock((struct thread *)td, 4, (struct timespec *)(void *)&sample);
    ops->uptime((struct timespec *)(void *)&after);
    if (iface_check(&checks, error == 0, "read native monotonic clock"))
        IFACE_SHARED_TIME_OBSERVATIONS(&checks, before, sample, after);
    {
        /* seconds by which CLOCK_MONOTONIC (clock 4) differs from the raw uptime bracket, reported if a check failed */
        const int64_t offset = (int64_t)sample.tv_sec - (int64_t)before.tv_sec;
        error = ops->clock((struct thread *)td, 0x7fffffff,
                            (struct timespec *)(void *)&sample);
        iface_check(&checks, error == 22, "clock rejects invalid clock identifier");
        if (checks.failed)
            iface_observe(td, (uint64_t)offset);
    }
    /* Do not subtract the PS5 resume offset: this native contract mismatch
     * must remain an honest FAIL on a target with nonzero offset. */
    return result_from_checks(checks);
}

static uint64_t ps5_time_wall_case(const struct ps5_time_ops *ops, void *td)
{
    struct iface_checks checks = {0, 0};
    struct ps5_time_sample before = {0}, sample = {0}, after = {0};
    int first, last;
    first = ops->clock((struct thread *)td, 0, (struct timespec *)(void *)&before);
    ops->wall((struct timespec *)(void *)&sample);
    last = ops->clock((struct thread *)td, 0, (struct timespec *)(void *)&after);
    if (iface_check(&checks, first == 0 && last == 0,
                    "independent realtime bracket failed"))
        IFACE_SHARED_TIME_OBSERVATIONS(&checks, before, sample, after);
    return result_from_checks(checks);
}

struct bintime;
struct ps5_time_binary { int64_t sec; uint64_t frac; };
static uint64_t ps5_time_uptime_case(const struct ps5_time_ops *ops,
                                    void (*binary)(struct bintime *))
{
    struct iface_checks checks = {0, 0};
    struct ps5_time_binary first = {0}, last = {0};
    struct ps5_time_sample before, sample = {0}, after;
    binary((struct bintime *)(void *)&first);
    ops->uptime((struct timespec *)(void *)&sample);
    binary((struct bintime *)(void *)&last);
    before.tv_sec = first.sec;
    before.tv_nsec = (int64_t)(((__uint128_t)first.frac * 1000000000u) >> 64);
    after.tv_sec = last.sec;
    after.tv_nsec = (int64_t)(((__uint128_t)last.frac * 1000000000u) >> 64);
    IFACE_SHARED_TIME_OBSERVATIONS(&checks, before, sample, after);
    return result_from_checks(checks);
}

static uint64_t ps5_time_pause_case(const struct ps5_time_ops *ops,
    int (*pause_fn)(const char *, int64_t, int64_t, int), void *td,
    int64_t interval, int flags)
{
    struct iface_checks checks = {0, 0};
    struct ps5_time_sample before = {0}, after = {0};
    int first, last, error;
    int64_t elapsed;
    if (!iface_check(&checks, interval > 0 && interval <= 429496729,
                     "pause interval exceeds 100ms bound"))
        return result_from_checks(checks);
    first = ops->clock((struct thread *)td, 4, (struct timespec *)(void *)&before);
    if (!iface_check(&checks, first == 0 && before.tv_sec >= 0 &&
                     before.tv_nsec >= 0 && before.tv_nsec < 1000000000,
                     "independent pause start clock failed"))
        return result_from_checks(checks);
    error = pause_fn("ifaceps", interval, 0, flags);
    last = ops->clock((struct thread *)td, 4, (struct timespec *)(void *)&after);
    IFACE_SHARED_WAIT_RESULT(&checks, error == 35);
    if (!iface_check(&checks, last == 0 && after.tv_sec >= before.tv_sec &&
                     after.tv_sec - before.tv_sec <= 1 &&
                     after.tv_nsec >= 0 && after.tv_nsec < 1000000000,
                     "independent pause end clock failed"))
        return result_from_checks(checks);
    elapsed = (after.tv_sec - before.tv_sec) * 1000000000 +
              after.tv_nsec - before.tv_nsec;
    /* 10.60: the wakeup is aligned to a hardclock tick, so a request returns up to one tick EARLY (observed 0.475 ms
     * for the one-tick request); require at least a quarter of the interval (observed 0.475-0.72 ms for 1 ms) and the upper bound. */
    IFACE_SHARED_WAIT_ELAPSED(&checks, elapsed >= (interval * 1000000000LL >> 32) / 4);
    IFACE_SHARED_WAIT_BOUNDED(&checks, elapsed <= 100000000);
    if (checks.failed)
        iface_observe(td, (uint64_t)elapsed);      /* elapsed ns between the two CLOCK_MONOTONIC reads */
    return result_from_checks(checks);
}

/* The native one-shot fixture owns all 64 bytes. Both the timer and callback
 * argument are heap-owned so a timed-out callback can retain them safely. */
struct callout;
struct ps5_time_callout {
    uint64_t next, prev;
    int64_t deadline, precision;
    void *arg;
    void (*fn)(void *);
    void *lock;
    volatile uint16_t flags, iflags;
    uint32_t cpu;
};
_Static_assert(sizeof(struct ps5_time_callout) == 0x40, "target callout size");
_Static_assert(offsetof(struct ps5_time_callout, arg) == 0x20, "target callback arg");
_Static_assert(offsetof(struct ps5_time_callout, fn) == 0x28, "target callback function");
_Static_assert(offsetof(struct ps5_time_callout, iflags) == 0x3a, "target pending flags");

struct malloc_type;
struct ps5_time_callback_owner {
    struct ps5_time_callout timer;
    struct ps5_iface_callback_completion completion;
};
_Static_assert(sizeof(struct ps5_time_callback_owner) <= 256,
               "callback heap state fits per-case cap");

static void ps5_time_callout_fire(void *arg)
{
    /* FreeBSD does not clear CALLOUT_ACTIVE when a callout fires: the handler owns callout_deactivate(). The first
     * console run (2026-11-19) showed the callback running but ACTIVE staying set (stage-2 timeout), so deactivate
     * the owning timer here before reporting completion. */
    struct ps5_time_callback_owner *owner = (struct ps5_time_callback_owner *)
        ((uint8_t *)arg - offsetof(struct ps5_time_callback_owner, completion));
    owner->timer.flags &= (uint16_t)~2u;
    ps5_iface_callback_mark((struct ps5_iface_callback_completion *)arg);
}

struct ps5_time_callout_ops {
    void (*init)(struct callout *, int);
    int (*reset)(struct callout *, int64_t, int64_t, void (*)(void *), void *, int, int);
    int (*stop)(struct callout *, int, void (*)(void *));
    void (*uptime)(struct timespec *);
    int (*pause)(const char *, int64_t, int64_t, int);
    void *(*allocate)(size_t, struct malloc_type *, int);
    struct malloc_type *type;
};

static uint64_t ps5_time_callout_case(const struct ps5_time_callout_ops *ops,
                                     int64_t tick, void *td)
{
    struct iface_checks checks = {0, 0};
    struct ps5_time_callback_owner *owner;
    struct ps5_time_sample before = {0}, now = {0};
    struct callout *c;
    int reset, stopped, valid;
    unsigned attempt, fired;
    if (!iface_check(&checks, tick > 0 && tick <= 42949672,
                     "callback tick exceeds 10ms"))
        return result_from_checks(checks);
    /* M_WAITOK|M_ZERO, 72 bytes, outside every lock and critical section.
     * Keep the typed heap owner pinned even after successful drain: a
     * callback already fetched on another CPU may still reach its argument. */
    owner = ops->allocate(sizeof(*owner), ops->type, ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_WAITOK_ZERO));
    if (!iface_check(&checks, owner != NULL, "owned callback allocation failed"))
        return result_from_checks(checks);
    c = (struct callout *)(void *)&owner->timer;
    ops->init(c, 1);
    iface_check(&checks, !(owner->timer.flags & 2) &&
        !(owner->timer.iflags & 4), "new MPSAFE callout is not idle");
    ops->uptime((struct timespec *)(void *)&before);
    valid = iface_check(&checks, before.tv_sec >= 0 && before.tv_nsec >= 0 &&
        before.tv_nsec < 1000000000, "callback start clock invalid");
    if (!valid) {
        return result_from_checks(checks);
    }
    reset = ops->reset(c, 4294967, 0, ps5_time_callout_fire,
                       &owner->completion, -1, 0);
    iface_check(&checks, reset == 0, "first reset replaced a pending timer");
    /* No wait >1ms, no lock held. Observe both callback completion and the
     * worker-active bit: returning from the handler precedes drain safety. */
    for (attempt = 0; attempt < 100; ++attempt) {
        int64_t elapsed;
        ops->uptime((struct timespec *)(void *)&now);
        valid = iface_check(&checks, now.tv_sec >= before.tv_sec &&
            now.tv_sec - before.tv_sec <= 1 && now.tv_nsec >= 0 &&
            now.tv_nsec < 1000000000, "callback wait clock invalid");
        if (!valid)
            break;
        elapsed = (now.tv_sec - before.tv_sec) * 1000000000 +
                  now.tv_nsec - before.tv_nsec;
        fired = ps5_iface_callback_count(&owner->completion);
        if ((fired && !(owner->timer.flags & 2)) || elapsed >= 99000000)
            break;
        (void)ops->pause("ifcb", 4294967, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
    }
    fired = ps5_iface_callback_count(&owner->completion);
    if (!fired || !valid) {
        /* Nonblocking cancellation; retain both callback argument and timer
         * until the loader pins this module and stops further callback cases. */
        (void)ops->stop(c, 0, NULL);
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
    }
    if ((owner->timer.flags & 2) || (owner->timer.iflags & 4)) {
        /* Fired, but the callout still looks active/pending. Drain it (stop with drain), then re-read: if it is
         * idle the retained state is safe, so report an ordinary FAIL with the observed struct instead of a
         * timeout that quarantines the boot; only an undrainable callout is a timeout. */
        const uint16_t seen_flags = owner->timer.flags, seen_iflags = owner->timer.iflags;
        int drained;
        (void)ops->stop(c, 1, NULL);
        drained = !(owner->timer.iflags & 4);
        /* flags | iflags << 8 | fires << 16 | flags after drain << 24 | iflags after drain << 32 */
        iface_observe(td, (uint64_t)(seen_flags & 0xff) | (uint64_t)(seen_iflags & 0xff) << 8 | (uint64_t)(fired & 0xff) << 16 |
                      (uint64_t)(owner->timer.flags & 0xff) << 24 | (uint64_t)(owner->timer.iflags & 0xff) << 32);
        if (!drained)
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
        checks.count++; checks.failed++;
        return result_from_checks(checks);
    }
    (void)ops->stop(c, 1, NULL);
    iface_check(&checks, fired == 1, "one-shot callback fired more than once");
    reset = ops->reset(c, 4294967296LL, 0, ps5_time_callout_fire,
                       &owner->completion, -1, 0);
    iface_check(&checks, reset == 0, "future rearm was not idle");
    stopped = ops->stop(c, 0, NULL);
    iface_check(&checks, stopped == 1, "future callout was not cancelled");
    if ((owner->timer.flags & 2) || (owner->timer.iflags & 4))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    (void)ops->stop(c, 1, NULL);
    iface_check(&checks, !(owner->timer.iflags & 4) &&
        ps5_iface_callback_count(&owner->completion) == 1,
        "drained callout retained work or fired twice");
    return result_from_checks(checks);
}

static int ps5_time_context(void *td, uint64_t text)
{
    uintptr_t current;
    if (!td || ((uintptr_t)td & 7) || ((uintptr_t)td >> 48) != 0xffff ||
        !text || (text & 0xfff) || (text >> 48) != 0xffff ||
        text > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES))
        return 0;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(current));
    return current == (uintptr_t)td &&
        *(const volatile uint32_t *)((const uint8_t *)td +
            PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET) == 0;
}

static uint64_t ps5_iface_function_time(unsigned index, void *td,
                                       const uint64_t uap[6])
{
    int wall;
    switch (index) {
    case PS5_CASE_KIMPORTS_KERN_CLOCK_GETTIME_INDEX:
    case PS5_CASE_LOADER_KERN_CLOCK_GETTIME_INDEX:
        wall = 0; break;
    case PS5_CASE_LOADER_NANOTIME_INDEX:
        wall = 1; break;
    case PS5_CASE_KIMPORTS_PAUSE_SBT_INDEX:
    case PS5_CASE_LOADER_PAUSE_SBT_INDEX:
        wall = 2; break;
    case PS5_CASE_LOADER_PAUSE_INDEX:
        wall = 3; break;
    case PS5_CASE_KIMPORTS_CALLOUT_INIT_INDEX:
    case PS5_CASE_KIMPORTS_CALLOUT_RESET_SBT_ON_INDEX:
    case PS5_CASE_KIMPORTS_CALLOUT_STOP_SAFE_INDEX:
    case PS5_CASE_LOADER__CALLOUT_STOP_SAFE_INDEX:
    case PS5_CASE_LOADER_CALLOUT_INIT_INDEX:
    case PS5_CASE_LOADER_CALLOUT_RESET_SBT_ON_INDEX:
        wall = 5; break;
    case PS5_CASE_LOADER_NANOUPTIME_INDEX:
        wall = 4; break;
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!uap || !ps5_time_context(td, uap[1]))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    const struct ps5_time_ops ops = {
        (int (*)(struct thread *, int, struct timespec *))
            (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_KERN_CLOCK_GETTIME_TEXT_OFFSET),
        /* Separate typed binding kimports.nanouptime: raw uptime producer,
         * never CLOCK_MONOTONIC, which adds PS5's resume offset. */
        (void (*)(struct timespec *))(uintptr_t)
            (uap[1] + PS5_CASE_LOADER_NANOUPTIME_TEXT_OFFSET),
        (void (*)(struct timespec *))
            (uintptr_t)(uap[1] + PS5_CASE_LOADER_NANOTIME_TEXT_OFFSET)
    };
    if (wall == 5) {
        int64_t tick;
        const struct ps5_time_callout_ops callback = {
            (void (*)(struct callout *, int))(uintptr_t)
                (uap[1] + PS5_CASE_KIMPORTS_CALLOUT_INIT_TEXT_OFFSET),
            (int (*)(struct callout *, int64_t, int64_t, void (*)(void *),
                     void *, int, int))(uintptr_t)
                (uap[1] + PS5_CASE_KIMPORTS_CALLOUT_RESET_SBT_ON_TEXT_OFFSET),
            (int (*)(struct callout *, int, void (*)(void *)))(uintptr_t)
                (uap[1] + PS5_CASE_KIMPORTS_CALLOUT_STOP_SAFE_TEXT_OFFSET),
            ops.uptime,
            (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
                (uap[1] + PS5_CASE_KIMPORTS_PAUSE_SBT_TEXT_OFFSET),
            (void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
                (uap[1] + PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET),
            (struct malloc_type *)(uintptr_t)
                (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET)
        };
        if (!uap[3] || (uap[3] & 0xfff) || (uap[3] >> 48) != 0xffff ||
            uap[3] > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES))
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        tick = *(const volatile int64_t *)(uintptr_t)
            (uap[3] + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
        return ps5_time_callout_case(&callback, tick, td);
    }
    if (wall == 4)
        return ps5_time_uptime_case(&ops,
            (void (*)(struct bintime *))(uintptr_t)
                (uap[1] + PS5_BINDING_HELPERS_BINUPTIME_TEXT_OFFSET));
    if (wall >= 2) {
        int64_t interval = 4294967; /* native SBT_1MS */
        int64_t tick;
        if (!uap[3] || (uap[3] & 0xfff) || (uap[3] >> 48) != 0xffff ||
            uap[3] > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES))
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        tick = *(const volatile int64_t *)(uintptr_t)
            (uap[3] + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
        if (tick <= 0 || tick > 42949672)
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        if (wall == 3)
            interval = tick; /* typed symbol.tick_sbt; one native tick */
        return ps5_time_pause_case(&ops,
            (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
                (uap[1] + PS5_CASE_KIMPORTS_PAUSE_SBT_TEXT_OFFSET),
            td, interval, wall == 3 ? ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK) :
                ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_CATCH));
    }
    return wall ? ps5_time_wall_case(&ops, td) : ps5_time_clock_case(&ops, td);
}

#endif
