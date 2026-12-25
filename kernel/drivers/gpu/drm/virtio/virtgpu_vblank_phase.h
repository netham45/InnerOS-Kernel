/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VIRTGPU_VBLANK_PHASE_H
#define VIRTGPU_VBLANK_PHASE_H

/* Most recent point on the VideoOut grid, never a timestamp in the future.
 * A missing anchor returns zero so the caller can use its local timer. */
static inline u64 virtio_gpu_vblank_last(u64 anchor, u64 now, u64 period)
{
	if (!anchor || !period || anchor > now)
		return 0;
	return anchor + (now - anchor) / period * period;
}
/* A VideoOut stamp on the grid of the guest's mode.  A mode at a fraction of the display's rate (59.94 of 119.88 Hz) has a slot
 * at every second refresh only: a flip at the refresh between two slots is moved back to the slot before it, or the grid would
 * jump half a period each time.  A mode whose rate the display's is no multiple of (75 of 119.88 Hz) keeps its own grid,
 * `counted`.  Unknown display rate, or a mode as fast as the display: the stamp itself. */
static inline u64 virtio_gpu_vblank_on_grid(u64 stamp, u64 counted, u64 period, u64 display)
{
	u64 slots, off, ahead;

	if (!stamp || !display || period < display + display / 4)
		return stamp;
	slots = (period + display / 2) / display;
	off = slots * display > period ? slots * display - period : period - slots * display;
	if (off > display / 8)
		return counted;
	if (stamp >= counted) {
		ahead = (stamp - counted + display / 2) / display % slots;
	} else {
		ahead = (counted - stamp + display / 2) / display % slots;
		ahead = ahead ? slots - ahead : 0;
	}
	return stamp - ahead * display;
}
/* The real flip and software timer can report the same vblank with sub-ms
 * jitter. Count it once, but still accept a genuinely later grid slot. */
static inline int virtio_gpu_vblank_should_count(u64 phase, u64 last_counted, u64 period)
{
	return phase > last_counted && phase - last_counted > period / 2;
}
/* If a real flip arrives before its timer IRQ, queue that very slot for
 * immediate timer delivery instead of skipping straight to the next one. */
static inline u64 virtio_gpu_vblank_rearm(u64 phase, u64 last_counted, u64 period)
{
	return phase + (virtio_gpu_vblank_should_count(phase, last_counted, period) ?
			0 : period);
}
/* Move the armed vblank timer onto the VideoOut grid; `candidate` is the first grid slot not yet counted.  Pulling the timer
 * earlier is always safe.  Pushing it later is needed too: the guest mode's period is shorter than the console's refresh
 * (16.6676 against 16.6834 ms), so the armed slot runs ahead of the grid after every flip, and a timer that may only move earlier
 * walks a whole period before it lines up again (a commit phase that rotates against the display).  It is bounded to half a
 * period: a slot further ahead of the candidate belongs to the previous refresh and is left to fire, so repeated notifications
 * cannot starve DRM's armed page-flip events. */
static inline u64 virtio_gpu_vblank_advance(u64 expiry, u64 candidate, u64 period)
{
	return expiry && expiry < candidate && candidate - expiry > period / 2 ? expiry : candidate;
}

/* Capture the armed slot before hrtimer_forward_now() skips overdue slots.
 * A worker can also have rearmed the next (future) expiry while the old
 * callback is running; that callback still owns the preceding slot. */
static inline u64 virtio_gpu_vblank_armed_phase(u64 expiry, u64 now, u64 period)
{
	return expiry > now && expiry >= period ? expiry - period : expiry;
}

/* The page-flip event cannot claim a grid slot not yet accounted for by DRM.
 * A slightly late timer timestamp is still the same VideoOut grid slot. */
static inline u64 virtio_gpu_vblank_event_phase(u64 projected, u64 counted, u64 period)
{
	if (!projected || !counted || !period || counted > projected + period / 2)
		return 0;
	/* A counted time more than half a period behind the latest grid point
	 * is stale (vblank was off or the timer lagged): report the projected
	 * grid point. The caller pairs it with DRM's current count; the time
	 * is still monotonic because it is the latest grid slot (<= now) and
	 * every later counted vblank lands on that slot or a later one. */
	if (counted + period / 2 < projected)
		return projected;
	return counted;
}


#endif
