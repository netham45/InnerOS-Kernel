# 05 — Display: how a Linux app gets pixels on the screen

Question: a Linux desktop (KWin, Xorg, gamescope or a framebuffer console) draws. How do those pixels reach the TV? Paths are relative to `~/lkl-kernel`; `W/` = `~/ps5_wayland`. Conventions: [README](README.md). Vulkan/GL command transport is [06-vulkan](06-vulkan.md); this page covers *KMS scanout and presentation*.

The one-sentence answer: **the guest sees a virtio-gpu PCI device; when its driver flushes a scanout, the core copies the damaged rectangle into a buffer it owns and shows it as a fullscreen Wayland client of the frontend compositor `ps5wl`, which composites it onto PS5 VideoOut.** There is no zero-copy path from Linux to VideoOut.

## Data flow

```mermaid
flowchart LR
  subgraph LUS["Linux userspace"]
    KW["KWin, Xorg, gamescope, fbcon"]
  end
  subgraph IOS["InnerOS kernel subsystem"]
    DRM["Linux DRM virtio-gpu driver (L4 paced flips)"]
    DEV["Core device: emulated PCI, controlq and cursorq"]
    SC["sc_pump: copy damaged rectangle"]
    PRES["Presenter: in-kernel Wayland client, 3 wl_shm buffers"]
  end
  subgraph FE["GameOS frontend"]
    GPUD["ps5wl-gpud (renderer: 2D mirror texture, 3D resources)"]
    WL["ps5wl compositor"]
    VO["VideoOut scanout buffers"]
  end
  KW -->|"DRM ioctls, page flip"| DRM
  DRM -->|"virtio commands"| DEV
  DEV --> SC
  SC --> PRES
  KW -.->|"2D dumb buffer in guest RAM (Venus-only: read directly)"| SC
  KW -.->|"virgl mode: TRANSFER_TO_HOST_2D uploads into a mirror texture"| GPUD
  GPUD -.->|"boxed vtest GET by the readback executor"| SC
  PRES -.->|"wl_shm pool, SCM_RIGHTS"| WL
  WL -.->|"composited frame"| VO
  WL -->|"frame callback, buffer release"| PRES
```

Three source kinds feed `sc_pump`: a **2D dumb buffer** (read straight from guest RAM when no virgl renderer is attached, or read back from its host mirror texture when one is), a **blob scanout** (host3D shared memory mapped into the core), and a **virgl 3D scanout** (read back from the renderer). Solid arrows are control; dashed are pixels. This page cites the committed tree (`HEAD` 1b66b526a, GPU series through commit 3ad50d0a); the shared working tree's `core/dev` can lag it, and an earlier draft of this page that said there was no 2D mirror was a stale-worktree reading.

## Sequence: one frame

```mermaid
sequenceDiagram
    autonumber
    participant A as Linux compositor (KWin or Xorg)
    participant D as Guest virtio-gpu driver
    participant G as Core lkl-gpu worker
    participant P as Presenter (dev_gpu_wl)
    participant W as ps5wl compositor
    participant V as VideoOut

    A->>D: atomic commit with page flip
    D->>G: SET_SCANOUT, then RESOURCE_FLUSH (fenced) on controlq
    G->>G: merge with queued flushes, hold fence
    G->>G: sc_wait_writers: wait for the writer contexts' fences captured at flush
    G->>G: sc_pump: copy blob rows or guest-backing rows, or hand a boxed GET to the readback executor
    G->>G: sc_readback_done consumes the executor result, converts rows into the presenter buffer
    G->>P: present: attach, damage_buffer, frame, commit
    P->>W: wl_surface.commit (shm buffer)
    W->>V: composite on the PS5 GPU, sceVideoOutSubmitFlip
    V-->>W: flip event (equeue)
    W-->>P: frame callback and buffer release
    P-->>G: frame done, retire buffer
    G-->>D: complete the flush fence, raise IRQ
    D-->>A: page-flip event, next frame may start
```

## How each piece works

**Emulated PCI.** `dev_vpci.c` presents a modern virtio GPU `1af4:1050` on bus 0 devfn 0 with INTx (no MSI). BAR0 holds common config, ISR, device config and queue notify; BAR2/3 exposes the host-visible blob region (region 1) (`core/dev/dev_vpci.c:2-19`; `core/dev/dev_iomem.c:71-84`; `HEAD:core/dev/dev_gpu.h:6-16`). Controlq (0) and cursorq (1) have 256 entries each. A guest notify only enqueues work; the `lkl-gpu` worker does all processing, `lkl-gpu-bell` forwards kqueue readiness, and completion updates the used ring and raises a deferred LKL IRQ (`HEAD:core/dev/dev_gpu.h:73-78`; `core/dev/dev_virtio.c:5-16`). Neither the commands nor the presenter buffers run on the LKL CPU lease; only the independent vtest GET and its private staging buffer run on a dedicated scanout-readback executor thread (`HEAD:core/dev/dev_gpu_scanout.c:2-4,440-462`).

