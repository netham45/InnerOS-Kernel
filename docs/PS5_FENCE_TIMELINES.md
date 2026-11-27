# Separate fence timelines: the flip does not gate rendering (guest virtio-gpu + core)

Owner: Ps5Core.  Status: implemented, core side host-tested (`test_flush_fence_own_timeline`, mutant-checked), guest side compiled into the next blob only (no host test possible for a kernel driver); never run on the console.  Source of the finding: FableReview-2's performance review §0 S1.

## Problem

The stock virtio-gpu driver gives every fence of the device the same dma-fence context (`vgdev->fence_drv.context`): render (execbuffer), transfers, resource creates AND the scanout flush that this guest kernel fences (virtgpu_plane.c, "LKL L4").  `virtio_gpu_fence_event_process` signals every OLDER fence of the context when a newer fence's response arrives, so the device may not answer a later fence of the context before an earlier one.  The core therefore holds every later fenced answer behind a fenced flush that is waiting for its frame to be shown (`tl0` list, `sc_defer_fenced`).  A flip is in flight for ~30 of every 33 ms, so every GL client's command completion waits for the compositor's `done`: `gpu.submit3d_total` 15.7 ms with the display on, 3.0 ms with it off; glmark2 150-180 fps vs 1400 fps.

## Change

Guest (`kernel/drivers/gpu/drm/virtio/`): each output owns a dma-fence context for its flush fences (`output->flip_fence_ctx = dma_fence_context_alloc(1)` in `vgdev_output_init`; `virtgpu_plane.c` allocates the flush fence on it).  `virtio_gpu_fence_alloc` sets `emit_fence_info` for any context other than the device-wide one, so the flush command carries `VIRTIO_GPU_FLAG_INFO_RING_IDX` (ring 0).  The flip event, its pacing and the 10 s timeout of the commit tail are unchanged.

Core (`dev_gpu_scanout.c`): a fenced flush WITH ring info is not put on the device-wide fence-order list (`sc_flush_on_tl0`): it is answered when its frame was shown (`flush_complete` -> `job_resp`, echoing flags, fence id, ctx 0, ring 0) and holds no other answer.  A flush WITHOUT ring info (an older guest) keeps the old behaviour, including its place in the list from the moment it is parked (see below).

## How ordering stays correct

* Guest: a dma-fence context only orders its own fences.  The flip's fence signals when the flip's response arrives (id match); nothing else of the device-wide context is signalled by it and it is signalled by nothing else.  The flip event is still sent from the flush fence's completion, so a commit still completes when its frame was shown.
* Device: the property "the frame is shown only after every stream that preceded the flush ran" does not depend on fence order at all: it is the writer snapshot + `sc_wait_writers` (and, since this blob, `flush_hold_ctx`: a flush parks behind its writers' parked streams).  Nothing in that mechanism is a fence of the device-wide timeline.
* Rendering vs. flip: before, a render fence N+1 was answered only after flip N; now it is answered when its render completed.  No guest code can depend on the old coupling: the render fence of the client never told the client anything about the flip.
* Render fences among themselves keep the device-wide context (and the core's per-ring in-order answers), so their relative order is unchanged.  The early-signal hazard between render fences of different processes (a newer context's answer signalling an older one's fence) is NOT changed here; it is fixed by the per-file render timelines below.
* Legacy: a flush without ring info and a render/create fence behind it keep their order (the old hold), now also when the flush was parked behind its writers (`sc_flush_enter_tl0`: the flush takes its place in the list when it is parked, so a later fence cannot overtake a flush that has not run yet).

## Evidence needed on the console (A/B)

glmark2 with the display on: `ft gpu.submit3d_total` avg should fall from ~15 ms to ~3 ms and the fps from 150-180 to several hundred; `ps5: gpu fences window ... held: tl0=` (FENCE_TRACE) should stay 0 while a flip is in flight.  If the flip event stops arriving (a guest hang in the commit tail), the first suspect is the flush response's flags: `gpu virgl submit`-class counters do not cover it; the host test pins the response shape.

## Tests

`python3 tests/core_gpu_host.py --only flush_fence_own_timeline` (ring-flagged flush: the later create is answered while the flip is pending and the flip completes; legacy flush: the create is held), `--only flush_parked_writers`.

## Per-file render timelines (the corrupted-frames fix, blob hwgl14s)

Evidence (R25, hwgl14q, Superposition windowed in KWin at 60 fps): `console-capture-latest.mkv` shows ~0.6 corrupted frames per second, each ONE frame (neighbours clean and identical to each other), the whole Superposition window area filled with random-colour blocks of 4x4 guest pixels (8x8 capture pixels), the desktop around it untouched; the encoder spent 5-15x the bits of its neighbours on exactly those frames, so the pixels were wrong in the source video, not in the capture.  The ring's `ps5: gpu fences window` lines show the cause's precondition: 4 of 50 sampled instants had a pending ring fence OLDER than the last answered one (`oldest_ring_fence=924733`, `last_id=924816`).

Cause: every render fence (execbuffer without a ring) was on the guest's ONE device-wide dma-fence context, and `virtio_gpu_fence_event_process()` signals every OLDER fence of the signalled fence's context.  The device answers per guest context (each virgl context retires when its own GPU work is done), so a fast context's later fence (KWin's composite) is answered while the client's older frame fence is still executing; the guest then signals the client's fence early, KWin (implicit sync) samples the half-rendered buffer.  The stock driver also skips the wait for an in-fence of the "same" context (`virtio_gpu_do_fence_wait`), which is wrong for a device that does not retire fences in order.

Change (guest only, `kernel/drivers/gpu/drm/virtio/virtgpu_submit.c`, the stock file added to the overlay with one block in `virtio_gpu_execbuffer_ioctl`; `virtgpu_drv.h`: `struct virtio_gpu_fpriv::exec_fence_ctx`): an execbuffer without `VIRTGPU_EXECBUF_RING_IDX` allocates (once, cmpxchg) a dma-fence context for its DRM file and uses it with ring 0.  The fence is therefore on its file's own timeline (`emit_fence_info`: INFO_RING_IDX, ring 0, which the core already answers on that context's ring 0), a newer fence of one process can never signal an older fence of another, and an in-fence of another file is really waited for.  No change to the core's answers and no head-of-line hold between contexts (the alternative, answering every fence in device-wide order, would bring S1 back).  Venus (explicit ring) and everything that is not a render fence (creates, transfers, flushes) are unchanged.

Proof counters (core, `LKL_TARGET_GPU_CTX_TRACE`): `ps5: gpu fence timelines legacy=N ringinfo=M inversions=K` (cumulative, with the 15 s window): `legacy` = virgl fences answered WITHOUT ring info, `ringinfo` = with it, `inversions` = a legacy fence answered while an older legacy fence of another context was still pending (a ring head or a stream in flight) = one early-signal hazard.  Expectation on the console with the new guest: `ringinfo` grows by the render fences, `legacy` stays at the few non-render ones, `inversions=0`; with the old guest (hwgl14q) the same line counts the hazard (R25 had it 8 % of the sampled instants).

Test: `python3 tests/core_gpu_host.py --only fence_timelines` (two contexts, the newer fence retires first: without ring info the core's answer is counted as an inversion, with ring info it is not, and in both cases the device answers it at once and the older one later; mutant: reversing the older-than comparison fails).  The guest change itself cannot be host-tested (kernel driver); the console shows it in the counters above and in the capture (no corrupted frames).
