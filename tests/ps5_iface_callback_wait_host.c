#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

struct malloc_type { int tag; };
static struct malloc_type test_type = { .tag = 7 };
static unsigned allocations, releases, sleeps;
static struct ps5_iface_callback_completion *active;
static struct iface_clone_extension_v1 *hook;
static unsigned clear_hook_on_tick;

static void *fake_allocate(size_t bytes, struct malloc_type *type, int flags)
{
    assert(type == &test_type && flags == 2 && bytes <= 256);
    ++allocations;
    return calloc(1, bytes);
}

static void fake_release(void *pointer, struct malloc_type *type)
{
    assert(type == &test_type);
    ++releases;
    free(pointer);
}

static int fake_pause(const char *, int64_t, int64_t, int);

#define PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET 0
#define PS5_BINDING_KIMPORTS_FREE_TEXT_OFFSET \
    ((uintptr_t)&fake_release - (uintptr_t)&fake_allocate)
#define PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET \
    ((uintptr_t)&fake_pause - (uintptr_t)&fake_allocate)
#define PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET 0
#define PS5_BINDING_HELPERS_M_WAITOK_VALUE 2
#include "../ps5/iface/runtime/callback_wait.h"
static int fake_pause(const char *label, int64_t timeout, int64_t slack, int flags)
{
    assert(label && timeout > 0 && slack == 0 && flags == 0x100);
    ++sleeps;
    if (sleeps == 3 && active)
        ps5_iface_callback_mark(active);
    if (hook && sleeps == clear_hook_on_tick)
        __atomic_store_n(&hook->active, 0u, __ATOMIC_RELEASE);
    return 35;
}

int main(void)
{
    const uint64_t text = (uintptr_t)&fake_allocate;
    const uint64_t data = (uintptr_t)&test_type;
    struct ps5_iface_callback_completion *state =
        ps5_iface_callback_alloc(text, data, sizeof(*state));
    assert(state && allocations == 1 && ps5_iface_callback_count(state) == 0);
    active = state;
    assert(ps5_iface_callback_wait(text, state, 5));
    assert(sleeps == 3 && ps5_iface_callback_count(state) == 1);
    ps5_iface_callback_mark(state);
    assert(ps5_iface_callback_count(state) == 2);
    active = NULL;
    assert(!ps5_iface_callback_wait(text, state, 0));
    assert(!ps5_iface_callback_wait(text, state, 30001));
    assert(ps5_iface_callback_alloc(text, data, 257) == NULL && allocations == 1);
    assert(ps5_iface_callback_alloc(text, data, 65537) == NULL && allocations == 1);
    ps5_iface_callback_free(text, data, state);
    assert(releases == 1);
    state = ps5_iface_callback_alloc(text, data, 256);
    assert(state && allocations == 2);
    ps5_iface_callback_free(text, data, state); /* No handler was registered. */
    assert(releases == 2);
    state = ps5_iface_callback_alloc(text, data, sizeof(*state));
    assert(state && allocations == 3 && ps5_iface_callback_count(state) == 0);
    sleeps = 0;
    assert(!ps5_iface_callback_wait(text, state, 2));
    assert(sleeps == 2 && ps5_iface_callback_count(state) == 0);
    /* A real timed-out callback retains this heap object and its module. This
     * test frees it only because no callback has ever been installed. */
    ps5_iface_callback_free(text, data, state);
    {
        struct iface_clone_extension_v1 extension = {
            .magic = IFACE_CLONE_EXTENSION_MAGIC, .owner = 0x1234
        };
        volatile uintptr_t slot = 0x2222;
        assert(!ps5_iface_private_hook_restore_and_drain(
            text, &slot, 0x9999, &extension, 5, 0));
        assert(slot == 0x2222 && extension.active == 0);
        assert(ps5_iface_private_hook_enter(&extension));
        assert(extension.active == 1);
        ps5_iface_private_hook_leave(&extension);
        assert(extension.active == 0);
        assert(ps5_iface_private_hook_enter(&extension));
        sleeps = 0;
        hook = &extension;
        clear_hook_on_tick = 3;
        assert(ps5_iface_private_hook_restore_and_drain(
            text, &slot, 0x9999, &extension, 5, 1));
        assert(slot == 0x9999 && sleeps == 3 && extension.active == 0);
        slot = 0x2222;
        extension.active = 1;
        clear_hook_on_tick = 0;
        sleeps = 0;
        assert(!ps5_iface_private_hook_restore_and_drain(
            text, &slot, 0x9999, &extension, 2, 1));
        assert(slot == 0x9999 && extension.active == 1);
        hook = NULL; /* A real timeout retains the extension and callback. */
        extension.magic = 0;
        assert(!ps5_iface_private_hook_enter(&extension));
    }
    assert(releases == 3);
    return 0;
}