**Guest driver changes.** The kernel driver is the stock virtio-gpu plus small changes: fenced context-init failure is reported synchronously, blob mappings never get execute permission (`HEAD:kernel/drivers/gpu/drm/virtio/virtgpu_vram.c:66-69`), a separate renderer resource id supports Venus, every primary-plane flush is fenced and `virtio_gpu_flip_done()` signals the page-flip event when the core completes the flush, and a custom `virtio_gpu_commit_tail()` waits for that flip (`kernel/drivers/gpu/drm/virtio/virtgpu_ioctl.c:45-49`; `virtgpu_drv.h:98-100`; `virtgpu_display.c:54-60,187-190,452-472`). An optional software vblank (`virtio_gpu.vblank=1`) is default-off and re-phases on each flip completion (`docs/PS5_SYSCALL_TIMING.md:214-218`). Net effect: KMS page flips are on the presenter's, that is VideoOut's, timeline.

**2D sequence.** `RESOURCE_CREATE_2D` (BGRA/BGRX 8888 only) → `ATTACH_BACKING` → `TRANSFER_TO_HOST_2D` → `SET_SCANOUT` → `RESOURCE_FLUSH`. Two modes exist, selected by whether virgl is enabled on the device (`config[12] == 3`, three capsets):

- **Venus-only (default PS5 BOOT profile).** `TRANSFER_TO_HOST_2D` is only validated (rect, offset, backing bounds). The guest backing *is* the resource and `RESOURCE_FLUSH` reads the damaged rectangle from it (`HEAD:core/dev/dev_gpu_scanout.c:10-12`; `HEAD:core/dev/dev_gpu.c:1620-1630`, where a 2D `CTX_ATTACH_RESOURCE` is refused "Venus-only path is unchanged").
- **Virgl enabled (QEMU semantics).** A 2D GEM resource attached to a virgl context gets a lazily created host texture mirror on the device's anchor connection (`gpu_virgl_mirror_create`, `PIPE_TEXTURE_2D`, render-target|sampler|scanout|shared; a resource created before a server answers is mirrored later) (`HEAD:core/dev/dev_gpu_virgl.inc:157-205`; `HEAD:core/dev/dev_gpu.c:1631-1658`). Initial backing and each `TRANSFER_TO_HOST_2D` rectangle are PUT to the renderer in chunks of at most 1 MiB of checked backing (`HEAD:core/dev/dev_gpu_virgl.inc:207-215`; `HEAD:core/dev/dev_gpu_scanout.c:1052-1062`). A flush of such a resource snapshots every attached writer context's ring-0 fence, waits for exactly those fences (`sc_wait_writers`), then reads the damaged pixels back from the mirror instead of stale guest backing. If the renderer is lost the scanout falls back to guest backing (`guest_fallback`, "dumb RAM survives renderer/connection loss") (`HEAD:core/dev/dev_gpu_scanout.c:370-390,693-760`).

The header comment of `dev_gpu_scanout.c` still describes only the validation-only behaviour; the code and `docs/KERNEL_LKL_SCANOUT.md:33-35` are authoritative.

**Pacing.** One presenter frame is in flight. Flushes arriving meanwhile merge (damage union) and all complete together at that frame's callback; a 200 ms timeout completes a frame whose callback never arrives (hidden surfaces throttle callbacks) (`HEAD:core/dev/dev_gpu_scanout.c:2-31`; `HEAD:core/dev/dev_gpu_wl.c:2-34`). Ring-less fences cannot overtake an earlier held flush.

**Cursor.** The cursorq `UPDATE_CURSOR` reads a ≤64×64 ARGB image from guest backing at update time; `MOVE_CURSOR` only changes position, and the cursor is sent to the compositor as the `wl_pointer` cursor surface (`HEAD:core/dev/dev_gpu_scanout.c:2-31`; `HEAD:core/dev/dev_gpu_wl.c:31-34`; `docs/KERNEL_LKL_SCANOUT.md:13`).

