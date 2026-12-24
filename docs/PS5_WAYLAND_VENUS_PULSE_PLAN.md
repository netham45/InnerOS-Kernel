# Wayland, Venus and audio for any stock Linux distribution through the in-kernel core

**Status: plan only.** Nothing here was built, loaded, run in a VM or on a console.

## Rulings in force (user, relayed by Main)

**Revision 5** (2026-11-16) adds the user's decisions on revision 4:

- **S1+S2 approved**, implemented directly in `~/ps5_wayland`. The first desktop gates accept software GL until they
  land.
- **virtio_snd audio** with the kernel speaking the PulseAudio protocol: approved.
- **Venus context limit raise:** approved, with the number set **by measurement** (§3.21).
- **First distributions approved:** Ubuntu 24.04, Fedora 43 KDE, Arch, Debian 13.
- **gamescope nested** is the default target.
- **KMS device:** **B18 approved** with L4 and L5 (§3.20).
- **P-mem PS5 measurement runs:** approved, to run once PS5 work resumes (§3.21).
- **Remaining open choices** are made in the plan by its author, choosing the conservative or standard option. They
  are listed in §9; the user is asked again only if something truly blocks.

Revision 4 rulings, still in force:

| # | Ruling | Where |
|---|---|---|
| 1 | Users run **any stock distribution, unmodified**. Only our kernel (`kernel/` LKL tree and the core) may change. Nothing may rely on Linux-side environment variables, driconf, udev rules, configuration files or particular package versions. The design states a minimum upstream feature set and degrades to software, never crashing | §3.2, §3.11, §5.6 |
| 2 | Venus goes through a **stock virtio-gpu device**. The core speaks vtest protocol 4 to the GPU server. Linux-side Mesa never speaks vtest | §3.9 |
| 3 | **ps5-wayland changes need a demonstrated cause** and are otherwise not made. dma-buf is such a cause (S1/S2). Changes go directly into the existing `~/ps5_wayland` checkout: no forks, copies or long-lived branches | §3.11, §4 |
| 4 | Linux-image (distribution) patches are forbidden: the patched-Mesa proposal (old L3) is **withdrawn**. L1 and L2 are kernel patches and stay. **The name L3 now refers to the kernel resource-ID patch** (§3.9) | §3.9 |
| 5 | **Full desktops** are the default target | §3.10, §5.6 |
| 6 | OpenGL (zink), D3D9–11 (DXVK) and D3D12 (vkd3d-proton) are in the first acceptance. This revision states honestly which of them reach the GPU with stock Mesa | §3.10 |
| 7 | **dma-buf** is to be treated as a design goal, and answered explicitly | §3.11 |
| 8 | **SteamOS and Bazzite** are later acceptance targets. The design must not rule them out | §3.13, §5.7 |
| 9 | Hot connect and disconnect of every server at any time | §3.14 |
| 10 | **Gamescope nested** is the user's vision and default target. A virtio-gpu **KMS scanout** is evaluated as an addition | §3.20, §5.7 |
| 11 | Venus context limit raised by **measurement** | §3.21 |

**Wording:**

- There is no host/guest memory split: LKL and FreeBSD share one kernel.
- Buffer pages come from FreeBSD shared-memory objects instead of LKL's private memory.
- "FreeBSD-side" or "FreeBSD server" names the other end.

**Work order.** FreeBSD implementation is in progress (WaylandBridge). The PS5 sections are kept and marked
**deferred**.

## Bases and citation conventions

**Bases:**

- `~/lkl-kernel`, branch `kernel-lkl`, at `6a57664c0`;
- `~/ps5_wayland`, `main`, at `d043bb7`.

**Conventions:**

| Prefix | Meaning |
|---|---|
| (bare path) | `~/lkl-kernel` |
| `PSW:` | `~/ps5_wayland` |
| `OLDPLAN:` / `OLDIMPL:` | `archive/desktop-plan` `c072c7813` / `archive/desktop-impl` `e24a040f3` |
| `LINUX:` | `~/lkl-freebsd/vendor/lkl` at `d0f76a77e` |
| `MESA-x.y:` | upstream Mesa tag |
| `VIRGL:` | virglrenderer `1.2.0` |
| `FBSD-x:` | freebsd-src at `release/11.0.0`, `release/11.4.0` or `releng/14.4` |
| `KWIN-5.27:` / `KWIN-6.4:` | `plasma/kwin` at `v5.27.11` / `v6.4.5` |
| `GAMESCOPE:` | `ValveSoftware/gamescope` at `0be04e4e968e` (2026-11-14) |

**[INFERENCE]** marks a conclusion that no source states and no test has shown.

## 0. Summary

### Everything is kernel devices and kernel sockets

**Wayland: the outer-compositor socket bridge (`core/bridge`).**

- One Linux AF_UNIX listener for the nested desktop compositor.
- The core relays bytes and SCM_RIGHTS to the FreeBSD compositor socket without parsing.

**GPU: a stock `virtio_gpu` device (`core/dev/dev_gpu.c`).**

- Render-only, Venus capset, blob resources.
- The core translates virtio-gpu Venus commands to vtest 4 toward `ps5wl-gpu-0` (PS5) or `virgl_test_server --venus`
  (FreeBSD).
- Blobs are server SHM objects mapped through FreeBSD's `shm_map`. Fences complete through vtest sync fds (doorbells).

**Audio (new): a stock `virtio_snd` device (`core/dev/dev_snd.c`).**

- The core plays PCM into the FreeBSD PulseAudio server as a PulseAudio native-protocol client.
- Every distribution's audio stack (PipeWire, PulseAudio, ALSA) uses the card by default.
- This replaces the Pulse socket passthrough. Stock PipeWire distributions own `$XDG_RUNTIME_DIR/pulse/native`, and
  native PipeWire clients never use it (§3.12).

**Memory.**

- A Linux memfd is ordinary guest memory until it is sent to the server; its content then moves into a FreeBSD shm object, and it is non-executable from then on (§3.8).
- Server-sent SHM descriptors become Linux files over the same pages.

### What stock distributions get (no Linux-side settings)

**Vulkan, DXVK, vkd3d-proton: GPU through Venus.** Requires upstream Mesa ≥ 25.2 with the Venus ICD installed.

- Mesa 25.2 is the first release whose Venus selects CPU-copy presentation by itself when the renderer has no dma-buf
  (`MESA-25.2.0:src/virtio/vulkan/vn_wsi.c:81-92`).
- 25.0.7 and 25.1.0 hard-code `sw_device = false` (`vn_wsi.c:84`).

**OpenGL: llvmpipe (CPU), on Wayland and on X11 alike.**

- Stock Mesa reaches a GPU driver only through a DRM device it is told about:
  - Wayland EGL learns it from the compositor's linux-dmabuf feedback or `wl_drm`
    (`MESA-25.2.0:src/egl/drivers/dri2/platform_wayland.c:2508-2552,3170-3176`);
  - X11 needs DRI3, which Xwayland offers only with glamor (dma-buf).
- Every such path needs Vulkan dma-buf in Venus, which needs dma-buf in the **server's** Vulkan driver. PS5 RADV has
  none (§3.11).
- Revision 3's "Plasma on X11 gives every GL program zink" relied on `MESA_LOADER_DRIVER_OVERRIDE`/`LIBGL_KOPPER_DRI2`.
  Under ruling 1 it is **withdrawn**: X11 GL is llvmpipe too.

**Desktop: the nested KDE Plasma compositor composites on the CPU** (QPainter). This is generic KWin behaviour when
the parent compositor has no linux-dmabuf (`KWIN-5.27:src/backends/wayland/wayland_backend.cpp:556-563`;
`KWIN-6.4:…:548-556`).

### dma-buf (§3.11): added through ps5-wayland changes S1 + S2

- **Kernel-only variants cannot provide it.**
  - Venus advertises dma-buf only when the server's Vulkan does.
  - PS5 RADV has no dma-buf export.
  - vtest cannot import across connections.
  - A kernel Wayland interposer would only fake device discovery.
- **Recommended:** two ps5-wayland changes with a demonstrated cause:
  - **S1:** gpud emulates linear dma-buf over the SHM + host-pointer memory it already uses, plus a vtest import
    command;
  - **S2:** ps5wl offers `zwp_linux_dmabuf_v1` and imports those buffers through its existing host-memory path.
- **Kernel parts:** descriptor translation and the import command. No protocol parsing.
- **With S1+S2,** stock Mesa on any distribution puts GL (Wayland and X11), KWin compositing and gamescope on the GPU.
  Before S1/S2 land, the "without dma-buf" behaviour above applies.

### SteamOS and Bazzite (§3.13)

- Their desktop modes (Plasma 6) work like any distribution.
- Their **gaming mode (gamescope)** requires `VK_KHR_external_memory_fd` and `VK_EXT_external_memory_dma_buf`
  unconditionally (`GAMESCOPE:src/rendervulkan.cpp:589-590,606-621`). It **starts only with S1**, and presents nested
  with S2.
- The stock embedded session additionally needs KMS: provided by B18 (§3.20).
- Their immutable roots boot under the core without their initramfs (§3.15).

### KMS scanout (§3.20): approved as phase B18

- **What:** the virtio-gpu device also exposes one scanout (connector, CRTC, primary and cursor planes, atomic
  modesetting, paced page-flip events). The core presents it as one fullscreen surface on the outer compositor, and
  feeds input through a stock `virtio_input` device.
- **What it unlocks:**
  - a plain DRM console;
  - any distribution's display manager booting straight into a session;
  - with S1, gamescope's stock KMS session (SteamOS gaming mode as shipped).
- **Cost:** 27–40 engineer-days, including two kernel patches: L4 paced flip events, L5 a VKMS off switch.
- **Hot plug:** a loss of the outer compositor unplugs the connector, and reconnection re-plugs it.

```mermaid
flowchart LR
  subgraph L["Stock Linux distribution (LKL in the kernel core)"]
    KW["nested compositor (KWin)"] --> L1["AF_UNIX /run/lkl-bridge/wayland-0"]
    APPS["Vulkan / DXVK / vkd3d-proton / zink"] --> RN["/dev/dri/renderD128 (virtio_gpu)"]
    AUD["PipeWire / PulseAudio / ALSA"] --> SND["virtio_snd card"]
  end
  subgraph K["Kernel core"]
    BR["core/bridge (Wayland)"]
    GD["dev_gpu: virtio-gpu → vtest 4"]
    SD["dev_snd: virtio-snd → PA native client"]
    W["shm window (shm_map)"]
    KQ["kqueue waiter"]
  end
  subgraph S["FreeBSD servers (PS5: ps5wl app / FreeBSD: sway, pulseaudio, virgl_test_server)"]
    WL["wayland socket"]
    GP["vtest socket"]
    PA["pulse/native"]
  end
  L1 --> BR --> WL
  RN --> GD --> GP
  SND --> SD --> PA
  BR --- W
  GD --- W
  KQ --- BR & GD & SD
```

## 1. Inventory

### 1.1 `ps5_wayland` (as it is today)

**Process model.** One foreground app hosts three servers: the wlroots compositor, `ps5wl-gpud` (vkr over PS5 RADV)
and PulseAudio 17 (`PSW:README.md:1-9`; `PSW:docs/PS5-DEV-GUIDE.md:132-139,292-321`).

**Wayland.**

- Socket: `/system_tmp/wayland-0` (`PSW:compositor/src/ps5wl.c:1106,1115,1382`).
- Globals (`:1270-1273,1307,1358,1370-1372`): `wl_compositor` v5, `wl_subcompositor`, `wl_data_device_manager`,
  screencopy, `xdg_wm_base` v3, `wl_seat`, virtual keyboard and pointer.
- Buffers: **`wl_shm` only, no linux-dmabuf** (`OLDPLAN:91-92`).
- Server-sent descriptors: the keymap SHM (`:300-338`) and clipboard pipes.

**Venus vtest** (`PSW:gpu-server/vtest/vtest.c`):

- protocol **4 only** (`:183-185`);
- `GET_CAPSET` 4 v0 (`:191-199`);
- 64 timelines (`:186-190`);
- one context per connection (`:201-203`);
- `RESOURCE_CREATE_BLOB` is HOST3D only and **server-allocated**: reply = id + one SHM fd (`:204-211`);
- `SUBMIT_CMD2` with `FLAG_RING_IDX` (`:144-171`);
- `SYNC_*` (`:216-233`);
- `SYNC_WAIT` → one pipe read end, one byte at completion (`:234-261,118-122`);
- immediate retire (`:125-143`);
- teardown destroys the context and closes the pipes (`:296-304`);
- the listener is rebound at start (`:344-357`);
- **no command imports a resource or an fd** (`:172-265`).

**Limits.**

- `ps5wl.c:1189` starts gpud with `NULL` config, so the defaults apply: PS5 **2 contexts**, 128 MiB mappable each,
  1 GiB device memory (`PSW:gpu-server/core/gpud.c:29-31,263-265`).
- PS5 RADV imports `SHM_ANON` through `VK_EXT_external_memory_host` and has **no dma-buf or opaque-fd export**
  (`PSW:docs/PS5-DEV-GUIDE.md:306-309`). ps5wl's own host stand-in masks lavapipe's external-fd extensions to match
  (`PSW:deps/mesa/README.md:47-54`).

**PulseAudio.**

- Unix socket `/system_tmp/pulse/native`, anonymous auth (`PSW:audio/embedded.c:96-112`).
- Native protocol 35. No SHM negotiated (`:90`; `OLDPLAN:151`).
- Modules loaded: the PS5 sink, native-protocol unix and tcp, suspend-on-idle (`embedded.c:104-105`).

### 1.2 Historic lane and old→new mapping

The archived desktop lane (`archive/desktop-plan` `c072c7813`, `archive/desktop-impl` `e24a040f3`; DS1–DS8 results in
`OLDIMPL`) targeted the retired supervisor/runner architecture.

| Old artifact | Status |
|---|---|
| ps5wl facts | reused after rechecking |
| Bridge ordering, credential and translation rules (`OLDPLAN:354-392`; `OLDIMPL:94-121`) | reused semantics, new code |
| irq → Linux eventfd wake (`0133`) | port |
| Linux memfd file type and seals (`0132`/`0134`/`0138`) | port; non-executable |
| virtio-gpu device idea (`old:src/lkl/gpu.c`) | concept reused; transport is vtest 4 |
| render-protocol client, `0135`, `0136` alignment | obsolete |
| Runner backing tables, control ABI 20, crash records | obsolete (`docs/KERNEL_LKL_PLAN.md:1094-1137`) |
| Environment-dependent findings (`MESA_VK_WSI_DEBUG`, `VN_PERF`, `LIBGL_KOPPER_DRI2`, `LIBGL_ALWAYS_SOFTWARE`) | **not usable under ruling 1.** Kept only as diagnostic knowledge |
| Pulse unix bridge (DS4, bit-exact) | superseded by virtio-snd (§3.12); its bit-exact oracle is reused |
| Harnesses | port |

## 2. Current core state

- **In-LKL oracle:** VKMS + `FRAME_READ` + `lklctl rfb`; uinput; snd-aloop (`core/frame/lkl_frame.h:1-24`;
  `config/lkl-systemd.config:90-105`). It stays as a control.
  - **`FRAME_READ` opens `/dev/dri/card0`** (`lkl_frame.h:4`). With `virtio_gpu` present it must select VKMS by driver
    name.
- **`core/dev/dev_virtio.c`:**
  - virtio-mmio v2 with asynchronous completions (`core/dev/dev_internal.h:99-141`);
  - no shared-memory-region registers (`:24-50`);
  - devices are added before kernel start (`core/dev/lkl_dev.h:49-55`).
- **`core/net`:** native sockets in the `lkl` kproc's table, with `soupcall` → irq readiness
  (`core/net/lkl_net.h:4-29`).
- **`core/mm/mm_proj.c`:** MAP = `pmap_enter(lkl_ram_frame[…])`; offsets beyond RAM are rejected (`:203-207`).
- **Imports** (`core/include/lkl_kimports.h`): `kern_socket`/`connectat`/`sendit`/`recvit`/`shutdown`/`close`,
  `soupcall_set`, `fget`/`fdrop`/`finstall`, `pmap_enter`/`qenter`/`qremove`, `kva_alloc`, `PHYS_TO_VM_PAGE` (`:64`).
- **Kernel config** (`config/lkl-systemd.config`): already has `MEMFD_CREATE`, `USER_NS`, `SECCOMP_FILTER`,
  `INPUT_UINPUT`, `EROFS_FS` (+ file-backed, ZIP), `BPF_SYSCALL`, `CGROUP_BPF`, `SECURITY_APPARMOR`, squashfs
  decompressors and `DRM_VKMS`. Not in the fragment (B12 checks the full effective config):
  - `DRM_VIRTIO_GPU`, `SYNC_FILE`, `SND_VIRTIO`;
  - `BTRFS_FS`, `OVERLAY_FS`, `BLK_DEV_LOOP`, `FS_VERITY`, `FUSE_FS`, `SECURITY_SELINUX`;
  - partition parsers.
- **Rule** (`AGENTS.md:19`): Linux owns devices and files, and the core's backends are explicit bridges.

## 3. Design

### 3.1 Principles

1. **FreeBSD servers see exactly what their native clients present today.**
2. **Linux sees only standard kernel interfaces:**
   - a virtio-gpu DRM device, a virtio-snd ALSA card;
   - AF_UNIX sockets, memfds, files;
   - nothing that needs a Linux-side setting.
3. **One kernel and core for FreeBSD and the PS5.** Only the server directory handed to BOOT differs.
4. **Never panic, wedge or leak.** The worst outcome for Linux is a client process dying, or a fallback to software.

### 3.2 Linux-facing surfaces and session start

| Need | What Linux sees | Server end |
|---|---|---|
| Desktop compositor's parent | AF_UNIX `/run/lkl-bridge/wayland-0` (created by the bridge; mode 0600, owner = configured session uid) | `wayland-0` / sway's socket |
| GPU | `virtio_gpu`: `/dev/dri/renderD128` + a card node without KMS (0 scanouts: `LINUX:drivers/gpu/drm/virtio/virtgpu_kms.c:228-232`) | vtest socket |
| Audio | `virtio_snd` ALSA card | `pulse/native` |
| Buffers | memfds from FreeBSD shm; files over server SHM; blob mmaps | — |
| Input | the outer compositor's `wl_seat` | — |

**Session start (distribution-agnostic).**

- No display manager can run: there is no KMS seat.
- The controller (`lklctl`, later the PS5 payload) acts as the login, through the ctl op `SPAWN`:

  ```
  systemd-run --uid=<user> -p PAMName=login --collect \
    --setenv=WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0 \
    --setenv=XDG_SESSION_TYPE=wayland --setenv=XDG_SESSION_CLASS=user \
    --setenv=XDG_SESSION_DESKTOP=KDE <session command>
  ```

  `systemd-run` and PAM login are present on every target. `<session command>` defaults to `startplasma-wayland`.
- The login creates the logind session and `XDG_RUNTIME_DIR`. `WAYLAND_DISPLAY` is the standard variable through which
  any display manager names the parent display; an absolute path is accepted by libwayland [INFERENCE: libwayland ≥
  1.15].
- **As observed (B7, Ubuntu, 14.4):**
  - such a unit gets a logind session of class `background` and type `unspecified`;
  - `pam_systemd` exports `XDG_SESSION_ID` and `XDG_RUNTIME_DIR=/run/user/<uid>`;
  - `DBUS_SESSION_BUS_ADDRESS` is set.
  - Nested weston and `weston-simple-shm` run in it.
- **Decision C19.** The controller, acting as the display manager, also passes the standard session-identity
  variables `XDG_SESSION_TYPE=wayland`, `XDG_SESSION_CLASS=user` and `XDG_SESSION_DESKTOP=<desktop>`. pam_systemd
  reads these to register the session [INFERENCE: honoured from the unit environment; B7 confirms with `loginctl`].
  - There is still **no seat** (no KMS or input device), so the session is not "active". polkit actions that require
    an active session are denied (R23).
  - B18 gives a seat0 session through a real display manager.
- **No Mesa, toolkit or audio variables are set.**
- Inside the session, the nested compositor serves its own clients on its own socket. Every application uses distro
  defaults.

### 3.3 Configuration and addressing (controller-side only)

**Controller configuration file.**

| Key | Meaning |
|---|---|
| `bridge_dir` | directory of the server sockets |
| `wayland=<server socket name>` | Wayland endpoint |
| `gpu=<vtest socket name>`, `gpu=required\|auto\|off`, `gpu_max_contexts`, `gpu_window_bytes` | GPU |
| `audio=<pulse socket name>` | audio |
| `memfd_shm=on\|off` | default `on` when any endpoint is configured |
| `session_user`, `session_cmd` | session start |
| shm limits | — |

**BOOT.**

- `bridge_dirfd` is installed like `lkl_boot_disk.fd` (`core/include/lkl_core_abi.h:310-317`).
- All server connections are `kern_connectat(bridge_dirfd, name)`.

**GPU at BOOT.**

- `CREATE_RENDERER` → `PROTOCOL_VERSION(4)` → `GET_CAPSET(4,0)`. The capset is cached.
- Linux fetches capsets once at probe, waiting 5 s each (`LINUX:drivers/gpu/drm/virtio/virtgpu_kms.c:81-100`).
- Server absent:
  - `gpu=required` fails BOOT;
  - `auto` exposes `num_capsets=0`: no Venus, so Vulkan and GL use the distro's software drivers;
  - `off` hides Venus deliberately. This is the kernel-side escape hatch for distributions that misbehave with Venus
    (§3.10).

**`LKL_CTL_BRIDGE` ctl op:** `STATUS` returns counters; `SET_DIR` replaces the directory descriptor.

### 3.4 Execution model

**`lkl-bridge` kthread.** Owns a bound Linux task. While bound it issues Linux socket calls; while unbound, native
`kern_*` calls. No BSD lock is held across a Linux entry (`docs/KERNEL_LKL_PLAN.md:659-666`).

**`lkl-desk-kq` kthread** (never takes the lease).

- One `kern_kevent` wait over every native descriptor of the bridge, GPU and audio backends.
- Events raise irqs: the bridge's Linux eventfd (`0133` design), the `lkl-gpu` worker and the `lkl-snd` worker.

### 3.5 Wayland bridge rules

**Ordering.**

- One Linux `recvmsg` becomes one native send. Rights go on the first byte only.
- Limits: 64 KiB and 253 rights per direction.
- Truncation → reset.
- B1 verifies FreeBSD `soreceive` boundaries [INFERENCE until then].

**Descriptor translation.**

