# Zero-copy presentation (PS5): gpud image -> compositor -> VideoOut, no readback, no row copy, no wl_shm upload

Status: stage B cutover implemented for Venus HOST3D SHM blob scanouts; native GPU import and VideoOut acceptance still require console qualification.
Rule (user, binding): ZERO copies between the app and the display; the readback route (TRANSFER_GET from gpud, `sc_pump` row copy into a presenter buffer, compositor upload) is REMOVED as the PS5
route (clean cutover; it stays only for the FreeBSD tier / the 2D-mirror test presenter). Baseline: docs/PS5_PRESENTATION_PATH.md option (b).
The PS5 Wayland presenter no longer allocates a scanout `wl_shm_pool` or
offers a `present` buffer upload. Both `SET_SCANOUT` and
`SET_SCANOUT_BLOB` require an exported image; refusal returns an error and
logs it, never reads/copies the pixels. Headless test presenters retain their
independent buffer implementation.

Venus blobs use `SCANOUT_BLOB_EXPORT (0x111)` on the owning Venus context
socket: `[server_resource_id, framebuffer width, height, stride, offset,
virtio_format, crop x, y, width, height]`. gpud verifies the live context
generation, resource serial, fd backing and view bounds; its 23-word image
descriptor carries the original stride and crop offset. A duplicated backing
fd and the mapped SHM stay pinned by the core and compositor ticket references
until the last imported GPU image/render completes. The compositor imports
this pinned host window as a linear sampled Vulkan image; a nonzero crop
offset uses an explicit linear DRM modifier layout and is refused if RADV
cannot import that exact layout. No staging upload or CPU repacking is allowed.

Shared 8-bit RGBA/BGRA images of Vulkan windows are not linear on the host, whatever the guest is told: VideoOut shows only its own tiled
layout, and the guest's drivers can name no layout but LINEAR. gpud makes them in the display's layout and calls them LINEAR (virglrenderer
patch 0215), notes that with their pages, and exports them like an OpenGL screen buffer: by physical extent when the memory is one piece
(VideoOut flips it, no copy), else by address (one composite). The guest kernel puts such a blob on the primary plane only whole
(`virtio_gpu_plane_atomic_check`). 10-bit images stay linear and are composited.


## Objects and lifetime
* **Scanout image** = a pinned gpud GPU image (VirGL), guest backing window (dumb), or Venus host-allocated SHM blob view. The core holds a generation-bound ticket, never a CPU pixel mapping.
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

## Presenter (core <-> ps5wl compositor)
The existing Wayland socket carries `ps5_zc_scanout.create_image`, `present`,
`done`, `failed`, and image destruction. `image_import/image_ready/img_release`
on the core presenter hand the opaque gpud descriptor through unchanged.
The compositor validates every descriptor word against gpud's live ticket,
imports direct image memory or a pinned host window into Vulkan, and samples
it on the GPU. A successful render/flip completion sends `done`; only then
does the core retire the queued flush and its guest fence. A failed import
marks the image lost and fails its pending flushes. Neither a failure nor a
reconnect can select a SHM presenter buffer.

## Core state machine (dev_gpu_scanout.c)
SET_SCANOUT (VirGL/2D) uses the anchor export; SET_SCANOUT_BLOB (Venus)
uses its owning context's `SCANOUT_BLOB_EXPORT` and remembers the exact
layout/crop and context generation in the image cache. Both bind via
`sc_zc_bind`; when gpud or the presenter refuses, the guest bind fails.
The ordinary `SET_SCANOUT` (0x103) validates the requested rectangle against
the resource bounds, not the advertised display mode or a 3840×2160 pixel
ceiling. A different-size mode or a cropped resource enters the existing
zero-copy export/import route; a genuine export/import failure is reported
as such, never disguised as a bad rectangle.
RESOURCE_FLUSH snapshots prior writer fences and waits for their GPU
completion before `image_ready`, then holds the flush through the
compositor's `done`. Unref and cache eviction release the core ticket;
the compositor's ticket independently pins the image until its in-flight
GPU render is complete. The PS5 Wayland presenter is image-only; the
separate headless test presenter may still use its private framebuffer.

