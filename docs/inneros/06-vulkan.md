# 06 — Vulkan and GL: how commands reach the PS5 GPU

Question: stock Mesa in the guest issues Vulkan or OpenGL calls. Which components carry them to the PS5 GPU, and where does memory and synchronization cross each boundary? Paths are relative to `~/lkl-kernel`; `W/` = `~/ps5_wayland`. Conventions: [README](README.md). Presenting the result is [05-display](05-display.md); memory windows are [04-memory](04-memory.md#windows-sharing-with-the-frontend).

Guest userspace is unmodified Mesa (25.2.8 in the reference image): **Vulkan uses Venus** (capset 4) and **GL uses virgl** (capsets 1/2, opt-in). The core does not interpret either protocol; it is a *transport* from the guest's virtio-gpu to a vtest socket served by `ps5wl-gpud` inside the foreground app.

## Components and routes

```mermaid
flowchart LR
  subgraph LUS["Linux userspace"]
    VK["Mesa Venus ICD (Vulkan)"]
    GL["Mesa virgl (OpenGL 4.6 with host3d blob)"]
  end
  subgraph IOS["InnerOS kernel subsystem"]
    DRM["Linux virtio-gpu DRM: SUBMIT_3D, blobs, fences"]
    CORE["Core gpu worker: vtest client"]
  end
  subgraph FE["GameOS frontend"]
    GPUD["ps5wl-gpud"]
    VKR["Venus renderer (vkr)"]
    VREND["vrend over Zink"]
    RADV["RADV on the PS5 GPU"]
  end
  VK -->|"ioctl"| DRM
  GL -->|"ioctl"| DRM
  DRM -->|"virtqueue"| CORE
  CORE -->|"AF_UNIX vtest, ctx per capset"| GPUD
  GPUD --> VKR
  GPUD --> VREND
  VKR --> RADV
  VREND --> RADV
```

Capset 4 (Venus) is the default; virgl capsets 1/2 are advertised only with the opt-in (`--gpu-virgl`) and only when the server validates both (`HEAD:core/dev/dev_gpu.h:10-12,18-23`; `HEAD:core/dev/dev_gpu.c:809,878`; `docs/KERNEL_LKL_SCANOUT.md:22`). The server embeds `vkr` for Venus (RADV) and real vrend running over Zink on RADV for GL, with EGL surfaceless initialization and cached capsets; vtest accepts clients on dedicated threads, and gpud is a thread/library of the compositor process, not a separate native process (`W/gpu-server/core/gpud.c:370-391`; `W/gpu-server/vtest/vtest.c:195-197,649-658,2275-2276`; `W/compositor/README.md:65-77,95-103`). A console `glxinfo` shows the whole stack in the guest: renderer string `virgl (zink Vulkan 1.4 (PlayStation 5 GPU (RADV NAVI21) ...`, OpenGL 4.6 core and compatibility profile, Mesa 25.2.8 (`artifacts/ps5-loader-review/g25-hwgl12-r4s3c-glxinfo-B.log`; earlier run `g24-hwgl8c-r4o-glxinfo-B.txt`).

## Sequence: context, submit, fence

```mermaid
sequenceDiagram
    autonumber
    participant M as Guest Mesa (Venus or virgl)
    participant D as Guest virtio-gpu DRM
    participant C as Core lkl-gpu worker
    participant S as gpud vtest server
    participant R as Renderer (vkr or vrend) on RADV

    M->>D: CONTEXT_INIT (capset 4, or 1/2)
    D->>C: CTX_CREATE
    C->>S: connect, CREATE_RENDERER, PROTOCOL_VERSION 4
    C->>S: GET_CAPSET compare, GET_PARAM MAX_TIMELINE_COUNT, CONTEXT_INIT
    M->>D: SUBMIT_3D command stream with fence
    D->>C: virtqueue request, FLAG_FENCE, ring idx
    C->>S: Venus: opaque SUBMIT_CMD2
    C->>S: virgl: split at TRANSFER3D, staging PUSH and PULL around copies
    S->>R: decode and execute
    R-->>S: submission retired
    S-->>C: pipe fd per ring SYNC_WAIT (oldest pending fence)
    C->>C: EVFILT_READ oneshot, complete ordered responses, rearm
    C-->>D: used ring, fence id, IRQ
    D-->>M: fence signalled
```

**Context setup** is connect → `CREATE_RENDERER` → `PROTOCOL_VERSION(4)` → compare `GET_CAPSET` → `GET_PARAM(MAX_TIMELINE_COUNT)` → `CONTEXT_INIT` (`HEAD:core/dev/dev_gpu.h:24-28`). A zero-init `CTX_CREATE` on an ordinary DRM file (first GL use) is treated as a VIRGL v1 context when both virgl capsets are advertised (`docs/KERNEL_LKL_SCANOUT.md:24`).

**Command transport.** Venus `SUBMIT_3D` becomes an opaque `SUBMIT_CMD2`. For virgl the core splits the stream at `TRANSFER3D` (opcode 43) and `COPY_TRANSFER3D` (45), and mirrors guest bytes through bounded staging PUSH/PULL (0x106/0x107); all other bytes go through unchanged (`HEAD:core/dev/dev_gpu.h:29-35,51-53`). The gpu worker is **serial**: in the hwgl6 desktop session a job waited 2.6 ms on average for the single worker (`docs/PS5_SYSCALL_TIMING.md:160`).

**Fences.** A `FLAG_FENCE` command echoes flags, fence id, ctx id and ring idx; a fenced non-submit command completes at once unless earlier fences of *its* ring are pending, then together with the newest of them. Per-ring `SYNC_WAIT` targets the **oldest** pending fence: gpud returns a pipe descriptor, the core watches it with `EVFILT_READ|EV_ONESHOT`, completes every fence of the ring up to the waited sequence in order and re-arms; the header explains why waiting for the newest would deadlock guests that signal a CPU-side dependency after seeing an earlier fence (`HEAD:core/dev/dev_gpu.h:32-35,64-72`; `W/gpu-server/vtest/vtest.c:1853-1856,2337-2371`). The compositor's resource-idle check identifies SHM objects by device/inode and waits for their previously submitted fences.

## Memory crossing the boundary

```mermaid
flowchart TB
  subgraph IOS["InnerOS kernel subsystem"]
    BK["Guest RAM backing (ATTACH_BACKING)"]
    WIN["Host-visible blob window, BAR region 1"]
  end
  subgraph FE["GameOS frontend"]
    SHM["SHM object per host3D blob"]
    VK["Imported as VkDeviceMemory (host pointer)"]
    TEX["vrend source texture"]
  end
  BK -.->|"virgl: TRANSFER3D via staging PUSH and PULL"| TEX
  SHM -.->|"mapped by the core into the window"| WIN
  SHM -.->|"VkImportMemoryHostPointerInfoEXT"| VK
  VK -.->|"Venus blob imported for presentation"| TEX
```

- **HOST3D blobs.** `RESOURCE_CREATE_BLOB` accepts HOST3D only (Venus size 1 B–1 GiB, virgl 1 B–256 MiB), and success returns a resource id plus one descriptor that must be a GameOS shared-memory object; it stays in the kproc descriptor table, never visible to Linux. `RESOURCE_MAP_BLOB` maps those pages into the host-visible window (BAR region 1) at a 4096-aligned offset chosen by the Linux driver, via `lkl_win_import_fd_at` (`shm_map`), *not* into ordinary guest backing (`HEAD:core/dev/dev_gpu.h:36-49`; `HEAD:core/dev/dev_gpu_vtest.c:614-660`). gpud's patches import the SHM using `VkImportMemoryHostPointerInfoEXT`, emulating external-memory handles and LINEAR modifiers instead of native dma-buf export (`W/gpu-server/core/patches/0007-dmabuf-over-shm.patch:2-11`). The kernel driver forbids executable permission on blob mappings (`HEAD:kernel/drivers/gpu/drm/virtio/virtgpu_vram.c:66-69`). This memory is an imported window, which the memory design handles separately from guest RAM ([04](04-memory.md#windows-sharing-with-the-frontend)).
- **virgl resources** are guest-backed: `RESOURCE_CREATE_3D` allocates a validated global vrend resource on the device anchor; `ATTACH_BACKING` mirrors the iov *length*, not addresses, into a renderer-owned staging allocation, and `TRANSFER_*_3D` copies between Linux RAM and vtest socket buffers after validating layout and bounds (`HEAD:core/dev/dev_gpu.h:51-53`). One virgl allocation may be up to 1 GiB (`GPU_VIRGL_RESOURCE_MAX`, `HEAD:core/dev/dev_gpu.h:345`) and staging is bounded by the smaller of guest RAM and 4 GiB (`HEAD:core/dev/dev_gpu_virgl.inc:525`); transfers larger than the wire limit are chunked (`docs/KERNEL_LKL_SCANOUT.md:54-56`). Staging costs a copy per transfer and, in the frontend, flexible memory (about 409 MiB available to the foreground app; 256 MiB SHM maps pass, a 1 GiB mmap fails ENOMEM: `W/docs/PS5-DEV-GUIDE.md:136-137`; `W/gpu-server/probes/RESULTS.md:155-162`). The zero-staging design (use guest RAM pages in place) was written for that reason (`docs/PS5_ZERO_STAGING_BACKING.md:3-6`).
- **Venus → virgl import for presentation.** Venus and virgl contexts are separate renderer contexts that consume the same SHM object. When a virgl context issues `CTX_ATTACH_RESOURCE` for a blob owned by a Venus context (the path used when stock Xorg/KWin presents a Vulkan swapchain), `do_attach()` calls `vt_res_import()` on that context's vtest connection with the blob's Venus server id, size and fd (guest `PIPE_RESOURCE_SET_TYPE` refers to that id), records the import per context slot and keeps it until DETACH, UNREF or connection teardown; whether the server supports it is probed once per context (`vt_probe_import`) (`HEAD:core/dev/dev_gpu.c:1043,1601,1665-1716`; `HEAD:core/dev/dev_gpu_vtest.c:660,727`). On the server side `virgl_import_venus_shm()` hands it to patched vrend, which materializes a source texture with `glTexSubImage2D` and refreshes it before later draws (`W/gpu-server/vtest/vtest.c:1703-1736`; `W/gpu-server/core/patches/0022-vrend-venus-shm-texture.patch:32-84`). It is a copy per refresh, not a shared texture.

## Why the GPU is shared with the compositor

`ps5wl` composites with RADV on the same GPU and owns VideoOut ([05](05-display.md#how-each-piece-works)); gpud runs in the same process and therefore the same GPU device, which is why Venus clients can be rendered without a separate native service. The Venus presentation path to VideoOut still ends in a `wl_shm` copy (`W/README.md:22-25`: zero-copy presentation for Venus clients is listed as not yet done).

## Evidence and what is not verified

A console screenshot shows the Kubuntu Plasma desktop on the PS5 with a `vkcube` window (the LunarG cube, X11 window decoration) rendering and presented inside it (`artifacts/ps5-loader-review/g25-hwgl11-r4s-vkcube.png`; further runs `g25-hwgl12-vkcube-clean-*.png`, whose contents I did not open), and the `glxinfo` above shows GL 4.6 over Zink on the PS5 GPU. The screenshot proves a Vulkan client reaches the screen; that the pixels travelled via the Venus-blob→virgl import (rather than another route) follows from the code in this document and was not separately traced in the artifact. Not verified: audio output, long-run stability (earlier runs record a D-state `vkcube` stall, `docs/PS5_SYSCALL_TIMING.md:222-234`). `W/gpu-server/DESIGN.md:1-27` predates the implementation.
