/* Host-only test of the guest's VideoOut phase arithmetic; run by tests/gpu_display_host.py.
 * cc -std=c11 -Wall -Wextra -Werror tests/virtgpu_vblank_host.c -o /tmp/virtgpu-vblank && /tmp/virtgpu-vblank */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t u64;
#include "../kernel/drivers/gpu/drm/virtio/virtgpu_vblank_phase.h"

/* Model the DRM atomic helper's synthetic flip_done event while exercising
 * the driver's actual phase helpers. A failed drm_crtc_vblank_get sends
 * immediately; successful acquisition requires a timer IRQ. */
struct flip_commit {
    int vblank_get_ok;
    int timer_running;
    int event_present;
    int armed;
    int done;
    u64 last_counted;
    u64 expiry;
};

static void flush_without_frame(struct flip_commit *commit)
{
    if (!commit->event_present)
        return;
    if (!commit->vblank_get_ok) {
        commit->done = 1;
        return;
    }
    commit->armed = 1;
}

static void timer_vblank(struct flip_commit *commit, u64 now, u64 period)
{
    u64 first, latest;

    if (!commit->timer_running)
        return;
    first = virtio_gpu_vblank_armed_phase(commit->expiry, now, period);
    latest = virtio_gpu_vblank_last(commit->expiry, now, period);
    if (first <= latest &&
        virtio_gpu_vblank_should_count(latest, commit->last_counted, period)) {
        commit->last_counted = latest;
        if (commit->vblank_get_ok && commit->armed) {
            commit->armed = 0;
            commit->done = 1;
        }
    }
}

static void test_flip_completion_paths(u64 anchor, u64 period)
{
    struct flip_commit active = {1, 1, 1, 0, 0, anchor, anchor + period};
    struct flip_commit get_failed = {0, 0, 1, 0, 0, anchor, anchor + period};
    struct flip_commit no_irq = {1, 0, 1, 0, 0, anchor, anchor + period};
    struct flip_commit no_event = {1, 1, 0, 0, 0, anchor, anchor + period};

    flush_without_frame(&active);
    flush_without_frame(&get_failed);
    flush_without_frame(&no_irq);
    flush_without_frame(&no_event);
    assert(active.armed && !active.done);
    assert(get_failed.done && !get_failed.armed);
    assert(no_irq.armed && !no_irq.done);
    assert(!no_event.armed && !no_event.done);
    timer_vblank(&active, anchor + period, period);
    timer_vblank(&no_irq, anchor + period, period);
    timer_vblank(&no_event, anchor + period, period);
    assert(active.done && !active.armed);
    /* These two states reproduce the 10-second flip_done wait when either
     * the vblank timer doesn't run or setup didn't attach an event. */
    assert(!no_irq.done && !no_event.done);
}

/* The console refreshes at 59.94 Hz, the guest mode's timer runs a little faster, and every flip is notified shortly after it
 * happened.  Once locked, each guest vblank IRQ must fire on the console's grid, exactly once per refresh. */
static void test_grid_follows_videoout(u64 anchor)
{
    const u64 host = 16683350, guest = 16667604, latency = 500000;
    u64 expiry = anchor + 7000000, counted = anchor;
    unsigned slot, fired_total = 0;

    for (slot = 1; slot <= 2400; ++slot) {
        const u64 flip = anchor + slot * host, now = flip + latency;
        u64 proposed;

        while (expiry <= now) {
            if (virtio_gpu_vblank_should_count(expiry, counted, guest)) {
                counted = expiry;
                if (slot > 60) {
                    const u64 off = (expiry - anchor) % host;
                    assert((off < host - off ? off : host - off) < 100000);
                    ++fired_total;
                }
            }
            expiry += guest;
        }
        proposed = virtio_gpu_vblank_rearm(virtio_gpu_vblank_last(flip, now, guest), counted, guest);
        expiry = virtio_gpu_vblank_advance(expiry, proposed, guest);
    }
    assert(fired_total >= 2338 && fired_total <= 2341);
}

/* A guest mode on a 119.88 Hz display that flips at any refresh.  At half its rate each guest vblank falls on every second refresh, always the same ones, however the flips lie; at its rate on
 * every one; at a rate the display has no multiple for (75 Hz) the guest's own timer runs undisturbed. */
