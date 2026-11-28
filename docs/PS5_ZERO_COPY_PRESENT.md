# Zero-copy presentation (PS5): gpud image -> compositor -> VideoOut, no readback, no row copy, no wl_shm upload

Status: DESIGN (core protocol proposal; frozen only after WineVenus' RADV import oracle proves a gpud-rendered image can be imported by ps5wl: `compositor/tests/scanout-oracle.c`).
Rule (user, binding): ZERO copies between the app and the display; the readback route (TRANSFER_GET from gpud, `sc_pump` row copy into a presenter buffer, compositor upload) is REMOVED as the PS5
route (clean cutover; it stays only for the FreeBSD tier / the 2D-mirror test presenter). Baseline: docs/PS5_PRESENTATION_PATH.md option (b).

## Objects and lifetime
* **Scanout image** = the gpud-side GPU image of a guest virgl resource that the guest bound with SET_SCANOUT (3D resource). gpud keeps it pinned for as long as an export of it is outstanding.
* **Export** (`SCANOUT_EXPORT`, core -> gpud, on the anchor connection, once per (resource, generation)): gpud answers an opaque 64-bit `handle` (generation << 16 | slot) plus the image description the importer
  needs, in this order (u32 words unless noted): `errno, handle lo, hi, phys_addr lo, hi` (the direct-memory physical address of the image memory), `extent lo, hi` (bytes of the allocation), `alignment`
  (64 KiB for the measured tiled B8G8R8A8 image), `width, height, depth, mip_levels, array_layers, samples, vk_format, vk_usage, vk_flags` (the exact VkImageCreateInfo: ALIAS bit, scanout
  usage), `tiling (optimal/linear/modifier), modifier lo, hi, nplanes, plane0 stride, plane0 offset, plane1 stride, plane1 offset, flags` (bit0 = the layout is the compositor's native scanout layout).
  WineVenus' E1 oracle (compositor/tests/scanout-oracle.c, model import: a 10 MiB host backing imported as optimal-tiled B8G8R8A8 VkImages in two independent RADV devices with
  VK_EXT_external_memory_host + ALIAS bit, 2,073,600/2,073,600 pixels agree; image requirements 8,847,360 B, 64 KiB alignment) shows the import form works for host memory; a native PS5 direct-memory
  proof of a GPU-PRODUCED image: PASSED on the console (g28: a direct PS5 allocation image aliased across two RADV devices, a GPU clear read back as 2,073,600 pixels with 0 mismatches, clean exit; artifacts/ps5-loader-review/g28-zero-copy-e1-foreground-wrapper-1f157101-body-9651.log:1-13). That oracle deliberately allocated/imported a direct image: it is NOT an actual gpud Zink resource and NOT 2D RAMMAP guest pages, and VideoOut composition is not yet proven; the cutover still waits for those. The core never interprets the blob: it forwards it unchanged to the compositor and keeps `handle`.
* **Wire (private vtest, anchor connection):** `GET_PARAM(0x10A4)` -> [valid, value] = 1 iff SCANOUT_EXPORT is implemented and its native proof passed (0x10A2 is SUBMIT_STATUS, 0x10A3 DMEM_BLOB); `0x10B SCANOUT_EXPORT [global id]` ->
  `[errno, N, w0..wN-1]` (N <= 64; w0,w1 = handle lo/hi are the only words the core parses); `0x10C SCANOUT_RELEASE [handle lo, hi]` -> [errno]; `0x10D` is reserved (no fence command).
  A refused export is exactly `[errno, 0]`: it rejects only the scanout binding, without closing the anchor or losing guest contexts. Malformed wire replies remain transport failures.
* **Release** (`SCANOUT_RELEASE [handle]`, core -> gpud) when the scanout is replaced / the resource is unref'd or detached / the anchor is lost / HALT. gpud may free the image only after BOTH its own
  release and the compositor's `image_release` for that handle (reference counted); the core never frees the memory itself.
* **Lifetime rule (the READ fence).** A frame of the image may be read by the compositor from `frame_ready(handle, seq)` until the compositor answers `frame_done(handle, seq)`. The core announces
  `frame_ready` ONLY after the render is complete on the GPU: the guest writers' fences have retired (`sc_wait_writers`: the context ring-0 timeline, completed by gpud's vrend fence callback
  `virgl_write_context_fence`, i.e. GPU completion, the same proof the readback route relied on). SUBMIT_STATUS is NOT used for this: it reports the CPU-side renderer_submit_cmd status, not GPU
  completion. No extra fence command is sent (0x10D is reserved). The guest's RESOURCE_FLUSH (and its fence, if any) is answered when the compositor answers `frame_done` = the flip/composition that read
  the image COMPLETED on VideoOut: the guest cannot start the next frame into a buffer still scanned out (natural backpressure; a guest with several buffers (page flipping) simply alternates exports).
* No copy: `sc_pump` on this route does no readback, no `rb_pixels`, no row copy; damage rectangles are forwarded as hints only.

