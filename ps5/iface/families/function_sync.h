#ifndef PS5_IFACE_FUNCTION_SYNC_H
#define PS5_IFACE_FUNCTION_SYNC_H
#include "function_vm.h"
#include "../runtime/callback_wait.h"
#include "function_proc_thread.h"

/* Target layout and cookies: authoritative ps5_kernel/research/D_sync.md:35-45.
 * No native struct casts and no externally shared locks. Assertion bodies are
 * shared with ib_mutex/ib_sx and the native critical pair. */
struct ps5_sync_lock {
    const char *name;
    uint32_t flags, data;
    void *witness;
    volatile uintptr_t word;
};
_Static_assert(sizeof(struct ps5_sync_lock) == 0x20, "target lock storage");
_Static_assert(offsetof(struct ps5_sync_lock, word) == 0x18, "target lock word");
struct sx;
struct ps5_sync_mutex_ops {
    void (*init)(volatile uintptr_t *, const char *, const char *, int);
    void (*lock)(volatile uintptr_t *, int, const char *, int);
    void (*unlock)(volatile uintptr_t *, int, const char *, int);
    void (*destroy)(volatile uintptr_t *);
    void (*cleanup_unlock)(volatile uintptr_t *, int, const char *, int);
};
struct ps5_sync_sx_ops {
    void (*init)(struct sx *, const char *, int);
    int (*xlock)(struct sx *, int, const char *, int);
    void (*xunlock)(struct sx *, const char *, int);
    int (*slock)(struct sx *, int, const char *, int);
    void (*sunlock)(struct sx *, const char *, int);
    void (*destroy)(struct sx *);
    void (*cleanup_xunlock)(struct sx *, const char *, int);
    void (*cleanup_sunlock)(struct sx *, const char *, int);
};

static uint64_t ps5_sync_mutex_case(const struct ps5_sync_mutex_ops *ops,
                                   uintptr_t owner, int options)
{
    struct iface_checks checks = {0, 0};
    struct ps5_sync_lock m = {0};
    const char name[] = "iface mutex";
    int initialized, owned;
    ops->init(&m.word, name, NULL, options); /* MTX_DEF=0 / MTX_SPIN=1 */
    initialized = (m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) != 0;
    IFACE_SHARED_MUTEX_INIT(&checks,
        initialized && m.name == name && m.word == 4);
    if (initialized && m.name == name && m.word == 4) {
        ops->lock(&m.word, 0, __FILE__, __LINE__);
        owned = (m.word & ~(uintptr_t)7) == owner;
        IFACE_SHARED_MUTEX_OWNED(&checks, owned);
        /* A returned lock call acquired our mutex; the owner assertion above
         * must never determine whether its release is attempted. */
        ops->unlock(&m.word, 0, __FILE__, __LINE__);
        IFACE_SHARED_MUTEX_RELEASED(&checks, m.word == 4);
        /* A failing tested release must not leave our acquired resource held. */
        if ((m.word & ~(uintptr_t)7) == owner)
            ops->cleanup_unlock(&m.word, 0, __FILE__, __LINE__);
    }
    if (initialized && m.word == 4) {
        ops->destroy(&m.word);
        IFACE_SHARED_MUTEX_DESTROYED(&checks, !(m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)));
    }
    return result_from_checks(checks);
}

