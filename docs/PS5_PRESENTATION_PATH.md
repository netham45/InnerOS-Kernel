# The presentation path: today's readback vs zero-copy scanout (design note, no code)

Question (Main): every displayed 1080p frame is read back from gpud (TRANSFER_GET, ~8 MB) through the core and re-uploaded by the compositor into VideoOut; there is no per-frame timeline explaining the earlier ~30 fps presentation cap. Compare (a) today's readback and (b) zero-copy scanout.

## What already exists (answers "no per-frame timeline")

A per-frame scanout timeline is already in the core and has never been run on the console: `-DLKL_GPU_TIMELINE=1` (default off, `core/target/ps5/ps5_gtl.c`, `GTL_*` hooks in `dev_gpu_scanout.c`, documented in docs/PS5_FIRST_CORE_RUN.md "scanout frame timeline"). One ring line per presented frame inside 300-frame windows (first at frame 120, then every 4000 frames, at most 4 windows per boot):
`ps5: gtl n= t= arr= busy= blk= wait= wake= rb= pick= cp= pr= fd= gap= iv=` = commit time, flushes merged, why the pump waited, first-flush-arrival -> pump start (`wait`), pump -> readback executor began (`wake`), the GET transfer (`rb`), readback done -> worker picked it up (`pick`), the row copy into the presenter buffer (`cp`), the presenter commit call (`pr`), **commit -> compositor frame callback (`fd`)**, previous callback -> this frame's first flush (`gap`), previous commit -> this commit (`iv`), plus a per-window interval histogram. All microseconds of the console's CLOCK_MONOTONIC (the host log's `[N ms]` clock). So the guest flush -> readback done -> commit -> flip chain is covered except the compositor's own work after the frame callback; WineVenus can log its VideoOut flip time in the same clock for the last segment. The next blob only needs the knob (`-DLKL_GPU_TIMELINE=1`) in its recipe: no new core code.

## (a) Today

Per displayed frame (core/dev/dev_gpu_scanout.c): guest RESOURCE_FLUSH of a virgl 3D (or 2D-mirror) resource -> `sc_pump` (writer fences first) -> a dedicated readback executor opens/uses one vtest connection (ATTACH_GLOBAL of the resource, `TRANSFER_GET`, UNREF) -> `sc_readback_done` (worker) copies the rows into the presenter's buffer with the format swizzle (`sc_copy_pixel_row`) -> `present()` = the Wayland commit -> the compositor copies/uploads into its VideoOut buffer and flips -> its frame callback retires the guest's fence. **Strictly serial: one frame in flight**; the next flush's readback only starts after the previous frame's callback.

Measured pieces (P-run rings): readback 3 ms average at ~3 MB damage per frame (`gpu sc window ... readback_avg_ms=3`, `avg_kb_frame=3072`), ~7 ms for a full 1080p BGRA frame (8.3 MB; N-run: 953 MB in 907 ms over 115 frames); the row copy is a CPU memcpy/swizzle of the same bytes (order of 1-3 ms per 8 MB, unmeasured: that is `cp` in the timeline); `gpu.present` (commit) is sub-millisecond; the compositor-side upload and the wait for the vblank are in `fd` (unmeasured). With a 16.7 ms vblank period the serial sum readback + copy + commit + `fd` crosses one vblank whenever it exceeds 16.7 ms, and a frame then lands on every second vblank: **30 fps is exactly what a serial pipeline of ~17-33 ms produces**, whatever each stage's own speed. [INFERENCE until a `gtl` ring exists.]

Costs per frame at the native size: 1080p 8.3 MB read + 8.3 MB written + 8.3 MB read by the compositor; 4K (3840x2160 is now allowed) 33 MB each way: a full-frame readback is ~28 ms, so 4K cannot reach 60 fps with readback at all, only with a small damage rectangle.

### Cheap improvements inside (a) (core only, no new interfaces)

1. Pipeline instead of serialize: `GPU_SC_NBUF` is already 3: start frame N+1's readback + copy while frame N waits for its callback (only the commit of N+1 must wait for N's callback). Per-frame cost becomes max(stage) instead of the sum; with readback 7 + copy 2 < 16.7 ms that is 60 fps at 1080p. Needs: the in-flight bookkeeping (`infl_*` vs `rb_*`) to allow a second frame in the readback state; fence order for the guest stays (flush completions in order).
2. Damage-only readback (already there: `rb_copy` = the merged damage) and skipping the copy when the damage is empty.
3. Readback straight into the presenter buffer (skip `sc->rb_pixels` + row copy) when the format needs no swizzle: saves the copy stage (`cp` -> 0).

## (b) Zero-copy scanout

Idea: the guest's scanout resource is a GPU image in gpud (RADV/vrend) allocated from, or exportable to, PS5 direct memory; the compositor imports that memory and either (b1) composites it (a GPU blit/composition into its VideoOut surface, no CPU touch) or (b2) registers it with VideoOut and flips it directly.

Expected per-frame cost: (b1) one GPU pass of ~1 ms at 1080p (~3 ms at 4K), no CPU copies, no readback; frame time = the guest's own render time, the flip rate = vblank; (b2) zero GPU copy, but only if the image's tiling/format is what VideoOut can scan out (RADV optimal tiling is not the PS5 display tiling: very likely a blit is unavoidable, i.e. (b1)).

What it needs:
- gpud: render the guest's scanout-capable resources (virgl 3D resources flagged for scanout, the 2D mirror) into images in exportable direct memory (the DMEM pool machinery of docs/PS5_DMEM_BLOB_POOL.md already gives kind-1 direct-memory slices for Venus blobs and 13i virgl backing; a GPU IMAGE needs a Vulkan allocation bound to such memory, not just backing), plus a way to say "resource N is now consistent": a completion signal for the guest's fence instead of the readback completing it.
- vtest protocol (core <-> gpud): a new request "SCANOUT_EXPORT resource -> {pool handle, offset, pitch, format, modifier/tiling, size}" and a release; the core keeps the same refusal conventions as RESOURCE_CREATE_BLOB.
- core: a new scanout source kind "host image": `sc_pump` skips the readback + copy and hands the presenter `{handle, offset, damage}`; the fence completes on the compositor's frame callback as today. The serial-pipeline fix (a.1) is still needed for fence ordering.
- presenter protocol (core is a client of the compositor's Wayland socket today): a buffer type that carries the direct-memory handle instead of a shm buffer (a wl_buffer from a new `ps5_direct_buffer` object, or a private protocol), including release events so the guest image is not rewritten while the compositor samples it.
- compositor (WineVenus): import the handle into its GPU context (a texture over that memory), blit/composite it into the VideoOut buffer, retire the frame callback after the flip; or, for (b2), register the memory as a VideoOut buffer.

Risks: every moving part is console-untested (importing foreign direct memory into the compositor's GPU context; tiling mismatch; synchronization between gpud's rendering and the compositor's sampling, today provided for free by the readback being a completed transfer); the guest sees the same device (no distro change).

## Recommendation

1. Next blob: add `-DLKL_GPU_TIMELINE=1`; WineVenus logs the VideoOut flip time in the same clock; one GravityMark/desktop window then tells whether the cap is the serial sum (-> a.1 pipelining) or the compositor's own cost (`fd`).
2. If the sum is the cause: implement a.1 (pipelined readback) in the core first: no interface changes, host-testable, and it is what 4K at damage-sized updates needs anyway.
3. (b) is the structural answer for 4K full-frame updates; design its gpud / protocol / compositor pieces together with WineVenus before any core change.
