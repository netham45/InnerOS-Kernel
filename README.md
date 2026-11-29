# LKL-backed Linux execution inside the FreeBSD kernel

A position-independent **core blob** (the Linux 6.12 LKL kernel with the `kernel/` overlay, plus the freestanding `core/` runtime) runs
inside the FreeBSD kernel and executes unmodified Linux x86-64 programs as native FreeBSD processes. A small native module loads the
blob; there is no supervisor process, runner, translator, shared kernel window or quartet policy any more. QEMU runs FreeBSD, not the
Linux applications. The Linuxulator, FreeBSD-side Linux syscall implementations, UML and a Linux VM as the runtime under test are
not used. The specification is `docs/KERNEL_LKL_PLAN.md`; the import/offset tables and every deviation found while implementing are in
`docs/KERNEL_LKL_KPI.md`; agent rules are `AGENTS.md`. The previous supervisor-era README is kept for history in
`docs/history/README-supervisor-era.md` (its statements about the runtime, the "no kernel module" rule and the 16 KiB quartet contract no
longer apply).

**Nothing in this repository has been run on the PS5.** All development and acceptance is native, in disposable KVM FreeBSD VMs on `kvmhost`.
The PS5 launch goes through `ps5/console.py` with the idle-baseline check; see `ps5/README.md`.

## Architecture