struct lock_object;
struct thread;
struct timespec;
struct ps5_sync_sample { int64_t tv_sec, tv_nsec; };
static uint64_t ps5_sync_sleep_case(const struct ps5_sync_mutex_ops *ops,
    int (*sleep_fn)(const void *, struct lock_object *, int, const char *,
                    int64_t, int64_t, int),
    int (*clock_fn)(struct thread *, int, struct timespec *), void *td)
{
    struct iface_checks checks = {0, 0};
    struct ps5_sync_lock m = {0};
    struct ps5_sync_sample before = {0}, after = {0};
    const uintptr_t owner = (uintptr_t)td;
    int channel = 0, error, first, last;
    const char name[] = "iface sleep interlock";
    ops->init(&m.word, name, NULL, 0);
    IFACE_SHARED_MUTEX_INIT(&checks,
        (m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && m.word == 4 && m.name == name);
    if ((m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && m.word == 4 && m.name == name) {
        ops->lock(&m.word, 0, __FILE__, __LINE__);
        IFACE_SHARED_MUTEX_OWNED(&checks, (m.word & ~(uintptr_t)7) == owner);
        if ((m.word & ~(uintptr_t)7) == owner) {
            first = clock_fn((struct thread *)td, 4,
                             (struct timespec *)(void *)&before);
            if (iface_check(&checks, first == 0 && before.tv_sec >= 0 &&
                            before.tv_nsec >= 0 && before.tv_nsec < 1000000000,
                            "independent sleep start clock failed")) {
                /* PWAIT, no PCATCH or PDROP; genuine 1ms interlocked timeout. */
                error = sleep_fn(&channel, (struct lock_object *)(void *)&m, 90,
                                "ifaceslp", 4294967, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
                last = clock_fn((struct thread *)td, 4,
                                (struct timespec *)(void *)&after);
                IFACE_SHARED_WAIT_RESULT(&checks, error == 35);
                if (iface_check(&checks, last == 0 &&
                                after.tv_sec >= before.tv_sec &&
                                after.tv_sec - before.tv_sec <= 1 &&
                                after.tv_nsec >= 0 && after.tv_nsec < 1000000000,
                                "independent sleep end clock failed")) {
                    int64_t elapsed = (after.tv_sec - before.tv_sec) * 1000000000 +
                                      after.tv_nsec - before.tv_nsec;
                    IFACE_SHARED_WAIT_ELAPSED(&checks, elapsed >= 250000); /* 10.60 with C_HARDCLOCK wakes at the next tick boundary: observed 0.62-0.72 ms for a 1 ms request */
                    IFACE_SHARED_WAIT_BOUNDED(&checks, elapsed <= 100000000);
                    if (checks.failed)
                        iface_observe(td, (uint64_t)elapsed);      /* ns the 1 ms _sleep actually took */
                }
                IFACE_SHARED_MUTEX_OWNED(&checks, (m.word & ~(uintptr_t)7) == owner);
            }
        }
        /* _sleep reacquires the interlock; if the ownership observation
         * failed, no sleep was attempted and the original lock remains held. */
        ops->unlock(&m.word, 0, __FILE__, __LINE__);
        IFACE_SHARED_MUTEX_RELEASED(&checks, m.word == 4);
        if ((m.word & ~(uintptr_t)7) == owner)
            ops->cleanup_unlock(&m.word, 0, __FILE__, __LINE__);
    }
    if ((m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && m.word == 4) {
        ops->destroy(&m.word);
        IFACE_SHARED_MUTEX_DESTROYED(&checks, !(m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)));
    }
    return result_from_checks(checks);
}

static uint64_t ps5_sync_spin_case(const struct ps5_sync_mutex_ops *ops,
                                  uintptr_t owner, volatile uint32_t *critical,
                                  volatile uint32_t *spin)
{
    const uint32_t before_critical = *critical, before_spin = *spin;
    const uint64_t result = ps5_sync_mutex_case(ops, owner, 1);
    struct iface_checks checks = {
        (unsigned)((result >> 16) & 0xffffu), (unsigned)(result & 0xffffu)
    };
    IFACE_SHARED_CRITICAL_EXIT(&checks, *critical == before_critical);
    iface_check(&checks, *spin == before_spin, "spin unlock restores IRQ nesting");
    return result_from_checks(checks);
}

static uint64_t ps5_sync_sx_case(const struct ps5_sync_sx_ops *ops,
                                uintptr_t owner)
{
    struct iface_checks checks = {0, 0};
    struct ps5_sync_lock s = {0};
    struct sx *sx = (struct sx *)(void *)&s;
    const char name[] = "iface sx";
    int error;
    ops->init(sx, name, 0);
    IFACE_SHARED_SX_INIT(&checks,
        s.word == 1 && s.name == name && (s.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)));
    if (s.word == 1 && s.name == name && (s.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED))) {
        error = ops->xlock(sx, 0, __FILE__, __LINE__);
        iface_check(&checks, error == 0, "sx_xlock returned error");
        if (error == 0) {
            IFACE_SHARED_SX_XOWNED(&checks, s.word == owner);
            ops->xunlock(sx, __FILE__, __LINE__);
        }
        IFACE_SHARED_SX_XRELEASED(&checks, s.word == 1);
        if (s.word == owner)
            ops->cleanup_xunlock(sx, __FILE__, __LINE__);
        if (s.word == 1) {
            error = ops->slock(sx, 0, __FILE__, __LINE__);
            iface_check(&checks, error == 0, "sx_slock returned error");
            if (error == 0) {
                IFACE_SHARED_SX_SOWNED(&checks, s.word == ps5_iface_value(PS5_FW_PS5_CONST_SX_SHARED_WORD));
                ops->sunlock(sx, __FILE__, __LINE__);
            }
            IFACE_SHARED_SX_SRELEASED(&checks, s.word == 1);
            if (s.word == ps5_iface_value(PS5_FW_PS5_CONST_SX_SHARED_WORD))
                ops->cleanup_sunlock(sx, __FILE__, __LINE__);
        }
    }
    if ((s.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && s.word == 1) {
        ops->destroy(sx);
        IFACE_SHARED_SX_DESTROYED(&checks, s.word == 6);
    }
    return result_from_checks(checks);
}

static uint64_t ps5_sync_critical_case(void (*enter)(void), void (*leave)(void),
                                      void (*cleanup_leave)(void),
                                      volatile uint32_t *nesting)
{
    struct iface_checks checks = {0, 0};
    const uint32_t before = *nesting;
    if (!iface_check(&checks, before != UINT32_MAX, "critical nesting overflow"))
        return result_from_checks(checks);
    enter();
    IFACE_SHARED_CRITICAL_ENTER(&checks, *nesting == before + 1);
    /* enter() completed: release the real critical section regardless of
     * whether the separately observed nesting field was correct. */
    leave();
    IFACE_SHARED_CRITICAL_EXIT(&checks, *nesting == before);
    /* Only an injected, distinct broken leave needs recovery. A bad nesting
     * observation must not cause a second real critical_exit. */
    if (cleanup_leave != leave && *nesting > before)
        cleanup_leave();
    return result_from_checks(checks);
}

/* The target callout is 64 bytes. Both its lock and wake channel belong to
 * the same persistent allocation, retained if callback retirement times out. */
struct callout;
struct malloc_type;
struct ps5_sync_callout {
    uint8_t reserved[0x38];
    volatile uint16_t flags, iflags;
    uint32_t cpu;
};
_Static_assert(sizeof(struct ps5_sync_callout) == 0x40, "target wake timer");
_Static_assert(offsetof(struct ps5_sync_callout, flags) == 0x38, "target active bit");
struct ps5_sync_wake_owner {
    struct ps5_sync_lock mutex;
    struct ps5_sync_callout timer;
    struct ps5_iface_callback_completion completion;
    unsigned ready;
    void (*wake)(const void *);
};
_Static_assert(sizeof(struct ps5_sync_wake_owner) <= 256,
               "interlocked callback heap state fits per-case cap");
struct ps5_sync_wake_ops {
    struct ps5_sync_mutex_ops mutex;
    void (*init_lock)(struct callout *, struct lock_object *, int);
    int (*reset)(struct callout *, int64_t, int64_t, void (*)(void *), void *, int, int);
    int (*stop)(struct callout *, int, void (*)(void *));
    int (*sleep)(const void *, struct lock_object *, int, const char *,
                 int64_t, int64_t, int);
    void (*wake)(const void *);
    int (*pause)(const char *, int64_t, int64_t, int);
    void *(*allocate)(size_t, struct malloc_type *, int);
    struct malloc_type *type;
};

static void ps5_sync_wake_fire(void *arg)
{
    struct ps5_sync_wake_owner *owner = arg;
    __atomic_store_n(&owner->ready, 1u, __ATOMIC_RELEASE);
    owner->timer.flags &= (uint16_t)~2u;     /* FreeBSD leaves CALLOUT_ACTIVE set: the handler deactivates (console 2026-11-19) */
    owner->wake(&owner->ready);
    ps5_iface_callback_mark(&owner->completion);
}

static uint64_t ps5_sync_wake_case(const struct ps5_sync_wake_ops *ops,
                                   uintptr_t current, int64_t tick)
{
    struct iface_checks checks = {0, 0};
    struct ps5_sync_wake_owner *owner;
    struct callout *timer;
    int reset, error;
    unsigned attempt;
    if (!iface_check(&checks, tick > 0 && tick <= 42949672,
                     "wake timer tick exceeds 10ms"))
        return result_from_checks(checks);
    /* M_WAITOK|M_ZERO, <128 bytes, before acquiring the owned mutex.
     * Keep the timer, interlock and channel pinned after success: a fetched
     * callout may arrive late and still access all three. */
    owner = ops->allocate(sizeof(*owner), ops->type, ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_WAITOK_ZERO));
    if (!iface_check(&checks, owner != NULL, "owned wake state allocation failed"))
        return result_from_checks(checks);
    timer = (struct callout *)(void *)&owner->timer;
    owner->wake = ops->wake;
    ops->mutex.init(&owner->mutex.word, "iface wake", NULL, 0);
    if (!iface_check(&checks, (owner->mutex.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) &&
        owner->mutex.word == 4, "private wake interlock not initialized"))
        return result_from_checks(checks);
    ops->init_lock(timer, (struct lock_object *)(void *)&owner->mutex, 0);
    iface_check(&checks, !(owner->timer.flags & 2) &&
        !(owner->timer.iflags & 4), "interlocked wake timer not idle");
    ops->mutex.lock(&owner->mutex.word, 0, __FILE__, __LINE__);
    IFACE_SHARED_MUTEX_OWNED(&checks,
        (owner->mutex.word & ~(uintptr_t)7) == current);
    reset = ops->reset(timer, tick, 0, ps5_sync_wake_fire, owner, -1, 0);
    iface_check(&checks, reset == 0, "first wake timer unexpectedly pending");
    /* _sleep atomically releases the test-owned mutex, then reacquires it.
     * callout_init_lock holds that very mutex for callback+wakeup. */
    error = ops->sleep(&owner->ready, (struct lock_object *)(void *)&owner->mutex,
                       90, "ifwake", 429496729, 0, 0);
    IFACE_SHARED_MUTEX_OWNED(&checks,
        (owner->mutex.word & ~(uintptr_t)7) == current);
    ops->mutex.unlock(&owner->mutex.word, 0, __FILE__, __LINE__);
    IFACE_SHARED_MUTEX_RELEASED(&checks, owner->mutex.word == 4);
    (void)ops->stop(timer, 0, NULL);
    if (!ps5_iface_callback_count(&owner->completion)) {
        /* No drain on uncertain callback state; keep its entire heap owner. */
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
    }
    for (attempt = 0; attempt < 16 && (owner->timer.flags & 2); ++attempt)
        (void)ops->pause("ifwake", 4294967, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
    if ((owner->timer.flags & 2) || (owner->timer.iflags & 4)) {
        const uint16_t seen_flags = owner->timer.flags, seen_iflags = owner->timer.iflags;
        (void)ops->stop(timer, 1, NULL);
        iface_observe((void *)current, (uint64_t)(seen_flags & 0xff) | (uint64_t)(seen_iflags & 0xff) << 8 |
                      (uint64_t)(owner->timer.flags & 0xff) << 16 | (uint64_t)(owner->timer.iflags & 0xff) << 24);
        if (owner->timer.iflags & 4)
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
        checks.count++; checks.failed++;       /* drained idle: an ordinary FAIL, no quarantine */
        return result_from_checks(checks);
    }
    (void)ops->stop(timer, 1, NULL);
    iface_check(&checks, error == 0 &&
        __atomic_load_n(&owner->ready, __ATOMIC_ACQUIRE) == 1 &&
        ps5_iface_callback_count(&owner->completion) == 1,
        "wakeup did not release exactly one interlocked waiter");
    return result_from_checks(checks);
}

struct ps5_sync_thread_result {
    unsigned observed;
};
_Static_assert(sizeof(struct ps5_proc_callback_case) +
               sizeof(struct ps5_sync_thread_result) <= 256,
               "owned worker callback heap state fits per-case cap");
struct ps5_sync_thread_argument {
    void (*lock)(void *, int, const char *, int);
    void (*unlock)(volatile uintptr_t *, int, const char *, int);
    struct ps5_sync_thread_result *result;
};

static void ps5_sync_thread_lock_body(void *argument, void *worker_td)
{
    const struct ps5_sync_thread_argument *args = argument;
    volatile uint32_t *nesting;
    uintptr_t lock;
    uint32_t before;
    unsigned observed = 0;
    if (!kernel_object((uintptr_t)worker_td))
        goto done;
    nesting = (volatile uint32_t *)((uint8_t *)worker_td +
        PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET);
    before = *nesting;
    if (before != 0)
        goto done;
    lock = *(const uintptr_t *)((const uint8_t *)worker_td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_LOCK_FIELD_OFFSET);
    if (!kernel_object(lock))
        goto done;
    args->lock(worker_td, 0, __FILE__, __LINE__);
    observed |= 1;
    const volatile uintptr_t *word = (const volatile uintptr_t *)(lock +
        PS5_BINDING_KABI_OFFSET_MTX_MTX_LOCK_FIELD_OFFSET);
    if ((*word & ~(uintptr_t)7) == (uintptr_t)worker_td && *nesting == before + 1)
        observed |= 2;
    /* Release the actual acquired spin mutex, not conditionally on its
     * observed owner or critical count. Never wait while held. */
    args->unlock((volatile uintptr_t *)(void *)word, 0, __FILE__, __LINE__);
    if (*nesting == before)
        observed |= 4;
done:
    __atomic_store_n(&args->result->observed, observed, __ATOMIC_RELEASE);
}

static uint64_t ps5_sync_thread_lock_case(void *td, const uint64_t uap[6])
{
    struct ps5_sync_thread_result *result;
    struct ps5_sync_thread_argument args;
    struct ps5_lifecycle_observations worker = {0};
    struct iface_checks checks;
    uint64_t word;
    unsigned flags;
    struct malloc_type *type = (struct malloc_type *)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET);
    void *(*allocate)(size_t, struct malloc_type *, int) =
        (void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET);
    if (!uap[3] || (uap[3] & 0xfff) || (uap[3] >> 48) != 0xffff ||
        uap[3] > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    /* 192-byte lifecycle state plus four result bytes remain pinned even
     * after a successful dtor observation: a fetched callback may arrive. */
    result = allocate(sizeof(*result), type, ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_WAITOK_ZERO));
    if (!result)
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    args.lock = (void (*)(void *, int, const char *, int))(uintptr_t)
        (uap[1] + PS5_CASE_KIMPORTS_THREAD_LOCK_FLAGS__TEXT_OFFSET);
    args.unlock = (void (*)(volatile uintptr_t *, int, const char *, int))(uintptr_t)
        (uap[1] + PS5_CASE_KIMPORTS_MTX_UNLOCK_SPIN_FLAGS__TEXT_OFFSET);
    args.result = result;
    word = ps5_lifecycle_run_owned_thread(uap, td, ps5_sync_thread_lock_body,
                                          &args, sizeof(args), &worker);
    if (((word >> 32) & 0xffu) == IFACE_STATUS_CALLBACK_TIMEOUT)
        return word; /* Worker may still touch result: retain heap and pin. */
    checks.count = (unsigned)((word >> 16) & 0xffffu);
    checks.failed = (unsigned)(word & 0xffffu);
    flags = __atomic_load_n(&result->observed, __ATOMIC_ACQUIRE);
    iface_check(&checks, flags == 7 && worker.entered == 1 &&
        worker.thread_dtor == 1 &&
        worker.published_thread == worker.observed_thread &&
        worker.observed_thread != (uintptr_t)td,
        "owned worker acquired and released its real scheduler spin mutex");
    return result_from_checks(checks);
}

static int ps5_sync_context(void *td, uint64_t text)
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

static uint64_t ps5_iface_function_sync(unsigned index, void *td,
                                       const uint64_t uap[6])
{
    unsigned family = 0;
    switch (index) {
    case PS5_CASE_KIMPORTS_MTX_DESTROY__INDEX:
    case PS5_CASE_KIMPORTS_MTX_INIT_INDEX:
    case PS5_CASE_KIMPORTS_MTX_LOCK_FLAGS__INDEX:
    case PS5_CASE_KIMPORTS_MTX_UNLOCK_FLAGS__INDEX:
    case PS5_CASE_LOADER___MTX_LOCK_FLAGS_INDEX:
    case PS5_CASE_LOADER___MTX_UNLOCK_FLAGS_INDEX:
    case PS5_CASE_LOADER___MTX_UNLOCK_SLEEP_INDEX:
    case PS5_CASE_LOADER__MTX_DESTROY_INDEX:
    case PS5_CASE_LOADER__MTX_INIT_INDEX:
    case PS5_CASE_LOADER_MTX_INIT_INDEX:
    case PS5_CASE_LOADER_MTX_LOCK_INDEX:
    case PS5_CASE_LOADER_MTX_LOCK_FLAGS__INDEX:
    case PS5_CASE_LOADER_MTX_UNLOCK_FLAGS__INDEX:
        family = 1; break;
    case PS5_CASE_KIMPORTS_SX_DESTROY_INDEX:
    case PS5_CASE_KIMPORTS_SX_INIT_FLAGS_INDEX:
    case PS5_CASE_KIMPORTS_SX_SLOCK__INDEX:
    case PS5_CASE_KIMPORTS_SX_SUNLOCK__INDEX:
    case PS5_CASE_KIMPORTS_SX_XLOCK__INDEX:
    case PS5_CASE_KIMPORTS_SX_XUNLOCK__INDEX:
    case PS5_CASE_LOADER___SX_XLOCK_INDEX:
    case PS5_CASE_LOADER___SX_XUNLOCK_INDEX:
    case PS5_CASE_LOADER__SX_SLOCK_INDEX:
    case PS5_CASE_LOADER__SX_SUNLOCK_INDEX:
    case PS5_CASE_LOADER__SX_XLOCK_INDEX:
    case PS5_CASE_LOADER__SX_XUNLOCK_INDEX:
    case PS5_CASE_LOADER_SX_DESTROY_INDEX:
    case PS5_CASE_LOADER_SX_INIT_INDEX:
    case PS5_CASE_LOADER_SX_INIT_FLAGS_INDEX:
    case PS5_CASE_LOADER_SX_SLOCK_INDEX:
    case PS5_CASE_LOADER_SX_SLOCK__INDEX:
    case PS5_CASE_LOADER_SX_SUNLOCK_INDEX:
    case PS5_CASE_LOADER_SX_SUNLOCK__INDEX:
    case PS5_CASE_LOADER_SX_XLOCK_INDEX:
    case PS5_CASE_LOADER_SX_XLOCK__INDEX:
    case PS5_CASE_LOADER_SX_XUNLOCK_INDEX:
    case PS5_CASE_LOADER_SX_XUNLOCK__INDEX:
        family = 2; break;
    case PS5_CASE_KIMPORTS_CRITICAL_ENTER_INDEX:
    case PS5_CASE_KIMPORTS_CRITICAL_EXIT_INDEX:
    case PS5_CASE_LOADER_CRITICAL_ENTER_INDEX:
    case PS5_CASE_LOADER_CRITICAL_ENTER_KBI_INDEX:
    case PS5_CASE_LOADER_CRITICAL_EXIT_INDEX:
    case PS5_CASE_LOADER_CRITICAL_EXIT_KBI_INDEX:
        family = 3; break;
    case PS5_CASE_KIMPORTS_MTX_UNLOCK_SPIN_FLAGS__INDEX:
    case PS5_CASE_LOADER___MTX_UNLOCK_SPIN_FLAGS_INDEX:
    case PS5_CASE_LOADER_MTX_UNLOCK_SPIN_FLAGS__INDEX:
        family = 4; break;
    case PS5_CASE_KIMPORTS__SLEEP_INDEX:
    case PS5_CASE_LOADER__SLEEP_INDEX:
        family = 5; break;
    case PS5_CASE_LOADER_VM_PAGE_LOCK_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_LOCK_KBI_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_UNLOCK_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_UNLOCK_KBI_INDEX:
        family = 6; break;
    case PS5_CASE_KIMPORTS_WAKEUP_INDEX:
    case PS5_CASE_KIMPORTS_WAKEUP_ONE_INDEX:
    case PS5_CASE_LOADER_WAKEUP_INDEX:
    case PS5_CASE_LOADER_WAKEUP_ONE_INDEX:
        family = 7; break;
    case PS5_CASE_KIMPORTS_THREAD_LOCK_FLAGS__INDEX:
    case PS5_CASE_LOADER_THREAD_LOCK_FLAGS__INDEX:
        family = 8; break;
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!uap || !ps5_sync_context(td, uap[1]))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    if (family == 5) {
        int64_t tick;
        if (!uap[3] || (uap[3] & 0xfff) || (uap[3] >> 48) != 0xffff ||
            uap[3] > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES))
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        tick = *(const volatile int64_t *)(uintptr_t)
            (uap[3] + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
        if (tick <= 0 || tick > 42949672)
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    }
    if (family == 8)
        return ps5_sync_thread_lock_case(td, uap);
    if (family == 7) {
        struct ps5_sync_wake_ops callback;
        int64_t tick;
        if (!uap[3] || (uap[3] & 0xfff) || (uap[3] >> 48) != 0xffff ||
            uap[3] > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES))
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        tick = *(const volatile int64_t *)(uintptr_t)
            (uap[3] + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
        callback.mutex = (struct ps5_sync_mutex_ops) {
            (void (*)(volatile uintptr_t *, const char *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_MTX_INIT_TEXT_OFFSET),
            (void (*)(volatile uintptr_t *, int, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_MTX_LOCK_FLAGS__TEXT_OFFSET),
            (void (*)(volatile uintptr_t *, int, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_MTX_UNLOCK_FLAGS__TEXT_OFFSET),
            NULL,
            NULL
        };
        callback.init_lock = (void (*)(struct callout *, struct lock_object *, int))
            (uintptr_t)(uap[1] + PS5_BINDING_HELPERS_CALLOUT_INIT_LOCK_TEXT_OFFSET);
        callback.reset = (int (*)(struct callout *, int64_t, int64_t,
            void (*)(void *), void *, int, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_CALLOUT_RESET_SBT_ON_TEXT_OFFSET);
        callback.stop = (int (*)(struct callout *, int, void (*)(void *)))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_CALLOUT_STOP_SAFE_TEXT_OFFSET);
        callback.sleep = (int (*)(const void *, struct lock_object *, int,
            const char *, int64_t, int64_t, int))(uintptr_t)
            (uap[1] + PS5_CASE_KIMPORTS__SLEEP_TEXT_OFFSET);
        callback.wake = (void (*)(const void *))(uintptr_t)
            (uap[1] + (index == PS5_CASE_KIMPORTS_WAKEUP_ONE_INDEX ||
                        index == PS5_CASE_LOADER_WAKEUP_ONE_INDEX ?
                PS5_CASE_KIMPORTS_WAKEUP_ONE_TEXT_OFFSET :
                PS5_CASE_KIMPORTS_WAKEUP_TEXT_OFFSET));
        callback.pause = (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET);
        callback.allocate = (void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET);
        callback.type = (struct malloc_type *)(uintptr_t)
            (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET);
        return ps5_sync_wake_case(&callback, (uintptr_t)td, tick);
    }
    if (family == 6)
        return ps5_vm_page_fixture(uap,
            PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET);
    if (family == 1 || family == 4 || family == 5) {
        /* All mapped loader aliases have the same proven canonical entries.
         * Slow __mtx_unlock_sleep is adapted to the public four-input ABI,
         * never passed the native observed-owner fifth argument. */
        const struct ps5_sync_mutex_ops ops = {
            (void (*)(volatile uintptr_t *, const char *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_MTX_INIT_TEXT_OFFSET),
            (void (*)(volatile uintptr_t *, int, const char *, int))
                (uintptr_t)(uap[1] + (family == 4 ?
                    PS5_BINDING_HELPERS_MTX_LOCK_SPIN_FLAGS_TEXT_OFFSET :
                    PS5_CASE_KIMPORTS_MTX_LOCK_FLAGS__TEXT_OFFSET)),
            (void (*)(volatile uintptr_t *, int, const char *, int))
                (uintptr_t)(uap[1] + (family == 4 ?
                    PS5_CASE_KIMPORTS_MTX_UNLOCK_SPIN_FLAGS__TEXT_OFFSET :
                    PS5_CASE_KIMPORTS_MTX_UNLOCK_FLAGS__TEXT_OFFSET)),
            (void (*)(volatile uintptr_t *))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_MTX_DESTROY__TEXT_OFFSET),
            (void (*)(volatile uintptr_t *, int, const char *, int))
                (uintptr_t)(uap[1] + (family == 4 ?
                    PS5_CASE_KIMPORTS_MTX_UNLOCK_SPIN_FLAGS__TEXT_OFFSET :
                    PS5_CASE_KIMPORTS_MTX_UNLOCK_FLAGS__TEXT_OFFSET))
        };
        if (family == 5)
            return ps5_sync_sleep_case(&ops,
                (int (*)(const void *, struct lock_object *, int, const char *,
                         int64_t, int64_t, int))(uintptr_t)
                    (uap[1] + PS5_CASE_KIMPORTS__SLEEP_TEXT_OFFSET),
                (int (*)(struct thread *, int, struct timespec *))(uintptr_t)
                    (uap[1] + PS5_BINDING_KIMPORTS_KERN_CLOCK_GETTIME_TEXT_OFFSET), td);
        if (family == 4)
            return ps5_sync_spin_case(&ops, (uintptr_t)td,
                (volatile uint32_t *)((uint8_t *)td +
                    PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET),
                (volatile uint32_t *)((uint8_t *)td +
                    PS5_BINDING_INLINE_STRUCT_THREAD_TD_MD_FIELD_OFFSET));
        return ps5_sync_mutex_case(&ops, (uintptr_t)td, 0);
    }
    if (family == 2) {
        const struct ps5_sync_sx_ops ops = {
            (void (*)(struct sx *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_INIT_FLAGS_TEXT_OFFSET),
            (int (*)(struct sx *, int, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_XLOCK__TEXT_OFFSET),
            (void (*)(struct sx *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_XUNLOCK__TEXT_OFFSET),
            (int (*)(struct sx *, int, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_SLOCK__TEXT_OFFSET),
            (void (*)(struct sx *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_SUNLOCK__TEXT_OFFSET),
            (void (*)(struct sx *))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_DESTROY_TEXT_OFFSET),
            (void (*)(struct sx *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_XUNLOCK__TEXT_OFFSET),
            (void (*)(struct sx *, const char *, int))
                (uintptr_t)(uap[1] + PS5_CASE_KIMPORTS_SX_SUNLOCK__TEXT_OFFSET)
        };
        return ps5_sync_sx_case(&ops, (uintptr_t)td);
    }
    /* Exact typed offset: inline.struct.thread.td_critnest, 0x47c. */
    return ps5_sync_critical_case(
        (void (*)(void))(uintptr_t)(uap[1] +
            PS5_CASE_KIMPORTS_CRITICAL_ENTER_TEXT_OFFSET),
        (void (*)(void))(uintptr_t)(uap[1] +
            PS5_CASE_KIMPORTS_CRITICAL_EXIT_TEXT_OFFSET),
        (void (*)(void))(uintptr_t)(uap[1] +
            PS5_CASE_KIMPORTS_CRITICAL_EXIT_TEXT_OFFSET),
        (volatile uint32_t *)((uint8_t *)td +
            PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET));
}

#endif