**The presenter is a Wayland *client*, not a proxy.** `dev_gpu_wl.c` connects over AF_UNIX (`/system_tmp/wayland-0` in the PS5 BOOT profile), discovers globals, creates one fullscreen `xdg_toplevel`, acks configure, then marks the connector connected. Three buffers share one `wl_shm` pool created locally (`shm_create` + `shm_map` in the core) and the same object is passed to the compositor with `wl_shm.create_pool` over SCM_RIGHTS, so the core's one copy is the only copy before the compositor; present order is attach → damage_buffer → frame → commit, retired by frame callback and buffer release (`HEAD:core/dev/dev_gpu_wl.c:2-34`; `ps5/app/ps5wl_boot_core.c:9-16,26-30,56-61`). Loss of the compositor unplugs the connector and retries after 0.5 s doubling to 5 s (`HEAD:core/dev/dev_gpu_wl.c:21-25`).

**Blob and 3D scanout.** `SET_SCANOUT_BLOB` maps the blob's host3D shared-memory object (`fget` + `shm_map`, never LKL pages) and `sc_pump` copies damaged rows (any pitch/offset) into the presenter buffers: one copy per frame, not zero-copy (`HEAD:core/dev/dev_gpu_scanout.c:671-676,1162-1236`; `docs/KERNEL_LKL_SCANOUT.md:31`). A virgl 3D scanout (or a mirrored 2D resource) is read back asynchronously: the worker prepares an independent vtest connection with `gpu_virgl_readback_prepare` (an `ATTACH_GLOBAL` reference pins the server resource), publishes a boxed GET with `rb_state = 1` and kicks the executor; `sc_readback_main` runs `vt_virgl_xfer(..., readback=1)` into private staging, sets `rb_state = 2` and wakes the worker, which validates source generation and binding, converts flipped/foreign-format rows and commits the presenter buffer (`HEAD:core/dev/dev_gpu_scanout.c:440-462,693-731`; `HEAD:core/dev/dev_gpu_virgl.inc:814-830`). Other GPU commands are not blocked during the GET (`docs/KERNEL_LKL_SCANOUT.md:33`).

**Who owns the screen.** `ps5wl` owns VideoOut. `output_commit()` locks the completed render buffer, calls `sceVideoOutSubmitFlip()`, the equeue flip event wakes a waiter, a pipe signals `flip_ready()`, which switches the displayed buffer and sends presentation feedback and the next frame callback; the render pass CPU-waits its timeline before commit (`W/compositor/src/backend/ps5/backend.c:206-225,283-345,382-418`).

**Input travels the opposite way.** The presenter forwards the compositor's evdev keyboard and pointer events into virtio-input; gamepad and the two-contact touchpad use bounded `LKL_BRIDGE_A_INPUT` batches, gated on the guest being running and focused (`core/dev/dev_gpu_wl.c:31-33`; `core/dev/dev_input.c:2-16`; `W/compositor/src/ps5wl.c:540-554`; `W/compositor/src/session_ps5.c:1659-1674`).

**Two other display routes exist and are different mechanisms.** `core/frame` implements `FRAME_READ` for an RFB presenter: bound DRM ioctls find a dumb framebuffer, mapping leases expose RAM pages, and hashes advance a frame sequence; it is not the Wayland presenter (`core/frame/lkl_frame.h:2-23`). A separate post-BOOT *bridge* exposes the outer Wayland socket inside the guest at `/run/lkl-bridge/wayland-0` (`ps5/app/ps5wl_boot_core.c:492-510`).

BOOT configures 1920×1080@60, vtest `/system_tmp/ps5wl-gpu-0`, presenter `/system_tmp/wayland-0` and sound `/system_tmp/pulse/native` (`ps5/app/ps5wl_boot_core.c:26-30,56-61`).

## Doc status

`docs/KERNEL_LKL_SCANOUT.md` matches the committed code (lazy 2D mirror, exact prior-writer fence snapshots, asynchronous dedicated reader). Stale pieces: the header comment of `core/dev/dev_gpu_scanout.c:10-12` (still says transfers are validation-only) and `W/README.md:22-25` ("LKL integration" listed as not yet). I initially read an older working tree of `core/dev`, concluded there was no mirror, and was corrected: the authority for `core/dev`, `core/entry`, `kernel/arch/lkl` here is `git show HEAD:<path>`.

## Evidence and what is not verified

A console screenshot of the Kubuntu Plasma desktop with a rendering `vkcube` window exists (`artifacts/ps5-loader-review/g25-hwgl11-r4s-vkcube.png`; see [06](06-vulkan.md#evidence-and-what-is-not-verified)), so the whole chain from KWin to VideoOut has produced pixels on a console. Not verified by me: audible output, long-run stability, and any per-frame timing beyond the profile numbers in `docs/PS5_SYSCALL_TIMING.md:158-160`. `W/gpu-server/DESIGN.md:1-27` predates implementation; `W/README.md:22-25` still says LKL integration is pending although `W/compositor/src/session_ps5.c:1231-1234` has the session code.
