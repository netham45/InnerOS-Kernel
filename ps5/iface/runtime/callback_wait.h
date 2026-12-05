#ifndef PS5_IFACE_RUNTIME_CALLBACK_WAIT_H
#define PS5_IFACE_RUNTIME_CALLBACK_WAIT_H

#include <stdint.h>
#include "clone_extension.h"
#include <stddef.h>

#ifndef PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET
#error Callback cases require a proven kimports.pause_sbt supporting binding
#endif

struct ps5_iface_callback_completion {
    unsigned fired;
};

/* A callback may run on another CPU. Its heap owner remains pinned after
 * unregister: a kernel site may already have fetched the handler pointer. */
static inline void
ps5_iface_callback_mark(struct ps5_iface_callback_completion *completion)
{
    __atomic_add_fetch(&completion->fired, 1u, __ATOMIC_RELEASE);
}

static inline unsigned
ps5_iface_callback_count(const struct ps5_iface_callback_completion *completion)
{
    return __atomic_load_n(&completion->fired, __ATOMIC_ACQUIRE);
}

/* Called only by the user-origin 504 case, with no locks/critical section held.
 * One kernel-owned millisecond timeout per iteration; no module callback is
 * installed by the wait itself. Cleanup/drain remains the case's responsibility. */
static inline int
ps5_iface_callback_wait(uint64_t text_base,
                        const struct ps5_iface_callback_completion *completion,
                        unsigned timeout_ms)
{
    int (*pause_sbt)(const char *, int64_t, int64_t, int) =
        (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
        (text_base + PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET);
    if (!text_base || !completion || !timeout_ms || timeout_ms > 30000)
        return 0;
    for (unsigned elapsed = 0; elapsed < timeout_ms; ++elapsed) {
        if (ps5_iface_callback_count(completion))
            return 1;
        (void)pause_sbt("iface cb", (int64_t)(UINT64_C(1) << 32) / 1000, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
    }
    return ps5_iface_callback_count(completion) != 0;
}

static inline int
ps5_iface_private_hook_enter(struct iface_clone_extension_v1 *extension)
{
    if (!extension ||
        __atomic_load_n(&extension->magic, __ATOMIC_ACQUIRE) !=
            IFACE_CLONE_EXTENSION_MAGIC)
        return 0;
    __atomic_add_fetch(&extension->active, 1u, __ATOMIC_ACQ_REL);
    return 1;
}

static inline void
ps5_iface_private_hook_leave(struct iface_clone_extension_v1 *extension)
{
    if (!extension)
        return;
    __atomic_sub_fetch(&extension->active, 1u, __ATOMIC_ACQ_REL);
}

/* A private-vector hook is safely torn down only when the one owned user
 * trigger has returned to user mode AND the runtime has joined that sibling.
 * A counter alone cannot rule out a callback pointer fetched before entry.
 * All other user runtime threads are parked until this function completes. */
static inline int
ps5_iface_private_hook_restore_and_drain(uint64_t text_base,
    volatile uintptr_t *hook_slot, uintptr_t original,
    struct iface_clone_extension_v1 *extension, unsigned timeout_ms,
    unsigned trigger_joined)
{
    int (*pause_sbt)(const char *, int64_t, int64_t, int) =
        (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
        (text_base + PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET);
    if (!text_base || !hook_slot || !extension || !trigger_joined ||
        !timeout_ms || timeout_ms > 30000 ||
        __atomic_load_n(&extension->magic, __ATOMIC_ACQUIRE) !=
            IFACE_CLONE_EXTENSION_MAGIC)
        return 0;
    __atomic_store_n(hook_slot, original, __ATOMIC_RELEASE);
    for (unsigned elapsed = 0; elapsed < timeout_ms; ++elapsed) {
        if (__atomic_load_n(&extension->active, __ATOMIC_ACQUIRE) == 0)
            return 1;
        (void)pause_sbt("iface hook", (int64_t)(UINT64_C(1) << 32) / 1000, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
    }
    return __atomic_load_n(&extension->active, __ATOMIC_ACQUIRE) == 0;
}

#if defined(PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET) && \
    defined(PS5_BINDING_KIMPORTS_FREE_TEXT_OFFSET) && \
    defined(PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET) && \
    defined(PS5_BINDING_HELPERS_M_WAITOK_VALUE)
struct malloc_type;

/* Each callback owner is at most 256 B and stays allocated after handler
 * publication, even on success; free is for pre-publication failure only. */
static inline void *
ps5_iface_callback_alloc(uint64_t text_base, uint64_t data_base, size_t bytes)
{
    void *(*allocate)(size_t, struct malloc_type *, int) =
        (void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
        (text_base + PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET);
    struct malloc_type *type = (struct malloc_type *)(uintptr_t)
        (data_base + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET);
    unsigned char *state;
    if (!text_base || !data_base || !bytes || bytes > 256 ||
        (uintptr_t)type < data_base)
        return NULL;
    state = allocate(bytes, type, PS5_BINDING_HELPERS_M_WAITOK_VALUE);
    if (state)
        for (size_t i = 0; i < bytes; ++i)
            state[i] = 0;
    return state;
}

static inline void
ps5_iface_callback_free(uint64_t text_base, uint64_t data_base, void *state)
{
    void (*release)(void *, struct malloc_type *) =
        (void (*)(void *, struct malloc_type *))(uintptr_t)
        (text_base + PS5_BINDING_KIMPORTS_FREE_TEXT_OFFSET);
    struct malloc_type *type = (struct malloc_type *)(uintptr_t)
        (data_base + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET);
    if (state)
        release(state, type);
}
#endif

#endif