static void test_fast_display(u64 anchor, u64 guest, unsigned refreshes)
{
    const u64 display = 8341675, latency = 300000;
    u64 expiry = anchor + guest, counted = anchor, last = 0;
    unsigned slot, fired = 0, state = 1;

    for (slot = 1; slot <= 4800; ++slot) {
        const u64 flip = anchor + slot * display, now = flip + latency;
        u64 grid, proposed;

        while (expiry <= now) {
            if (virtio_gpu_vblank_should_count(expiry, counted, guest)) {
                counted = expiry;
                if (slot > 60) {
                    const u64 step = counted - last, want = refreshes ? refreshes * display : guest;
                    const u64 off = (counted - anchor) % (refreshes * display + !refreshes);

                    assert(!last || (step > want - 300000 && step < want + 300000));
                    assert(!refreshes || off < 300000 || refreshes * display - off < 300000);
                    ++fired;
                    last = counted;
                } else {
                    last = counted;
                }
            }
            expiry += guest;
        }
        state = state * 1103515245u + 12345u;
        if (state >> 16 & 1)
            continue;                                       /* nothing new was shown at this refresh */
        grid = virtio_gpu_vblank_on_grid(flip, counted, guest, display);
        proposed = virtio_gpu_vblank_rearm(virtio_gpu_vblank_last(grid, now, guest), counted, guest);
        expiry = virtio_gpu_vblank_advance(expiry, proposed, guest);
    }
    {
        const u64 want = 4740 * display / (refreshes ? refreshes * display : guest);
        assert(fired >= want - 2 && fired <= want + 2);
    }
}

int main(void)
{
    const u64 v = 16666667;
    const u64 anchor = 1000000000;
    test_flip_completion_paths(anchor, v);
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
    assert(virtio_gpu_vblank_advance(0, anchor + v, v) == anchor + v);
    assert(virtio_gpu_vblank_advance(anchor + v, anchor + 2 * v, v) == anchor + v);
    assert(virtio_gpu_vblank_advance(anchor + 2 * v, anchor + v, v) == anchor + v);
    test_grid_follows_videoout(anchor);
    test_fast_display(anchor, 8341640, 1);
    test_fast_display(anchor, 16683350, 2);
    test_fast_display(anchor, 16666667, 2);
    test_fast_display(anchor, 13333333, 0);
    /* a display at the mode's rate, or an unknown one: the stamp is the grid, as before */
    assert(virtio_gpu_vblank_on_grid(anchor + 5, anchor - v / 2, v, 16683350) == anchor + 5);
    assert(virtio_gpu_vblank_on_grid(anchor + 5, anchor - v / 2, 13333333, 16683350) == anchor + 5);
    assert(virtio_gpu_vblank_on_grid(anchor + 5, anchor - v / 2, v, 0) == anchor + 5);
    assert(virtio_gpu_vblank_on_grid(0, anchor, v, 8341675) == 0);
    /* a stamp older than the counted slot, by one refresh: the slot before it */
    assert(virtio_gpu_vblank_on_grid(anchor - 8341675, anchor, v, 8341675) == anchor - 2 * 8341675);
    {
        u64 expiry = anchor + v;
        for (u64 slot = 1; slot < 120; ++slot) {
            u64 notification = anchor + slot * v - 1000;
            u64 proposed = virtio_gpu_vblank_rearm(
                virtio_gpu_vblank_last(anchor, notification, v), anchor + (slot - 1) * v, v);
            expiry = virtio_gpu_vblank_advance(expiry, proposed, v);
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
    assert(virtio_gpu_vblank_event_phase(anchor + v, anchor + v - v / 4, v) == anchor + v - v / 4);
    /* Stale counted time (> half a period old) yields the projected slot. */
    assert(virtio_gpu_vblank_event_phase(anchor + v, anchor, v) == anchor + v);
    assert(virtio_gpu_vblank_event_phase(anchor + 100 * v, anchor, v) == anchor + 100 * v);
    assert(virtio_gpu_vblank_event_phase(anchor + v, anchor + v / 2 + 1, v) == anchor + v / 2 + 1);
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
