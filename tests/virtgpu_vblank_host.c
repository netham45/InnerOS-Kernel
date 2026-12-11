/* Host-only test of the guest's VideoOut phase arithmetic.
 * cc -std=c11 -Wall -Wextra -Werror tests/virtgpu_vblank_host.c -o /tmp/virtgpu-vblank && /tmp/virtgpu-vblank */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t u64;
#include "../kernel/drivers/gpu/drm/virtio/virtgpu_vblank_phase.h"

int main(void)
{
    const u64 v = 16666667;
    const u64 anchor = 1000000000;
    assert(virtio_gpu_vblank_last(0, anchor, v) == 0);
    assert(virtio_gpu_vblank_last(anchor, anchor - 1, v) == 0);
    assert(virtio_gpu_vblank_should_count(anchor + v, anchor, v));
    assert(!virtio_gpu_vblank_should_count(anchor + 300000, anchor, v));
    assert(!virtio_gpu_vblank_should_count(anchor, anchor, v));
    assert(virtio_gpu_vblank_should_count(anchor + 2 * v, anchor + v, v));
    /* A phase notification that wins the race with its timer IRQ queues
     * that slot immediately; one already counted queues the next slot. */
    assert(virtio_gpu_vblank_rearm(anchor + v, anchor, v) == anchor + v);
    assert(virtio_gpu_vblank_rearm(anchor + v, anchor + v, v) == anchor + 2 * v);
    assert(virtio_gpu_vblank_rearm(anchor + v + 300000, anchor + v, v) ==
           anchor + 2 * v + 300000);
    /* Continuous VideoOut notifications must not move a pending timer
     * farther into the future and starve a no-flush commit's flip event. */
    assert(virtio_gpu_vblank_advance(0, anchor + v) == anchor + v);
    assert(virtio_gpu_vblank_advance(anchor + v, anchor + 2 * v) == anchor + v);
    assert(virtio_gpu_vblank_advance(anchor + 2 * v, anchor + v) == anchor + v);
    {
        u64 expiry = anchor + v;
        for (u64 slot = 1; slot < 120; ++slot) {
            u64 notification = anchor + slot * v - 1000;
            u64 proposed = virtio_gpu_vblank_rearm(
                virtio_gpu_vblank_last(anchor, notification, v), anchor + (slot - 1) * v, v);
            expiry = virtio_gpu_vblank_advance(expiry, proposed);
            assert(expiry <= anchor + slot * v);
            expiry = anchor + (slot + 1) * v; /* timer fired; callback rearmed */
        }
    }
    /* The callback may run after N+1 even though N was armed. One precise
     * timestamp lets pinned drm_update_vblank_count() advance all elapsed
     * periods in one call (max_vblank_count=0, framedur_ns=period). */
    assert(virtio_gpu_vblank_armed_phase(anchor + v, anchor + 2 * v + 1, v) ==
           anchor + v);
    assert(virtio_gpu_vblank_should_count(anchor + 2 * v, anchor, v));
    assert((anchor + 2 * v - anchor + v / 2) / v == 2); /* one IRQ, +2 */
    assert(virtio_gpu_vblank_armed_phase(anchor + 2 * v, anchor + v + 1, v) ==
           anchor + v);
    {
        /* Model the timer's one drm_crtc_handle_vblank() and the pinned
         * drm_update_vblank_count() timestamp fallback (no hw counter). */
        const u64 latest = anchor + 30 * v;
        u64 drm_count = 42, counted_time = anchor;
        unsigned event_calls = 0;
        if (virtio_gpu_vblank_should_count(latest, counted_time, v)) {
            drm_count += (latest - counted_time + v / 2) / v;
            counted_time = latest;
            event_calls++;
        }
        assert(drm_count == 72 && counted_time == latest && event_calls == 1);
    }
    assert(virtio_gpu_vblank_last(anchor, anchor, 0) == 0);
    assert(virtio_gpu_vblank_last(anchor, anchor + v - 1, v) == anchor);
    assert(virtio_gpu_vblank_last(anchor, anchor + v, v) == anchor + v);
    assert(virtio_gpu_vblank_last(anchor, anchor + 600 * v + 9000000, v) == anchor + 600 * v);
    /* A flip before the timer uses DRM's previous counted grid slot, not
     * the newer VideoOut phase with the previous slot's sequence. */
    assert(virtio_gpu_vblank_event_phase(anchor + v, anchor, v) == anchor);
    assert(virtio_gpu_vblank_event_phase(anchor + v, anchor + v, v) == anchor + v);
    assert(virtio_gpu_vblank_event_phase(anchor + v, anchor + 2 * v, v) == 0);
    assert(virtio_gpu_vblank_event_phase(anchor + v, 0, v) == 0);
    /* A late flush answer never becomes a new vblank or re-phases the grid. */
    for (u64 i = 1; i < 120; ++i) {
        const u64 answer = anchor + i * v + 10000000;
        assert(virtio_gpu_vblank_last(anchor, answer, v) == anchor + i * v);
    }
    puts("virtgpu vblank phase: PASS");
    return 0;
}