## Presenter (core <-> ps5wl compositor) private protocol (replaces the shm buffer route)
The core already is a client of the compositor's socket; the zero-copy route uses a private object next to the existing buffer path:
* `image_import(handle, <the export blob>)` when a handle is first used; `image_release_ack(handle)` when the compositor dropped its import (after the core's SCANOUT_RELEASE).
* `frame_ready(handle, seq, damage[])` (core -> compositor); `frame_done(handle, seq)` (compositor -> core) on VideoOut completion; `image_lost(handle)` (compositor -> core) if the import failed
  (the core then fails the guest's flush with an error and logs `gpu scanout import refused`; it never falls back to readback).
The wire encoding (wayland `ps5_direct_buffer` object vs a private fd-less side channel) is WineVenus' decision; the core side is a presenter ops table (`import/ready/release`), host-tested with a fake
presenter.

## Core state machine (dev_gpu_scanout.c)
sc source kind `image`: SET_SCANOUT of a 3D resource on the zero-copy target -> `SCANOUT_EXPORT` (if the server answers non-OK: the SET_SCANOUT fails with ERR_UNSPEC, no readback fallback) ->
`image_import`; RESOURCE_FLUSH -> wait for the context's pending submits to retire -> `frame_ready` -> `frame_done` -> answer the flush. Replacement/loss: `frame_done` never arrives -> on
presenter disconnect or image_lost the flush is completed with an error; the resource's export is released. The 2D-mirror (dumb) resources have no GPU image: on this target they are exported the
same way (gpud mirrors them into an image once per flush; that mirror upload is the guest's own write, not a presentation copy) [OPEN: WineVenus to confirm it supports this].

## Core implementation status (host-tested, inert until enabled)
`LKL_TARGET_GPU_ZC_PRESENT` (0 everywhere today; runtime `gpu_zc_present`): SET_SCANOUT of a virgl 3D resource exports it (`vt_scanout_export`, `sc_zc_bind`), a failing export or a presenter without the
`img_import/img_ready/img_release` ops fails the BIND (ERR_UNSPEC; never a readback); `sc_pump` presents through `sc_zc_pump` AFTER `sc_wait_writers` (the guest writers' ring-0 timeline retired = GPU fence completion:
that is the render-complete proof, so no SCANOUT_FENCE command is sent; 0x10D stays reserved), calls `img_ready(handle, seq, damage)`, and the flushes complete in `gpu_sc_img_done(handle, seq)`; unbind/UNREF/rebind
release the image (`SCANOUT_RELEASE`, `img_release`); an anchor loss drops it with the scanout. Server numbers: GET_PARAM 0x10A4, commands 0x10B/0x10C (0x10A3 is DMEM_BLOB, 0x10A2 SUBMIT_STATUS). Host tests:
`test_zc_present` (fake gpud + test presenter: three fenced frames, no TRANSFER_GET, no pixel copy, refused export / refused import fail the bind and leave nothing live, UNREF releases, anchor loss). The wl
presenter's `img_*` encoding is the compositor's wire (WineVenus) and is NOT implemented yet: enabling the macro before it exists makes SET_SCANOUT fail, so the PS5 default flips to 1 only together with it.
**2D (dumb) scanouts (fbcon, early boot, SDDM/KWin software compositing) are zero-copy too.** The guest's pixels are written by its CPU into guest RAM; the core exports the BO's backing runs to the server
(`SCANOUT_DUMB_BEGIN/RUNS`, GET_PARAM 0x10A4 value 2) which maps them back to back through RAMMAP (whole 16 KiB groups) and shows them as an image; `RESOURCE_FLUSH` = present(seq, damage), TRANSFER_TO_HOST_2D is a
no-op. That requires the runs to be 16 KiB aligned (all but the last a multiple of 16 KiB), which Linux's scattered 4 KiB shmem pages are NOT: the core REFUSES such a bind (`ps5: gpu scanout: dumb resource N cannot be shown
without a copy ... NO OUTPUT`) and **our guest kernel** therefore allocates dumb-BO backing as contiguous chunks: `kernel/drivers/gpu/drm/virtio/virtgpu_object.c` (overlay; `CONFIG_LKL_EXT_USER_QUARTET` = PS5 builds
only, FreeBSD unchanged) gives `params->dumb` non-virgl non-blob BOs a backing of naturally aligned `alloc_pages_exact` chunks of at most the buddy limit (4 MiB; a 1080p BO = 3 runs), rounded up to 16 KiB, handed to the
shmem helper as its page array (mmap / vmap / sg table / put_pages work unchanged); an allocation failure is -ENOMEM (the mode set fails: an honest "no output", never scattered pages). The distro is untouched.

## Presenter wire v1 (core = client in core/dev/dev_gpu_wl.c, compositor = WineVenus; agreed)
One fd-less private global `ps5_zc_scanout` (version 1) on the existing Wayland socket; absent => the SET_SCANOUT of a virgl resource fails (no wl_shm fallback).
* `ps5_zc_scanout.create_image(new_id image, u32 handle_lo, u32 handle_hi, u32 width, u32 height, array<u32> desc)`: desc = the server's export words AFTER the handle (at most 62 words), opaque to the core; width/
  height = the scanout rect. Compositor errors come back asynchronously as `failed`.
* `ps5_zc_image.present(u32 seq, int x, int y, int w, int h)`: the image holds the final frame `seq` (GPU fences retired); damage in scanout coordinates; the core then sends `wl_surface.commit` (no attach, no
  frame callback on this route). One frame in flight: no second present before `done`. `destroy` after the core's SCANOUT_RELEASE.
* events: `done(u32 seq)`: the flip of frame seq (or a later one) completed on the display (the core answers the guest's flush); `failed(u32 reason /* errno */)`: terminal, the core unbinds the scanout, releases the
  image and fails the pending flushes (`ps5: gpu scanout import refused by the compositor`).
* Core behaviour: a flush is NEVER completed without a real flip acknowledgement: a present that is not answered within 2 s (WL_ZC_TIMEOUT_MS) declares the image lost (ring line `scanout image lost`, io_errors++): the scanout is unbound, the pending flushes FAIL, the image is released and destroyed; the guest rebinds. A reconnect re-imports the exported image (the server still
  holds it). Host test `test_wl_zc` (mock compositor with the global): bind, create_image words, present+commit without wl_surface.attach, done-paced flush, a swallowed present (watchdog: image lost, flush fails, rebind works), destroy on UNREF, refused import.

## What is NOT decided here (needs the console import oracle)
Whether RADV can import the PS5 direct-memory range of the image by `(pool handle, offset, size, stride, modifier)` (`VK_EXT_external_memory_host` over a mapped range vs a different handle form), and
whether VideoOut can scan the image directly (b2) or the compositor needs one GPU composition pass into the VideoOut tile (b1). Both fit the protocol above: only the export blob's fields change.

## Image cache across SET_SCANOUT rebinds (F1) and the transient refusal (F2)

The guest rebinds the scanout many times a second during Plasma startup (g44: ~22/s).  One export + one compositor import (8.8 MB mapping) per rebind is what ran the compositor into `failed(35)`.

* **Cache.**  `struct gpu_scanout.zc_ent[GPU_ZC_CACHE = 4]`, keyed by (resource id, rect size).  A bind of a resource that has an entry is free: no export, no `create_image`.  Entries are released (`SCANOUT_RELEASE` to gpud + `ps5_zc_image.destroy`) on UNREF / DETACH of the resource, anchor loss, a terminal presenter failure and LRU eviction (the oldest unbound entry goes when a fifth would be created).  `gpu_zc_cache_max` (default 4; 1 = the old drop-on-rebind behaviour) is a variable only so tests and the first console run can pin it.
* **Presenter.**  `core/dev/dev_gpu_wl.c` keeps one slot per cached image with its own pending present.  A second present on an image whose `done` is outstanding is never sent (`wlp_img_ready` answers `GB_EAGAIN`; the pump keeps the flushes queued and retries when the `done` arrives).  `img_seq` is monotonic across rebinds.  A present unanswered for 2 s (`WL_ZC_TIMEOUT_MS`) still declares that image lost.
* **F2.**  `ps5_zc_image.failed(35)` (EAGAIN: the compositor already holds 8 images) is transient: the bound image is kept, `create_image` is retried with the SAME handle after ~4 ms (at most 8 tries), and the present rides the retry.  Every other reason is terminal (`io_errors++`, image lost, scanout unbound, flushes fail).  A flush never completes without a real `done`.
* **Tests.**  `test_zc_cache` (fake presenter: A/B/A/B rebinds export twice, LRU, UNREF, cache size 1), `test_wl_zc_cache` (real wl presenter + mock compositor with several live images: 12 flips -> 2 `create_image`, 12 presents, never two on a busy image; `failed(35)` twice -> same handle retried, flush completes by `done`, no io_error; UNREF -> destroy).

### Rebind with a frame in flight (fix after hwgl13y: stale display / "3 frames then black")

The guest does NOT pace its flips on the flush completion (virtio-gpu sends the DRM flip event at commit time), so SET_SCANOUT(B) + RESOURCE_FLUSH(B) regularly arrive while the present of the previous image A is still unanswered.  `gpu_sc_img_done` matches the BOUND image only, so A's `done` is (rightly) stale after the rebind, but `infl_idx` (the "a frame is in flight" marker set by the zero-copy pump) was left set: nothing ever cleared it, the pump stayed blocked behind it, B's flushes queued for good and the compositor kept showing the last frame of A (observed: desktop frozen, Superposition window black after ~3 flips, guest X root correct).  `sc_zc_unbind_cur` now clears `infl_idx` whenever it leaves a zero-copy image (rebind, UNREF/DETACH of the bound resource, lost image); the in-flight flushes are completed by the same unbind as before.  A's late `done` only frees A's presenter slot (`gpu_sc_img_idle` pumps the queue behind it).  Tests: `test_zc_cache` (fake presenter: A in flight -> rebind B -> B presents; UNREF of the bound in-flight resource then rebind) and `test_wl_zc_cache` (real wl presenter, mock compositor with a 60 ms done delay); both fail on a mutant without the reset.