**2D (dumb) scanouts (fbcon, early boot, SDDM/KWin software compositing) are zero-copy too.** The guest's pixels are written by its CPU into guest RAM; the core exports the BO's backing runs to the server
(`SCANOUT_DUMB_BEGIN/RUNS`, GET_PARAM 0x10A4 value 2) which maps them back to back through RAMMAP (whole 16 KiB groups) and shows them as an image; `RESOURCE_FLUSH` = present(seq, damage), TRANSFER_TO_HOST_2D is a
no-op. That requires the runs to be 16 KiB aligned (all but the last a multiple of 16 KiB), which Linux's scattered 4 KiB shmem pages are NOT: the core REFUSES such a bind (`ps5: gpu scanout: dumb resource N cannot be shown
without a copy ... NO OUTPUT`) and **our guest kernel** therefore allocates dumb-BO backing as contiguous chunks: `kernel/drivers/gpu/drm/virtio/virtgpu_object.c` (overlay; `CONFIG_LKL_PS5_SCANOUT_CONTIG` = PS5 builds
only, FreeBSD unchanged) gives `params->dumb` non-virgl non-blob BOs a backing of naturally aligned `alloc_pages_exact` chunks of at most the buddy limit (4 MiB; a 1080p BO = 3 runs), rounded up to 16 KiB, handed to the
shmem helper as its page array (mmap / vmap / sg table / put_pages work unchanged); an allocation failure is -ENOMEM (the mode set fails: an honest "no output", never scattered pages). The distro is untouched.

**Why the scanout views stay on Sony's 16 KiB path (the one exception to the core-owned 4 KiB tables, docs/PS5_OWNED_PAGE_TABLES.md section 6).** Everything else the core maps for guest memory (user projection, RAMMAP windows for guest buffers, kernel aliases) is written into page tables the core owns at 4 KiB granularity.  The dumb-scanout view is different in kind: the compositor (`session_ps5_dumb.c`, `DUMB_PAGE = 0x4000`) hands the BO's pages to the GPU/display through the SDK (`sceKernelMapDirectMemory`), and Sony's GPU grant validates that mapping against its own vm map and its own 16 KiB-granular entries; a window whose PTEs we wrote ourselves is refused by that grant.  So the view must be an SDK mapping, with the SDK's 16 KiB alignment and contiguity rule, and only dumb BOs (scanout buffers) pay for it: Linux's ordinary memory, including every other DRM buffer, is plain scattered 4 KiB pages.

## Presenter wire v1 (core = client in core/dev/dev_gpu_wl.c, compositor = WineVenus; agreed)
One fd-less private global `ps5_zc_scanout` (version 1) on the existing Wayland socket; absent => the SET_SCANOUT of a virgl resource fails (no wl_shm fallback).
* `ps5_zc_scanout.create_image(new_id image, u32 handle_lo, u32 handle_hi, u32 width, u32 height, array<u32> desc)`: desc = the server's export words AFTER the handle (at most 62 words), opaque to the core; width/
  height = the scanout rect: the image's first pixels when the image is larger (a framebuffer that reaches over the display's edge); desc has the image's own size. Compositor errors come back asynchronously as `failed`.
* `ps5_zc_image.present(u32 seq, int x, int y, int w, int h)`: the image holds the final frame `seq` (GPU fences retired); damage in scanout coordinates; the core then sends `wl_surface.commit` (no attach, no
  frame callback on this route). One frame in flight: no second present before `done`. `destroy` after the core's SCANOUT_RELEASE.
  If the core cannot allocate a `destroy` request or sending it fails, it closes
  the Wayland connection instead, so the compositor cannot retain an image
  object indefinitely. Backing retirement still depends on gpud's independent
  image-reference proof. Reconnect reimports retained cached tickets.
* events: `done(u32 seq)`: the flip of frame seq (or a later one) completed on the display (the core answers the guest's flush); `failed(u32 reason /* errno */)`: terminal, the core unbinds the scanout, releases the
  image and fails the pending flushes (`ps5: gpu scanout import refused by the compositor`).
* Core behaviour: a flush is NEVER completed without a real flip acknowledgement, and a late picture is never refused: the flush waits for it. After 2 s without an answer (WL_ZC_TIMEOUT_MS, io_errors++) the compositor gets the image again, as a new image object, with the same frame, unless another image has replaced that frame. A reconnect re-imports the exported image (the server still
  holds it). Host test `test_wl_zc` (mock compositor with the global): bind, create_image words, present+commit without wl_surface.attach, done-paced flush, a swallowed present (shown at the second try), destroy on UNREF, refused import. `test_wl_frame_timeout`: a picture late by 0.6 s and the one behind it are both shown.

## What is NOT decided here (needs the console import oracle)
Whether RADV can import the PS5 direct-memory range of the image by `(pool handle, offset, size, stride, modifier)` (`VK_EXT_external_memory_host` over a mapped range vs a different handle form), and
whether VideoOut can scan the image directly (b2) or the compositor needs one GPU composition pass into the VideoOut tile (b1). Both fit the protocol above: only the export blob's fields change.

## Image cache across SET_SCANOUT rebinds (F1) and the transient refusal (F2)

The guest rebinds the scanout many times a second during Plasma startup (g44: ~22/s).  One export + one compositor import (8.8 MB mapping) per rebind is what ran the compositor into `failed(35)`.

* **Cache.**  `struct gpu_scanout.zc_ent[GPU_ZC_CACHE = 4]`, keyed by (resource id, rect size).  A bind of a resource that has an entry is free: no export, no `create_image`.  Entries are released (`SCANOUT_RELEASE` to gpud + `ps5_zc_image.destroy`) on UNREF / DETACH of the resource, anchor loss, a terminal presenter failure and LRU eviction (the oldest unbound entry goes when a fifth would be created).  `gpu_zc_cache_max` (default 4; 1 = the old drop-on-rebind behaviour) is a variable only so tests and the first console run can pin it.
* **Presenter.**  `core/dev/dev_gpu_wl.c` keeps one slot per cached image with its own pending present.  A second present on an image whose `done` is outstanding is never sent (`wlp_img_ready` answers `GB_EAGAIN`; the pump keeps the flushes queued and retries when the `done` arrives).  `img_seq` is monotonic across rebinds.  A present unanswered for 2 s (`WL_ZC_TIMEOUT_MS`) is sent again with a new image object.
* **F2.**  `ps5_zc_image.failed(35)` (EAGAIN: the compositor already holds 8 images) is transient: the bound image is kept, `create_image` is retried with the SAME handle every ~4 ms until there is room, and the present rides the retry.  Every other reason is terminal (`io_errors++`, image lost, scanout unbound, flushes fail).  A flush never completes without a real `done`.
* **Tests.**  `test_zc_cache` (fake presenter: A/B/A/B rebinds export twice, LRU, UNREF, cache size 1), `test_wl_zc_cache` (real wl presenter + mock compositor with several live images: 12 flips -> 2 `create_image`, 12 presents, never two on a busy image; `failed(35)` 20 times -> same handle retried, flush completes by `done`, no io_error; UNREF -> destroy).

### Rebind with a frame in flight (fix after hwgl13y: stale display / "3 frames then black")

The guest does NOT pace its flips on the flush completion (virtio-gpu sends the DRM flip event at commit time), so SET_SCANOUT(B) + RESOURCE_FLUSH(B) regularly arrive while the present of the previous image A is still unanswered.  `gpu_sc_img_done` matches the BOUND image only, so A's `done` is (rightly) stale after the rebind, but `infl_idx` (the "a frame is in flight" marker set by the zero-copy pump) was left set: nothing ever cleared it, the pump stayed blocked behind it, B's flushes queued for good and the compositor kept showing the last frame of A (observed: desktop frozen, Superposition window black after ~3 flips, guest X root correct).  `sc_zc_unbind_cur` now clears `infl_idx` whenever it leaves a zero-copy image (rebind, UNREF/DETACH of the bound resource, lost image); the in-flight flushes are completed by the same unbind as before.  A's late `done` only frees A's presenter slot (`gpu_sc_img_idle` pumps the queue behind it).  Tests: `test_zc_cache` (fake presenter: A in flight -> rebind B -> B presents; UNREF of the bound in-flight resource then rebind) and `test_wl_zc_cache` (real wl presenter, mock compositor with a 60 ms done delay); both fail on a mutant without the reset.