| Linux → server | Server receives |
|---|---|
| memfd whose pages are a FreeBSD shm object | its native object (zero copy; first export pins it) |
| file over a server SHM | the original object |
| pipe/FIFO, AF_UNIX stream | a socketpair end + byte relay (clipboard), **implemented in B9b**. A server-sent named FIFO write end is relayed too. At most 8 relays per connection: a 9th pipe is refused at `RELAY_OPEN` and resets the connection with `relays_rejected` (`rights_rejected` unchanged) |
| **`wl_shm` pool source that is not a shm-backed memfd**, which are valid pool sources:<br>• a regular file: stock Wine sends wineserver's unlinked `tmpmap-*`;<br>• a Linux memfd: recent Wine, Proton-GE and Arch's Wine 11.x send `memfd_create("wine-mapping", MFD_EXEC)`, an ordinary exec-capable shmem memfd that stays exec-capable inside the guest for PE mappings | **file pool** (Main's decision; WaylandBridge.PoolImpl).<br>• **Shadow:** the server receives a **non-executable** shadow hostshm memfd (a FreeBSD shared-memory object). The guest kernel (`arch/lkl/kernel/bridge.c`, c2s thread) fills it with `kernel_read` of the source through the guest page cache; the source is never written.<br>• **Refresh:** when the descriptor crosses, and again before **every** later message on the connection, writing only the 4 KiB pages that differ. A bitmap of ever-written shadow pages keeps sparse files free.<br>• **Skip rule:** the stamp + writable-mapping skip applies only to file systems that stamp mmap stores; shmem (tmpfs, memfds) is compared before every message.<br>• **Size:** re-read on every refresh, so `wl_shm_pool.resize` follows; the shadow only grows.<br>• **Limits per connection:** 32 pools, 256 MiB per file, 512 MiB total.<br>• **Refused** (connection reset, `pool_refused` + `rights_rejected`): non-regular files, pseudo file systems (proc, sysfs, devpts, …), hugetlbfs/`MFD_HUGETLB`, unreadable (`O_WRONLY`) descriptors, and memfd sharing off (no shadow).<br>• **Release:** when the guest closes every fd and mapping, or when the connection ends.<br>• **Core:** `LKL_BRIDGE_OP_POOL_STAT=19`; stats `pool_opened/released/refused/bytes_copied/syncs/syncs_skipped`.<br>• **Gates:** `core-bridge.py filepool`, with rows `memfd-exec-pooled` and `wlshm-plain-*`; qualified on 14.4/11.4/11.0.<br>• **Result:** Wine Wayland windows with D3D11 on Venus present (Contract). Cost: R34 |
| anything else, including DRM/dma-buf fds | reset + counted reason |

| Server → Linux | Linux receives |
|---|---|
| `DTYPE_SHM` (8) | a Linux file over a window slot (RO if the native file lacks `FWRITE`) |
| `DTYPE_PIPE` / `DTYPE_SOCKET` | a Linux pipe or socketpair + relay (**B9b, implemented**). FreeBSD pipes are bidirectional, so a server pipe's read end cannot be told from its write end; both are adopted (informational) |
| **inert descriptor**: not `DTYPE_SHM`, and a positional 1-byte read returns EOF at once (`/dev/null`, an empty file) | **a Linux `/dev/null`** (ABI `LKL_BRIDGE_RIGHT_INERT=3`, counter `rights_inert`). Needed because wlroots sends `wl_keyboard.keymap(NO_KEYMAP)` with a `/dev/null` fd whenever a seat keyboard has no keymap yet (for example every outer `wtype` virtual keyboard before its keymap). Resetting that killed nested KWin (`Wayland connection broke`, respawn loop, session shutdown). Qualified on 14.4, 11.4 and 11.0 (gate rows `shm-null-inert`/`-counters`) |
| anything else (sockets other than relays, files with content) | reset |

**Credentials.** `SCM_CREDENTIALS` is consumed and replaced by native `SCM_CREDS`.

### 3.6 Doorbells

- **Definition.** Readiness descriptors handed out in-protocol by a server: vtest `SYNC_WAIT` pipes (ps5wl,
  `vtest.c:239-256`) or eventfds (upstream, `VIRGL:vtest/vtest_renderer.c:2112`; `DTYPE_EVENTFD` 13).
- **Consumer.** The GPU backend only. They live in the kproc table under `EVFILT_READ|EV_ONESHOT`.
- **Outcome.** Readable → fences complete. EOF → the context is lost.
- No polling, no spinning (`AGENTS.md:30`).

### 3.7 The shm window: FreeBSD shm pages in the kernel

Every shared object reaches the core as a native descriptor: a vtest blob fd, a bridge-received SHM fd, or an object
the core creates for a memfd. The core maps it with FreeBSD's own helper, then projects the pages.

| Step | KPI | 11.0 | 11.4 | 14.4 | Imported now | PS5 binding (`ps5/iface/ps5_bindings.json`) |
|---|---|---|---|---|---|---|
| fd → `struct file *` | `fget`/`fdrop` | ✓ | ✓ | ✓ | **yes** | `fget` bound |
| Wire the pages in `kernel_map` with an object reference; shrink blocked (`shm_kmappings`) | `shm_map` | `FBSD-11.0:sys/kern/uipc_shm.c:978` | `:980` | `:1849` | no | **not bound** (P0) |
| Release | `shm_unmap` | `:1036` | `:1038` | `:1907` | no | **not bound** (P0) |
| KVA → physical | `pmap_kextract` | ✓ | ✓ | ✓ | no | **proven** (0x8e3450) |
| Physical → `vm_page` | `PHYS_TO_VM_PAGE` | ✓ | ✓ | ✓ | **yes** | **proven** (0x6346a0) |
| Window alias / projection | `pmap_qenter`/`pmap_enter` | ✓ | ✓ | ✓ | **yes** | bound |
| Create / grow (memfd) | `kern_shm_open` (11) / `kern_shm_open2` (14 thunk); `kern_ftruncate` | ✓ | ✓ | ✓ | no | not bound |

**Why `shm_map`.** It is FreeBSD's kernel consumer API (14.4 `uipc_shm.c:1845-1901`):

- it type-checks `DTYPE_SHM`;
- it references and wires the object;
- it refuses object shrink while mapped (`FBSD-11.0:uipc_shm.c:434`);
- its signature is the same on all three releases.

The alternatives are worse:

- direct `vm_object` grabbing needs version-specific page-lock and pager imports;
- server-process lookups need an address the server never sends;
- a pmap walk takes no page reference.

**Slot.**

- `{file ref, shm_map kva, pages[i] = PHYS_TO_VM_PAGE(pmap_kextract(kva+i·4K)), window kva, state, owner}`.
- `pmap_qenter` places the pages at the window KVA, which is the PFN Linux sees.
- Two regions:
  - **virtio-gpu shared-memory region 1** (new `SHM_SEL`/`LEN`/`BASE` registers in `dev_virtio.c`). As implemented,
    it has a fixed base at `0x7000_0000_0000`. Linux chooses blob offsets, and they are resolved through window slots
    keyed by an explicit base (`lkl_win_import_fd_at`).
  - **the bridge/memfd region.**

**Linux side.**

- Blob mmaps go through `io_remap_pfn_range` (`LINUX:drivers/gpu/drm/virtio/virtgpu_vram.c:49,63`).
- Bridge and memfd files use `vmf_insert_pfn`.
- `mm_proj.c` looks window PFNs up in the slot table and fails closed.
- uaccess copies through the alias. GUP returns `-EFAULT`.

**memfds from FreeBSD shm** (as implemented in B4; WaylandBridge, 2026-11-16):

- `kernel/mm/memfd.c` hook; objects and a sorted slot lookup in the core window code. Default on with any endpoint;
  kernel-side and invisible to distributions.
- **A memfd gets its `SHM_ANON` object when it first crosses the bridge, not at `memfd_create`** (host pages are wired
  memory of a small kernel pool; a browser makes hundreds of memfds it never sends). Until then it is a stock shmem
  memfd in every respect. At the crossing the content is copied, existing shared mappings move to the object under
  their users and seals stay. `MFD_EXEC` and hugetlb memfds never cross; a memfd with a private, executable or
  userfaultfd mapping, or with pinned pages, stays stock and the server gets a pool shadow (below).
- Chunks of 64 KiB, mapped lazily on first touch; the FreeBSD object size is chunk-rounded. A fault or a `read()`/`write()`
  that finds no free host page sleeps in Linux and asks again, without holding a CPU.
- Limits: a 1 GiB byte budget, 2048 objects and 8192 slots.
- **Exec is refused.**
- **Private mappings** (changed in B9; supersedes the earlier refusal):
  - a `MAP_PRIVATE` mapping of a memfd range that has **never been touched** becomes an ordinary anonymous private
    mapping (never executable);
  - private mappings of already-populated ranges remain refused (C15).
  - Cause: Qt 5 QML's V4 engine maps memfds `MAP_PRIVATE|PROT_RW` (JSVMStack) and `PROT_NONE|MAP_NORESERVE` +
    `madvise(MADV_DONTNEED)` (JSGCHeap). The refusal crashed KWin and plasmashell in `QV4::ExecutionEngine` (B9,
    Plasma 5.27).
  - **Known deviations** (documented in WaylandBridge's README): later `write()`s to the memfd are not seen through
    such a mapping, and a truncate-shrink gives no SIGBUS there (R26).
- Seals. Shrink → SIGBUS, but the object never shrinks.
- **No hole punch yet.** The `fspacectl` support planned for 14.4 is deferred (C16).
- Unaffected by server disconnects.
- **Verified with real clients:** FreeBSD sway renders the Linux client's pixels; stock Ubuntu `weston-simple-shm`.
- **mremap growth (bug found in B7, fixed).**
  - Shm memfd mappings are `VM_PFNMAP|VM_DONTEXPAND`, so `mremap()` growth failed with `EFAULT`.
  - Weston's `wl_shm_pool` resize then killed weston-desktop-shell (`wl_shm_pool@3: error 2: failed mremap`).
  - The fix in `kernel/mm/mremap.c` lets `lkl_hostshm_vma_growable()` mappings (memfds only; imported objects stay
    fixed-size) through the grow check.
  - The `bridge_memfd_client` fixture now checks mremap grow, shrink and fixed-move; the native control passes.

### 3.8 Executable pages: not allowed, nothing needs them

**Rule.**

- Bridge, memfd and blob mappings behave like `noexec` files: `mmap(PROT_EXEC)` → `EPERM`, `mprotect(+X)` → `EACCES`.
- Blobs get this through kernel patch **L2** (a `VM_EXEC` refusal in `virtio_gpu_vram_mmap`).

**Exceptions:**

- .NET CoreCLR's W^X memfd falls back by itself (dotnet/runtime `src/coreclr/minipal/Unix/doublemapping.cpp:61,135-157`).
- Wine uses `MFD_EXEC` memfds: development builds (wine master `server/mapping.c:349-354`), and also recent Wine,
  Proton-GE and Arch's Wine 11.x. Those stay ordinary Linux memfds and stay exec-capable inside the guest. When one
  crosses the bridge as a `wl_shm` pool, the server gets a non-executable shadow (§3.5 file pool).

**Reason.** FreeBSD servers hold writable handles to every object they share.

### 3.9 GPU: stock virtio-gpu over vtest 4

**Device** (`core/dev/dev_gpu.c` on `dev_virtio.c`).

- virtio ID 16, controlq and cursorq. **Transport: virtio-pci (modern), not virtio-mmio** (decision C20; see "Bus
  type" below). Implementation is phase B3b.
- Features: `VERSION_1`, `RESOURCE_BLOB`, `CONTEXT_INIT`, `VIRGL`.
- `num_scanouts=0`, `num_capsets=1` (Venus).
- Shared-memory region 1 (virtio-pci shared-memory capability under C20).
- Asynchronous `lkl-gpu` worker.

**Bus type: why the GPU must be a PCI device** (found in B7 by WaylandBridge, 2026-11-16; evidence in
`artifacts/wayland-bridge/session`).

- **Symptom.** Stock Ubuntu Mesa 25.2.8 ships the Asahi Vulkan driver (`libvulkan_asahi.so`) on amd64. On our device
  it prints `could not get caps: Invalid argument / could not connect vdrm / Error opening virtio-gpu device for Asahi
  native context` and then segfaults (NULL + 0x40) inside `vkEnumeratePhysicalDevices`. That kills every Vulkan
  program using the loader with no settings: `vulkaninfo`, `vkcube`, DXVK. Each other ICD alone behaves: Venus works;
  lavapipe works; intel, nouveau, radeon and gfxstream fail cleanly.
- **Cause, part 1 (upstream Mesa bug).** Trail in `MESA-25.2.0:src/asahi/vulkan/hk_physical_device.c`:
  1. `:1140-1142`: accept if the node has a render node and `bustype == DRM_BUS_PLATFORM`.
  2. `:1159-1160`: accept driver name `asahi` **or `virtio_gpu`**.
  3. `:1179`: `pdev = vk_zalloc(...)`, so `pdev->vk.instance` is NULL.
  4. `:1192-1195`: `agx_open_device` fails ("could not connect vdrm": no Asahi capset, `agx_device_virtio.c:290-298`),
     then `goto fail_pdev_alloc`.
  5. `:1292`: `vk_free(&pdev->vk.instance->alloc, pdev)` dereferences `NULL->alloc`. `alloc` follows
     `struct vk_object_base` in `struct vk_instance` (`src/vulkan/runtime/vk_instance.h:80-88`), giving the observed
     NULL + 0x40.
  - The bug is present in Mesa 25.0.7, 25.1.0 and 25.2.0/25.2.8.
  - **Fixed upstream** by commit `27328375913d` "hk: fix instance reference in vk_free" (Sergio Lopez,
    2025-09-30; MR !37642). It is first in **mesa-25.3.0**, and was not backported to 25.2.x through 25.2.8.
- **Cause, part 2 (our transport).** libdrm reports a virtio device's **parent** bus (`xf86drm.c`
  `drmParseSubsystemType`, "Try to get the parent (underlying) device type").
  - A virtio-mmio device's parent is a platform device, hence `DRM_BUS_PLATFORM`, which Asahi accepts.
  - Stock QEMU guests use virtio-gpu-pci, hence `DRM_BUS_PCI`, which Asahi rejects at its first check. That is why
    they never hit the bug.
  - Venus accepts PCI with the virtio vendor and device IDs, or platform
    (`MESA-25.2.0:src/virtio/vulkan/vn_renderer_virtgpu.c:1562-1576`).
- **Smaller kernel-side tricks, evaluated against the stock checks.** All fail:

  | Trick | Effect on libdrm / Asahi / Venus | Verdict |
  |---|---|---|
  | Platform OF `compatible`, modalias, uevent or sysfs properties | Asahi reads none of them; only bus type and driver name (`hk_physical_device.c:1140-1160`) | **no effect** |
  | A parent whose subsystem libdrm does not know | `get_subsystem_type` returns `-EINVAL` (`xf86drm.c:3586-3599`), so `drmParseSubsystemType` returns `DRM_BUS_VIRTIO` (`:3613-3620`), so `drmProcessPciDevice` (`:4544-4547`) needs `PCI_SLOT_NAME` and `vendor`/`device` files on the parent (`:3713-3719,3817-3859`). Without them the device is dropped, so Venus loses it too; with them it is a fake PCI device in sysfs that udev and other tools would misread | **reject** |
  | `faux` bus (`DRM_BUS_FAUX`) or any non-PCI, non-platform bus | Venus accepts only PCI 1af4:1050 or platform (`vn_renderer_virtgpu.c:1562-1576`) | **breaks Venus** |
  | A different DRM driver name | Venus requires `virtio_gpu` (`vn_renderer_virtgpu.c:1604`) | **breaks Venus** |
  | Failing open, version or stat for Asahi | indistinguishable from Venus's own probe (same node and calls) | **breaks Venus** |
  | Answering Asahi's capset query | would drive Asahi into the native-context protocol it then expects | **unsafe** |

  The **only** bus type that Venus accepts and Asahi rejects is PCI with the virtio IDs. That is what a real
  virtio-pci function gives.
- **Kernel-only fix (C20): present the GPU on virtio-pci.**
  - The LKL tree already has a PCI host bridge driven by host operations (`LINUX:arch/lkl/drivers/pci.c`, operations
    `struct lkl_dev_pci_ops` in `arch/lkl/include/uapi/asm/host_ops.h:40-56`): config read/write, BAR
    `resource_alloc`, `irq_init`, `map_page`; `CONFIG_PCI` is on by default (`arch/lkl/Kconfig:146-152`).
  - The core implements those operations for one function per bus: vendor `0x1af4`, device `0x1050`, virtio 1.0
    modern capabilities (common, notify, ISR, device config, **shared-memory capability** for region 1).
  - The BAR is memory-only and routed through the core's existing iomem callbacks. I/O-port BARs are never used:
    `__pci_ioport_map` panics in LKL (`pci.c:35-40`). Region 1 is a 64-bit BAR whose `resource_alloc` returns the
    window base. DMA addresses are LKL physical addresses (identity `map_page`), and INTx goes through `irq_init`.
    MSI is not needed.
  - Linux's stock `virtio_pci` (`CONFIG_VIRTIO_PCI`) and `virtio_gpu` then run exactly as in a QEMU guest.
  - libdrm reports `DRM_BUS_PCI` with the virtio IDs: Venus accepts, Asahi skips silently on every Mesa version.
  - Other virtio devices (block, net, snd) stay on virtio-mmio.
  - **Other software is more at home on PCI.** It is the stock QEMU and libvirt layout that distributions test:
    - Venus exposes `VK_EXT_pci_bus_info` from the virtio-gpu PCI identity (`vn_renderer_virtgpu.c:1371-1374`), which
      Mesa's WSI uses for its native-versus-prime decision;
    - Wine/DXVK adapter enumeration (`VK_EXT_pci_bus_info`, `/sys` PCI IDs) sees an ordinary PCI GPU;
    - KWin and gamescope open DRM nodes through udev independently of bus;
    - systemd seat tagging uses `ID_PATH` (`pci-…` instead of `platform-…`), same result;
    - `lspci` lists it.
    - No known consumer requires a platform GPU.
  - **PS5.** The PCI "hardware" is the core's software implementation of LKL host operations: config space in memory
    and BAR accesses through the existing iomem callbacks. It uses no FreeBSD PCI KPI and no new import, so it is the
    same code on FreeBSD and the PS5.
- **Interim until B3b lands.** Gated test rows may set the Vulkan loader's own `VK_LOADER_DRIVERS_DISABLE='*asahi*'`
  (loader ≥ 1.3.234), **in the test harness only**, never in the product session launcher. Every gated run also
  records the stock no-variable result.
- **Distribution note.** Mesa ≥ 25.3 does not crash even on virtio-mmio (clean `VK_ERROR_INCOMPATIBLE_DRIVER`), but
  the C20 transport is required for Ubuntu 24.04 (25.2.8) and any 25.0–25.2 build.

**Translation (one vtest connection per virtio context):**

| virtio-gpu | vtest / core | Notes |
|---|---|---|
| `GET_CAPSET_INFO`/`GET_CAPSET(4,0)` | BOOT cache | |
| `CTX_CREATE(VENUS)` | `connectat` → `CREATE_RENDERER` → `PROTOCOL_VERSION(4)` → `GET_CAPSET` (compare) → `GET_PARAM(MAX_TIMELINE_COUNT)` → `CONTEXT_INIT(4)` | over `gpu_max_contexts`, server absent or refused → LOST |
| `SUBMIT_3D(bytes, fence, ring)` | `SUBMIT_CMD2` with `FLAG_RING_IDX` (`vtest.c:149`); fenced commands add sync point `(sync[ring], ++seq)` | Venus bytes are never decoded |
| Fence completion | one outstanding `SYNC_WAIT(sync[ring], oldest pending seq)` per ring. When it fires, complete every pending fence ≤ the sync's current value in order, then re-arm for the next oldest. **Not the newest:** waiting for the newest can deadlock a Linux program that signals a CPU-side dependency only after seeing an earlier fence (found in implementation) | about one per frame (`OLDIMPL:634`) |
| `RESOURCE_CREATE_BLOB(HOST3D)` | `RESOURCE_CREATE_BLOB(HOST3D, flags, size, blob_id)` → server id + SHM fd. With **L3** (below), the server id becomes the resource id Linux reports, and the core keys resources by `(ctx, id)` | GUEST and HOST3D_GUEST → error |
| `MAP_BLOB` | `fget` + `shm_map`; place in region 1; `OK_MAP_INFO(CACHED)` | |
| `UNMAP_BLOB`/`UNREF` | after Linux unmaps: `pmap_qremove`, `shm_unmap`, `fdrop`, `RESOURCE_UNREF` | |
| `CTX_ATTACH_RESOURCE` (owner) | bookkeeping | |
| `CTX_ATTACH_RESOURCE` (other context) | the importer registers the other context's blob (vtest `RESOURCE_IMPORT`, §3.11 S1) when the server answers `GET_PARAM(0x100)`; `ERR_INVALID_RESOURCE_ID` when it does not, or the id is unknown to the core | S1 implemented (B15) |
| `CTX_DESTROY` | close the connection | |
| 2D/scanout/cursor | `ERR_UNSPEC` | |

**Notifications.**

- The virtqueues are LKL-RAM rings read directly by the in-kernel backend. They need no shared object: the server
  never sees them.
- Fences arrive through doorbells. Completion uses the virtio irq.

**Kernel patches.**

- **L1** (≈30 lines): virtio-gpu context init waits for a fenced `CTX_CREATE` response and returns `-ENOSPC`/`-ENODEV`.
  Implemented as overlay files under `kernel/drivers/gpu/drm/virtio/`, together with L2.
  - Stock Linux queues `CTX_CREATE` without waiting (`LINUX:drivers/gpu/drm/virtio/virtgpu_ioctl.c:42-71`). A refused
    or absent context would otherwise surface only when Venus's 3 s ring watchdog aborts the process
    (`MESA-25.2.0:src/virtio/vulkan/vn_common.h:57`, `vn_common.c:256-300`).
  - With L1, `vkCreateInstance` fails cleanly, and applications or the loader move to the next device (e.g. lavapipe).
- **L2:** the exec refusal (§3.8).
- **L3, resource IDs the server chose** (found in implementation by WaylandBridge, 2026-11-16).
  - **Why.**
    - Venus embeds the resource ID it knows from `DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB` (`res_handle`) inside its
      command stream, for example in `vkCreateRingMESA` and `VkImportMemoryResourceInfoMESA`.
    - A vtest server assigns its own IDs, and protocol 4 lets no client choose them. ps5wl uses a per-connection
      counter from 1 (`PSW:gpu-server/vtest/vtest.c:205-206`; per-context lookup `gpud.c:213-216`).
      `virgl_test_server` uses a per-child counter. The server log proves the mismatch:
      `DBG CreateRing resourceId=2 res=NULL`.
    - The core cannot rewrite IDs inside Venus streams (it does not parse Venus).
  - **Patch as built** (WaylandBridge, 2026-11-16; Linux `virtio_gpu` kernel overlay; two IDs per blob, decision C17):
    - The HOST3D `RESOURCE_CREATE_BLOB` request carries a private `blob_flags` bit `0x80000000` (`LKL_REPORT_ID`).
      The core strips it and still validates the stock flags. Creation is synchronous.
    - The reply carries the server ID in the two words after the response header.
    - The driver stores it as `bo->srv_res_handle` and returns it as `res_handle` from the
      `RESOURCE_CREATE_BLOB` and `RESOURCE_INFO` ioctls. **Nothing else uses it.**
    - Virtio commands keep the driver's unique allocator/sequence `hw_res_handle`. The core's key is unchanged, and
      there is no `hdr.ctx_id` change. The core maps `hw_res_handle` → `(context connection, server ID)`.
    - 2D/dumb resources (B18) and guest blobs keep allocator IDs.
    - **Host test:** server IDs repeat across two connections while the Linux-side IDs stay unique. The real-server
      proof (14.4 first) is pending.
  - The rejected alternative (adopting the server ID as `hw_res_handle` and keying by `(ctx, id)`) would collide when
    Linux reuses a context ID while a blob of the destroyed context lives on, e.g. as an exported dma-buf.
  - **Cost and risk:**
    - one synchronous round trip per blob creation. Venus suballocates, so this is rare [INFERENCE];
    - IDs are unique only per context, so any cross-context sharing must go through S1's import, which needs
      globally unique IDs (below).

### 3.10 Graphics with stock Mesa: what reaches the GPU

| Client | Path with stock upstream Mesa ≥ 25.2, no Linux settings | GPU? | Evidence |
|---|---|---|---|
| Vulkan applications (vkcube, games) | Venus on `renderD128`. The loader and the Mesa device-select layer prefer the GPU-type Venus device over lavapipe [INFERENCE: device-select orders by type]. Presentation: Venus sets software transport itself because the renderer lacks dma-buf, so the CPU copy goes into `wl_shm` (Wayland) or MIT-SHM/PutImage (X11) | **yes** | `vn_wsi.c:81-92`; swapchain needs only renderer sync-fd semaphore import (`vn_physical_device.c:1094-1112,1169-1175`), which ps5wl's own Venus clients prove on the PS5 |
| DXVK (D3D9–11) under Wine/Proton | Vulkan on Venus. Needs Vulkan 1.3, `EXT_robustness2`, `KHR_swapchain` (dxvk v2.5 `src/dxvk/dxvk_extensions.h:313,327`), and feature-level-dependent features (`dxvk_adapter.cpp:172-260`). Venus 25.2 passes these through when the renderer has them | **yes** (subject to renderer features) | `vn_physical_device.c` extension table |
| vkd3d-proton (D3D12) | Vulkan on Venus. Uses `EXT_mutable_descriptor_type`, `KHR_push_descriptor`, `EXT_robustness2` and more, all passed through by Venus. `EXT_descriptor_buffer` is not passed through, so vkd3d-proton falls back to descriptor sets. Sparse binding is disabled on lavapipe (`vn_physical_device.c:847-849`), so no tiled resources on FreeBSD | **yes** (feature-dependent) | same |
| OpenGL, Wayland-native EGL | EGL's DRM path needs the render node named by the compositor (linux-dmabuf feedback or `wl_drm`) (`platform_wayland.c:2508-2552`). Neither ps5wl nor nested KWin (no dma-buf import) names one. EGL retries with zink, fails the same way, then uses llvmpipe (`MESA-25.2.0:src/egl/main/eglapi.c:695-711`) | **no** (llvmpipe) | |
| OpenGL, X11 (Xwayland) | Xwayland has no glamor (it needs GBM/dma-buf from its parent), hence no DRI3, so EGL-X11 rejects zink without multibuffers (`platform_x11.c:1301-1306`) and GLX uses drisw | **no** (llvmpipe) | |
| Nested KWin (Plasma 5.27 / 6.x) | OpenGL compositing only if the parent has linux-dmabuf and a GBM/DRM device. Otherwise QPainter (CPU) | CPU | `KWIN-5.27:…/wayland_backend.cpp:556-563`; `KWIN-6.4:…:548-556` |
| zink in general | needs the DRM device from the windowing system as above. Venus has no dma-buf import, so no EGL dma-buf, so no compositor can advertise linux-dmabuf for its clients | — | `vn_physical_device.c:1004-1024,1163-1166` |

**Kernel-only options for Wayland-native GL** (Main's list):

- **(a) The bridge advertises `zwp_linux_dmabuf_v1` feedback naming `renderD128` to the clients of the *outer*
  bridge.**
  - **Feasible, at a cost:** an in-kernel Wayland interposer.
    - It must inject a registry global and implement the dma-buf objects locally.
    - Wayland servers reject gaps in client object IDs (libwayland's `wl_map_insert_at` → EINVAL; the old lane hit
      this, commit `4bb77c1ef`). Every locally handled new_id therefore needs a filler request toward the server, for
      example a `wl_display.sync` whose `done`/`delete_id` the interposer swallows. The interposer must also synthesize
      `delete_id` toward the client.
    - Feedback events need a format-table memfd and the `renderD128` dev_t.
    - `create_params` answers `failed`.
  - **What it unlocks:** zink on Venus for GL programs connected **directly** to ps5wl. Stock EGL's DRM path then
    finds the render node; virgl fails on the Venus-only capset; EGL retries zink (`eglapi.c:701-704`); kopper
    presents through Venus WSI.
  - **What it does not unlock:**
    - applications inside a nested desktop. Their compositor (KWin) advertises dma-buf only if its own EGL can import
      dma-bufs, which zink-over-Venus cannot;
    - KWin GL compositing;
    - gamescope.
  - **Side effect:** KWin, seeing linux-dmabuf from its parent, tries its GBM/OpenGL backend first
    (`KWIN-6.4:…/wayland_egl_backend.cpp:268-275`) and must fail back to QPainter [INFERENCE].
  - **Cost:** about 10–15 days, plus a permanent protocol parser in the kernel.
- **(b) Guest-side dma-buf only.** The kernel already exports blob resources as dma-bufs.
  - Venus advertises `VK_KHR_external_memory_fd`/`VK_EXT_external_memory_dma_buf` only when the **renderer** exposes
    `VK_EXT_external_memory_dma_buf` (`vn_physical_device.c:1004-1024,1163-1166`). The renderer's extension list
    travels inside the Venus stream, which the core does not parse (§3.11).
  - **Unlocks nothing.**
- **(c) Kernel-controlled selection inputs** (sysfs/udev properties, driver names).
  - Mesa's loader uses the kernel driver name or PCI IDs only to pick *which* driver to load for a DRM fd it already
    has. Wayland/X11 GL get that fd only from the windowing system.
  - No kernel-visible property puts zink on a render node without the compositor naming it.
  - A VIRGL capset would select virgl (GL over virtio), but the servers have no GL renderer (ps5wl Mesa is built
    without GL: `OLDPLAN:132`).
  - **Unlocks nothing.**

**Recommendation.**

- **Do not build (a).** Real dma-buf (§3.11, S1+S2) supersedes it.
- **Until S1/S2 land,** GL runs on llvmpipe and Vulkan/D3D run on the GPU with stock Mesa. That is the acceptance
  state of the first desktop gates.
- **After S1/S2,** stock Mesa reaches the GPU for GL without any Linux-side setting:
  - EGL/GBM fall back to zink by themselves (`eglapi.c:701-704`; `gbm_dri.c:284-300`);
  - compositors advertise dma-buf feedback.

**Comparison with "Plasma on X11"** (revision 3's fallback):

- Without environment variables it gives llvmpipe GL too (X11 row above). It also loses KWin's Wayland session.
- **Plasma Wayland nested stays the default.**

**Older or incomplete distributions** (degrade, never crash):

| Distribution state | Result |
|---|---|
| No Venus ICD installed (e.g. Arch without `vulkan-virtio`) | Vulkan uses lavapipe if present, otherwise none; GL uses llvmpipe |
| Mesa < 25.2 with Venus (e.g. Debian 13 with 25.0.x) | Venus enumerates, but its WSI is hardware-only. Surface-support queries fail, so applications that choose devices by surface support move to lavapipe. Applications that do not (risk, R6) may fail: `gpu=off` is the kernel-side escape |
| Context refusal (quota) | with L1, a clean `vkCreateInstance` failure |

### 3.11 Adding dma-buf (ruling 7: a design goal)

ps5-wayland changes are allowed when they have a demonstrated cause, and dma-buf is one (§4). This section therefore
ranks kernel-only variants against variants that change the GPU server (gpud) and the compositor.

**Facts that fix the shape of any solution.**

- **F1 Venus decides from the renderer.** It advertises `VK_KHR_external_memory_fd`/`VK_EXT_external_memory_dma_buf`
  only if the renderer advertises `VK_EXT_external_memory_dma_buf` (`vn_physical_device.c:1004-1024,1163-1166`). The
  kernel can already PRIME-export shareable HOST3D blobs as Linux dma-bufs (stock `virtio_gpu`), but stock Mesa never
  uses that unless F1 holds.
- **F2 PS5 RADV.**
  - It has `VK_EXT_external_memory_host` and **no dma-buf or opaque-fd export** (`PSW:docs/PS5-DEV-GUIDE.md:306-309`).
  - gpud already backs every mappable `VkDeviceMemory` with a server `SHM_ANON` object imported as a host pointer, and
    exports blobs as that SHM fd (`PSW:gpu-server/core/patches/0001-in-process-host-memory.patch:66-137,340-354`;
    `PSW:gpu-server/core/gpud.c:204-237`).
  - ps5wl's wlroots already imports host-pointer memory as Vulkan images (`PSW:deps/ps5/patches/wlroots/0005-vulkan-host-memory-render-targets.patch:332`;
    `README.md` "Allocator/buffer ABI").
  - gpud and the compositor are **one process on one RADV device**.
- **F3 vtest.**
  - Blobs are server-allocated only: `RESOURCE_CREATE_BLOB(HOST3D, flags, size, blob_id)` → fd (`vtest.c:204-211`).
  - No command imports a resource into another connection (`vtest.c:172-265`).
  - Upstream vkr imports DMABUF/OPAQUE, not SHM (`PSW:gpu-server/render/LKL-DEVICE.md:105`).
- **F4 Stock Mesa fallbacks need no Linux settings** once a dma-buf-capable Venus exists:
  - EGL retries zink when virgl fails on the Venus-only capset (`eglapi.c:701-704`);
  - GBM retries zink the same way (`MESA-25.2.0:src/gbm/backends/dri/gbm_dri.c:284-300`).
- **F5 Consumers.**
  - Nested KWin needs a parent with linux-dmabuf and a DRM device for GL compositing (`KWIN-6.4:…/wayland_backend.cpp:548-556`).
  - Stock EGL on Wayland needs its compositor's dma-buf feedback (`platform_wayland.c:2508-2552`).
  - gamescope needs `KHR_external_memory_fd` + `EXT_external_memory_dma_buf` (`GAMESCOPE:src/rendervulkan.cpp:589-590,606-621`).

**Variants.**

| ID | Variant | Changes | Size / risk | Unlocks |
|---|---|---|---|---|
| **S1** | **gpud dma-buf over SHM.** Linear-only cross-process sharing (see the S1 design below) | `PSW:gpu-server/core/patches/` (new patch over the 0001 machinery): extension, property, export and import paths in vkr. `PSW:gpu-server/vtest/vtest.c:172-265`: one new command. `PSW:gpu-server/core/gpud.c:204-237`: `gpud_core_import`. **Kernel:** the core sends `IMPORT` on `CTX_ATTACH_RESOURCE` from another context (§3.9 row changes from error to import); shareable blobs | ps5wl ≈ 300–450 lines, **10–15 days**; kernel 3–4 days. **Risk medium-high:** vkr internals; RADV host-pointer *images* (only buffers are probed on hardware, `PSW:gpu-server/PLAN.md:317` C2a); Venus/zink behaviour with renderer-emulated dma-buf; linear rendering cost | Inside Linux: zink dma-buf import/export; GBM on the render node (F4); Xwayland glamor → DRI3 → **X11 GL on GPU**; `EGL_EXT_image_dma_buf_import`; **gamescope can start** (F5). Still not KWin GL: the parent lacks linux-dmabuf |
| **S2** | **ps5wl linux-dmabuf.** The compositor offers `zwp_linux_dmabuf_v1` v4 (linear format table; feedback `main_device` = the Linux render node dev_t `makedev(226,128)`, the first DRM render node in Linux; `virtio_gpu` is the only render-capable device). It imports each dma-buf buffer as a host-pointer linear image, or as a buffer plus a GPU copy into its texture, through the existing host-memory ABI | `PSW:compositor/src/ps5wl.c:1227-1242` (renderer init: create the linux-dmabuf global with a renderer that accepts host-memory dma-buf); wlroots patch beside `0005` (dmabuf import from an SHM fd as host memory; linear); a gpud call `gpud_wait_resource_idle(fd)` used before sampling (cross-context ordering, below). **Kernel:** the bridge translates a Linux dma-buf whose exporter is a `virtio_gpu` blob into that blob's native SHM fd (descriptor translation; no parsing) | ps5wl ≈ 250–400 lines, **8–12 days**; kernel 2–3 days. **Risk medium:** ordering/sync; compositor stalls bounded by a timeout | With S1: **KWin OpenGL compositing** (F5) → KWin advertises dma-buf feedback to its clients → **Wayland GL on the GPU inside desktops**; zero-copy presentation to ps5wl (no WSI CPU copy); gamescope nested on the Wayland backend. Without S1: only GL-device discovery for direct clients (like K-a) |
| **K-a** | Kernel-only fake feedback: the bridge interposes Wayland, injects linux-dmabuf feedback naming `renderD128` and answers `create_params` with `failed` (§3.10) | kernel interposer (registry injection, ID fillers, synthetic `delete_id`) | 10–15 days; **permanent in-kernel Wayland parser; high risk** | GPU GL only for programs directly on ps5wl. Not desktops, not KWin GL, not gamescope. Pushes KWin into a GBM attempt that must fail back [INFERENCE] |
| **K-d** | Kernel-only translation of LINEAR dma-buf `create_params` into `wl_shm` over the same pages (with S1 instead of S2) | K-a plus pool/buffer translation | 15–20 days; **high risk** (parser) | With S1: the same as S1+S2, but ps5wl uploads `wl_shm` (one copy) and the kernel carries a Wayland parser |
| **K-b** | Guest-side dma-buf only | none (exists) | — | **Nothing** (F1) |
| **K-c** | Kernel-controlled selection inputs (sysfs, driver names, a VIRGL capset) | — | — | **Nothing**: Mesa obtains the DRM device from the windowing system. A VIRGL capset needs a GL renderer the servers lack |
| **S3** | Real export from PS5 RADV | — | — | **Impossible:** no dma-buf or opaque-fd export (F2) |

**S1 design.**

- **Advertisement.** gpud's vkr advertises `VK_KHR_external_memory_fd` + `VK_EXT_external_memory_dma_buf` to Venus
  clients and **emulates `VK_EXT_image_drm_format_modifier` with LINEAR as the only modifier**. The original text here
  said "no modifier extension, implicit modifiers"; that is wrong: stock Venus refuses every external image whose tiling
  is not `DRM_FORMAT_MODIFIER_EXT` (Mesa `vn_physical_device.c`, `vn_GetPhysicalDeviceImageFormatProperties2`, "venus
  doesn't support legacy tiling for scanout purpose"), and the B15 run reproduced it
  (`external_image_properties VkResult -11`). vkr therefore advertises the extension to the client, answers
  `GetImageDrmFormatModifierPropertiesEXT` with LINEAR, reports the explicit pitch of the (LINEAR) image, and strips the
  extension and the emulated handle types from what the driver sees.
- **Export.** vkr forces every image or buffer created with `VkExternalMemory*CreateInfo(DMA_BUF)` to
  `VK_IMAGE_TILING_LINEAR`, in a host-pointer-importable memory type (SHM-backed, as today). Exporting the
  `VkDeviceMemory` is the existing `CREATE_BLOB` SHM path.
- **Import across contexts.** A new vtest command `VCMD_RESOURCE_IMPORT(res_id, size)` carries the exporter blob's SHM
  fd over SCM_RIGHTS. vkr's resource import accepts SHM by mapping it aligned and importing it with
  `VkImportMemoryHostPointerInfoEXT`, reusing `vkr_shmem_import`.
- **Globally unique resource IDs (required by L3).**
  - The importer's Venus embeds the exporter's ID: PRIME import yields the same `hw_res_handle`.
  - Per-context IDs that both start at 1 would collide in the importing context.
  - S1 therefore replaces ps5wl's per-connection counter (`vtest.c:205-206`, `++c->resource`) with one gpud-wide
    counter (gpud is one process), and `VCMD_RESOURCE_IMPORT` registers the import under the exporter's ID.
  - The FreeBSD stand-in gets the same change in its S1 test patch, run single-process:
    `virgl_test_server --no-fork --multi-clients` (without `--no-fork` every client is a forked process with its own
    resource table, and a resource of another client does not exist: B15 run 6 showed ids repeating per client).
  - Before S1 no cross-context sharing exists, so per-context IDs (L3 keyed by `(ctx, id)`) are correct.
- **Property queries.** `GetPhysicalDeviceExternal{Buffer,Image}Properties` and `GetMemoryResourcePropertiesMESA`
  answer for host-pointer types.

**Ordering and sync (S1+S2).**

- **Inside Linux,** producers and consumers synchronise as usual: Venus exports sync_files from virtio fences, and Mesa
  imports and exports them into dma-buf reservations through the generic `DMA_BUF_IOCTL_{EXPORT,IMPORT}_SYNC_FILE`.
- **Toward ps5wl,** whose GPU work is in the same process as the producer's context, S2 waits on the producer
  context's latest submitted fence before sampling a newly committed buffer: `gpud_wait_resource_idle`, resolved by
  SHM identity, which ps5wl already tracks (`deps/ps5/patches/wlroots/0004-report-shm-import-descriptor-identity.patch`).
- This is coarse but correct, and needs no explicit-sync protocol or kernel parsing.

**Ranking.**

1. **S1 + S2** (recommended).
   - Every consumer gets the GPU: Vulkan, DXVK and vkd3d-proton; GL in nested desktops (Wayland and X11); KWin GL;
     gamescope.
   - Presentation becomes zero-copy.
   - The kernel adds only descriptor translation and the import command. No protocol parsing.
   - Cost: ps5wl about 18–27 days; kernel 5–7 days.
2. **S1 + K-d.** The same reach without touching ps5wl's compositor, but it adds a permanent in-kernel Wayland parser
   and one copy per frame. Kernel 15–20 days.
3. **S1 alone.** X11 GL on the GPU, and gamescope starts. Nested KWin stays QPainter and Wayland GL stays llvmpipe.
4. **K-a.** GPU GL only for programs directly on ps5wl.
5. **K-b, K-c, S3.** Nothing.

**Where the changes go.**

- ps5-wayland changes for S1/S2 are made **directly in the existing `~/ps5_wayland` checkout** read for this plan (the
  user keeps a backup). No fork, no copy, no long-lived branch.
- Each change carries its evidence (F1–F5) in its commit message.
- The FreeBSD stand-in (`virgl_test_server` + lavapipe) gets the equivalent of S1 only through test-only parity
  patches (§5.2). Until S1 lands, the stand-in masks dma-buf so that it behaves as the PS5 does.

### 3.12 Audio: stock virtio-snd → PulseAudio native client in the core

**Why.**

- Stock distributions run PipeWire or PulseAudio with their own `$XDG_RUNTIME_DIR/pulse/native`.
- Native PipeWire/ALSA clients never touch a Pulse socket.
- Redirecting them would need Linux-side configuration, which ruling 1 forbids.
- A kernel sound card is picked up by every audio stack by default.

**Device** (`core/dev/dev_snd.c`).

- virtio-snd for Linux's stock `virtio_snd` driver (`CONFIG_SND_VIRTIO`).
- One output stream: S16LE, 48 kHz, stereo, matching the ps5wl sink (`PSW:audio/module-ps5-sink.c:16-19`). Capture is
  later.
- Control requests: PCM info, set params, prepare, start, stop, release.
- The tx queue carries period buffers.

**Backend.**

- A minimal PulseAudio native-protocol client (protocol 35) over `kern_connectat(bridge_dirfd, "pulse/native")`:
  - `AUTH` (anonymous accepted, `embedded.c:103`);
  - `SET_CLIENT_NAME`;
  - `CREATE_PLAYBACK_STREAM` (S16LE/48k/2, a target latency);
  - memblock writes paced by the server's `REQUEST`s;
  - `DRAIN`/`DELETE_PLAYBACK_STREAM`.
- No SHM (copy path, as negotiated today).
- The tx buffer completes when consumed into the stream, which paces ALSA.

**Disconnect.** The stream errors: pending tx buffers complete with `VIRTIO_SND_S_IO_ERR`, Linux reports an xrun/error
and PipeWire restarts the stream. The next start reconnects. No Linux process has to die.

The guest kernel backports Linux `f0e9db0f84249` to clear partially filled period messages on PCM PREPARE.
RELEASE completes queued TX buffers, but cannot clear a short period that was never sent by the driver.
`scripts/core-snd.py real-reopen` tests 512-frame MMAP writes into 480-frame periods, followed by
same-file DROP and XRUN restarts without new HW_PARAMS.

**As built (B6, WaylandBridge, 2026-11-16):**

- Code: `core/dev/dev_snd.c` + `dev_snd_pa.c`; BOOT `--snd DIR NAME`; `lklctl snd stats`; `CONFIG_SND_VIRTIO`.
- The PA connection is made at the first PCM prepare.
- tx completion is paced by the server's `REQUEST` credit, with a cap on how far Linux may run ahead (the server
  holds at most buffer − period). `tlength` = buffer/2.
- **Qualified:**
  - 14.4, 11.4 and 11.0 against the native PA peer: bit-exact tone; hot kill/restart, 20 + 3 cycles;
  - 14.4 against real PulseAudio with stock Ubuntu `aplay`: bit-exact monitor capture; 3 kill/restart cycles.
- **Inherent limit:** ALSA's `wait_for_avail` returns `EIO` after about 1.1 × buffer time without hardware-pointer
  progress, so any server stall longer than that surfaces to the application as `EIO` (R21).
- Capture (rx) is not implemented (C13).

**Cost and surface.** About 10–14 days. The core now *speaks* the PA protocol (a bounded tagstruct subset), not just
relays it. Fuzzing was planned in B11, which is deferred indefinitely (C23).

### 3.13 Gamescope, SteamOS and Bazzite (later targets)

**gamescope requirements** (`GAMESCOPE:src/rendervulkan.cpp`):

| Requirement | Source | Satisfiable here? |
|---|---|---|
| Vulkan device with `VK_KHR_external_memory_fd` + `VK_EXT_external_memory_dma_buf` (always enabled; missing → abort) | `:589-590,606-621` | **no**: Venus advertises them only with renderer dma-buf (§3.11) |
| `VK_EXT_image_drm_format_modifier` | optional, falls back (`:456-466,517-520`) | — |
| `VK_EXT_physical_device_drm` and an opened render node | `:470-504`; warns without | Venus provides `EXT_physical_device_drm` (`vn_physical_device.c:1197`) |
| KMS (DRM backend, the SteamOS "embedded" session) | needs a primary node with planes | **no**: render-only device. Scanouts would not help while the first row fails |
| Nested mode (Wayland/SDL backends) | no KMS | blocked by the first row |

**Consequence.**

- SteamOS's and Bazzite's gaming sessions cannot start until **S1** (§3.11), and present nested only with **S2**.
- The stock embedded gamescope session uses the DRM/KMS backend, which needs a primary node with planes. Running it
  unchanged would additionally need virtio-gpu scanouts whose frames the core presents to the outer compositor. That
  is provided by B18 (§3.20). gamescope's Wayland backend remains the default nested path.
- **Kernel-side answer without S1: none.** Faking the extension would fail at the first buffer import.

**Desktop modes work as any distribution:**

- SteamOS desktop mode is Plasma 6.
- Bazzite ships KDE (Plasma 6) and GNOME images.
- Steam itself runs as a desktop application (X11/CEF): llvmpipe GL for its UI, games on Venus through Proton's bundled
  DXVK/vkd3d-proton.
- Steam Input needs `uinput`/`evdev` (present).

**GNOME (Bazzite GNOME).** A nested gnome-shell/mutter on a Wayland parent without linux-dmabuf is **unverified**
[INFERENCE]. Decision: acceptance uses KDE images, and GNOME is exercised in B14 as a recorded, non-gating row. With
B18, GNOME boots on KMS like any display-manager session.

### 3.14 Hot connect and disconnect

**(1) Server absent; reaching a new server.**

- Bridge listener (outer Wayland) lives from BOOT to HALT. Each accept triggers one `connectat`. On failure the Linux
  connection is reset (`ECONNRESET`), so the nested compositor exits with a connection error. No probing.
- **GPU contexts:** created against whatever server is bound. Absent, refused or over quota → LOST (L1: clean ioctl
  error).
- **Audio:** reconnects at the next stream start.
- Capset bytes are compared on every new context.

**(2) Teardown.**

1. **Wayland connection.**
   - Queued server bytes and rights are delivered, then the Linux peer gets `ECONNRESET` (`sk_err`, as Linux's
     `unix_release_sock` does on close with unread data). Never a plain EOF.
   - Rights are closed exactly once. Relays close.
   - Imported SHM slots are revoked: fault → **SIGBUS**, `read` → `EIO`, `mmap` → `ENODEV`.
   - The nested desktop exits, and with it every application inside it.
2. **GPU context.**
   - Pending fenced requests complete with `RESP_ERR_UNSPEC`, so Linux fences signal and nothing hangs in the kernel.
   - Later commands fail immediately.
   - Venus aborts on its 3 s ring watchdog (`vn_common.c:256-300`).
   - Blob slots are **not** revoked. Pages stay valid but stale, and are never reused until Linux `UNMAP_BLOB`/`UNREF`
     at process exit. This avoids a `virtio_gpu` mmap-zap hook.
3. **Audio:** the stream errors and restarts later (§3.12).
4. **memfds:** untouched.

**(3) Lifetimes:** §3.16.

**(4) PS5:** §6.

**(5) Tests:** §5.5.

### 3.15 Booting stock, immutable and ostree distributions under the core

**Today.** BOOT mounts a root disk (fstype selectable), extra mounts, switches root and runs `/sbin/init`. There is no
initramfs, no module loading and no firmware boot (`core/include/lkl_core_abi.h:327-357`).

**Consequences common to all distributions:**

- The distribution's bootloader, kernel, initramfs and modules never run, so **Secure Boot, shim, UKIs, module
  signing, lockdown and TPM measured boot are not involved**.
- LUKS-encrypted roots would need `DM_CRYPT` plus passphrase entry: later work.
- Every needed driver is built into our kernel. `systemd-modules-load` failures are harmless.
- Display managers (SDDM/GDM) fail without KMS. Sessions are started by the controller (§3.2), and the failed DM unit
  is harmless [INFERENCE: B12 confirms per distribution].

| Family | Root layout | What BOOT must do | Kernel features |
|---|---|---|---|
| Plain (Ubuntu, Debian, Fedora Workstation, Arch) | ext4 or btrfs (Fedora: subvol `root`) on a GPT partition | select **partition** and **mount options** (`subvol=`): a small BOOT ABI addition (`root_part`, `root_opts`); systemd mounts the rest from fstab | GPT/MSDOS partition parsing, `BTRFS_FS` |
| ostree / composefs (Bazzite, Fedora Atomic) | physical root = sysroot partition; deployments under `/ostree/deploy/<os>/deploy/<csum>.<n>`; `ostree=` kernel argument | mount the sysroot and run the deployment's `ostree-prepare-root` as PID 1 [INFERENCE: OSTree supports running without an initramfs]. It sets up the deployment, composefs `/usr`, `/etc` and `/var`, then execs systemd. The cmdline is passed through unchanged | `OVERLAY_FS` with metacopy/redirect and data-only lowers, `EROFS_FS` (+ file-backed: present), `BLK_DEV_LOOP`, optional `FS_VERITY` |
| SteamOS (A/B, read-only btrfs root, `/etc` overlay, `/var` and `/home` partitions) | `rootfs-A`/`rootfs-B` | mount the active slot read-only. **Open:** SteamOS builds its `/etc` overlay in its own initramfs hooks [INFERENCE]; BOOT must replicate it through `lkl_boot_mount` entries, or the hook's equivalent must be identified (B12 research) | `BTRFS_FS`, `OVERLAY_FS` |
| Snaps (Ubuntu Firefox) | squashfs + loop + AppArmor + seccomp | — | squashfs (present), `BLK_DEV_LOOP`, AppArmor (present) |
| Flatpak / portals | user namespaces, FUSE | — | `USER_NS` (present), `FUSE_FS` |
| Fedora / Bazzite SELinux | runs disabled without kernel SELinux | optional `SECURITY_SELINUX` (later) | — |

**PS5 stock Kubuntu root (after m3bk).** The earlier desktop root filled its
8.37 GB filesystem and its Firefox snap seed lacked the essential `core` snap;
snapd reported `cannot seed: essential snap "core" required by model missing`.
`build/winevenus-kubuntu-24.04/build-image.sh` now assembles the full
`kubuntu-desktop` metapackage with Recommends, NetworkManager's installer
netplan configuration, and the stock Firefox snap, using snapd's signed classic
model and assertions for `snapd`, `core`, `bare`, `core26`, `gnome-core26`,
`mesa-2604`, `gtk-common-themes` and `firefox`. Its compact 12 GiB ext4 image
passed host `e2fsck -fn` (171605 files, 1617917/3145728 blocks). In the m3bm
PS5 boot, `snapd.seeded.service` finished and graphical.target was reached;
**launching Firefox itself has not yet been verified**. To avoid sending 256 GiB
of zeroes over FTP, upload the compact image contiguously to a new staging
path, extend **only its backing file** with one zero byte at offset
274877906943 (256 GiB minus one), then require a read-only PS5-side
SHA256 of **all 274877906944 logical bytes** to match the trusted host
digest before any rename or BOOT. Size and a hash of only the compact
prefix are insufficient: the PS5 FTP server truncates previous content
on multi-span REST+STOR (the m3br benchmark root failed full SHA).
The trusted full hash is the compact image followed by 244 GiB of zeroes,
streamed through SHA256 on the host without allocating a 256 GiB host image.
Preserve the previous live root until the full check passes; only then
back it up and atomically install the staging file. The ext4 filesystem is
still 12 GiB at that point; per the user's request, **the user**, not the
installer, runs `resize2fs` in the guest to use the new backing-file space.

The deployed compact image **already contains** the enabled
`getty@tty1.service` symlink (`debugfs` inode 2089); do not alter the user's
live root based on the mistaken hypothesis that its getty was disabled.
Whether the service is active and whether guest keyboard input reaches the
VT rather than Xorg on tty2 require a read-only guest service/VT snapshot.

**Root assembly by source-string mounts (B14).** An initramfs assembles the root of an immutable distribution with bind mounts, an overlay and
file-backed filesystems, none of which fit `lkl_boot_mount` (block device + path). `lkl_ctl_boot_args` therefore has `xmounts[]`
(`struct lkl_boot_xmount`: flags `BIND/REC/RO/MKDIR/DISK/PRIVATE`, a `source` string, `fstype`, an ABSOLUTE `path` in the pre-switch namespace
and mount data) and `newroot`, the mount point the root switch moves onto `/` (default `/root`). They run in order after `mounts` and before
the switch, on the same guarded BOOT stack as the existing root step (`core/entry/rootfs.c`); `lklctl boot --xmount 'FLAGS|SOURCE|FSTYPE|/PATH[|OPTIONS]'
--newroot /DIR`. Host-tested against the syscall mock (`tests/core_entry_k1_host.c`).

### 3.16 Lifetime and reference rules

- **Objects:**
  - `conn` owns its socket, relays and imported slots;
  - `gctx` owns its vtest socket, doorbells, syncs and blob slots;
  - `sstream` owns its PA connection;
  - `slot` holds `{file ref, shm_map kva, pages, window kva, LIVE→REVOKING→REVOKED→FREED}`.
- **R-1** Faults take `invalidate_lock` shared and re-check LIVE. Revoke takes it exclusive, then calls
  `unmap_mapping_range`.
- **R-2** PTE zaps → synchronous `pmap_remove` on every projecting vmspace (`docs/KERNEL_LKL_PLAN.md:574,584`).
- **R-3** uaccess copies page by page under the lease. Revoke needs the lease.
- **R-4 Release order:**
  1. no Linux PTE;
  2. `pmap_qremove`;
  3. `shm_unmap` of **whole `kernel_map` entries only**. FreeBSD merges adjacent `shm_map`s of one object into a
     single entry, and `shm_unmap` of a part returns EINVAL ("caller must unmap the entire entry",
     `uipc_shm.c`). Its pages then stay wired. B10 measured +4130 wired pages per 16 MiB memfd mapped in 64 KiB
     chunks, about 64 MiB per nested desktop session pair. The fix (dead-pending chunk slots + chain flush,
     `window.c`) is guarded by the memfd gate's `memfd-wire-balance` row: ±128 pages over 10 rounds after a warm-up;
     200-round runs stay bounded on 14.4/11.4;
  4. `fdrop`;
  5. the range is free.

  A FREED slot with a live PTE is a core bug and leads to DEAD.
- **R-5** Server-side references are independent.
- **R-6** Races (fault, socket I/O, submit, fence wait, rights reception, `MAP_BLOB`, HALT) take the paths above. HALT
  is bounded at 10 s, then EBUSY.
- **R-7** Server errors are counted, never DEAD.

### 3.17 Security, limits, counters

- The core parses only control messages, descriptor types, fixed virtio-gpu/vtest/virtio-snd records and the
  PA-protocol subset it speaks. Venus and Wayland bytes are opaque.
- The core reaches only sockets inside `bridge_dirfd`. Linux never holds native descriptors. No window page is
  executable.
- **`STATUS` counters:** connections, GPU contexts and requests, doorbells, audio streams, slots, wired pages, native
  descriptors.
- **Accepted risk:** servers parse Linux-controlled bytes as they do for native clients. A GPU fault is console-wide on
  the PS5.

### 3.18 Code, ABI, imports and kernel config

**Core files:**

- `core/bridge/`;
- `core/dev/dev_gpu.c` + `dev_gpu_vtest.c`;
- `core/dev/dev_snd.c` + `dev_snd_pa.c`;
- `core/mm/mm_window.c`;
- `dev_virtio.c` shared-memory registers;
- `mm_proj.c` window lookup;
- `frame.c` VKMS selection;
- `boot.c`/`ctl.c`: BOOT fields, `root_part`/`root_opts`, `LKL_CTL_BRIDGE`.

**Linux (`kernel/`):**

- the memfd/import file type, routing, uaccess/projection;
- the bridge irq→eventfd;
- the reset helper;
- **L1**, **L2**, **L3** (resource IDs).

**Config** (minimum kernel uAPI for the design):

- `DRM`, `DRM_VIRTIO_GPU`, `SYNC_FILE` (render node, syncobjs, sync_file);
- `SND_VIRTIO`;
- `MEMFD_CREATE` (+ sealing);
- `UNIX` with SCM_RIGHTS;
- `INPUT_UINPUT`/`INPUT_EVDEV`;
- `USER_NS`, `SECCOMP_FILTER`, cgroup v2 + `CGROUP_BPF`/`BPF_SYSCALL`;
- `OVERLAY_FS`, `EROFS_FS`, `BLK_DEV_LOOP`, `BTRFS_FS`, `FUSE_FS`, squashfs, AppArmor;
- partition parsers;
- optional `FS_VERITY`, `SECURITY_SELINUX`.

**Imports:**

- `shm_map`, `shm_unmap`, `pmap_kextract`;
- one kqueue thunk `kq_op` (covers the `kern_kqueue`/`kern_kevent` uses). `struct lkl_kimports` reserved space is now
  exhausted (`reserved[0]` used), so any further import needs a kimports version bump (R18);
- `kern_shm_open`/`kern_shm_open2`, `kern_ftruncate`, `kern_socketpair`;
- optional `fspacectl`.

### 3.19 Alternatives rejected

- vtest-through-bridge without a device: superseded.
- Cross-domain proxy: ruled out.
- vsock: no descriptor passing.
- AF_UNIX host-socket family.
- Exporting LKL RAM.
- Pulse socket passthrough as the audio path: not distribution-agnostic (§3.12).
- The (a) interposer: not recommended now (§3.10).
- Venus stream rewriting (to fake renderer extensions): unsafe, and imports would still fail server-side.
- Multiplexing Venus contexts: per-process object IDs collide.

### 3.20 A KMS scanout on the virtio-gpu device (user question)

**Can we?** Yes. Stock `virtio_gpu` becomes a full KMS driver as soon as the device reports `num_scanouts ≥ 1`:

- it keeps `DRIVER_MODESET|DRIVER_ATOMIC` (`LINUX:drivers/gpu/drm/virtio/virtgpu_kms.c:228-235`);
- it exposes a connector, a CRTC, a primary plane and a cursor plane per scanout;
- it learns modes from `GET_DISPLAY_INFO` (and `GET_EDID` with `VIRTIO_GPU_F_EDID`, `virtgpu_kms.c:165`);
- it re-probes on a config-change `VIRTIO_GPU_EVENT_DISPLAY` (`virtgpu_kms.c:35-55`; `virtgpu_drv.c:126-131`).

**Device additions (core, `dev_gpu.c`).**

| virtio-gpu command | Core action |
|---|---|
| `GET_DISPLAY_INFO` / `GET_EDID` | one scanout. Mode = the outer compositor's output size and refresh (from `wl_output`, or `xdg_toplevel.configure` when fullscreen); `enabled` = surface connected |
| `RESOURCE_CREATE_2D` + `RESOURCE_ATTACH_BACKING` (dumb buffers: pages in LKL RAM) | record the backing page list |
| `TRANSFER_TO_HOST_2D` | copy the damaged rectangle from LKL RAM into the core-owned SHM pool that backs the surface buffer. LKL pages are never exposed to the compositor |
| `SET_SCANOUT` / `SET_SCANOUT_BLOB` (`virtgpu_plane.c:220`) | bind the scanout to a 2D resource (pool copy) or to a **blob**. A blob is already a FreeBSD shm object (§3.7), so it is a `wl_shm` pool on its own SHM fd (zero copy for the linear dma-buf images S1 produces), or a linux-dmabuf buffer once S2 exists |
| `RESOURCE_FLUSH` | `wl_surface.attach/damage/commit`. The flush completes at the compositor's next `wl_surface.frame` callback (pacing) |
| cursorq `UPDATE_CURSOR` / `MOVE_CURSOR` | a cursor subsurface, or `wl_pointer.set_cursor` |

**Presentation: an in-kernel Wayland *client* for one fullscreen surface.**

- It uses a fixed interface subset: `wl_display`, `wl_registry`, `wl_compositor`, `wl_shm` (+ `zwp_linux_dmabuf_v1`
  with S2), `xdg_wm_base`/`xdg_surface`/`xdg_toplevel` (fullscreen), `wl_output`, `wl_seat`/`wl_keyboard`/`wl_pointer`.
- It connects through `bridge_dirfd` like the bridge does.
- It is not a proxy: the core is the only client of that connection. The protocol surface is bounded, like the PA
  client of §3.12.

**Input.**

- A stock `virtio_input` device (`CONFIG_VIRTIO_INPUT`) with a keyboard and an absolute pointer (tablet), fed from the
  surface's `wl_seat`.
- `wl_keyboard.key` already carries evdev codes. The pointer maps to `EV_ABS` on the scanout size.
- libinput in any distribution picks it up without configuration.

**Kernel patches.**

- **L4, paced page flips.**
  - Stock `virtio_gpu` fences `RESOURCE_FLUSH` only for **dumb** framebuffers (`virtgpu_plane.c:145-160,260-261`),
    and waits at most 50 ms (`:157`).
  - It has no vblank support. CRTC flush only notes modesets (`virtgpu_display.c:120-136`), so page-flip events fire
    at commit.
  - Blob framebuffers (GBM: KWin DRM backend, gamescope) would free-run.
  - **L4 fences every scanout flush and completes the page-flip event when the core completes the flush** at the
    outer frame callback. That gives one flip per compositor frame, the information gamescope and KWin pace on.
    About 80–150 lines.
- **L5, in-LKL oracle off switch** (decision C18; **done in B7**).
  - `vkms.disable=1`: a 6-line overlay parameter in `kernel/drivers/gpu/drm/vkms/vkms_drv.c`.
  - snd-aloop's **stock** `snd_aloop.enable=0` (no patch).
  - `lklctl boot --no-oracle` appends both to the cmdline.
  - **Verified in stock Ubuntu:** only `card0`/`renderD128` (virtio) in `/dev/dri`; ALSA card 0 is the virtio
    `SoundCard`; no Loopback.
  - The oracle profile keeps both devices.
- **Config:** `VIRTIO_INPUT`, `DRM_FBDEV_EMULATION` and `FRAMEBUFFER_CONSOLE`, which `config/lkl-systemd.config`
  currently leaves unset (`:95-96`). The in-LKL oracle profile keeps fbdev off.

**What it unlocks.**

| Consumer | Needs | With B18 alone | With B18 + S1 (+ S2) |
|---|---|---|---|
| Plain DRM console (fbcon over DRM fbdev emulation, dumb buffers) | KMS, dumb buffers | **yes** (copy path) | yes |
| Any distribution's display manager (SDDM, GDM, LightDM) booting straight to a session | KMS, input, a seat | **yes**: KWin DRM backend and mutter on dumb buffers render with llvmpipe/QPainter [INFERENCE: per-compositor software paths on KMS] | GPU compositing (GBM on zink needs S1) |
| gamescope's stock KMS session (SteamOS / Bazzite gaming mode as shipped) | KMS atomic, primary + cursor planes, `IN_FORMATS`, a Vulkan device with dma-buf (`rendervulkan.cpp:589-590`), paced flips | no | **yes** (S1 for Vulkan dma-buf; L4 for pacing; S2 makes it zero-copy) |
| The nested default target | — | unaffected | unaffected |

**Hot connect and disconnect: the connector unplugs.**

- **Outer compositor lost** (EOF or error on the core's client connection):
  - `GET_DISPLAY_INFO` reports `enabled = 0`; the core raises `VIRTIO_GPU_EVENT_DISPLAY` and a config-change irq, so
    Linux sends a hotplug uevent;
  - pending flush fences complete immediately (no flip waits forever);
  - `virtio_input` stays present but silent;
  - the core's pool SHM objects and surface state are freed;
  - blob scanouts keep their slots until Linux unreferences them (§3.16 R-4).
- **Reconnection.** Unlike bridge listeners, the core is itself the client here, so it reconnects with a bounded
  backoff (0.5 s → 5 s), using kqueue timers, no spinning. On success it sets `enabled = 1` and raises the event
  again. Linux compositors re-modeset on the hotplug, which the user's rule ("never unable to reconnect") requires.
- **What Linux sees:** KMS clients on the scanout see a monitor unplug and re-plug, not a crash. Whether a given
  compositor survives an unplug of its only output is that compositor's behaviour; the B18 tests record it.

**Cost** (27–40 engineer-days):

- scanout and 2D command set: 6–9;
- in-kernel surface client (+ dma-buf client with S2): 8–12;
- `virtio_input`: 3–5;
- L4 + L5: 3–4;
- connector hot plug and reconnect: 2–3;
- tests: 5–7.

**Decision (approved by the user): add it as B18, after B17.**

- Nested stays the default.
- B18 is the only route to gamescope's **stock** KMS session and to unmodified display-manager boots. It reuses S1,
  S2, the shm window and the hot-plug machinery.
- Its console and display-manager rows do not need S1, so they can be accepted first. The gamescope-KMS row follows
  S1.

### 3.21 Choosing the Venus context limit by measurement (S3q)

**Goal.** Replace ps5wl's default PS5 limits (2 contexts, 128 MiB mappable, 1 GiB device memory per context;
`gpud.c:29-31,263-265`) with values derived from measured PS5 memory.

**Budgets.**

- The foreground app has about 409 MiB of flexible memory, and SHM it maps counts against it
  (`PSW:docs/PS5-DEV-GUIDE.md:137`). gpud's mappable allocations are SHM mapped in that app (F2).
- The direct-memory pool is 12 GiB (`PS5-DEV-GUIDE.md:136`).

**Method** (ps5wl-native console runs through `ps5/console.py` with the baseline check, once PS5 runs resume; no LKL
needed for steps 1–3):

1. **Fixed cost per context.**
   - Start ps5wl.
   - Record the app's flexible and direct memory: the existing allocation diagnostics,
     `PSW:deps/mesa/patches/0003-ps5-allocation-diagnostics.patch` and `0004`, plus gpud's own reservation counters
     (`gpud_memory_reserve`, `gpud.c:53-99`).
   - Then open N = 1…8 idle Venus contexts with a native client (`ps5wl-vkcube-venus` with presentation disabled, or
     the vtest client of `gpu-server/tests`).
   - Per-context delta = (memory at N) − (memory at N−1). Median of 3 runs.
2. **Working set per context type**, under a temporarily raised `max_ctx`:
   - `vkcube` 1080p;
   - a 1080p KWin-GL-like compositor load: Venus WSI double buffer + 2 window textures;
   - a DXVK/vkd3d title proxy: the pinned DXVK and vkd3d-proton triangle tests at 1080p;
   - for each, peak mappable SHM and peak device memory.
3. **Limits.**
   - `host_bytes_per_ctx` = the observed mappable peak of the heaviest supported context type × 1.25.
   - `device_bytes_per_ctx` = the same rule on device memory, capped so that `max_ctx` × device ≤ 75% of the
     direct pool.
   - `max_ctx` = floor((flexible budget − compositor baseline − 64 MiB margin) / (fixed + `host_bytes_per_ctx`)),
     where "compositor baseline" is the step-1 N=0 value.
   - If S1/S2 make GL processes use contexts, the desktop profile's mix (KWin + plasmashell + 2 GL apps + 1 game)
     must fit. Otherwise the plan records which processes fall back to llvmpipe (L1 makes that clean).
4. **Change** (S3q): pass the measured `struct ps5wl_gpud_config` at `ps5wl.c:1189`, commit in `~/ps5_wayland` with
   the measurement table, and re-run step 2's loads at the new limit to confirm no allocation failure below the
   limits.

**Repeat** after S1/S2. Linear dma-buf images may change per-context mappable use.

### 3.22 Stock distributions on a Venus-only virtio-gpu: session mode, Vulkan presentation and GL

**Revision 7: host vrend GL over Zink/Vulkan, dual capsets.** The user selected host-side Zink, **not** guest-side Zink, and retained stock guest Mesa for both GL (`virgl`) and Vulkan (`Venus`). Revision 6 below remains evidence about the older Venus-*only* device; its conclusions that stock GL necessarily selects `kms_swrast` do not apply after a real virgl capset, context and host vrend are installed. The FreeBSD test renderer is virglrenderer 1.2.0 vrend GL over host Mesa Zink/lavapipe; the PS5 production renderer uses host Zink/RADV. Neither test path puts `LIBGL_ALWAYS_SOFTWARE` or a Mesa override in the guest.

| Stock guest command / feature | Core translation, server contract |
| --- | --- |
| `VIRTIO_GPU_F_VIRGL`, `RESOURCE_BLOB`, `CONTEXT_INIT` and PCI DRM major 0 | Existing features remain; capset indices enumerate Venus id 4, VIRGL id 1, VIRGL2 id 2 only when both virgl caps answered at BOOT. `GET_CAPSET_INFO` returns the true cached length; `GET_CAPSET` returns immutable, bounded server bytes. Venus-only servers keep id 4 alone. Stock Mesa `GETPARAM(3D_FEATURES,CAPSET_QUERY_FIX,RESOURCE_BLOB,HOST_VISIBLE,CONTEXT_INIT,SUPPORTED_CAPSET_IDs)` then selects virgl2 while its Venus ICD still selects id 4. `RESOURCE_UUID` / cross-device sharing are not advertised. |
| `CTX_CREATE` / destroy, `SUBMIT_3D`, fence | One protocol-4 vtest socket per virtio context with `CONTEXT_INIT(1/2/4)`; unmodified `SUBMIT_CMD2` preserves opaque virgl command bytes and per-context sync values/doorbell fence ordering. Virgl1/2 support ring 0 only, as vrend rejects nonzero ring indices; Venus keeps its existing multi-ring timelines. A broken connection transitions its context to LOST; no spinning or forgotten fences. |
| `RESOURCE_CREATE_3D`, `CTX_ATTACH/DETACH`, `RESOURCE_UNREF` | A long-lived device anchor context `CONTEXT_INIT(1)` creates low-half global guest IDs via `0x102 CREATE_GLOBAL` (11 words; final word is `VIRGL_RESOURCE_Y_0_TOP`, not a shared-memory size), carrying the guest resource flag exactly; each virgl socket attaches by `0x101 ATTACH_GLOBAL`, detaches via vtest `RESOURCE_UNREF`. The anchor owns the resource until guest UNREF; Venus blobs use server-created high-half IDs. Closing a socket drops its refs; anchor EOF or failed kqueue re-arm drops the anchor, invalidates its 3D resources until UNREF, and a new create reconnects. |
| `RESOURCE_ATTACH/DETACH_BACKING`, `TRANSFER_TO/FROM_HOST_3D` | Backing entries must be inside LKL-owned Linux RAM; at most 32,768 entries / 256 MiB per resource, 524,288 entries per device and 256 MiB renderer staging per device. `0x104` passes only id + backing size to create a renderer-owned staging iov, `0x105` detaches it; no guest RAM pointer or native descriptor crosses vtest. Host `0x103 TRANSFER_LAYOUT` returns checked format/block geometry, required bytes and effective strides. Core independently verifies bounded row/stride/layer arithmetic, backing length and a 64 MiB request cap, then uses socket vtest `TRANSFER_PUT/GET` (not GET2/PUT2: those need renderer-mapped shared memory). PUT sends precisely the data-size word's byte count (no word padding, as the pinned renderer consumes exactly that count). FROM copies *only* live rows through a persistent backing cursor, walking each guest iov at most once, never copying padding. |
| In-band virgl `VIRGL_CCMD_TRANSFER3D` (opcode 43) inside `SUBMIT_3D` | vrend operates on its persistent renderer-owned iov, not the guest's backing; per-context core parses bounded virgl command headers, splits a batch at each transfer while preserving command order, `0x106 STAGING_PUSH` mirrors Linux bytes immediately before a TO_HOST submit, and `0x107 STAGING_PULL` reads bytes immediately after FROM_HOST. A 0x103 layout query bounds each rectangle/stride/offset against the renderer resource and guest backing; a failed pull leaves guest RAM unchanged. The host vtest-4 extension returns errno on backing and staging operations and consumes/emits exactly the requested byte count (no 4-byte padding). The last split batch carries the original sync point; guest fences still retire on the native vtest doorbell. A disconnected server loses context and anchor resources; fresh 3D creates reconnect. |
| `SET_SCANOUT` of a 3D B8G8R8X8/ARGB resource, `RESOURCE_FLUSH` | The existing paced presenter reads back damage through vtest GET on the anchor, then copies changed rows into the rotating Wayland/headless buffer. A 1920×1080 full frame costs 8,294,400 socket bytes plus the presenter copy; damaged regions cost `4*w*h`. Renderer loss fails queued flushes, unbinds the lost scanout and leaves Linux free to re-probe/recreate it. Later zero-copy needs exporter-backed GL images / native image import; it is not simulated here. |

The presenter owns a submitted buffer until its frame callback (or 200 ms timeout), independently of the guest flush that caused it. Xorg/glamor rapidly rebinds distinct 3D framebuffer resources; rebinding may cancel the old flush but must not permit the pump to overwrite the still-in-flight presenter buffer index. A callback without a remaining flush still retires that buffer and pumps the new bound resource, avoiding three permanently busy buffers and stalled later fences. Completed virgl ring-less submit fences also enter the scanout timeline, so a later submit cannot overtake an earlier paced scanout flush.

The current FreeBSD stand-in **and** current gpud both accept at most 64 MiB per staging request and consume/send exactly the declared byte count, with no 4-byte padding or staging-limit `GET_PARAM`. The core bounds each legal in-band transfer to 64 MiB and splits its socket mirror through one named staging-chunk limit (64 MiB in production; 8 MiB only under native `LKL_DEV_TEST` for boundary and byte-order tests). It does not invent a second PS5 wire contract or advertise virgl on PS5 by default.

**Safety gate:** `lklctl boot --gpu DIR NAME --gpu-virgl` is the explicit opt-in for virgl capsets 1/2. With no flag, the PS5 BOOT path does not query 1/2 and remains Venus-only even if the renderer advertises them; the boot ABI and device config reuse a previously reserved flag bit without changing either struct's layout. In-band FROM_HOST is asynchronous on gpud: core submits an internal sync point, parks the stream (only its context waits) until that sync point's doorbell fires on the device pump, and only then issues `STAGING_PULL` or publishes Linux RAM. The final split batch carries its original guest fence with a strictly later sync value.

Mesa also emits in-band `VIRGL_CCMD_COPY_TRANSFER3D` (opcode 45): its word 1 is the GL image/buffer, word 12 is a separate renderer staging resource, word 13 the staging byte offset and word 14 holds synchronization/direction flags. Core queries GL geometry but bounds and mirrors the separate staging resource's guest backing; a GL resource need not have backing. The same per-context bounded FROM_HOST fence and atomic guest write apply.

`PIPE_BUFFER` (virgl target 0) declares its width in **bytes**, not pixels: Mesa's glamor staging buffers are routinely multiple MiB wide. Core permits up to 256 MiB per buffer with height/depth/array_size all one, while textures retain the 16384-pixel dimension limit and a conservatively charged 256 MiB allocation bound. A malformed `TRANSFER3D` / `COPY_TRANSFER3D` request receives `ERR_INVALID_PARAMETER` without poisoning an otherwise live context; only transport or renderer-protocol failure loses the context.

**Native acceptance:** `tests/core_gpu_host.py` full suite and `--tsan` on the private core, including a dual-capset in-process mock vrend with global resources, hostile transfer bounds, mixed Venus/virgl fence order, 3D frame hashes, loss and reconnect. **VM acceptance (slot 6):** the untouched Kubuntu 24.04.5/Mesa 25.2.8 image must show `virgl (...)` in `eglinfo -B -p gbm`, `glxinfo -B`, `es2_info`; Xorg glamor and per-screen DRI3, KWin GL compositing, Venus `vkcube` xcb/Wayland, no *guest* llvmpipe. Measure first-frame time and socket readback bandwidth; record the observed results, not a prediction, under `artifacts/wayland-bridge/virgl-core/`.

**Revision 6 (2026-11-18): measured on stock guests.** This revision corrects revision 5; the text below the line is
kept as history and is superseded where it conflicts. Owners: Contract (B15/B16), Ia32Exec2 (B18/B19).

| # | Fact | Evidence | Status |
|---|---|---|---|
| M1 | Mesa 25.0.7 (Debian 13) and 25.3.6 (Fedora 43) **never reach zink** on our `virtio_gpu`. virgl fails (`GET_CAPS` EINVAL, "No virgl contexts available on host"). **GBM** (KWin): the DRI frontend falls back to a `kms_swrast` screen that succeeds, so GBM's zink retry (`d64df991bb0d`) does not run. **EGL on Wayland** (clients): the zink retry runs, but its kopper probe hits virgl again and the software screen wins (M7) | Contract strace (`eglinfo -p gbm`, Fedora; Debian 13); Ia32Exec2 (K1, K2) | measured |
| M2 | On `card0` (primary node), `kms_swrast`/llvmpipe works fully: GBM LINEAR bo, dma-buf export, cross-process import, EGL dma-buf import, GL draw, writes visible both ways | Contract, Fedora 43 | measured |
| M3 | On `renderD128` the same first step fails: `DRM_IOCTL_MODE_CREATE_DUMB` → EPERM. Dumb ioctls carry no `DRM_RENDER_ALLOW` (`LINUX:drivers/gpu/drm/drm_ioctl.c:636-638`). KWin's `DrmDevice::open` picks the render node from the parent's `main_device` | Contract (fixture: EPERM on renderD128, success on card0) | measured |
| M4 | **Nested KWin 6 does not work on our device.** KWin 6.7.5 with a parent offering linux-dmabuf and a render device (the ps5wl/S2 parent) takes its OpenGL branch, prints "No virgl contexts available on host" twice and exits 1, with no QPainter fallback. KWin 6.3 (Debian 13) fails at M3. KWin 6.8.3 (Arch) on a dma-buf-less parent quits with "Configured compositor not supported by Platform" | Contract; CoreSkeleton (Arch) | measured |
| M5 | `vkcube --wsi wayland` on Venus (S1 linear export) presents inside KWin's DRM backend on `card0` (`kms_swrast` imports the blob dma-buf), Debian 13 Mesa 25.0.7, no environment variables. KWin compositing: OpenGL on llvmpipe | Ia32Exec2 `artifacts/b18/plasma/kms-debian*` | measured |
| M6 | Mesa 25.3.6: llvmpipe on `card0` EGL-imports Venus LINEAR image and buffer dma-bufs (R8G8B8A8 64×64, B8G8R8A8 32×48); GL samples them (0 of 12288 / 0 of 4608 bytes differ); GL writes into the import are seen by the Venus exporter; GPU-written Venus data is visible (ordering still via fences) | Contract P3 (`fixtures/egl_dmabuf_peer.c`, `fixtures/vk_dmabuf_xproc.c`) | measured |
| M7 | Wayland EGL clients inside KWin get llvmpipe on both Debian 13 and Fedora 43 (K2 pattern; `libvulkan` opened 0 times). On both, KWin's linux-dmabuf `main_device` = `0xE200` (`card0`, 226:0). **Root cause (K2):** EGL's zink retry runs as a second DRM-path attempt, and its `kopper_init_screen` probes the fd's native driver (`pipe_loader_drm_probe_fd(fd, zink=false)`, virgl) instead of zink, so `libvulkan` is never loaded. Debian's `mesa 25.0.7-2+deb13u1` carries `kopper-Revert-kopper-Explicitly-choose-zink.patch` (upstream stable cherry-pick `e6481d3f42e0`, in 25.0.8/25.1); upstream ≥ 25.1 contains the same revert. `MESA_LOADER_DRIVER_OVERRIDE=zink` works only because `loader_get_driver_for_fd` then returns "zink". **Final:** nothing kernel-visible changes it (no device node, feedback or capset) | Ia32Exec2 `artifacts/b18/plasma/kms-debian/k2/FINDINGS.md`, `artifacts/b18/plasma/kms-fedora/gate2/eglinfo-wayland-debug.txt` | measured (Debian 13, Fedora 43) |
| M8 | Native Linux on a Venus-only virtio-gpu behaves the same: llvmpipe GL, same nested failure | — | **[INFERENCE]**: same Mesa/KWin/`virtio_gpu` code. Not measurable here: kvmhost has QEMU 8.2.2 (Venus needs ≥ 9.2) and no host GL. A partial native control (Fedora KDE under QEMU `virtio-vga` 2D: KWin on card0 + llvmpipe) runs in B19 |

**Corrections to revision 5:**

- "Mesa ≥ 25.1 chooses zink by itself" is **false** (M1).
- Route K's "apps inside KWin get zink via its feedback" is **false** (M7).
- Route N (nested KWin with S1+S2) **fails** on every KWin 6 (M4).
- On every stock distribution, GL runs on llvmpipe, the same as native Linux on a Venus-only device (M8). Vulkan,
  DXVK and vkd3d-proton run on Venus.

**Options re-evaluated:**

- **(1) Nested KWin with a software path.** Needs:
  - a kernel patch allowing dumb ioctls on the render node, diverging from upstream policy;
  - KWin's guest-RAM dumb-buffer dma-bufs reaching the parent. That means either a per-frame copy, which needs
    Wayland parsing in the kernel (rejected design class), or new FreeBSD-shm-backed dumb buffers;
  - a dma-buf parent: S2 on the PS5 only, not testable on FreeBSD.

  GL would still be llvmpipe. **Rejected.**
- **(2) Route K for all KWin 6 distributions** (KMS session on the B18 scanout, KWin DRM backend on `card0`).
  - It rests on M2, M5 and M6.
  - It needs only B18 + S1, both landed or approved.
  - It is testable on FreeBSD (B18 + S1 stand-in + outer sway) and works on the PS5 unchanged. S2 then only adds a
    zero-copy scanout path.
  - **Recommended.**

---

*Revision 5 text (history):*

**Finding** (Contract, B15/B16). Debian 13 ships Mesa 25.0.7.

- Its GBM picks the driver for the `virtio_gpu` fd. virgl then fails on our Venus-only device
  (`MESA-25.0.7:src/gallium/winsys/virgl/drm/virgl_drm_winsys.c:1172-1181`, "No virgl contexts available on host"),
  and `kms_swrast` wins (`src/gbm/backends/dri/gbm_dri.c:276-285`; 25.0.7 has no zink retry).
- The zink retry is upstream commit `d64df991bb0d` "gbm/dri: Match zink autoloading from egl" (2025-03-29; MR
  !34163), first in 25.1.

**Why strict `vkcube` fails on 25.0.7: presentation needs dma-buf in both directions.**

- Venus hard-codes a hardware WSI device (`MESA-25.0.7:src/virtio/vulkan/vn_wsi.c:84`, `.sw_device = false`).
- **Wayland:** a non-software WSI binds only `zwp_linux_dmabuf_v1`, never `wl_shm`
  (`src/vulkan/wsi/wsi_common_wayland.c:905-915`). Without it the surface is lost (`:1030-1033`).
- **X11:** a non-software WSI requires DRI3 (`src/vulkan/wsi/wsi_common_x11.c:601-604,398-408`).
- So on 25.0.x a Venus swapchain needs **(i)** Venus able to export a dma-buf, i.e. renderer dma-buf, S1
  (`vn_physical_device.c:1004-1024`), and **(ii)** a compositor that offers linux-dmabuf and imports it.
- **Nested KWin cannot provide (ii)** with a parent lacking linux-dmabuf:
  - it creates the linux-dmabuf global only from its EGL backend (`KWIN-6.3.6:src/platformsupport/scenes/opengl/abstract_egl_backend.cpp:192`);
  - its nested Wayland backend offers OpenGL only when the parent has linux-dmabuf and a DRM device
    (`KWIN-6.3.6:src/backends/wayland/wayland_backend.cpp:550-557`).
  - Even with S2 on the PS5, 25.0.7's GBM gives `kms_swrast` dumb buffers (guest-RAM 2D resources) for KWin's own
    output. The bridge cannot translate those: they are not FreeBSD shm objects.
- **No `wl_shm` path for hardware Venus** exists in any stock Mesa without `MESA_VK_WSI_DEBUG=sw`. ps5wl had to patch
  Mesa for exactly that (`PSW:deps/mesa/patches/0001-wayland-hardware-shm.patch`).

**Routes evaluated:**

| Route | Mesa 25.0.7 | Mesa ≥ 25.1 | PS5 | Effort | Verdict |
|---|---|---|---|---|---|
| **V: advertise the VIRGL/VIRGL2 capset and serve virgl (GL) contexts from the GPU server** | GBM/EGL pick virgl, so GL works. vkcube still needs S1 + a dma-buf compositor. KWin's virgl GBM buffers are host-GL textures with no FreeBSD shm identity, so they cannot reach ps5wl without new server-side texture→SHM export. Virgl↔Venus buffer sharing (vkcube image into KWin's virgl EGL) needs cross-context resource import in the server, which vtest lacks | **Regresses:** the loader still maps `virtio_gpu` → virgl first (`loader.c` driver map), which now succeeds, so zink-on-Venus is never selected (`gbm_dri.c` retry and `eglapi.c:705-713` run only on failure). GL then runs through virgl→host GL, a double translation with a lower GL version | gpud is vkr-only and deliberately links no vrend/libepoxy (`PSW:gpu-server/PLAN.md:87-91`); PS5 Mesa is built without GL (`OLDPLAN:132`). Needs a GL Mesa build (zink on RADV), EGL surfaceless, libepoxy, vrend, and virgl↔vkr sharing | ≥ 6–10 weeks, PS5 mostly | **reject** |
| **W: a `wl_shm` path for hardware Venus WSI** | none without env (above) | ≥ 25.2 does it itself (`vn_wsi.c:81-92`) | — | — | **impossible** for 25.0–25.1 |
| **N: nested KWin with S1+S2** | fails: KWin's own GBM output is `kms_swrast` dumb buffers, untranslatable to the parent | works (zink-on-Venus GBM with S1) | S2 needed | in B15/B16 | **works for ≥ 25.1 only** |
| **K: KMS session on the B18 scanout + S1** (recommended) | The distribution's own display manager and KWin DRM backend run on the virtio-gpu card. GBM → `kms_swrast` → KWin GL on llvmpipe, which KDE uses by default in GPU-less VMs. **KWin's EGL backend then offers linux-dmabuf** (`abstract_egl_backend.cpp:192`), naming `renderD128`. vkcube (Venus with S1: linear exportable images) presents into KWin, which imports the blob dma-buf through `kms_swrast` (PRIME handle + mmap of the mapped blob) [INFERENCE: B19 proves]. Wayland EGL apps inside KWin get the render node from the feedback and retry zink after virgl fails (`eglapi.c:705-713`), giving **GPU GL for applications**. KWin's own compositing is CPU (llvmpipe). Output reaches ps5wl through B18's scanout pool (copy), not through dma-buf | **No regression:** no capset change; GBM retries zink (25.1+), so KWin GL runs on Venus | Same code; needs B18 + S1 only (both approved). No ps5wl change beyond S1 | 3–5 days on top of B18 and B15 | **recommend** |

**Decision C24 (revision 6, approved by the user 2026-11-18; supersedes the revision-5 C24 approved the same day;
route V stays rejected). B19 owner: Ia32Exec2.**

- **All KWin 6 distributions** (Debian 13, Fedora 43, Arch; SteamOS/Bazzite desktop mode later) run their desktop as
  a **KMS session** on the B18 scanout:
  - their own display manager runs on `card0`, with login through `virtio_input`;
  - KWin DRM backend; no Linux-side configuration.
- **Nested sessions** remain only for compositors measured to run nested on a dma-buf-less parent: Plasma 5.27
  (QPainter, Ubuntu 24.04, B9) and weston/pixman. Nested gamescope runs inside either session.
- The controller picks `session=nested|kms` per distribution profile (outside Linux).
- **GL is llvmpipe** on every stock distribution, matching native Linux on a Venus-only virtio-gpu (M8, [INFERENCE]).
  It is recorded as parity, not as a degrade row. GPU GL would require a virgl capset served by gpud (route V,
  rejected) or `MESA_LOADER_DRIVER_OVERRIDE` (excluded by ruling 1).
- **Testable on FreeBSD:** B18 + S1 stand-in + outer sway. No PS5 needed.

### 3.23 Clipboard in KMS sessions: accepted gap

**Gap.** In a KMS session (C24 rev. 6) the guest is a full display. Its compositor owns the clipboard, and no Wayland
connection crosses the bridge, so B9b's relays do not apply. **There is no outer↔guest clipboard in KMS sessions**
(R32). Nested sessions keep B9b.

**User ruling (2026-11-19):**

- The gap is accepted (O5).
- No clipboard helper of any kind (O2 rejected).
- The outer↔guest clipboard is minimal priority, and no work is scheduled.
- The per-distribution package checks were dropped.

The evaluation below is kept as the record of what was considered.

**What native VMs use.** QEMU/libvirt, GNOME Boxes and UTM pair a virtio-serial port named `com.redhat.spice.0` with
`spice-vdagent` in the guest. A udev rule starts `spice-vdagentd` when the port appears, and a per-session agent is
autostarted from `/etc/xdg/autostart`. The agent watches only the **X11** clipboard. On KWin Wayland, host→guest
works, but guest→host works only while an Xwayland window has focus: KWin mirrors the Wayland selection into
Xwayland only then. This was measured by UTM on KWin 6.6.6 with spice-vdagent 0.23.0
(<https://github.com/utmapp/UTM/issues/7969>, 2026-11-12; Red Hat bug 2016563). Native Wayland support is an
unmerged upstream MR (`ext-data-control-v1`, MR !57, mirrored at <https://github.com/ericdwhite/vd_agent>)
[INFERENCE: unmerged as of 2026-11].

**What the session compositors offer.** KWin exposes a data-control global to every client:

- `zwlr_data_control_manager_v1` in 6.0 to 6.3.6;
- `ext_data_control_manager_v1` v1 from 6.4 (`KWIN-6.7.5:src/wayland/datacontroldevicemanager_v1.cpp:15,19`;
  created at `src/wayland_server.cpp:406`).

Neither is in KWin's restricted-interface list (`KWIN-6.7.5:src/wayland_server.cpp:138-144,168`;
`KWIN-6.3.6:src/wayland_server.cpp:129-136`). Any client in the session can therefore observe and set the selection
without a focused surface. Mutter offers neither, which does not matter for the current distribution list.

**Options:**

| # | Option | Linux side | Directions | Verdict |
|---|---|---|---|---|
| O1 | virtio-serial + spice-vdagent (native standard): a core virtio-console port `com.redhat.spice.0` speaking the VDAgent protocol | works only where the distribution installs `spice-vdagent`. Measured: absent from the Ubuntu 24.04 gate image, with no package, udev rule, units or autostart (Contract, 2026-11-18). Other images not checked (dropped) | host→guest; guest→host only from Xwayland apps on KWin (UTM measurement) | not pursued |
| O2 | Kernel-provided clipboard agent: a user-mode helper embedded in our kernel that acts as a data-control client of the session compositor | none installed | both | **rejected by the user** |
| O3 | KDE Connect clipboard plugin over the network | only *Suggested* on Ubuntu 24.04 (`artifacts/b18/plasma/install.log:162`); needs pairing | both | rejected |
| O4 | Type-paste through `virtio_input` on an explicit outer hot key | none | outer→guest, text only | not pursued |
| O5 | Accept the gap | — | — | **chosen** (user ruling) |

**Outer side, measured (kept for B18).** Contract read ps5wl's globals through the bridge with `wayland-info`
(2026-11-18). The build is FreeBSD-native wlroots 0.20.2 with patches 0001/2/4/5/7/8/9, headless. It offers:

- `wl_shm` v2, `zwp_linux_dmabuf_v1` v4;
- `wl_compositor` v5, `wl_subcompositor`;
- `wl_data_device_manager` v3;
- `zwlr_screencopy_manager_v1` v3, `xdg_wm_base` v3, `wl_seat` v9;
- virtual keyboard and virtual pointer, `wl_output` v4.

It offers **no** data-control global, `wp_viewporter`, `xdg_output` or cursor-shape.

## 4. ps5-wayland: changed only with a demonstrated cause

**Policy** (user):

- ps5-wayland changes need a clear, evidenced cause, and are otherwise not made.
- When implemented, they go **directly into the existing `~/ps5_wayland` checkout** read for this plan (the user keeps
  a backup). No forks, no copies, no long-lived branches.

**Revision-1 proposals:** all dropped or avoided. Hot-plug uses the servers' existing per-client teardown and socket
rebinding (`vtest.c:296-304,344-357`).

**Changes with a demonstrated cause:**

| Change | Cause | Where | Size | Effect |
|---|---|---|---|---|
| **S1** gpud dma-buf over SHM + `VCMD_RESOURCE_IMPORT` | F1–F3 (§3.11): without it Venus has no dma-buf, so no GPU GL in desktops and no gamescope | `gpu-server/core/patches/` (new patch on the 0001 host-memory machinery), `gpu-server/vtest/vtest.c:172-265`, `gpu-server/core/gpud.c:204-237` | ≈ 300–450 lines | §3.11 |
| **S2** ps5wl `zwp_linux_dmabuf_v1` with SHM/host-pointer import + `gpud_wait_resource_idle` | F5: nested KWin needs parent linux-dmabuf for GL; zero-copy presentation | `compositor/src/ps5wl.c:1227-1242`, `deps/ps5/patches/wlroots/` beside `0005`, `gpu-server/core/gpud.c` | ≈ 250–400 lines | §3.11 |

**Approved changes with a demonstrated cause (continued):**

| Change | Cause | Where | Size | Effect |
|---|---|---|---|---|
| **S3q** raise the Venus context and memory limits to measured values | `ps5wl.c:1189` starts gpud with `NULL`, so the PS5 defaults are 2 contexts, 128 MiB mappable each and 1 GiB device memory (`gpud.c:29-31,263-265`). After S1/S2, every GL process, KWin and gamescope each take one context (§3.10) | pass a measured `struct ps5wl_gpud_config` at `ps5wl.c:1189` (`max_ctx`, `host_bytes_per_ctx`, `device_bytes_per_ctx`; fields at `gpu-server/include/ps5wl_gpud.h:11-12`) | ≈ 10 lines + measurement | §3.21 |

The core still cannot multiplex contexts: Venus object IDs are per-process.

## 5. Test plan

### 5.1 Topology

- **14.4 tier:** GENERIC VM, `kldload lkl_loader.ko`, `scripts/kvm-kmod.py`, sealed blob and bundle (`AGENTS.md:44`).
- **Servers:** user `lkldesk`, a harness-owned process group, `/var/run/lkl-desktop/` passed as `bridge_dir`.
- **11.4 / 11.0 tiers:** no server packages, and no eventfd on 11.x. Native C peers cover:
  - the bridge;
  - `shm_map`;
  - virtio-gpu against a vtest-4 peer serving a recorded capset, SHM blobs and pipe doorbells;
  - virtio-snd against a minimal PA-protocol peer.

### 5.2 FreeBSD server setup (14.4)

**Packages:** `sway`, `grim`, `wtype`, `pulseaudio` 17, `virglrenderer` 1.2.0 (VENUS=on), `mesa-dri` (lavapipe),
`vulkan-loader`.

**Wayland:**

- `XDG_RUNTIME_DIR=/var/run/lkl-desktop WLR_BACKENDS=headless WLR_RENDERER=pixman sway -c sway.conf`
  (`output HEADLESS-1 resolution 1920x1080`). These environment variables are FreeBSD-side, which is allowed.
- `grim` captures; `wtype` types.

**PulseAudio:**

- `pulseaudio -n --daemonize=no --exit-idle-time=-1 -F lkl.pa`, with `enable-shm = no` and `enable-memfd = no`.
- `module-null-sink sink_name=lkl norewinds=1 rate=48000 channels=2`;
  `module-native-protocol-unix socket=…/pulse/native auth-anonymous=1`.
- Capture: `parec -d lkl.monitor --raw`.

**GPU:**

- `virgl_test_server --venus --socket-path …/gpu-0` (protocol 4, `VIRGL:vtest/vtest_protocol.h:30`; eventfd doorbells).
- **As built (B3):** the stand-in is FreeBSD virglrenderer 1.2.0 with **gpud's vkr patches `0001`/`0002` applied
  verbatim** (`fixtures/venus_standin`), plus two test-only parity patches:
  - libc `memfd_create`;
  - a relaxed render-server proxy SHM size check (`>= blob_size`). vkr rounds host-pointer memory to 16 KiB, and the
    upstream proxy demands equality.
  This makes the FreeBSD stand-in's memory path the PS5's own.
- B5 records the blob fd type (must be `DTYPE_SHM`) and the option names.
- **Stand-in parity patches (test-only, FreeBSD side):** the stand-in lavapipe is built from pinned Mesa with an
  environment switch that:
  - reports `VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU`, so Linux device selection behaves as on PS5 RADV;
  - masks `KHR_external_memory_fd`/`EXT_external_memory_dma_buf`/`EXT_image_drm_format_modifier`, so Venus behaves
    as on the PS5 (no dma-buf, §3.11). ps5wl's own host stand-in does the same
    (`PSW:deps/mesa/venus-patches/0002-lavapipe-no-external-fd.patch`).
- `gpu_max_contexts=2` in parity runs.

### 5.3 Fixtures (Linux-side test payloads)

Payloads are installed only in the user's home or as each distribution's official packages; the distribution itself is
not modified.

| Area | Fixture |
|---|---|
| Bridge | `socket_bridge_abi` vs native peer: ordering, credentials, backpressure, reset delivery, relays, rejections (DRM fd), churn |
| Window import | RW/RO SHM: coherence, no exec, GUP `-EFAULT`, peer disconnect → SIGBUS |
| memfd | port of `old:fixtures/hostshm_abi.S` |
| GPU | `lkl_gpu_abi`: capset, context init with L1 errors, blob create/map/unmap, fenced execbuffer + syncobj wait, cross-context attach (error against a server without import; the import itself once S1 is there), `PROT_EXEC` blob → `EPERM`. **Per-ICD matrix with no variables** (B3b): every ICD installed by the distribution, loaded alone and all together; each must succeed or fail cleanly, never crash; libdrm bus type recorded (`DRM_BUS_PCI`, IDs 1af4:1050) |
| Audio | `speaker-test`/`aplay` of the 2 s, 997 Hz, S16LE 48 kHz WAV through the virtio-snd card → native `parec` of the null-sink monitor is bit-exact (`OLDIMPL:1375-1381`); PipeWire default route reaches the card |
| Vulkan | `vulkaninfo` (Venus device present and chosen); `vkcube` 600 frames on Wayland and on X11 (Xwayland) |
| GL | `glxinfo -B` / `eglinfo` record llvmpipe; `es2gears`/`glxgears` animate (software) |
| Direct3D | Wine (distribution package) + DXVK (pinned release DLLs in the prefix): d3d9/d3d11 triangle tests; vkd3d-proton (pinned) D3D12 triangle. Each log must name the Venus adapter, and frames must change |

### 5.4 Controls

- **Native Linux control:** the same payloads on a reference Linux machine against sway, PulseAudio and
  `virgl_test_server` with the parity patches.
- **FreeBSD-native control:** FreeBSD clients directly against the servers.
- **In-LKL control:** VKMS/uinput/snd-aloop.

### 5.5 Hot connect/disconnect

`scripts/core-desktop.py hotplug --server {wayland,gpu,audio,all} --cycles N` (50 per server, 20 for `all`).

**Load:** the nested Plasma session with vkcube, a DXVK triangle, glxgears (software), audio playback, an
SHM-touching fixture and a blob-touching fixture.

**Each cycle:**

1. **Kill** the server group (SIGKILL in 2 of 3 cycles, SIGTERM in 1).
2. **Within 5 s, or 8 s for GPU:**
   - Wayland clients exit (the nested desktop dies);
   - Venus clients abort; the SHM toucher takes SIGBUS;
   - the audio stream errors, but its Linux process survives;
   - no task is stuck in D state.
3. **While the server is down:**
   - new sessions fail within 2 s;
   - new Vulkan instances fail cleanly (L1) and fall back to lavapipe where installed;
   - audio start reports an error.
4. **Restart within 5 s:** a new session, 60 frames, a bit-exact audio run, `vulkaninfo`.
5. **Leaks:** counters at baseline; `vmproj_live` at baseline; `M_LKL` entries within ±24 and 128 KiB, with no
   strictly increasing trend. `v_wire_count` is judged growth-only within ±64 pages, **net of the FreeBSD buffer cache**
   (`vfs.bufspace`/4096), against a baseline taken after a guest pre-touch, `drop_caches` and a settle. Cycle 0 is an
   unjudged warm-up. `proc_live` and `linux_user_tasks` are compared (row `hot-leak-vmproj`). That row caught
   user-mode-helper zombies (apport via `core_pattern`, `UMH_WAIT_EXEC`/`UMH_NO_WAIT`): two per aborting client,
   never reaped. Contract fixed it in `proc_umh.c`.
6. **D state** is judged only on user tasks of the killed group's clients: the same pid and `wchan` in ≥ 5 samples
   over ≥ 5 s.

**Whole run:** no DEAD, no panic; PID 1 and a control process survive; HALT/RESET/unload succeed; WITNESS is clean.

### 5.6 Multi-distribution desktop acceptance (default target)

**Distributions** (each a stock, unmodified image):

| Distribution | Mesa | Venus ICD | Expected |
|---|---|---|---|
| Ubuntu 24.04 (noble-updates) | 25.2.8 (Launchpad) | [INFERENCE] in `mesa-vulkan-drivers` | GPU Vulkan |
| Fedora 43 KDE | ≥ 25.2 [INFERENCE] | [INFERENCE] | GPU Vulkan |
| Arch (current) | — | `vulkan-virtio`, not installed by default | records the degrade path |
| Debian 13 (oldest) | 25.0.x | — | records the Mesa < 25.2 degrade path |

**Session:** Plasma Wayland through route K for stock-distribution desktop acceptance, including Ubuntu 24.04.
Ubuntu's SDDM defaults to Plasma X11; the gate opens the stock greeter's Desktop Session menu through the core's
virtio-input tablet, clicks the Wayland entry at the screenshot's actual resolution, OCR-verifies the selected
**Desktop Session: Plasma (Wayland)** footer *before* typing the password, and strictly checks logind's
`Type=wayland` on `seat0` afterward. The separate greeter proof is in
`artifacts/distro/b9-ubuntu-greeter-selection.txt` and its three screenshots. Nested Plasma 5.27 on Ubuntu remains
a separate supported profile (§3.12), started by `SPAWN` as in §3.2.

**Checks** (two differing outer-compositor captures each; renderer and adapter strings recorded):

1. **Desktop:** panel and wallpaper; Konsole launched via `wtype`, with typed text; Dolphin; clipboard.
2. **Vulkan:** `vkcube` 600 frames inside the desktop; the adapter is "Virtio-GPU Venus (…)" on Mesa ≥ 25.2 with the
   ICD.
3. **D3D9/11 and D3D12:** under Wine inside the desktop, on the Venus adapter.
4. **GL:** `glxgears`/`es2gears` animate on llvmpipe. Recorded as the expected outcome under §3.10, not a failure.
5. **Audio:** default-route playback through the distribution's own PipeWire/WirePlumber reaches the sink bit-exact.
   This is gating on desktop profiles with L5. Before L5 lands it is recorded only.
6. **Capacity:** with `gpu_max_contexts=2`, a third Vulkan application fails cleanly (L1) and uses lavapipe or
   reports no device. The kernel survives.
7. **Degrade distributions:**
   - every program either runs (software) or exits with an error;
   - no kernel DEAD;
   - no hang;
   - `gpu=off` brings any misbehaving distribution to all-software.
8. **Stability:** 10 minutes under load, then logout, HALT, RESET and unload with counters at baseline.

### 5.7 Later acceptance targets

- **Bazzite KDE** (ostree/composefs boot, §3.15): desktop mode checks 1–8; Steam desktop application starts; a
  Proton game runs on Venus.
- **SteamOS desktop mode** (Plasma 6): the same checks.
- **Nested gamescope inside a desktop (S1+S2, separate from stock gaming mode):**
  - Ubuntu 24.04 Plasma 5.27/QPainter and weston/pixman are the nested desktop profiles in C24 revision 6.
    With S1+S2, `gamescope --backend wayland -- <game>` must render Vulkan/Proton pixels inside those sessions.
    Debian 13, Fedora 43 and Arch KWin 6 desktops instead need B18 KMS; do not count a failed nested KWin
    session as a gamescope result.
  - before S1, gamescope refuses to start (`rendervulkan.cpp:606-621`), and the check is that it fails without
    kernel harm.
- **Stock KMS gaming session** (SteamOS/Bazzite as shipped, autologin into `gamescope-session`): needs B18 (§3.20)
  plus S1; this is not the nested-desktop row.
  The stock SteamOS gaming gate waits for Steam's first-run client self-update before judging the KMS scanout;
  its 504,927 KB **Download complete** log line alone is not an installed/update-complete marker. The OOBE
  `/usr/bin/steam` wrapper deliberately passes `-skipinitialbootstrap` and says the downloaded package is for
  the **next boot**. After proving the first boot staged it, the gate poweroffs and reboots the same private disk
  with the same BOOT arguments, restarts the stock gaming autologin and waits for an actual installed marker before
  testing pixels. Its no-leak teardown shuts down SDDM and the user manager from the FreeBSD-side controller so
  a fresh SSH login cannot reactivate PipeWire. The wrapper also clears `~/.steam` and
  `~/.local/share/Steam` on OOBE launches (observed g4 vendor restart erased the staged 494 MB), so second-boot
  installation, black pixels and the boot-time 0x1204 GPU attach replies remain separate strict questions:
  a vanished staging cache or incomplete install must **not** pass the bootstrap or pixel rows.
  The strict SteamOS g9 gate proved this full same-disk reboot path: first boot staged 505,004 KiB
  after `Download complete`, guest PID 1 exited, the core HALT/RESET/BOOT sequence reattached the
  same disk, and stock gaming autologin started again. The second boot downloaded the same
  504,927 KB update from the beginning and again stopped at `Download complete` without an
  installation marker throughout the 60-minute bootstrap window. Its black 1920×1080 scanout
  stayed at `sc_blob_binds=0`, `sc_frames=59`; pixels were deliberately not judged before client
  readiness. The g9 bootstrap and pixel rows **FAIL**, while session, reboot, logout, no-leak
  (bridge 0/0/0, GPU 0/0/0, sound 0), and end-core-alive rows pass. This demonstrates an
  OOBE bootstrap/launcher cycle, not an independently proven GPU scanout or 0x1204 core bug:
  no installed client was available to exercise the stock gaming UI. Evidence:
  `artifacts/distro/b14-gaming-steamos-14-g9.jsonl`.
  A same-image native Linux-kernel control used QEMU/KVM with the same disk size and network, but
  only a 2D `virtio-vga`: the available QEMU 8.2.2 GL module fails to load and the host has no
  render node. Native `gamescope` aborted during Vulkan initialization before the stock Steam
  launcher could start (its gamescope environment file was absent). Calling the unmodified
  vendor launcher headlessly confirmed the same `-skipinitialbootstrap` wrapper, but Steam
  exited without a display before downloading. This control **cannot establish** whether a
  native Venus/3D-enabled gaming session installs its client; do not report its missing pixels
  or absent download as native re-download behavior. The LKL g9 verdict stays strict FAILED
  and the independent core/scanout question stays open. Evidence:
  `artifacts/distro/b14-steamos-native-2d-control.txt`.

### 5.8 Gates

| Gate | Pass |
|---|---|
| G-B1 | bridge on 14.4 and 11.4 |
| G-W1 | window import on 14.4 and 11.4 |
| G-M1 | memfd; K6 and nightly matrix with `memfd_shm=on` |
| G-G1 | `lkl_gpu_abi` on 14.4 and 11.4 |
| G-S1 | virtio-snd bit-exact on 14.4; PA peer on 11.4 |
| G-V1 | Vulkan, D3D and GL rows on Ubuntu |
| G-D1 | §5.6 on Ubuntu, Fedora, Arch and Debian |
| G-H1 | §5.5 |
| G-I1 | Bazzite and SteamOS desktop modes (later) |
| G-K1 | B18: fbcon console visible on the outer compositor; SDDM (or the distribution's display manager) boots to a Plasma session on the scanout with `virtio_input` typing; paced flips (one per outer frame, ±1); connector unplug/replug across 20 compositor kill/restart cycles with no leak; with S1, `gamescope-session` (stock KMS) starts and runs a Proton title |
| G-C | controls |

## 6. PS5 (deferred)

**No translator in the payload SDK.**

- ps5-payload-sdk v0.44 at `~/ps5_wayland/.sdk` and `~/lkl-ps5-launch/.sdk` (`.ps5wl-sdk-sha256` `4d06eab7…`,
  matching `ps5/sdk.lock.json`).
- Its `target/include/ps5/kernel.h` offers kernel and process copies (`:61-62,80-81`), `kernel_get_proc_file`
  (`:78`), protection calls (`:93-95`) and vmspace/pmap offsets (`:40,56`). `iommu.h` and `mdbg.h` (`:28-33`) offer
  copies only. Nothing maps a process mapping into the kernel or holds pages.
- The byepervisor loader's user-space walker takes no page reference
  (`~/ps5_kernel/byepervisor-module-loader-public/paging.c:10-163`).

**Kernel route.** `shm_map`/`shm_unmap` **do not exist in the 10.60 image** (LTO; R12 is real). The bindings below
are adapted and host-tested from `kernel_1060.bin` disassembly (WaylandBridge, 2026-11-20, `docs/ps5_ad/{bridgenet,
shmkq,shmmap,fdnet}.md`); none has run on the console.

| Binding | PS5 implementation |
|---|---|
| `kern_socketpair` | rebuilt from `sys_socketpair` `0x557650`; honours `SOCK_CLOEXEC` through the `falloc` flags |
| `kern_writev` / `kern_readv` | `fget` + `dofilewrite` `0x514030` / `dofileread` `0x513a10` |
| `m_get2` | `0x4683d0` |
| `kern_ftruncate` | `0x514330` |
| `shm_create` | the syscall body `0x818ea0` |
| `kq_op` | `kqueue_register` `0x3608f0`, `kqueue_scan` `0x363db0`, with a copyout-refusal harvest [INFERENCE] |
| `pmap_kextract` | `0x8e3450` (raw) |
| **`shm_map` (fallback)** | page grab (`vm_page_grab` `0xb851f0`, per `uiomove_object` `0x818000`), wire (`0xb849e0`), `kva_alloc` + `pmap_qenter` (the `vm_thread_new` pattern), `shm_kmappings++`, so an `ftruncate` shrink gives EBUSY (`0x818563`) |
| **`shm_unmap` (fallback)** | exact entry, from a 4096-slot table. Offsets are multiples of 16 KiB, and each window has an unmapped 16 KiB guard in front. At most 4096 live windows (against `LKL_WIN_MAX` 8192). No object reference is taken: the caller's `fp` pins the shmfd |

**Window projection on the PS5 maps by physical address** (new `lkl_win_pa` in `window.c`).

- Ps5Mem's projector needs 16 KiB-aligned, physically consecutive window pages.
- Linux must map window files 16 KiB-congruent.
- Guest-RAM export to the app's VA is `LKL_CTL_RAMMAP` = 18 (Ps5Mem). The caller is the app's thread; the export is
  revoked at HALT or exit.

**ps5wl environment facts** (Contract):

- One foreground-app process hosts the compositor, gpud and PulseAudio as threads.
- Sockets: `/system_tmp/wayland-0` (`XDG_RUNTIME_DIR=/system_tmp`), Pulse at `/system_tmp/pulse/native`, and the
  gpud socket directory `PS5WL_SOCK_DIR` (default `/system_tmp/ps5wl`). Payload uid is 1.
- AF_UNIX bind on `/system_tmp` works, and so does `SCM_RIGHTS`. 32 MiB `SHM_ANON` and named shm are coherent in
  both directions.
- **File-backed `MAP_SHARED` on `/system_tmp` fails** with ENOSPC after ~256 KiB: it is a tiny fs, for sockets only.
  So on the PS5 every pool and shadow (§3.5 file pool) must be a shm object, never a file under `/system_tmp`.

**Console probes still owed (one each):**

- `shm_create` + `ftruncate` + `shm_map`/`shm_unmap` of 256 KiB: pattern, EBUSY on shrink, wire count;
- `kq_op` WAIT;
- the `socketpair` `CLOEXEC` flag byte;
- an `m_get2` control mbuf with `SCM_RIGHTS` through `kern_sendit`.

**Teardown requirements (unproven on the console):**

- wired 16 KiB pages survive a server exit;
- `shm_unmap` is synchronous;
- the 4 KiB aliases are removed first;
- nothing is executable.

**Run order:**

1. P-fd;
2. Wayland;
3. audio;
4. Venus `vulkaninfo` and `vkcube`;
5. DXVK and vkd3d-proton;
6. Plasma;
7. hot-plug.

### 6.1 Guest RAM from the foreground app's direct memory: lifetime and safety (design review, 2026-11-20)

**User choices:** bring-up guest RAM comes from VM domain 0. The full system takes guest RAM from the foreground app's
direct-memory budget (about 12 GiB). That is the app context ps5wl runs in (`PSW:docs/PS5-DEV-GUIDE.md:132-136`).
**Concern:** the in-kernel core then depends on an app the user can close easily. Mechanism design (donation by VA,
mapping, F1–F5): Ps5Mem's `docs/PS5_FULL_SYSTEM_RAM_DESIGN.md` (lkl-freebsd tree). This section answers the
lifetime question.

**Facts.** Raw `kernel_1060.bin` offsets. P = read from instructions (Ps5Mem, confirmed by my own disassembly with
`build/ps5mem/dm/dsm.py`); I = inference.

| # | Fact | Source |
|---|---|---|
| F-a | **Exit frees everything, immediately.** On app-process exit, dmem frees every segment on the process's per-process record, returning it at once to the unit's segment tree. The handler is `dmem_handle_process_exit` (`0x2b17e0`→`0x4111f0`→`0x4118d0`), registered in `0x410cf0` (`0x41101b-0x41103d`) through `0x759080` on the event `process_exit_vmspace_exit_done`, priority `0x4e20`. The record is a hash keyed by `struct proc *` (`0x403900`). Each segment is freed with `0x405000(unit, proc, start, len, 0xa)`; a failure panics ("free in dmem_free_proc_all_area failed"). The handler also destroys the process's allocate-on-demand pools (`0x40a540`) | P |
| F-b | **No revocation of foreign mappings.** Nothing on that path reaches `pmap_remove` or an invalidation (direct calls, depth 5). A mapping made outside the app's vmspace, e.g. the core's kernel arena through `0x8f2d80(kernel_pmap, …)` or an endpoint pmap, would **silently alias the next owner's pages** | P (direct calls); I (indirect calls) |
| F-c | **The app's memory cannot be held past its exit.** No refcount or hold exists on segments or areas, so the core cannot keep the app's API allocation pinned once the app exits | P (no such path found) |
| F-d | **Exit handlers can run first.** Handlers run in ascending priority, lower numbers first (insert loop `0x759293`). Generic `process_exit` handlers sit at `0x2710`; a core handler below that runs before dmem's free | P |
| F-e | **Kernel-context claims are unowned.** A claim through the internal allocator `0x408fd0` passes proc = NULL (`0x40915f`, `0x409191`), so no record exists and **it survives any app's exit**. It also bypasses the budget accounting the app's API allocations go through | P (arguments); I (accounting) |
| F-f | **Areas look add-only.** The title area is not unregistered or resized at exit: the exit path does not call `0x408320`, `0x407980`/`0x407d50` or `0x4067b0` | P for the exit path; I that no deleter exists |
| F-g | **Suspend keeps the memory.** A suspended app keeps its dmem. The only suspend/resume hooks unmap and remap one TEE area for the SVM-registered pid (`0x413960`, `0x413a30`); `process_pre_resume_phase0` only clears a 16 KiB table (`0x3189b0`) | P (hooks); I (no other) |
| F-h | **Bring-up RAM has no owner.** Domain-0 BOOT pages are object-less and owner-less, so they survive their creator's exit. On the console, the core with `keep=1` outlived the killed loader runtime and stopped cleanly from a new process | P (code); console run (Ps5Loader artifacts) |
| F-i | **One foreground app at a time.** Only one BigApp holds the foreground slot, and the launcher refuses to replace one (`PSW:launcher/README.md:12-14`). Plain payloads have no usable direct memory (`sys_budget_set(0)`). A BigApp exits only via `LoadExec("exit")` or the shipping close (SuspendApp → SIGKILL → `sceLncUtilKillApp`); a raw kill leaves a zombie (`PS5-DEV-GUIDE.md:136-140`) | ps5-wayland docs |
| F-j | **The guest's devices already live in that app.** ps5wl hosts the display server, gpud (Venus) and PulseAudio as threads of the foreground app (`PS5-DEV-GUIDE.md:293-330`) | ps5-wayland docs |

**What must never happen (safety invariants):**

- **S1.** No core mapping (kernel arena, any endpoint pmap, the 4 KiB slot PTEs) and no core access to a donated
  physical address once the donor's dmem handler can run.
  - The core's own exit handler on `process_exit` (priority < `0x2710`) must, for `proc == donor`: stop guest CPUs,
    zap Linux PTEs, unmap the PAs from every endpoint pmap and the kernel arena, and complete the TLB shootdown.
  - It must do all of that **before returning**, in bounded time, without waiting on the dying app.
- **S2.** Donations are refused until the exit handler is installed through its CFI landing **and** passed console
  milestone F5. Ps5Mem's interim "app crash = reboot" is not acceptable as a running mode: with no handler, a crash
  hands guest pages to the next title (F-b).
- **S3.** A donation is accepted only from the donor process and only for PAs inside a registered dmem area, never the
  VM page array (Ps5Mem §2). The handler is registered before the first donation and removed only after
  `RAM_RETURN`.
- **S4.** No guest page that cannot be lost may live in donated RAM. That covers kernel memory, page tables, pinned
  and bridge-window pages. This matters only for option O2.

**Options:**

| # | Option | Safety | What the user sees | Verdict |
|---|---|---|---|---|
| O1 | **Guest lives and dies with the app.** Donation (Ps5Mem) + the S1 exit handler, which HALTs the guest synchronously + an orderly ps5wl "Quit" that first powers the guest off (an ACPI-style power-button request, distribution poweroff), then `RAM_RETURN`, then `LoadExec("exit")` | S1–S3 hold; simplest | Quit from ps5wl → clean Linux shutdown. Close from the PS home screen, or an app crash → Linux stops at once, like a power cut (journal recovery on next boot). Rest mode keeps the app and its memory (F-g; core behaviour in rest mode is open, Q-R3) | **recommended first** |
| O2 | **Shrink instead of die.** Guest RAM = a domain-0 base (owner-less, F-h, ~1–2 GiB) + a donated extension as hot-removable memory (`ZONE_MOVABLE` only, S4). Orderly close: the guest offlines the extension (migrate, drop caches, swap/zram), returns it, and keeps running headless; display, GPU and audio leave as hot-unplug (§5.5). Abrupt close: the S1 handler unmaps the extension, and Linux treats its pages as poisoned (`memory_failure`: owning processes are killed, page cache dropped); a non-movable page there means HALT | S1–S4; poison handling must finish inside the S1 bound | Linux survives closing the app (headless, reachable over the network); after a crash, only processes holding extension pages die | follow-up, only if the user wants Linux to outlive the app. Needs memory hot-plug in the LKL arch (today a flat RAM window): 15–25 engineer-days [INFERENCE] |
| O3 | Pin the app's pages past its exit | impossible: no hold exists (F-a, F-c) | — | rejected |
| O4 | The kernel claims the area itself once registered (`0x408fd0`, unowned, F-e) | Sony never gives a claimed page to anyone else, but the claim bypasses the budget. The next title's container believes its pool is free and its allocations fail; whether `dmem_resize_segment` at the next launch tolerates occupied gaps is unproven (it prints "gap allocation error") | Linux outlives every app, but games fail to start or crash while Linux runs | rejected: it breaks other titles and rests on unproven area lifetime (F-f is I) |
| O5 | A dedicated long-lived container that only holds the memory | only one foreground app exists (F-i), and plain payloads get no direct memory, so the holder would have to *be* the foreground app. ps5wl already is, and must be for the GPU, display and audio (F-j) | — | collapses into O1 |
| O6 | Checkpoint the guest to SSD on close and resume later | needs a whole-LKL-instance snapshot (kernel threads, core state) or in-guest hibernation, which needs Linux-side swap/`resume=` configuration | Linux resumes where it was | rejected for now (cost; the Linux-side configuration ruling) |

**Recommendation.**

1. **Bring-up:** domain 0 only. The guest does not depend on the app (F-h); ps5wl going away is a device hot-unplug.
2. **Full system:** O1. The guest's display, GPU and audio live in the same app (F-j), so Linux without the app is
   headless anyway. Tying RAM to it adds "Linux stops" to "screen and sound stop", and S1 keeps that safe.
   - ps5wl gains a Quit action that shuts Linux down cleanly before exiting (a ps5-wayland change with a demonstrated
     cause, §4).
   - The home-screen close and crashes are a power cut.
3. **O2 only on request:** if the user wants Linux to survive closing the app (headless servers, long jobs), O2 is
   the honest way: the guest shrinks to the domain-0 base. It is a separate work package (LKL memory hot-plug +
   poison path), after F1–F5.
4. **Gate before any donation:** F5 (the exit handler) passes on the console with the supported kill path *and* with
   a deliberate crash of a test donor. After the donor's exit, a read-only probe walks the kernel arena **and every
   pmap the core ever entered into** (the core's `vmproj` list: the endpoint pmaps of the guest's processes). It must
   show that none of the donated PAs remains mapped. Ps5Mem adopted this gate in `PS5_FULL_SYSTEM_RAM_DESIGN.md` §4,
   withdrawing its interim "app crash = reboot".
   - O1 needs no memory hot-removal in Linux; O2 does, and this kernel tree has none (Ps5Mem).

**Open questions:**

- **Q-R1 — answered by the user, 2026-11-20:** O1. On the PS5 the core's lifecycle and every Linux process are tied
  to the foreground app. There is no attach/detach model for keeping Linux alive across app exits, so O2 is dropped.
  Hibernate-to-disk on app close is a future goal (§6.4).
- **Q-R2 (console):** does Sony's home-screen "Close" go through SuspendApp first (time for an orderly guest
  shutdown), or straight to kill? Ps5Loader/Ps5Core can observe the event order with a test donor.
- **Q-R3 (console):** what happens to the core's kernel threads in rest mode (`system_suspend_phase0`, "System
  suspend watchdog")? This applies to the bring-up too.
- **Q-R4:** the S1 handler's worst-case time: unmapping 12 GiB from every endpoint pmap and the arena, with 2 MiB
  leaves in the arena (Ps5Mem §3). Measure in F5.

**Effort** [INFERENCE]:

- O1 on top of Ps5Mem's F1–F5: the exit handler and its CFI landing, 3–5 days; the ps5wl Quit path and guest
  power-button request, 2–3 days; console gates, 2–3 days.
- O2: dropped (user ruling above).

### 6.2 Loader integration into the foreground app (user ruling 2026-11-20)

**Goal.** ps5_wayland's foreground app (the BigApp started through hbldr, `PSW:launcher/README.md:8-14`) loads and
owns the core. The guest's lifetime is the app's process lifetime. The generic loader (`~/ps5_module_loader`) stays
generic: no LKL, Wayland or dmem knowledge.

**What exists today.** LDR = `~/ps5_module_loader` (stock); LP = `ps5/loader-patches`. Facts from Ps5Loader and
Ps5Core, 2026-11-20.

1. The user's hypervisor-defeat payload runs, then rest/resume.
2. `module_loader.elf` runs as a plain (elfldr) payload.
   - `p3_install` (`LDR:phase3_runtime1060.c:414`) moves the module LOADED→PREPARED, publishes the locator
     (`~:506-508`), and **immediately** calls `p3_attach_and_run` (`:509`). There is no prepare-only mode.
   - Attach takes the **calling** process (`kernel_get_proc(getpid())`, `:266`), swaps its `p_sysent` to the
     router's clone vector (`:271`ff), calls init 500 and hello 504, and **restores the vector at the end of every
     step** (`~:430-470`).
   - A step that leaves the process on a foreign vector is quarantined (console: run p4-attach, status 52), unless
     the core's DETACH (ctl op 15) hands the clone vector back first (console: m3k, run p9).
3. A later run rediscovers a PREPARED module through `p3_resume` (`:537-558`). It requires: router LIVE,
   `attachment_count` 0, `inflight` 0, the module PREPARED with zero init/hello calls, and the same digest.
4. **Re-init without a reboot** is console-proven many times with LP `standalone-60-reinit` (FINI = 504 op 3, drain,
   overwrite the image, re-run).
   - After a **killed** attached process, stock re-init refuses (`attachment_count`=1).
   - LP `standalone-96-dead-attachment` recovers when the attached process is no longer on allproc (console: run
     p4-after). A new process's FINI stopped a guest left running: `HALT … unload_ok=1 … in_blob=0 wired=0`, then
     a fresh boot.
5. Core FINI (504 op 3) is console-proven (`ps5_stage.c`, `docs/PS5_FIRST_CORE_RUN.md` S3b; worst case ~9.5 s). It
   does a bounded HALT, waits for every leaver, seals, removes the CFI routes and restores the caller's vector.
   - **The `process_exit`-driven teardown does not exist yet** (PORT_PLAN §3.3.5 is design only). Today a guest
     stops only through a userland FINI, or the next process's re-init after a kill.
6. **Endpoint spawn:** `fork1` from a thread of the core's kproc `lkl` ran on the console (m3j, Ps5Loader artifact
   `20261120T051405015527Z-loader-p8-stage4`): rc 0, the child ran and called `exit1`.
   - Reaping is pending: the kproc's sigacts reparent children to init.
   - The kproc **inherits its creator's credentials and container**. So by the user rule below it must be created by
     a system-area plain payload, never by the app.
7. LDR contains no fork, rfork, pthread or VideoOut. It does send a notification (`util.c:84-92`). An integrated
   build must leave out the interface-test knob `PHASE3_IFACE_CALLBACKS` (LP `iface_runtime_mode.h`), which builds
   pthread code.

**User rule (2026-11-20): our processes stay in the SYSTEM area.**

- Multiple processes in the foreground container crash the console, and fork is disallowed there.
- So the core's kproc `lkl` and every Linux endpoint process are created in the system area by the plain-payload
  stage, **never inside the foreground app's container**.
- The foreground app only holds and donates memory and runs the session and the presenter.
- The kproc inherits its creator's credentials and container (Ps5Core), so **the creator must be a plain payload**.
  Endpoints are forked from the kproc (`core/proc/proc_core.c:618`), so they land in the system area too.

**Split of responsibilities:**

| Component | Does | Does not |
|---|---|---|
| **System host**: a plain payload in the system area, resident once per boot (the generic loader's prepare stage plus the core's host op; started after rest/resume like `module_loader.elf`) | (1) **Prepare:** install, then stop after the locator is published (module PREPARED). **New loader patch:** return before `:509`; not written, not run. (2) **Per session, on the app's request** (loopback socket, as ps5wl's resident installer does): attach briefly, INIT the core, and **create the kproc `lkl` in its own system-area context** (new core op `HOST_PREPARE`; today the kproc is created inside BOOT), then DETACH. The router is free again for the app. (3) **Watch** the app's pid (kqueue `NOTE_EXIT`). After the app exits, run the LP 96 recovery + FINI so the module is ready for the next session | hold guest memory; outlive the guest's purpose (the guest still dies with the app) |
| Generic loader, attach library (in the app) | `ml_attach()` = the existing `p3_resume` → `p3_attach_and_run` path on the **calling** process, in a new **keep** mode: the process keeps the clone vector until DETACH/FINI. `ml_dispatch(op, arg)` = 504. LP 60 + 96 on by default; built without `PHASE3_IFACE_CALLBACKS`. Generic: no knowledge of what the module is | create processes; know LKL, Wayland or dmem |
| ps5_wayland app (ps5wl) | Session owner, controller, memory donor (§6.1) and presenter target, all in its own single process. It carries the control vector for its whole life, so the core dies with it | fork or create processes (dev-guide rule 1; user rule above); exit other than `LoadExec("exit")` |
| Core (blob) | `HOST_PREPARE` creates the kproc from the system-host caller. BOOT from the app **refuses** when no system-area kproc exists, and never creates one itself. It accepts the app as controller (no `ATTACH_CONTROLLER` handshake file). **New:** a `process_exit` handler (raw `0x759080`, priority < `0x2710`) on the app process: mark DEAD, run the S1 revocation (§6.1), then the bounded HALT and leaver wait. That happens either in the handler if `exit1` context may sleep that long, or handed to an image kthread with the image kept loaded until it leaves (Ps5Core's open item) | create processes in any context but the system host's kproc |

**Session sequence:**

1. **Once per boot:** the hypervisor payload, rest/resume, then the system host starts and prepares.
2. **App start:** compositor, gpud, PulseAudio.
3. **App → host request:** the host attaches, INITs, creates the kproc in the system area (`HOST_PREPARE`) and
   detaches.
4. **App** `ml_attach()` in keep mode.
5. **App** allocates direct memory and **donates** it (Ps5Mem's protocol, `PS5_FULL_SYSTEM_RAM_DESIGN.md` §2),
   gated by §6.1 S2.
6. **App** issues BOOT (RAM = donation, or domain 0 during bring-up). Linux processes are forked by the system-area
   kproc.
7. **Presenter** (§6.3) connects to ps5wl's socket and takes the screen.
8. Run until one of these exits:
   - **Quit** (a ps5wl menu entry, plus the existing exit combos rerouted, §6.3 step 4): send the guest a
     power-button event (`virtio_input` `KEY_POWER`; systemd-logind powers off by default). After a bounded wait
     (60 s), HALT whatever is left, `RAM_RETURN`, DETACH, FINI (≤ ~10 s, S3b), release the direct memory,
     `LoadExec("exit")`.
   - **Home-screen close / KillApp:** whether SuspendApp precedes the kill is unknown (§6.1 Q-R2). If it does and
     leaves time, the same Quit path runs from the suspend notification. Otherwise the core's exit handler stops the
     guest: a power cut, and the ext4 journal replays at the next boot.
   - **App crash:** the exit handler (power cut).
   - **Rest mode:** the app is suspended and keeps its direct memory (§6.1 F-g). What the core's threads do is
     §6.1 Q-R3.
9. **After any app exit**, the system host sees `NOTE_EXIT`. It runs the LP 96 recovery + FINI if the app did not
   finish them, so the next launch starts at step 2 without a reboot (console-proven for a killed loader process via
   a new process's FINI; to be re-proven with the app as the attached process).

**Generic-loader changes** (the user's tree; to be agreed; today LP patches are default-off test tooling):

- the prepare-only stop;
- a resident system-host mode (prepare, then serve attach/INIT/DETACH requests and post-exit recovery);
- attach keep mode in a library usable from the app;
- LP 60 and 96 on by default;
- build without `PHASE3_IFACE_CALLBACKS`.

**Prerequisites and risks:**

**Console result, 2026-11-20 (Ps5Loader, `artifacts/ps5/20261120T065613744559Z-app-k2-app`): stage A gate PASSED.**

- The foreground app (hbldr BigApp, pid 121, uid 0; it created no process) ran `ml_attach` with rc 0 on the core the
  payload had prepared. The kproc `lkl` had been created in the system area.
- Its 504 call (core stage 5 CONTROL + ATTACH) returned `rax=0x301060a11`. Syscall 210 STATE gave `state=1`; DETACH
  gave `was_attached=1`.
- `ml_detach` returned rc 0 and the app exited with `EXIT 0` and nothing left over (`run-result.json`: `exit 0`,
  `leftover []`).
- So attach from the app context works, which settles the attach part of Q-L2 (body.log:1-8).
- **Still unproven:**
  - BOOT from the app with RAM donation;
  - `process_exit` binding to the app;
  - FINI of the prepared core.

- **Q-L2: kernel R/W inside the hbldr-launched app — settled for attach** by the stage A result above: the app's
  `ml_attach` uses the payload SDK's `kernel_copyin/out`, `kernel_get_proc` and the `KERNEL_ADDRESS_*` macros
  (`LDR:util.c:8,20`, `paging.c:4,21`, `kdlsym.c:2,15-31`). The "system host attaches the app by pid" fallback is not
  needed.
- **Process creation stays in the system area (rule above).** Gate before any guest runs: a console run of
  `HOST_PREPARE` from the system host while the app is foreground, then stage-4 spawns (Ps5Core's m3j shape).
  Every spawned process must be shown outside the app's container. Reaping must work too: today the kproc's
  sigacts reparent children to init (Ps5Core, fix pending).
- **Exit handler in `exit1` context:** whether it may sleep for the bounded HALT (Ps5Core); otherwise kthread
  handoff.

**Effort** [INFERENCE]:

- loader prepare-stop + resident system-host mode + keep-mode library: 4–7 days;
- ps5wl session owner + host request channel + Quit path: 4–6 days;
- core `HOST_PREPARE` (kproc creation split from BOOT) + integrated attach + `process_exit` teardown (Ps5Core offered
  to build it) + S1 revocation: 7–10 days;
- console gates (app-context kernel R/W, system-area process creation while the app is foreground, kill/crash
  recovery by the host): 3–5 days.

### 6.3 A real Linux console on the PS5 screen (user question): yes

**Why it works:**

- **Display:** B18's KMS scanout is presented by the core's in-kernel Wayland surface client to the outer compositor.
  On the FreeBSD tier this is measured: fbcon login visible through headless sway; 20/20 compositor kill/restart
  cycles; `wtype` keys reach the guest (`artifacts/b18/HANDOVER_B18_SLICE.md:11`). The kernel already builds VT,
  fbdev emulation, fbcon and `VIRTIO_INPUT` (`config/lkl-systemd.config:101-117`).
- **Input:** ps5wl's PS5 backend reads a USB/Bluetooth keyboard (`sceKeyboard*`), a mouse (`sceMouse*`) and the
  DualSense (`scePad*`), and feeds them as wlroots keyboard and pointer devices
  (`PSW:compositor/src/backend/ps5/input.c:99-110,123-175,189-198`). wlroots delivers them to the focused surface
  as evdev keycodes, and B18 turns them into `virtio_input` events (§3.20).

**Steps:**

1. **Boot messages on screen.** Enable `CONFIG_VT_CONSOLE`. The PS5/desktop profiles boot with
   `console=tty0 console=lkl_console`: the last `console=` is `/dev/console`, so PID 1's console stays on the core
   ring (the reason VT_CONSOLE is off today, `HANDOVER_B18_SLICE.md:7`), and printk reaches both.
   - `lkl_console` (`kernel/arch/lkl/kernel/console.c:240-255`) has no index, so the name matches as written.
   - The core's "console= disables the ring" warning (`core/entry/boot.c:419-431`) must accept a cmdline that also
     names `lkl_console`.
   - The VT console replays the log buffer (`CON_PRINTBUFFER`), so lines printed before fbcon took over appear too.
2. **Login on screen.** No Linux-side change: with a VT present, systemd's getty generator starts `autovt@tty1`, so
   a stock distribution shows its text login.
3. **Presenter on the PS5.** B18's surface client connects to `/system_tmp/wayland-0` (`PSW:ps5wl.c:1106`) and
   requests fullscreen (ps5wl honours `xdg_toplevel` fullscreen, `ps5wl.c:931-941`).
   - Its kernel-side AF_UNIX client uses the bridge's existing PS5 paths (WaylandBridge, 2026-11-20):
     - **Connect:** `kern_connectat(td, wl_dirfd, fd, sockaddr*)`, a proven one-to-one raw entry (`0x557240`,
       `ps5/iface/ps5_bindings.json`, no adapter), already used by `bridge.c:446` and the GPU front ends.
     - **Receive:** `soreceive` (raw `0x532430`) called directly with `UIO_SYSSPACE` and a control-mbuf chain. The
       core walks the chain for incoming `SCM_RIGHTS` (kernel `struct file *`, `fdrop` + `m_freem`). `kern_recvit`,
       which fdnet refuses (`docs/ps5_ad/fdnet.md:25`), is never used.
     - **Send:** `m_get2` control mbuf + `kern_sendit` (adapted).
     - **Readiness:** `soupcall_set/clear` (CFI-gated) and `kq_op`.
   - The control-mbuf path gets its console check from the `m_get2` + `SCM_RIGHTS` step of the netprobe stage being
     built (step 3).
   - In the integrated model (§6.2) it is the same process as ps5wl, still over the socket.
4. **ps5wl key handling (a ps5-wayland change with a demonstrated cause, §4).**
   - Under the lifetime ruling these combos are a Linux power cut, because they terminate the compositor: Alt+Esc
     (`ps5wl.c:215-216`), Ctrl+Alt+Backspace (`:260-266`) and Options+Share (`backend/ps5/input.c:174-175`).
     Route them to Quit (§6.2).
   - `handle_keybinding` swallows Alt+F1 and Alt+Tab even with fewer than two toplevels, because the `break` still
     returns `true` (`ps5wl.c:218-231`). Ctrl+Alt+F1 therefore never reaches Linux. Pass Alt combinations through
     while the core's surface has focus.
5. **Keymap.** Evdev codes pass through. The layout is the guest's own (`vconsole.conf`); ps5wl's embedded keymap
   only matters to Wayland clients.
6. **Acceptance:**
   - **FreeBSD tier:** the boot log from the first kernel line on the outer screen; a getty login typed on the outer
     keyboard; Ctrl+Alt+F2/F1 switching; a KMS session started and ended, returning to the console.
   - **PS5:** the same through ps5wl with a USB keyboard and with DualSense keys; Quit from the keyboard performs
     the orderly shutdown.

**Effort** [INFERENCE]: 3–5 days on top of B18 and the PS5 socket bindings, plus 1–2 days in ps5wl.

**The older browser console stays useful as a remote and fallback console** (not needed for the screen). The
`lkl-ps5-launch` tree (branch `ps5-console`, `cf549d1`; status in `~/lkl-ps5-launch/LAUNCH_ORDER.md:3-7,45`) has a
console that ran on the PS5 on 2026-10-20: 4,893 replayed boot bytes, fitted in the PS5 browser and on a phone, with
token-protected Stop. Reusable parts:

- `host/freebsd/console_server.c`: token-authenticated HTTP + an RFC 6455 bridge, ring replay by offset,
  multiple viewers with a slow-viewer drop, `TIOCSWINSZ` resize;
- `host/freebsd/xterm_assets.S` + `vendor/xterm/` (xterm.js 5.5.0, addon-fit 0.10.0) + `scripts/verify-xterm-assets.py`;
- `scripts/probe-console-websocket.py` (browser-equivalent client and gates).

It was written for the userland supervisor. Here it would run as a thread of the foreground app, reading the
core's console ring through 504, with the same plaintext-LAN caveats (`LAUNCH_ORDER.md:648-651`). It is optional.

### 6.4 Future: hibernate to disk on app close (planning only)

**Goal.** Closing the app saves the running Linux and the next launch resumes it. Under the lifetime ruling, the
saved image is the only state that outlives the app.

**Exit conditions the design must handle:**

| Condition | Time available | What hibernation can do |
|---|---|---|
| Quit from inside (ps5wl menu or rerouted combos) | unbounded; the app waits | full hibernate, then exit |
| Home-screen Close | unknown: does SuspendApp precede the kill, and for how long (§6.1 Q-R2)? | hibernate in the suspend window if it is long enough, else fall back to the last checkpoint or a power cut |
| App crash / KillApp without notice | none (the S1 handler must return promptly, §6.1 S1) | none; resume only from an earlier checkpoint, if checkpoints are taken |
| Rest mode | the app stays suspended with its memory (§6.1 F-g) | not needed if the core survives rest mode (§6.1 Q-R3); otherwise hibernate on the suspend event |
| Power loss, console crash | none | an earlier checkpoint only |
| Storage full or write error | — | abort the hibernation, then a clean poweroff (never a partial image marked valid) |
| Changed blob, kernel build, firmware, or root image since the save | — | refuse to resume (the image header records the blob build-id, firmware id and root-image generation); boot fresh |
| A second app instance or a different user | — | one image per user; refuse others |

**State that does not survive and must be handled on resume:**

- Venus contexts in gpud (lost: applications see `VK_ERROR_DEVICE_LOST`, so virtio-gpu needs a device reset on
  resume);
- Wayland and Pulse connections to ps5wl (reset, as with a compositor restart, §5.5);
- TCP connections through the host-socket bridge;
- endpoint processes, which are native PS5 processes (re-created, or the guest restarts them).

**Two approaches, both large:**

- **(a) In-guest Linux hibernation (swsusp).**
  - The core provides a virtio-blk swap device backed by a file. `resume=` and `hibernate=` are kernel cmdline,
    which is ours.
  - It needs:
    - `ARCH_HIBERNATION_POSSIBLE` support in the LKL arch;
    - virtio-gpu, virtio-snd and virtio-input freeze/restore in our 6.12 tree [INFERENCE: virtio-gpu hibernation
      support is newer upstream];
    - the swap area active, which normally needs `swapon`, i.e. Linux-side configuration unless the kernel does it.
  - Endpoints must be recreated by the core after restore.
- **(b) Core-level snapshot.** Freeze the guest, write guest RAM plus core state, and recreate the endpoints and
  native objects on load. This is CRIU-like for the native side.

**Choose after:** Q-R2 and Q-R3 are answered; S1 and the integrated session (§6.2) are proven; the guest RAM size
(write time) is known.

**Not scheduled.**


## 7. Phases and effort (FreeBSD first)

| ID | Deliverable | Acceptance | Depends | Engineer-days [INFERENCE] |
|---|---|---|---|---|
| B0 | ABI review; `iface` cases (`connectat`-at-dirfd, `kqueue`/`kevent` from a kthread, `shm_map`/`unmap`, `shm_open`, `socketpair`) on 14.4/11.4/11.0; effective kernel config audit (§3.18) | review; cases pass | — | 3–4 |
| B1 | Wayland bridge core, reset, server-absent behaviour, counters | G-B1 | B0 | 7–10 (**done**: WaylandBridge) |
| B2 | Shm window, import file, revocation | G-W1 | B0 | 7–10 (**done**) |
| B3 | virtio-gpu device + vtest 4 + doorbells + loss/reconnect + L1/L2/L3 + VKMS selection. Implemented as "GpuCore" with one `lkl-gpu` worker and a doorbell pump; BOOT `--gpu DIR NAME [--gpu-contexts N --gpu-region-mib N --gpu-require-server]`; `lklctl gpu stats` | G-G1 | B0, B2 | 13–18 (**done**: real Venus, stock Ubuntu Mesa 25.2.8 against the stand-in; compute and kill/restart under load qualified on 14.4; 11.0 runtime proof passes; **no real Venus server on 11.x**, as expected) |
| B3b | **virtio-pci transport for the GPU** (C20): core implementation of `struct lkl_dev_pci_ops` for one modern virtio-pci function (config space, capabilities including shared memory, memory BARs via iomem callbacks, region-1 BAR = window, INTx); `CONFIG_VIRTIO_PCI`; GPU moves off virtio-mmio | per-ICD no-variable matrix passes on stock Ubuntu 24.04 (Mesa 25.2.8); `vulkaninfo`/`vkcube` with no variables; all B3 gates re-run; 14.4, 11.4, 11.0 | B3 | 6–9 |
| B4 | memfd on FreeBSD shm | G-M1 | B2 | 7–10 (**done**; verified with sway and `weston-simple-shm`) |
| B5 | Server provisioning, stand-in parity patches, harness, controls | G-C | — | 5–7 |
| B6 | virtio-snd device + PA native client | G-S1 | B0 | 10–14 (**done**: 14.4/11.4/11.0 vs the PA peer; 14.4 vs real PulseAudio) |
| B7 | Session start (`SPAWN` + `systemd-run` login), Wayland end to end; **L5** oracle off switch (VKMS + snd-aloop, C18) and a WirePlumber default-route check | first session on Ubuntu; default sink = virtio-snd | B1, B2, B4, B5, B6 | 3–5 (+0.5 for L5) (**partly done**: L5, the mremap fix, nested weston + `weston-simple-shm` in the session on 14.4. Pending, awaiting kvmhost: WirePlumber default sink, `pw-play` bit-exact, Vulkan in the session, logout and leak rows) |
| B8 | Vulkan / D3D / GL acceptance rows | G-V1 | B3, B5, B7 | 5–8 |
| B9 | Nested Plasma acceptance | G-D1 (Ubuntu) | B6–B8 | 5–8 (**in progress**: nested Plasma 5.27 on 14.4 with outer sway/wlroots 0.20; QML private-mapping and inert-descriptor fixes landed; the in-session clipboard row (`wl-copy`/`wl-paste`/klipper) passes; gate RAM 2048 MiB) |
| B9b | **Clipboard relays** between the outer compositor and the nested desktop (C21): pipe/socket descriptor rows of §3.5 in both directions, bounded byte relays on the shared kqueue. kimports v5 (`kern_socketpair`, `kern_writev`, `kern_readv`) bound on 14.4, 11.4 and 11.0 | **Done** (WaylandBridge): relay gate 53/53 on 14.4/11.4/11.0; nested Plasma clipboard byte-exact at 1.2 MB in both directions. SIGPIPE: `kern_writev` EPIPE leaves SIGPIPE queued on the thread, and the next `PCATCH` sleep returns `ERESTART`, so the core sets `SO_NOSIGPIPE` on both socketpair ends and clears bit 12 of `td_siglist` after a pipe EPIPE | B9 | 3–5 (done) |
| B10 | Hot-plug + leaks + WITNESS | G-H1 (§5.5 judging). **In progress** (WaylandBridge): 14.4 weston, 3 cycles each of `audio`/`wayland`/`all`, qualified (42 rows); Plasma `all` and `gpu` reruns pending (kvmhost down). Found and fixed: the `shm_map` whole-entry leak (§3.16 R-4) and the umh zombies (§5.5) | B9 | 4–6 |
| B11 | **Deferred indefinitely** (user, C23). Fuzzing (control messages, virtio-gpu, vtest, virtio-snd, PA subset) is not scheduled. Latency budgets move to the **end of the plan**, unless a concrete latency issue appears earlier | — | — | 0 now (was 4–6) |
| B12 | Distribution boot: `root_part`/`root_opts`, ostree prepare-root as init, SteamOS overlay research, config additions, image tooling | the four distributions boot | B0 | 8–12 |
| B13 | Multi-distribution acceptance (Fedora, Arch, Debian) | G-D1 complete | B9, B12 | 6–9 |
| B14 (later) | Bazzite, SteamOS desktop modes | G-I1 | B13 | 6–10 |
| B15 | **S1** in `~/ps5_wayland` gpud (dma-buf over SHM, `VCMD_RESOURCE_IMPORT`); kernel cross-context import; the same patch on the FreeBSD stand-in's vkr | Venus advertises dma-buf; cross-process import fixture; `lkl_gpu_abi` import rows | B3 | 13–19 |
| B16 | **S2** in `~/ps5_wayland` compositor (linux-dmabuf, SHM import, idle wait); kernel dma-buf→SHM translation in the bridge | Kernel translation fixture on FreeBSD (a native peer receives the blob's SHM fd for a Linux dma-buf). The compositor half is verifiable **only against ps5wl itself**: no stock FreeBSD compositor offers linux-dmabuf without a DRM device (sway/pixman does not) | B15, B1 | 10–15 |
| B17 | S1+S2 Vulkan/dma-buf and nested gamescope, per C24 revision 6 (not GPU GL or nested KWin 6) | **FreeBSD stand-in (S1):** Venus dma-buf and cross-process import; gamescope headless starts. **PS5 (S1+S2):** process-shared RADV `ps5wl` advertises `zwp_linux_dmabuf_v1` v4 (64-bit `main_device`/tranche target `0xe280`, LINEAR ARGB/XRGB via the data-pointer importer), `wp_presentation`, relative-pointer manager and pointer constraints; GPU idle wait orders guest blob reads. Host Vulkan/lavapipe integration may prove wire, input and pixels, **not** PS5 RADV. On hardware, require painted Venus Vulkan/Proton pixels, input/lock/confine and resource baselines in C24's supported nested sessions (Ubuntu Plasma 5.27/QPainter, weston/pixman); KWin 6 distributions use B18 KMS first. Stock SteamOS/Bazzite gaming mode is a separate B18+S1 KMS row with Steam first-run update gate (§5.7). GL remains llvmpipe parity, not a B17 GPU-GL target. Arch PE32 games under packaged nested gamescope cannot pass while stock distro lacks its i386 gamescope Vulkan WSI layer; do not label the missing layer a core/ps5wl fix. | B15, B16, B13; B18 for KWin 6/KMS | 5–8 |
| P1 (deferred) | PS5 bring-up incl. P0 bindings | per run | PS5 P5 | 10–14 |

**Totals [INFERENCE]:**

- FreeBSD B0–B13: **87–127 engineer-days**. Of that:
  - hot connect/disconnect: about 10–13;
  - audio: 10–14;
  - distribution boot: 8–12.
- **dma-buf (§3.11):**
  - **B15 S1** (gpud) 10–15, plus kernel import 3–4;
  - **B16 S2** (ps5wl compositor) 8–12, plus kernel dma-buf→SHM translation 2–3;
  - **B17** S1+S2 nested-gamescope/Vulkan acceptance on the C24-revision-6 session profiles; KWin 6/KMS and SteamOS/Bazzite gaming modes also need B18: 5–8.
  - Together **28–42** (ps5wl changes made in `~/ps5_wayland` directly).
  - S1 needs a FreeBSD-side counterpart for the stand-in: the same patch applied to the pinned upstream vkr used by the
    test server (test-only, part of B15).
- B14: 6–10. PS5: 10–14. Not recommended: (a) interposer 10–15; K-d 15–20.

**Revision 5 additions:**

| ID | Deliverable | Acceptance | Depends | Engineer-days [INFERENCE] |
|---|---|---|---|---|
| P-mem | Venus memory measurement on the PS5 (§3.21), then S3q | measured per-context budget and chosen `max_ctx` recorded | P1 run discipline; S1 for the desktop profile | 3–5 (+ console runs) |
| B18 | KMS scanout + `virtio_input` + in-kernel Wayland surface client + L4 + connector hot-plug (§3.20). L5 lands earlier, in B7 | G-K1 | B3, B13 (S1 for the gamescope row; S2 for zero-copy) | 27–40 |
| B19 | **KMS-session profile for all KWin 6 distributions** (§3.22, C24 rev. 6): controller `session=kms`; distribution DM on the B18 scanout; KWin DRM backend on `card0` | Per distribution (Debian 13, Fedora 43, Arch): typed DM login via `virtio_input`; KWin compositing type and renderer recorded; KWin offers linux-dmabuf; `vkcube --wsi wayland` 600 frames on Venus with no Linux-side variables; `es2gears_wayland` `GL_RENDERER` = llvmpipe recorded as parity; connector unplug/replug 3 cycles with session recovery; native control: Fedora KDE under QEMU `virtio-vga` (KWin on card0 + llvmpipe). Gate: `artifacts/b18/plasma/kms_profile_gate.sh`. **Done:** Debian 13 LOGIN, KWIN_GL (llvmpipe), VKCUBE (600 frames, exit 0); Fedora 43 (`kms-fedora/gate2/summary.txt`): LOGIN (SDDM Wayland greeter), KWIN_GL (OpenGL, llvmpipe LLVM 21.1.8), DMABUF (v5, `card0`), VKCUBE (600 frames, exit 0), EGL parity recorded (llvmpipe), HOTPLUG 3/3 (KWin and plasmashell PIDs unchanged, native fds unchanged, desktop returns). **Remaining:** native `virtio-vga` control (Ia32Exec2); Arch (CoreSkeleton) | B18, B15 | 4–6 |

**Critical path:** B0 → B2 → B3 → B8 → B9 → B13, with B15 → B16 and B18 converging on the C24-revision-6 B17 PS5 rows. B1, B4–B7 and B12 run alongside;
P-mem runs when console runs resume. With WaylandBridge plus 2 implementers:

- about 9–11 calendar weeks to G-D1 (software GL);
- about 5–7 more to GPU GL in desktops;
- about 6–8 more to G-K1.

## 8. Risks

| # | Risk | Retirement |
|---|---|---|
| R1 | A kernel defect panics the host | small parsers, fuzzing, WITNESS, native-first |
| R2 | `soreceive` boundaries | B1 |
| R3 | `virgl_test_server` blob fd type | B5 |
| R4 | Stand-in fidelity (lavapipe ≠ RADV) | parity patches; PS5 run |
| R5 | `virtio_gpu` with 0 scanouts in LKL (the old lane needed `4a8e66e20`) | B3 |
| R6 | Mesa < 25.2 with a Venus ICD: applications that pick Venus without checking surface support may fail | Debian acceptance; `gpu=off` |
| R7 | **GL is software everywhere until S1/S2** (desktop shells, browsers, Steam UI) | B15–B17 |
| R14 | S1/S2: RADV host-pointer *images* unproven on PS5 (only buffers probed, `PSW:gpu-server/PLAN.md:317`); Venus/zink with renderer-emulated linear dma-buf; cross-context ordering via `gpud_wait_resource_idle` | FreeBSD stand-in with the S1 patch first; buffer-plus-copy fallback in S2; PS5 run |
| R8 | Nested KWin QPainter CPU cost | B9 frame times |
| R9 | KWin 6 / GNOME nested behaviour differs by version | multi-distribution acceptance; GNOME unverified |
| R10 | Immutable-distribution boot without initramfs (ostree prepare-root as PID 1; SteamOS `/etc` overlay) | B12 research and boot gates |
| R11 | PA-protocol client in the kernel | bounded subset; bounds checks reviewed in B6. Fuzzing deferred (C23) |
| R12 | PS5 lacks `shm_map`/`shm_unmap` (confirmed: LTO removed them from 10.60) | fallback adapted and host-tested (§6: page grab + wire + `kva_alloc`/`pmap_qenter`, exact-entry unmap, ≤ 4096 live windows); console probe owed |
| R13 | One LKL CPU | latency budgets at the end of the plan, or earlier on a concrete issue (C23) |
| R15 | KMS: blob framebuffers flip unfenced in stock `virtio_gpu` (fence only for dumb buffers, `virtgpu_plane.c:145-160,260-261`) and there is no vblank, so KMS clients would free-run | L4 paced flip completion (§3.20) |
| R16 | KMS: VKMS (the in-LKL oracle) is a second KMS card; display managers may light it instead of the virtio scanout | L5 VKMS off switch on the kernel command line in desktop profiles |
| R17 | KMS: the kernel speaks the Wayland client protocol (one surface) | fixed interface subset; no proxying. Fuzzing deferred (C23) |
| R18 | `struct lkl_kimports` reserved space is exhausted. B6 (audio), B18 (KMS) and the PS5 bindings will need new imports | bump the kimports version in B0-style ABI review before B6; loader and PS5 table checker updated in step |
| R19 | `MAP_PRIVATE` mappings of **populated** shm memfd ranges are refused (`EPERM`, no fallback). Untouched ranges become anonymous private mappings (B9) | the multi-distribution acceptance records any program that maps populated memfds privately; C15 |
| R26 | Anonymous replacement of untouched private memfd mappings deviates from Linux: later `write()`s to the memfd are not visible through the mapping, and a truncate-shrink gives no SIGBUS there | accepted for the observed users (Qt 5 QML stacks and GC heaps); B13 records any program that relies on either behaviour |
| R27 | A pipe or socket descriptor crossing the bridge reset the connection, so a paste from the outer compositor killed the nested desktop | **retired:** B9b done (relay gate 53/53, 1.2 MB byte-exact both ways) |
| R33 | Nested weston/pixman: since p9, vkcube's default Venus WSI fails in `demo_init_vk_swapchain`. It works only with `MESA_VK_WSI_DEBUG=sw`, which is not allowed in acceptance (KWin is fine). Unexplained regression against p2 | **open** (WaylandBridge); weston rows stay failing until the cause is found, with no environment workaround |
| R34 | File pools compare the source with the shadow before every message on the connection, writing only differing pages. A large shmem pool (Wine's memfd/tmpmap) costs a read-and-compare pass per message even when nothing changed | accepted for correctness; `bytes_copied`/`syncs`/`syncs_skipped` measured with the latency budgets at the end (C23) |
| R35 | PS5 full system: when the donor app exits, its direct memory goes straight back to Sony's allocator, with no revocation of foreign mappings (§6.1 F-a, F-b). A guest still using donated RAM would alias the next title's pages | §6.1 S1–S3: a core `process_exit` handler (priority < `0x2710`) revokes synchronously; no donation before F5 passes on the console |
| R28 | Desktop memory: nested Plasma needed 2 GiB of LKL RAM before the lease trip stopped recurring | gate RAM 2048 MiB; re-measured with the latency budgets at the end (C23) |
| R29 | Route K depends on `kms_swrast` on `card0` importing Venus blob dma-bufs | **retired by measurement:** Mesa 25.0.7 (M5) and 25.3.6 (M6) |
| R30 | GL runs on llvmpipe on every stock distribution (M1, M7): desktop shells, browsers and the Steam UI render on the CPU | accepted as parity with native Linux on a Venus-only virtio-gpu (M8, [INFERENCE]); B19 records frame times. GPU GL only through route V (rejected) or a user ruling reopening it |
| R31 | S2's linux-dmabuf makes nested KWin 6 take its OpenGL branch, which fails on our device (M4) | KWin 6 runs as a KMS session everywhere (C24 rev. 6); S2 stays useful for zero-copy scanout and gamescope |
| R32 | **Accepted gap:** no outer↔guest clipboard in KMS sessions (§3.23). B9b covers nested sessions only | user ruling 2026-11-19: accepted (O5), minimal priority, no helper, no work scheduled |
| R20 | L3 makes blob creation synchronous. The userspace-visible `res_handle` (server ID) repeats across contexts; the virtio `hw_res_handle` stays unique. A dma-buf imported into another process reports the exporter's server ID, which may name a different resource there until S1's globally unique IDs | `lkl_gpu_abi` rows: two contexts with equal server IDs; PRIME re-import in the same context; B3 VM gates. Cross-context imports only with S1 |
| R21 | Audio: a FreeBSD-side PulseAudio stall longer than about 1.1 × the ALSA buffer time surfaces as `EIO` from `wait_for_avail` (inherent in ALSA) | accepted; PipeWire restarts the stream; recorded in B9 |
| R22 | Audio: with snd-aloop present, the desktop's default sink may be the Loopback | retired by L5 (C18, verified in Ubuntu); B7/B9 check WirePlumber's default route |
| R23 | Sessions started by `systemd-run` have no seat, so they are never "active": polkit `allow_active` actions are denied, and seat-aware components may idle | C19 sets type/class/desktop; B9 records which Plasma features need an active session; B18 provides seat0. **Observed in B7:** pam_systemd registered the unit as `Type=wayland Class=user Desktop=KDE`, `State=active Active=yes`, `Seat=` empty. The predicted `Active=no` did not occur; B9 still records seat-dependent features |
| R24 | Stock Mesa 25.0–25.2 Asahi Vulkan driver crashes on a virtio-gpu device reported as a platform device (upstream bug, fixed in 25.3.0), killing every loader-based Vulkan program | C20/B3b virtio-pci transport; harness-only loader variable until then |
| R25 | LKL's PCI host path is little-used: one function per bus, INTx, memory BARs only, `__pci_ioport_map` panics | B3b uses only memory BARs and INTx; the B3 gate suite re-runs on the PCI transport on all three tiers |

## 9. Decisions (no open questions to the user)

**Approved by the user:** S1, S2, S3q (measured limits), virtio_snd audio, the four first distributions, nested
gamescope as default, B18 with L4/L5, the P-mem runs.

**User ruling (2026-11-17):** B11 fuzzing is deferred indefinitely; latency budgets move to the end unless a concrete
issue appears (C23). Owners: Ia32Exec2 takes B18, CoreSkeleton B12/B13, Contract B15/B16, WaylandBridge B10.

**Choices made in this plan** (conservative/standard options; revisit only with evidence):

| # | Choice | Decision | Reason |
|---|---|---|---|
| C1 | Wine / DXVK / vkd3d-proton for the D3D rows | each distribution's own Wine package; DXVK and vkd3d-proton as their latest upstream release at B8 start, pinned by version and SHA-256 in `sources.lock.json`, installed as DLLs in the test user's prefix | standard upstream releases; no distribution change |
| C2 | Venus default | `gpu=auto`. `gpu=off` stays the kernel-side escape for distributions that misbehave (R6) | stock behaviour wherever Venus works |
| C3 | memfd pages from FreeBSD shm | default **on** whenever an endpoint is configured; `memfd_shm=off` stays available | required for `wl_shm` sharing; off otherwise |
| C4 | Session command | `startplasma-wayland` (nested KWin); `session_cmd` configurable | approved default target |
| C5 | Plasma version | whatever each distribution ships (5.27 on Ubuntu 24.04, 6.x elsewhere) | stock distributions |
| C6 | GNOME | non-gating row in B14 (above) | unverified nested behaviour |
| C7 | SteamOS `/etc` overlay | B12 identifies SteamOS's initramfs hook and replicates its mounts as `lkl_boot_mount` entries. If that fails, SteamOS is gated only on B18 + a display-manager boot of its desktop mode | standard mount replication, no SteamOS change |
| C8 | ostree boot | the deployment's `ostree-prepare-root` as PID 1. If it does not support initramfs-less boot on the tested Bazzite release, BOOT performs the same mounts itself (sysroot, deployment `/usr` composefs, `/etc`, `/var`) | uses upstream OSTree first |
| C9 | SELinux / LUKS / TPM | not in the first acceptance: SELinux runs disabled; encrypted roots are unsupported | conservative scope |
| C10 | KMS reconnect backoff | 0.5 s doubling to 5 s; one connection attempt at a time | bounded; no spinning |
| C11 | KMS mode | the outer compositor's output size and refresh; 1920x1080@60 when unknown | standard EDID-free mode |
| C12 | Venus limit formula | §3.21: 1.25× measured peak, ≤ 75% of the direct pool, 64 MiB flexible margin | conservative headroom |
| C13 | Audio stream | one playback stream, S16LE 48 kHz stereo; capture later | matches the ps5wl sink |
| C14 | The (a) interposer and K-d | not built | superseded by S1+S2 |
| C15 | Private mappings of shm memfds | untouched ranges → anonymous private mapping (B9); populated ranges stay refused. Add true private COW only if B13 finds a stock program that needs it (R19, R26) | the narrowest change that fixed Qt 5 QML |
| C21 | Clipboard relays across the bridge | B9b, done with the kimports v5 bump (R18) | a paste from the outer compositor must not kill the session ("never crash"); ps5wl also offers `wl_data_device_manager` (`PSW:compositor/src/ps5wl.c:1272`), so the PS5 needs it too |
| C22 | Inert server descriptors | deliver as a Linux `/dev/null` (B9) | wlroots' `NO_KEYMAP` with `/dev/null` is standard protocol behaviour |
| C23 | Fuzzing and latency budgets | B11 fuzzing deferred indefinitely; latency budgets at the end of the plan, or earlier only for a concrete latency issue | user ruling, 2026-11-17 |
| C24 | Session mode on stock distributions (revision 6) | KMS session on the B18 scanout for all KWin 6 distributions; nested only for compositors measured to work nested (Plasma 5.27, weston); GL on llvmpipe recorded as parity; route V rejected (§3.22) | measured: nested KWin 6 fails on our device (M4); KWin on card0 with llvmpipe imports Venus dma-bufs (M5, M6) |
| C16 | memfd hole punch | deferred. Accounting counts the chunk-rounded populated size; revisit if B13 shows sparse memfds (e.g. foot) exhausting the 1 GiB budget | standard semantics already hold without it (punch is optional for clients) |
| C17 | L3 resource-ID scheme | two IDs per blob: the unique driver `hw_res_handle` for virtio commands, the server ID for userspace `res_handle`; the core maps the former to the latter | avoids the context-ID-reuse collision of `(ctx, id)` keying (§3.9 L3) |
| C18 | In-LKL oracle devices (VKMS, snd-aloop) on desktop profiles | off by kernel cmdline (L5), brought forward to B7. The oracle profile keeps them | stock desktops then see only the virtio card and display; no routing configuration on the Linux side |
| C19 | Session identity for controller-started sessions | pass `XDG_SESSION_TYPE=wayland`, `XDG_SESSION_CLASS=user`, `XDG_SESSION_DESKTOP=<desktop>` with `WAYLAND_DISPLAY` (the variables a display manager passes); no Mesa or toolkit variables. **Verified in B7** | standard display-manager behaviour |
| C20 | GPU transport | virtio-pci (modern) via LKL's existing PCI host operations, not virtio-mmio. Interim harness-only `VK_LOADER_DRIVERS_DISABLE='*asahi*'` until B3b | makes the device look exactly like a stock QEMU virtio-gpu, so no Linux-side variable is needed; the Asahi bug is avoided on all Mesa versions |