* `kmod/lkl_loader` (a FreeBSD kernel module) reads `/boot/modules/lkl-core.bin`, allocates it executable, supplies the FreeBSD import
  table (`core/include/lkl_kimports.h`, `LKL_KIMPORTS_VERSION 5`) and offset table (`core/include/lkl_kabi.h`, `LKL_KABI_VERSION 11`), and
  installs one control syscall. The same blob runs unmodified on FreeBSD 14.4 (through the loader's adapter thunks) and on 11.4, the
  PS5-fidelity tier (no thunks).
* `tools/lklctl` is the controller (`core/include/lkl_core_abi.h`, `LKL_CORE_ABI_VERSION 1`).
* Linux creates every process. The core gives each Linux thread group an *empty* FreeBSD process (an endpoint, created by the core's `lkl`
  kproc) running the core's Linux syscall vector (`core/vec`): a Linux `syscall` instruction is a native FreeBSD syscall that enters LKL on
  the thread's own kernel stack; page faults and exceptions reach Linux through the same vector (`sv_trap`, `sv_sendsig`). The Linux `mm` is
  authoritative; `core/mm` projects it into the endpoint's vmspace with synchronous pmap enter/remove/protect on direct 4 KiB entries
  (16 KiB host allocation unit).
* Layout: `core/{entry,host,dev,net,mm,proc,vec,console,frame}` (freestanding C), `core/include` (the frozen ABI headers), `core/build`
  (linker script, packer, closure/provenance tooling), `kernel/` (LKL overlay), `kmod/lkl_loader`, `tools/lklctl`, `fixtures/` (Linux test
  programs), `scripts/kvm-kmod*` (VM harness), `scripts/core-k0.py` ... `core-k6.py` and `core-hostops.py` (drivers), `host/freebsd`,
  `src/lkl` (the retained native consumers: display/RFB, console server, profile and kernel-observability tools).

## Build

* `make core-blobs` builds the production (`LKL_CORE_TEST=0`) and test (`LKL_CORE_TEST=1`) blobs in `build/core` and `build/core-test`
  (versioned immutable publication with `CORE_VERSION=vN`), each with a sealed `bundle/` (headers, configuration, toolchain and source
  provenance). `python3 tests/core_blob_closure_host.py <blob>` is the closure gate (RELATIVE-only relocations, no undefined symbols,
  integer/no-red-zone code, matching ABI). `make core-kernel` builds the shared Kbuild cache; `KCFLAGS=...` is forwarded.
* `make core-blobs PRIVATE=<name> CORE_JOBS=10` (or `make core-blob PRIVATE=<name> LKL_CORE_TEST=1`) builds from a working-tree **copy** into
  `build/<name>/`; use a distinct name per owner, archive blob + bundle SHA, then delete the private tree (`scripts/kvm-kmod/README.md`,
  "Private blob builds").
* `make core-blob CORE_SMP=1 LKL_CORE_TEST=1` selects the SMP kernel/core pair. Only this link aligns the `.data..percpu`
  input to a 4 KiB boundary inside the resettable `.data` range; `__per_cpu_end` marks the actual end of the input,
  not a padded page. The default UP link receives no extra alignment.
* The native side is built in the guest from the sealed bundle's headers: `make -C kmod/lkl_loader [LKL_CORE_TEST=1]`, `make -C tools/lklctl`
  (the drivers do this). `make lklctl` builds the controller from the working tree.

## Load and run (FreeBSD 11.4 and 14.4, `root`)

```sh
install -m 600 lkl-core.bin /boot/modules/lkl-core.bin
kldload ./kmod/lkl_loader/lkl_loader.ko
lklctl init
lklctl boot --ram-mib 512 --cmdline 'loglevel=7' --disk-rw root.ext4 --mount-root --root-disk 0 --init /sbin/init \
       [--init-arg A]... [--init-env K=V]... [--mount DISK:FSTYPE:/DIR[:ro,nosuid,nodev,noexec,mkdir]]... \
       [--netdev [--net-address A.B.C.D]] [--gpu DIR NAME [--gpu-contexts N] [--gpu-region-mib N] [--gpu-require-server]] [--snd DIR NAME [--snd-require-server]] [--forward tcp|udp:HOSTPORT:GUESTPORT[:ADDR]]... [--perf] [--trace] [--alloc-audit] \
       [--lease-watchdog-ms N] [--fastcall] [--fastident]
lklctl state | spawn [--console] PATH [ARG...] | wait [--nohang] PID | console {read-out|read-err|write-in TEXT [--hup|--tty]|hup-in}
lklctl logs [--follow] [--output FILE]        # the log ring: kernel printk, core events, JSON shutdown events
lklctl trace [--from SEQ]                     # syscall/process trace ring (BOOT --trace; default off)
lklctl snapshot {cpu|ext-user|census|core|tasks|net|lease|perf|build}
lklctl halt ; lklctl reset ; kldunload lkl_loader
lklctl rfb --port N [--png FILE] [--wav FILE]  # frame/input/audio bridge
lklctl gpu stats                               # virtio-gpu counters (one JSON line, zeros without a device)
lklctl snd stats                               # virtio-snd counters (one JSON line, zeros without a device)
lklctl bridge add --dir DIR --name SOCK --guest PATH [--mode OCT] [--uid N] [--gid N] [--max-conn N] [--no-memfd-shm] | remove --id N | stats   # FreeBSD-socket bridge
```

**Installer ISO boot (native ISO-mode path).** `lklctl boot --iso /path/to/installer.iso --ram-mib 4096` reads the image's ISO9660/Joliet GRUB or ISOLINUX boot entry, uses the core kernel instead of the ISO's kernel, and passes the boot entry's initramfs and command line unchanged to Linux. It creates a sparse, blank 8 GiB `/path/to/installer.iso.target.img` as `/dev/vda`, or reuses an existing regular 8 GiB target without truncating it, with the ISO read-only as `/dev/vdb`. The installer/live initramfs must discover and mount the ISO itself; BOOT does not mount an ext4 root or change the distro media. `CONFIG_BLK_DEV_INITRD`, ISO9660, squashfs, overlay and loop are built into the core kernel. A read-only virtio block disk is **not** an ATAPI `/dev/sr0`: installers that require SCSI CD-ROM ioctls or only scan optical devices cannot yet use this device. The running guest needs a display/console suitable for its installer and sufficient wired Linux RAM. This mode has no PS5 test status.

The core provides its own exact-release `modules.builtin` and `modules.builtin.bin` from the kernel build on a private `/lib/modules` tmpfs before PID 1, so stock `modprobe` recognizes built-in drivers without modifying the ISO or installed disk. Its tty is `/dev/ttyLKL0`, matching `/proc/consoles` and stock systemd-udev's serial-tty device rule, so the installed distro's serial getty starts without changing the distro. Existing callers' `console=lkl_console` kernel argument is translated to `console=ttyLKL0` by the core.

After the installer finishes and the core is halted/reset, boot its installed disk without attaching the ISO, for example `lklctl boot --ram-mib 3072 --disk-rw /path/to/installer.iso.target.img --mount-root --root-disk 0 --root-part 1 --root-fstype ext4 --init /sbin/init` (use the root partition and filesystem selected in the installer). The ISO is not needed for this boot.

**Guest RAM** (`--ram-mib N`, default 256; a 16 KiB multiple of at least 16 MiB, `boot_validate` bounds it at 2^36 bytes). The RAM is wired host memory taken
page by page at BOOT, before the Linux kernel starts, so a shortage is a clean `ENOMEM` BOOT failure (state back to BOOTING), never a half-started kernel.
`lklctl` first compares the request (plus 32 MiB or 1/32 headroom) with the host's free + reclaimable pages and says "requested X MiB, free+reclaimable Y
MiB" instead of failing deep inside BOOT; `--ram-min-mib M` lets a boot take less than `--ram-mib` when the host cannot spare it, never below M. Physical
contiguity is NOT required (1 MiB chunks, then 16 KiB blocks, then four single 4 KiB pages; the PS5's memory manager still needs its own 16 KiB blocks).
Tested numbers (private blob v16.2 in VMs, BOOT wall time; "fragmented" = a fixture that leaves no free run of 4 pages): 14.4 unfragmented 4096 MiB 0.74 s;
fragmented 512 MiB 0.25 s, 2048 MiB 0.72 s, 4096 MiB 1.36 s, 6144 MiB 1.99 s; 11.4 unfragmented 4096 MiB 0.66 s, 6144 MiB 0.98 s; fragmented 512 MiB
1.31 s, 1024 MiB 2.33 s (v16.1: 185 s for 1 GiB). 4096 MiB is the supported desktop-guest size; larger sizes need the same free memory and have been run up to 6144 MiB.

**Socket bridge** (`lklctl bridge`, `core/bridge/`, `kernel/arch/lkl/kernel/bridge.c`; inactive unless an endpoint is added). One endpoint exposes the FreeBSD
AF_UNIX socket `DIR/SOCK` (a Wayland server's `wayland-N`) to the guest as the listening socket `--guest PATH` (e.g. `/run/lkl-bridge/wayland-0`, mode 0600,
owner `--uid`/`--gid`). Each guest connection opens one FreeBSD connection and relays bytes both ways (Linux kthreads; a FreeBSD-side `lkl-bridge` kthread
does the nonblocking socket calls; readiness arrives as an interrupt). SCM_RIGHTS descriptors cross in both directions: a FreeBSD shared-memory (`shm_open`)
object becomes a guest file (`hostshm`) that `mmap(MAP_SHARED)` maps straight onto the object's FreeBSD pages (`shm_map`, wired; no copy, no executable
mappings, read-only objects stay read-only, private mappings are read-only), and such a guest file sent back reaches the server as the same FreeBSD object;
a **regular file** the guest sends (stock Wine's wayland driver: `wl_shm.create_pool` over wineserver's unlinked `tmpmap-*` file, which the client `mmap(MAP_SHARED)`s and keeps writing)
becomes a **pool**: the server gets a *shadow* FreeBSD shared-memory object instead (a hostshm memfd, so it needs memfd sharing: no `--no-memfd-shm`), which the guest kernel fills by
reading the file through the guest page cache (the file is never written) when the descriptor crosses and again before EVERY later message of that connection, so what the client
stored before its `wl_surface.commit` is in the object when the server reads the commit. A refresh reads the whole file and writes only the 4 KiB pages that differ from the shadow
(about one pass of memory bandwidth over the file per message; pages never written are known to be zero and not read back); on a file system that stamps stores through a shared mapping it
is skipped when the file has no writable shared mapping, now or at the previous refresh, and its size, mtime and ctime are unchanged (stamps taken within the timestamp granularity of a
change are never trusted). Shmem (tmpfs and memfds) does not stamp mmap stores: its pools are compared before every message, never skipped. The size is read at every refresh, so
`ftruncate` growth (`wl_shm_pool.resize`) follows. A **Linux memfd** is a regular file like any other: recent Wine (Proton-GE, Arch Wine 11.x) backs its pools with
`memfd_create("wine-mapping", MFD_EXEC)`, which stays an ordinary exec-capable memfd inside the guest (Wine maps PE images from it) and is sent as a pool, so the server only ever gets the
non-executable shadow (any seals, sealed content included; hugetlbfs files, `MFD_HUGETLB`, are refused). The
shadow only grows (a shrunk file keeps its old size and tail; a file that outgrows a limit stops being refreshed); the same open file sent again reuses its pool; a pool ends with the
connection, or at the first message after the guest closed every descriptor and mapping of the file (one last refresh runs first). Limits per connection: 32 pools, 256 MiB per file,
512 MiB in all; only regular files opened for reading on real file systems (not procfs, sysfs, devpts and the like) qualify, so a file past a limit, a device, FIFO, socket, write-only
file or a failed shadow (memfd sharing off) is refused and resets the connection, counted in `pool_refused` and `rights_rejected`. `lklctl bridge stats` shows `pool_opened`,
`pool_released`, `pool_live`, `pool_refused`, `pool_bytes_copied`, `pool_syncs` and `pool_syncs_skipped` (the guest batches them into the core with `LKL_BRIDGE_OP_POOL_STAT`);
any other descriptor in either direction (DRM, dma-buf, pipe, socket, a hugetlb memfd) is refused and resets the connection. **memfds** (`memfd_shm`, on while any
live endpoint lacks `--no-memfd-shm`): `memfd_create()` without `MFD_EXEC`/`MFD_HUGETLB` creates a hostshm file over a new anonymous FreeBSD shared-memory object, so a guest
`wl_shm` pool is the compositor's own mapping. The object grows with `ftruncate`/`fallocate`/`write` (never shrinks; Linux hides the tail and zeroes it on a shrink), only the
64 KiB chunks that are touched are wired (a 1 GiB sparse memfd wires its touched chunks), seals (`F_ADD_SEALS`) and `/proc/self/fd` reopen behave like a shmem memfd, and a
server disconnect never affects a memfd. Deliberate differences: `PROT_EXEC`/`mprotect(+X)` of a mapping of the FreeBSD object (shared, a read-only private view, a private range that has content) and `MAP_PRIVATE|PROT_WRITE` of a range with content are refused (a private writable mapping of an untouched range is anonymous memory and keeps stock exec semantics: Qt's QML JIT `mprotect(+X)` works, `kernel/arch/lkl/kernel/hostshm_policy.h`), `FALLOC_FL_PUNCH_HOLE` is
`EOPNOTSUPP`; `mremap()` may grow a memfd mapping (a `wl_shm_pool` resize: the client `ftruncate`s, the server `mremap`s; pages beyond the file's size SIGBUS), a window import stays fixed-size; at most 2048 memfd objects and 1 GiB of wired chunks exist at once (further memfds, and every `MFD_EXEC` memfd, are ordinary Linux memfds, which cross the bridge as pools). When the FreeBSD server goes away the guest peer gets
ECONNRESET and every mapping of its objects is revoked (SIGBUS on the next touch); the endpoint keeps listening and a restarted server is served by the next
connection. `lklctl bridge stats` and `lklctl status` (`nupcall`) expose the counters; HALT/DEAD tear everything down. Gates: `scripts/core-bridge.py
{bridge,wayland,shm,memfd,wlshm,filepool}`; host tests `tests/core_bridge_host.py`, `tests/core_window_host.py`; records under `artifacts/wayland-bridge/`.

**virtio-gpu** (`core/dev/dev_gpu*.c`; BOOT `--gpu DIR NAME`, only at BOOT like every device). A stock virtio-gpu device that appears as a **modern virtio-PCI function** (bus 0 device 0, 1af4:1050, subsystem 1af4:1100, class 0x0380; `core/dev/dev_vpci.c`: BAR0 = common/ISR/device/notify capabilities, INTx, BAR2 = the shared-memory window capability for region 1; `lkl_pci=gpu` on the kernel command line, LKL's one-function PCI host bridge; LKL has no I/O BARs, so memory BARs only; the other virtio devices stay virtio-mmio). PCI is deliberate: stock libdrm then reports DRM_BUS_PCI, which Mesa 25.2's Asahi Vulkan ICD rejects (on a platform-bus virtio-gpu it segfaults in `vkEnumeratePhysicalDevices`, killing every Vulkan program) and Venus accepts. The device: virtio id 16 (controlq + cursorq, VIRGL, RESOURCE_BLOB, CONTEXT_INIT, Venus capset with optional VIRGL/VIRGL2
capsets) is translated to the FreeBSD-side vtest protocol 4 (virglrenderer `virgl_test_server --venus`, or any vtest-4 server) over the socket `DIR/NAME`: one vtest connection per virtio context,
fenced submits become SUBMIT_CMD2 with per-ring sync points, fences complete when the server's sync doorbell (a pipe/eventfd waited on with a kqueue, never polled) becomes readable, blobs are FreeBSD shared-memory
objects mapped into the guest at `0x7000_0000_0000 + Linux-chosen offset` (host-visible region, `--gpu-region-mib`). Server loss makes its contexts LOST (pending fences complete with an error, later commands fail at once;
mapped blobs stay valid but stale until the guest unmaps them); a restarted server serves new contexts. The default is 32 simultaneous live GL/Vulkan contexts (`--gpu-contexts` may raise it to 64); failed contexts remain named until their destroy request and the 128-slot table leaves room for them. A server that accepts a context connection then closes it during negotiation is a resource refusal (guest `-ENOSPC`, `gpu stats.handshake_refused`), whereas an absent server remains `-ENODEV`. Kernel patches (kernel/drivers/gpu/drm/virtio): L1 context-init waits for the reply (`-ENODEV` absent/incompatible, `-ENOSPC` over
`--gpu-contexts` or server refusal), L2 blob mappings are never executable, L3 a host-3D blob create waits for the reply, which (private blob flag `0x80000000`) carries the server's own resource id: that number is what
user space sees as `res_handle` (Venus command streams embed it; the server numbers resources per connection) while virtio commands keep the device-unique id. The capset is read when the Linux driver probes (BOOT), so start the server first. Gate: `scripts/core-gpu.py {gpu,hotplug,absent}` against a fake vtest-4 peer (`fixtures/vtest_peer.c`),
host test `tests/core_gpu_host.py`. Real Venus: `scripts/core-venus-ubuntu.py` runs stock Ubuntu Mesa (Venus) against a FreeBSD-built virglrenderer 1.2.0 `virgl_test_server --venus` (lavapipe) carrying the PS5 gpud's vkr patches
(`fixtures/venus_standin`, `fixtures/venus_server_build.sh`): `vulkaninfo` lists "Virtio-GPU Venus", a compute workload (`fixtures/vk_compute.c`) over blob-backed host-visible memory is verified element by element, and the server is killed/restarted under load.
The full-session user gate is `scripts/session-gl.py`: run it after an SDDM login in each X11/Wayland session; its JSONL records renderer/ICD, concurrent GL/Vulkan clients, GPU context counts, and process mapping of software-renderer libraries. An SSH-only session is not equivalent to a graphical seat login.

**Host-side virgl alongside Venus.** When the BOOT-time vtest server offers capsets VIRGL (1) and VIRGL2 (2), the device advertises both alongside Venus (4); stock guest Mesa uses its unmodified `virgl` OpenGL driver, while its Vulkan ICD keeps using Venus. The renderer executes virgl through vrend GL on host Mesa Zink/Vulkan (RADV on PS5, lavapipe in the FreeBSD VM), not guest Zink. Each 3D context has a protocol-4 socket; a device-owned anchor holds 3D resources independently of any context, using server extensions `CREATE_GLOBAL` (0x102) and `ATTACH_GLOBAL` (0x101). The `TRANSFER_LAYOUT` (0x103) supplies checked block geometry before bounded guest-RAM copies on socket `TRANSFER_PUT`/`TRANSFER_GET`; 0x104/0x105 attach/detach a separate renderer-owned staging iov. Core splits in-band virgl `TRANSFER3D` commands to mirror guest bytes through 0x106/0x107 around each submit; guest RAM addresses and native file descriptors never cross this bridge. A 3D KMS scanout reads back damaged BGRA rectangles on `RESOURCE_FLUSH`, then reuses the 2D/Wayland presenter and its fence timeline. Server loss fails pending virgl fences and unbinds a lost 3D scanout; old resources stay stale until unref, while new contexts/resources reconnect. Venus-only vtest servers retain the original one-capset behaviour. The host gate is `tests/core_gpu_host.py` (including `--tsan`); the VM recipe and ledger are `artifacts/wayland-bridge/virgl-core/`.
For an opted-in virgl device, a guest dumb `RESOURCE_CREATE_2D` buffer attached to a GL context also acquires a lazily created server-global texture (the original 2D resource and guest backing remain intact). The core uploads its existing backing at first mirror creation and every mirrored `TRANSFER_TO_HOST_2D` rect, and attaches/detaches the same texture to virgl contexts. A bound 2D scanout reads the host texture on flush, after prior writer-context fences have retired; an absent or lost server falls back to guest backing. This is necessary for Xorg glamor, which renders into dumb framebuffers. Unsupported 2D formats and unavailable mirrors remain guest-backed; the 15-second context trace reports cumulative mirror fallbacks. This path is entirely off unless `--gpu-virgl` is enabled.
Scanout orientation follows the renderer's observed GET bytes, not the flag's name: guest Mesa virgl 3D scanouts normally carry Y_0_TOP=0 and read back top-down; only a 3D resource with Y_0_TOP=1 needs vertical row/box inversion. The internal 2D mirror also uses flag 0 so both CPU-uploaded and GL-rendered pixels remain top-down. A native host test reproduces byte-exact real vrend corner/side-marker vectors for six formats and both flag values, including partial damage.
Virgl-context HOST3D `RESOURCE_CREATE_BLOB` sends a seventh vtest cmd18 word containing the guest's resource id; the renderer must create and attach its GL buffer under that exact id because Mesa embeds it in opaque virgl command streams. A successful server reply carries that id plus a FreeBSD shared-memory object fd; `[0, ENOMEM|EINVAL]` without an fd refuses the allocation without losing the context. The core maps/unmaps the fd through the existing host-visible window and caps each virgl blob at 256 MiB. This bridge alone does **not** make GPU buffers coherent: a renderer using a separate GL allocation must copy guest-changed SHM bytes into GL before submission and copy GPU-changed GL bytes back before signaling the guest fence. Servers that cannot meet this synchronization contract must refuse the virgl blob rather than return an unrelated or noncoherent fd. Venus cmd18 keeps its original six-word request and one-word reply.

Virgl is opt-in: `lklctl boot --gpu DIR NAME --gpu-virgl` sets `LKL_BOOT_GPU_F_VIRGL` in the existing `gpu_flags` field; direct BOOT callers must set this bit themselves. Without it, even a dual-capset server receives only the existing Venus probe and advertises Venus capset 4. No PS5/kmod boot-args producer currently sets this bit; the PS5 path stays Venus-only until its renderer gains the staging contract.

When enabled, probing both optional virgl capsets has one 800 ms absolute deadline. A Venus-only server that rejects, closes, sends malformed data or stays silent on those queries still leaves the already validated Venus capset available to Linux; its `num_capsets` remains 1 and Venus contexts use new vtest sockets. The optional probe cannot consume the Linux driver's five-second capset wait.
For an ordinary DRM file that issues GL commands without `VIRTGPU_CONTEXT_INIT`, Linux sends `CTX_CREATE(context_init=0)` asynchronously. On an opted-in device advertising virgl capsets 1/2, this selects VIRGL v1 (the vtest `CONTEXT_INIT` capset id is 1); explicit VIRGL2 and Venus context ids retain their existing meanings. Linux's `NUM_RINGS` and `POLL_RINGS_MASK` ioctl parameters are stored separately, not encoded in `context_init`; unknown high bits for virgl are refused, while Venus retains its earlier behavior. On a Venus-only device, unsupported initializations retain a LOST context id until the guest destroys it, so asynchronous callers receive `ERR_UNSPEC` on later submits instead of `ERR_INVALID_CONTEXT_ID`. The host regression `virgl_default_context_reuse` checks the context-init matrix, old pending fences and resource imports through immediate destroy/recreate of the same id.

Opt-in PS5 context diagnostics: build with `PS5_EXTRA_CFLAGS=-DLKL_TARGET_GPU_CTX_TRACE=1` to emit at most 512 GPU lines per device instance (default builds compile the state and hooks out). Lines name every created/refused context (guest process `debug_name`, sanitized; raw `context_init` and refusal reason), guest destroy, context/anchor loss with call-site origin and last vtest opcode/transport phase/errno, unknown context ids on the first and every 256th invalid response, and per-command error counts in 15-second windows. Scanout bind transitions report source kind (2D, blob or 3D), resource, format and reject reason; the same 15-second window counts flushes by source kind and 3D readback bytes, duration and failures. Invalid virgl stream checks are nonfatal when the socket remains aligned. The host gate `tests/core_gpu_host.py --ctx-trace` compiles this path; `--only virgl_context_lifetime` exercises one context through 10,240 fenced submits and continuous staging/pixmap churn.

**dma-buf over shared memory (S1/S2, `docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md` 3.11).** A server that answers `GET_PARAM(0x100)` (ps5-wayland gpud with `0007-dmabuf-over-shm.patch`; the stand-in with `fixtures/venus_standin/0007` + the test-only `0008`, run as `virgl_test_server --no-fork --multi-clients`) lets a second context ATTACH another context's blob: the core sends the vtest `RESOURCE_IMPORT` (resource id + size, one SCM_RIGHTS descriptor of the blob's shared-memory object; resource ids are server-wide unique) instead of answering `ERR_INVALID_RESOURCE_ID`; imports are charged to the creator, never re-exported, and dropped with the context or on unref (`lkl_gpu_stats.imports/import_errors/import_unrefs/imports_live`). The Venus ICD then advertises `VK_KHR_external_memory_fd` + `VK_EXT_external_memory_dma_buf` + `VK_EXT_image_drm_format_modifier` (LINEAR only, emulated by vkr; `PS5WL_VKR_NO_DMABUF=1` turns it off). `lkl_gpu_blob_export(res_id, &kfd)` (`core/dev/dev_gpu.c`) hands a kernel-process descriptor of a live blob's shared-memory object to the rest of the core: the bridge sends a Linux dma-buf of a host-3D blob (`LKL_BRIDGE_RIGHT_GPU`, `lkl_virtgpu_dmabuf_resource` in the virtio-gpu overlay) to a FreeBSD Wayland server as that object (`bridge stats.dmabuf_rights_out`). Gates: `scripts/core-dmabuf.py` (`DMABUF_B17=1` adds GBM/zink and gamescope rows), host tests `tests/core_gpu_host.py` (`test_import`, `test_blob_export`) and `tests/core_bridge_host.py` (`test_gpu_right`).

**virtio-snd** (`core/dev/dev_snd.c`, `dev_snd_pa.c`; BOOT `--snd DIR NAME`, e.g. `--snd /var/run/lkl-desktop pulse/native`, only at BOOT). A stock virtio-snd device (virtio-mmio id 25, one S16LE 48 kHz stereo playback
stream) for Linux's `virtio_snd` driver; every audio stack on the guest (PipeWire, PulseAudio, ALSA) sees a card. The core plays the PCM into the FreeBSD-side PulseAudio server as a native-protocol client
(protocol 35, bounded subset: AUTH, SET_CLIENT_NAME, CREATE_PLAYBACK_STREAM, memblock writes paced by the server's REQUESTs, DRAIN/FLUSH/PREBUF/DELETE, no SHM) over `connectat(dir, name)`; a tx buffer completes near the time its
bytes play, which paces ALSA; at most `buffer - period` bytes of guest data are ever held by the server. STOP/PREPARE/START after an XRUN reuse the same server stream: FLUSH discards the preceding run's tail and resets playback accounting without losing server credit. An XRUN's RELEASE gives an identical-parameter re-PREPARE one second to reuse that stream; a timed worker wait deletes an unreused stream without draining it or keeping the sink active past the grace period. A normal STOP drains its short tail, and an ordinary PCM RELEASE closes the stream. Server loss makes the stream LOST (pending buffers complete `IO_ERR`, the guest's PCM
write fails/xruns), and the next PCM prepare/start reconnects. Server loss during the idle XRUN RELEASE grace silently discards the retained stream; the next START reconnects. A prepared-but-never-started PCM creates no server stream, so no server is needed at BOOT (`--snd-require-server` makes it so). Counters: `lklctl snd stats`.
The stream requests `prebuf=tlength` so the PulseAudio sink has its full target queued before each start; PulseAudio clamps the default 16,384-byte request to 14,340 bytes. This increases start/restart latency only, not steady-state latency (`tlength` and `minreq` are unchanged).
Gate: `scripts/core-snd.py {snd,hotplug,absent,real}` against `fixtures/pa_peer.c` (a PulseAudio-protocol peer verified against a real PulseAudio) and, on 14.4, real PulseAudio 17 with stock Ubuntu `aplay` and a
`parec` capture of the null sink's monitor (bit-exact); host test `tests/core_snd_host.py`.

**Desktop profile (L5) and session start.** `lklctl boot --no-oracle` appends `vkms.disable=1 snd_aloop.enable=0` to the kernel command line (VKMS has a 6-line overlay patch for its off switch, `kernel/drivers/gpu/drm/vkms/vkms_drv.c`; snd-aloop's `enable` is stock): the in-LKL oracle devices (VKMS, snd-aloop) are absent and the virtio-gpu card is the only DRM card (`card0`, `renderD128`) and virtio-snd ALSA card 0; without the flag both oracles stay. A session is started the way the controller does it: the ctl op `SPAWN` of `systemd-run --uid=U -p PAMName=login --collect --setenv=WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0 CMD` (logind session, `XDG_RUNTIME_DIR`, systemd --user). `scripts/core-session.py` (14.4) boots stock Ubuntu with Wayland+Venus+Pulse and `--no-oracle`, starts a nested weston (+`weston-simple-shm`) in that session on the FreeBSD sway, checks Vulkan sees Venus inside the session, WirePlumber's default sink and a `pw-play` bit-exact to PulseAudio's monitor, then logout and counters back to baseline.
killed and restarted under running clients.

Never put `console=` on the kernel command line (it disables the only console, `lkl_console` -> log ring); BOOT passes the command line
through unchanged. Test-only operations (`test-vfs`, `test-fault`, `test-stack`, `test-hostops`, `test-net`, `test-mm`) exist only in
`LKL_CORE_TEST=1` blobs; production blobs refuse them. HALT with live processes syncs and unmounts what BOOT mounted and drains the endpoints
like a DEAD core (`core_halt` event `linux_halted:0`); the orderly stop is PID 1's job (`poweroff` in the guest, then HALT with
`linux_halted:1`). Kernel paths never print in steady state: diagnostics are counters read through typed `snapshot`s and the log ring.

## Test

Everything runs in the disposable KVM VMs on `kvmhost` through `scripts/kvm-kmod.py up|down|reset|sync|run|kmod-build|savecore|stage-inputs
--slot N --tier 11|14|11d|14d|14m` (see `scripts/kvm-kmod/README.md`). Tiers: `11` = FreeBSD 11.4, `14` = 14.4 GENERIC, `11d`/`14d` =
WITNESS+INVARIANTS debug kernels, `14m` = 14d plus a private `KLKLMEMGUARD` kernel (`--memguard`). Run `stage-inputs --slot N` after a slot
`down`/reset before any driver that boots the Ubuntu image.

| Driver | What it gates |
|---|---|
| `scripts/core-k0.py` | blob + loader: packer, closure, load/unload, malformed-blob negatives |
| `scripts/core-k1.py` | BOOT/HALT/RESET/DEAD cycles (20 per run), live-endpoint HALT/DEAD drain, SNAPSHOT lease/perf, shutdown events, missing-image SPAWN, workstation `e2fsck`; `--production` for production blobs, `--memguard` on 14m |
| `scripts/core-k2.py`, `core-k3.py`, `core-k4.py` | first ELF and PID 1; threads/signals/FPU; fork/exec/exit/wait/revocation, multiple `mm` |
| `scripts/core-k5.py {tty-pty,socket,network-package,rfb}` | host bridges: console/pty, sockets, host networking + package install, frame/input/audio |
| `scripts/core-venus-ubuntu.py` | real Venus end to end: Ubuntu Mesa 25.2 Venus on the FreeBSD virglrenderer server, vulkaninfo, verified Vulkan compute, server kill/restart under load (14.4) |
| `scripts/core-snd.py {snd,hotplug,absent,real}` | virtio-snd over a PulseAudio-protocol peer: card, bit-exact 997 Hz tone, flow control and pacing, xrun/drop/100-cycle leak loop, hot kill/restart of the server (idle/streaming/starting/draining, 20+3 cycles), absent server; `real` (14.4): real PulseAudio + Ubuntu `aplay`, bit-exact capture |
| `scripts/core-session.py` | desktop session end to end (14.4): oracle devices off, login session via SPAWN+systemd-run, nested weston on the FreeBSD sway, Venus device, default audio route, logout and leak baseline |
| `scripts/core-desktop.py hotplug --server {wayland,gpu,audio,all} --cycles N [--session {weston,plasma}]` | G-H1 (plan 5.5, 14.4 / 14d): the FreeBSD servers (the outer compositor `ps5wl` (`HOT_OUTER=ps5wl`, default; `sway` selectable), the Venus stand-in, PulseAudio) die and return under a nested desktop session with load; Wayland clients reset (SIGBUS on imported SHM), Venus clients abort, the audio stream errors and recovers, no task in D, new session / Vulkan / audio fail cleanly while down and work after the restart, counters (bridge, gpu, snd, `vmproj_live`, `v_wire_count`, `M_LKL`, kproc fds, nkthread) at baseline every cycle; `selfcheck` needs no VM |
| `scripts/core-gpu.py {gpu,hotplug,absent}` | virtio-gpu over a vtest-4 peer: capset, 50 contexts, blob coherence both ways, ordered fences, exec refusal, quota error, hot kill/restart of the server (20+3 cycles, counters at baseline), absent server |
| `scripts/core-bridge.py {bridge,wayland,shm,memfd,wlshm,filepool}` | socket bridge: relay throughput, churn, endpoint remove/re-add, server kill/restart chaos; real FreeBSD Wayland compositor (sway headless) registry parity; FreeBSD shared-memory objects mapped in the guest (coherence both ways, read-only, 64 MiB, revoke on disconnect = SIGBUS); memfd over FreeBSD shm (semantics, sealing, sparse, export to a FreeBSD server, `memfd_shm=off`); a wl_shm client whose pixels the FreeBSD sway renders (screenshot by `grim`), also over a plain unlinked file; `filepool`: regular files as wl_shm pools (shadow object refreshed before every message: initial copy, mmap and pwrite stores, growth, dedupe, release; refusals, peer killed mid-run, leak baselines) |
| `scripts/core-k6.py` | stock Ubuntu PID 1 acceptance: `--allow-pid1`, probes from the workstation (`ssh -J kvmhost`), native judge, orderly poweroff, clean HALT/RESET/unload; hard per-run budget (`--run-budget`, default 900 s), stall abort with diagnostics (`--stall-timeout`), `--init-timeout 300` |
| `scripts/core-hostops.py`, `scripts/core-fastpath.py`, `scripts/core-vdso.py` | host-op/memory checks; opt-in raw-syscall fast paths (default off until VM-proven); vDSO |

**Hot-plug gate (G-H1).** `scripts/core-desktop.py hotplug` runs `--cycles N` (default 50, 20 for `--server all`) of: new login session (nested weston, or Plasma with `--session plasma`; ~5 min to start with software rendering, so acceptance runs use a small N) and load (vkcube on Venus, es2gears software, `fixtures/desktop/wl_keymap_shm.c` = an SHM toucher on the keymap the bridge imports, `fixtures/vk_compute.c` = a blob toucher, `fixtures/snd_probe.c hot streaming reopen` = a stream that outlives its server, optionally the DXVK triangle of `HOT_DXVK_CMD`) -> kill of the server's process group (SIGKILL in cycles 1 and 2 of 3, SIGTERM in the third) -> the 5 s (GPU: 8 s) window -> down-phase probes (a new session fails within 2 s, a new Vulkan instance fails cleanly or falls back to lavapipe, a new audio stream reports an error) -> restart within 5 s -> new session, `vkcube --c 60`, a bit-exact audio run, `vulkaninfo` lists Venus -> logout and the leak rows. Every row is an independent verdict (one `hotplug-cycle` ledger row per cycle, one `hotplug-summary`); no DEAD / panic, no WITNESS or INVARIANTS report (judged from the harness's `witness_detected` / `assertion_detected`, so real only on `--tier 14d`), PID 1 and a control process survive, and HALT / RESET / unload are the harness's cleanup. Knobs and the cycle structure are in the script's docstring (`HOT_*`). Cycle 0 is an unjudged warm-up, the baseline follows a guest RAM pre-touch (row `hot-pretouch`) and a dropped page cache, and the raw per-cycle counter series are in the ledger; `HOT_BARE=session|server|memfd|import` (and `HOT_DTRACE=1`) bisect a leak without judging; the memfd gate of `scripts/core-bridge.py` has the rows `memfd-wire-balance` / `memfd-wire-balance-slots` (10 rounds of a touched 16 MiB memfd, FreeBSD wired pages back within 64). `python3 scripts/core-desktop.py selfcheck` and `python3 tests/core_desktop_host.py` (a simulation of the guest and the servers with one injected finding per row) need no VM.

**Outer compositor of the hot-plug gate.** The Venus stand-in reports an integrated GPU (`fixtures/venus_standin/0009`), so Mesa's Venus presents through linux-dmabuf; a sway / nested weston / KWin 5 parent has none and vkcube's swapchain fails after a 10-15 s stall (not a core regression: the p10 and p12 blobs behave the same). `core-desktop.py` therefore runs `ps5wl` (the console's compositor, built natively on the VM exactly as `scripts/core-kwin6.py` does) as the outer, and the vkcube load and the `hot-frames-60` row present to it directly with the default WSI and must report `IntegratedGpu`; the nested desktop still runs gears, the SHM toucher and the login session on it. `HOT_OUTER=sway` keeps the old outer, with the nested vkcube on Mesa's wl_shm WSI (`MESA_VK_WSI_DEBUG=sw`) as a labelled diagnostic (`hot-wsi-sw-workaround`); `--session plasma` defaults to it, because Ubuntu's KWin 5.27 does not start on ps5wl (`startplasma-wayland`: "could not determine $DISPLAY"). Plasma restarts KWin a few times after its outer died, so the desktop's exit limit is `HOT_DESKTOP_EXIT_S` (25 s for plasma).

Host tests (no VM): `python3 tests/core_{entry,host_ops,mm,net,console,frame}_host.py`, `tests/core_raw_pointer_guard_host.py`,
`tests/core_k{1,5,6}_driver_host.py`, `core/{dev,proc,vec}/test/run.sh`, `python3 tests/kmod_no_translator.py --list --no-build` (the K7
cutover inventory). A PASS needs a real zero exit and `timed_out:false` in the ledger; a printed marker is never a result. Failed attempts
are never overwritten or deleted: a rerun gets new output files.

For an owner-held checkpoint, stage only its approved files, then freeze the
exact index with
`python3 scripts/freeze-staged-source.py --output build/<unique-checkpoint>/source`.
The new archive contains
`.private-source.json` with the original repository root, the staged tree and
the `scopes`/`object_format`/`snapshot_sha256`/`changes` fields that
`core/build/provenance.py` requires (computed by the frozen tree's own
`core/build/private.py`); run the host suite from that directory with a unique `--output` evidence path.
The marker is required for external FreeBSD header paths and historical
compiled-source proof in detached archives. Before committing, confirm
`git write-tree` still equals the archive's `staged_tree`; never qualify the
moving worktree or overwrite a prior snapshot/result.
By default the suite builds its reference Linux getppid fixture from the
frozen source into the invocation's `k6-benchmark/` evidence directory and
records the compiler, source digest and binary digest. `--provenance` can
instead select an existing, verified build; no untracked benchmark is required
inside the source archive.

## Status and evidence

Ledgers are JSON lines under `artifacts/`; the `summary` record's `qualified`, `exit_status` and `failure` fields are authoritative.

* **Historical v13:** K0–K6 passed on the recorded native tiers; K1 production on 14m failed at HALT and was subsequently qualified by v14 and v15.1. Original failures remain failures.
* **v15.1 (`0ef26e22`)** was the first complete qualified72-row set (52 production,20 test), including K1 production MEMGUARD on14m,30 independent K6 runs on11.4 and2 on14.4. Bank: `artifacts/core-matrix-v15.1-bank.json`.
* **v15.2 (`b0011e75`, production `ea53df35…`, test `c909d82e…`) qualified72/72**, including clean slot resets. It added HALT quiesce-before-unwind, the60-second watchdog and DEAD quiet wait, framed orphan/reaper/thread-start paths, lease diagnostics and thread snapshots. Bank: `artifacts/core-matrix-v15.2-bank.json`.
* **v15.3 (`77bc01f0`) did not qualify:** its stopped controller exited130, with70 rows executed,68 passed and2 failed. Its detach frame and host cancellation/TSAN fixes remain; this failed attempt is not relabeled by later success. Bank: `artifacts/core-matrix-v15.3-bank.json`.
* **v15.4 (`bfa881a5`, production `39ea6dbf…`, test `96a95688…`) qualified72/72**, including clean slot resets. It retains v15.3 and adds non-unwinding net/block-worker cleanup, fail-closed fini, framed proc-kthread cleanup and atomic virtio-ring publication. Bank: `artifacts/core-matrix-v15.4-bank.json`.
* **K7rc1 failed:** its HALT/cleanup failures and nofault panic remain in `artifacts/core-matrix-k7rc1-nightly-run1-{failed,bank}.json` and `artifacts/k7rc1-halt-panic-kgdb.json`; no failed row is converted into a pass.
* **K7rc2 (`ecfd3c3f`, production `94219ace…`, test `920a79a8…`) qualified144/144** in two consecutive complete72-row matrices with stable source and unchanged blob hashes. Bank: `artifacts/core-matrix-k7rc2-nightly-bank.json`.
* **Merged K7 tree:** combines the native-only cutover with v15.4 and the interface/shared-layout work. The pre-merge archive tag is `archive/pre-k7` (`76956b37`). A newly sealed merged blob pair still needs its own native requalification; the two predecessor verdicts do not qualify a different binary.
* **v16.0 build integration:** the first build of `e2ab3cb7` failed on duplicate, identical quiescence definitions introduced by the automatic merge. The duplicate block was removed without changing behavior; the failed attempt remains in `artifacts/core-v16.0-initial-build-failed.json`.
* **K7 admission:** `tests/kmod_no_translator.py` checks retired runtime paths, symbols and references and builds the pair. `--no-build`/`--list` is inventory only, never qualification. Merge evidence is indexed by `artifacts/core-k7-merge-evidence-bank.json`. `NOT_IMPLEMENTED` is an acceptance failure; historical raw ledgers remain immutable.
* **PS5:** this in-kernel work has not run there; K8 and the PS5 backend are not qualified.

## Disposable root filesystems and images

* The Ubuntu base image is authenticated by SHA-256 (`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`, canonical raw image in
  the guest `/home/builder/lkl-inputs/rootfs.base.ext4`) and is never modified: every driver hashes it, copies it to a disposable image, opens that
  read-only or read-write as the test needs, and verifies the canonical hash again afterwards (`SOURCE_IMAGE_UNCHANGED`). Provisioning must not
  modify the developer's host kernel, firewall, physical disks or unrelated VMs; downloads come from the documented official source with checksums
  (`make ubuntu-image`, `scripts/ubuntu-image-*.py`, `scripts/kvm-kmod/inputs.py`).
* VM disks are overlays on an immutable base. VM CPU model qualification, slot directories (`/root/klkl/slotN`) and ports
  (`2300+10*slot`) are documented in `scripts/kvm-kmod/README.md`; a slot's lifecycle lock must never be reacquired by a command that runs
  inside it.
* The shared stock-boot seed is derived by `scripts/ubuntu-image-seed.py` (netplan network-config with a non-optional NIC and per-link
  nameservers; `--seed-local` for K6).
