# InnerOS architecture overview

**InnerOS** runs an unmodified Linux userspace (stock Kubuntu 24.04 in the reference setup) on a PS5 by running Linux *inside* GameOS, not beside it. This page answers one question: how can that work? The deep dives are linked at the end. Conventions are in the [README](README.md). Paths are relative to `~/lkl-kernel` unless a repository is named.

## The idea in five sentences

1. The Linux kernel (a modified Linux Kernel Library, LKL) is built as a blob that a loader installs **into GameOS kernel space**; it never sees real hardware and uses GameOS services (threads, semaphores, sockets, files, memory) as its backing.
2. Every Linux task that runs user code is a **native GameOS thread** (an *endpoint*) inside a native process whose syscall vector points at InnerOS, so GameOS's own scheduler places it on CPUs ([03](03-scheduling.md)).
3. Linux stays authoritative for what a process *is* (PIDs, fds, signals, memory maps, wait/exit); GameOS only executes it. Linux kernel code runs one task at a time under a single CPU lease ([02](02-syscall-dispatch.md)).
4. Guest memory is 16 KiB GameOS pages donated by the frontend; Linux's 4 KiB page tables stay authoritative and are *projected* into native address spaces at 16 KiB granularity with per-4 KiB protection ([04](04-memory.md)).
5. Devices are emulated at the virtio boundary and bridged to the GameOS frontend (Wayland compositor, GPU server, PulseAudio) ([05](05-display.md), [06](06-vulkan.md)).

## Architecture and ownership

```mermaid
flowchart TB
  subgraph LUS["Linux userspace (unmodified)"]
    APPS["Kubuntu 24.04: init, KWin or Xorg, Mesa, apps"]
  end
  subgraph GOS["GameOS kernel"]
    PROCS["Native processes and threads: endpoints, kproc lkl"]
    HOST["Host APIs and scheduler: files, sockets, direct memory, pmap"]
  end
  subgraph IOS["InnerOS kernel subsystem (modified LKL blob)"]
    CORE["Core: vec dispatcher, proc, mm projector, host layer, devices"]
    LKL["Linux kernel: tasks, mm, VFS, net, DRM"]
  end
  subgraph FE["GameOS frontend (foreground app)"]
    LAUNCH["Launcher and session control"]
  end
  LDR["Loader: installs and prepares the blob"]

  APPS -->|"syscall, fault"| PROCS
  PROCS -->|"p_sysent vector"| CORE
  CORE -->|"lkl_ext_user_syscall under lease"| LKL
  CORE -->|"threads, waits, timers"| HOST
  LDR -->|"install, INIT, PREPARE"| CORE
  LAUNCH -->|"attach, donate RAM, BOOT"| CORE
```

**Control.** Solid arrows only. A Linux program's syscall or fault enters GameOS first (the process's vector points at InnerOS), the core runs Linux under the single lease, and the core in turn uses GameOS threads, waits and timers for everything Linux needs. The loader and the foreground app are the two outside parties that drive the core's lifecycle.

```mermaid
flowchart LR
  subgraph FE["GameOS frontend"]
    LAUNCH["Launcher: allocates 11 GiB direct memory"]
    WL["ps5wl compositor, VideoOut"]
    GPUD["ps5wl-gpud: vrend and Venus on RADV"]
    PA["PulseAudio, AudioOut"]
  end
  subgraph GOS["GameOS kernel"]
    FILES["root.img file and native sockets"]
  end
  subgraph IOS["InnerOS kernel subsystem"]
    CORE["Core devices: virtio-gpu, blk, net, snd, input"]
  end
  LAUNCH -.->|"guest RAM, 16 KiB blocks"| CORE
  FILES -.->|"blocks, packets"| CORE
  CORE -.->|"frames: Wayland client, SHM"| WL
  CORE -.->|"vtest, SHM blobs, fences"| GPUD
  CORE -.->|"PCM, PA native protocol"| PA
```

**Data.** Dashed arrows only. Guest RAM comes from the frontend; storage and network come from GameOS; graphics and audio go out through the core's virtio devices to the frontend. Linux userspace never touches any of these directly, only through the guest kernel's virtio drivers.

The boundary between **GameOS kernel** and the **InnerOS kernel subsystem** is real: the blob is code and data the loader placed in kernel memory; it calls Sony kernel functions through raw pointers and receives callbacks from them through CFI landing thunks (see corrections, row 2). The boundary between **Linux userspace** and the InnerOS kernel subsystem is the syscall/fault edge only.

## Components

| Component | What it is | Where |
|---|---|---|
| Loader | Standalone retail-10.60 module loader. Allocates kernel backing (a 64 MiB + 4 KiB code/image block plus state and clone blocks), verifies and copies the blob, publishes pages, installs CFI landings, runs INIT (syscall 500) and staged 504 calls (INIT/PREPARE/BOOT/FINI). Project patches add re-init, session modes and (in the working tree, not yet committed at HEAD) hold, SOFT re-init and a local TLB flush | `~/ps5_module_loader/README.md`; `ps5/loader-patches/README.md`; [07](07-lifecycle.md) |
| Core | Kernel-resident runtime around LKL: `vec` (syscall/fault entry), `proc` (endpoint creation), `mm` (projector), `host` (threads/waits/timers on GameOS), `dev` (virtio devices), `bridge`, `net`, `frame`, `target/ps5` (Sony-specific adapters) | `core/` |
| Modified LKL | Linux with an *external user mode*: `lkl_ext_user_syscall`, uaccess through Linux page tables, projection notifiers, x86-64 and ia32 syscall tables, vDSO | `kernel/arch/lkl/kernel/ext_user/` |
| Foreground app | `ps5wl` compositor, `ps5wl-gpud` (thread/library inside it), embedded PulseAudio, session control that donates RAM and boots the core | `~/ps5_wayland` |
| Launcher | Home-screen installer that starts the foreground app (`hbldr_launch`) | `~/ps5_wayland/launcher/main.c:175-207,306-315` |
| Linux userspace | Unmodified distro on an ext4 root image file opened by the app and passed as a descriptor | `core/dev/dev_blk_file.c:3-12`; `ps5/app/ps5wl_boot_root.c:62-74` |

## Who owns what

| Concern | Owner | Doc |
|---|---|---|
| CPU placement of user code, preemption | GameOS scheduler | [03](03-scheduling.md) |
| Which Linux task is `current`, wait queues, wakeups | Linux (one task at a time, single lease) | [03](03-scheduling.md) |
| PIDs, fds, signals, exit/wait, mm layout | Linux (endpoints are execution vehicles only) | [01](01-process-loading.md), `~/lkl-freebsd/AGENTS.md:21` |
| Physical memory | GameOS direct memory, donated by the foreground app | [04](04-memory.md) |
| Page tables of native processes | GameOS owns; core edits them as a projection of Linux's | [04](04-memory.md) |
| Display scanout, VideoOut flips | Frontend (`ps5wl`) | [05](05-display.md) |
| GPU command execution | Frontend (`ps5wl-gpud`) on the PS5 GPU | [06](06-vulkan.md) |
| Session start/stop | Foreground app (session state machine) plus core lifecycle | [07](07-lifecycle.md) |
| Storage and networking | Linux drivers on virtio devices; backing is a GameOS file and GameOS sockets | `core/dev/dev_blk_file.c`, `core/net/lkl_net.h:7-25` |

Storage: the root image is a normal file (`/data/lkl/root.img`) read and written with `kern_preadv/kern_pwritev`; writes are acknowledged early and drained even under DEAD (`core/dev/dev_blk_file.c:65-79,163-188,233-247`; `docs/PS5_BLK_WRITEBACK.md:11-16`). Networking uses non-blocking native sockets on the `lkl-net` kthread, and the virtio NIC answers ARP/DHCP/ICMP locally (`core/dev/dev_net.c:25-34,73`; `core/dev/dev_net_nic.c:36-49`). Audio is a virtio-snd device that is a PulseAudio native-protocol *client* of the frontend's PulseAudio over AF_UNIX (`core/dev/dev_snd_pa.c:2-34`). Gamepad, keyboard and pointer reach the guest as virtio-input (`core/dev/dev_input.c:2-16`).

## Corrections to the first draft

`~/flowchart.png` is a good sketch; these are the places where it differs from the implementation.

| # | First draft says | What the source shows | Source |
|---|---|---|---|
| 1 | GameOS "schedules Linux processes… not by the Linux kernel" | Half right. GameOS schedules the *native threads* that execute Linux user code (placement, preemption, parallel user-mode execution). Linux still chooses which Linux task is `current` and runs all kernel-side Linux work serialized under one lease; blocked Linux tasks sleep in Linux wait queues and wakeups are real `try_to_wake_up` | `kernel/arch/lkl/kernel/threads.c:147-176`; `kernel/arch/lkl/kernel/vcpu.c:3-7`; [03](03-scheduling.md) |
| 2 | GameOS kernel "modified to reuse unused thunks for callbacks" | No GameOS code is patched to schedule or run Linux. What the loader does is install *CFI landing* entries (the four landings it saves/restores as int3 on re-init) so Sony kernel→blob callbacks pass forward-edge CFI; PS5 also replaces five sysentvec callback addresses with CFI-route thunks and keeps the native `sv_thread_detach`. Whether these landings were "unused" thunks beforehand is `[INFERENCE]` (not checked in the Sony image) | `core/target/ps5/ps5_stage.c:211-240`; `ps5/loader-patches/README.md:19`; `~/ps5_module_loader/README.md:82-84` |
| 3 | Loader "allocates a 64 MB RW kernel memory block… calls kernel entrypoint" | The image is 64 MiB (`IMAGE_BYTES`), with 64 MiB + 4 KiB of code backing plus separate state and clone allocations. Its pages are **not all RW**: code RX, writable data RW+NX, padding R+NX. The block is the blob image, *not* guest RAM. The entry is a private syscall (500 init, 504 dispatch), not a plain call | `core/build/ps5_container.py:8-18,35-36`; `~/ps5_module_loader/loader_bootstrap1060.inc:614-627`; `core/target/ps5/entry_ps5.S:26-77` |
| 4 | Loader "starts Foreground App" | No. The user starts the foreground app from the home screen via the installer's `hbldr_launch`. The loader only installs and prepares the blob (PREPARE creates the `lkl` kproc and routes, before the app exists). The app then *attaches* to the installed blob through the loader library it embeds (`ml_attach`: 504 CONTROL/ATTACH/BIND), donates RAM and issues BOOT | `~/ps5_wayland/launcher/main.c:175-207,306-315`; `~/ps5_wayland/compositor/src/session_ps5.c:1031-1040`; `core/entry/boot.c:1183-1203` |
| 5 | Kernel "has custom syscall dispatcher" | Accurate, with a precision: the native process's `p_sysent` pointer is replaced by a cloned vector with a single dispatcher entry. GameOS's global tables are untouched. This is also what "process list entry modified" means | `core/proc/proc_core.c:700-713`; `core/vec/vec_build.c:39-52` |
| 6 | "Linux memory mapped at 16KB chunks… takes 16KB quartets and applies 4KB memory protections" | Correct, and the division of labour is: GameOS `pmap_enter` maps one 16 KiB descriptor as four 4 KiB PTEs; the core then rewrites each slot's PTE to Linux's per-page access and encodes holes as V=1, U=0, RW=0, NX=1. Linux side places anonymous/page-cache memory in order-2 owners so a granule's four frames are consecutive | `docs/PS5_QUARTET_DESIGN.md:7-11,22-33`; `core/target/ps5/mm_pte.h:4-14`; [04](04-memory.md) |
| 7 | Kernel "implements 32 and 64 bit" | True for the syscall ABI: x86-64 plus ia32 via `int 0x80` only (`sysenter`/`syscall32` are not supported) | `docs/IA32_COMPAT.md:87-100`; [02](02-syscall-dispatch.md) |
| 8 | "Internal storage-backed image for storage" | An ext4 root *file* on console storage, handed over as a descriptor by the foreground app and accessed through GameOS file calls | `core/dev/dev_blk_file.c:3-12`; `ps5/app/ps5wl_boot_root.c:62-74` |
| 9 | Foreground app "12GB memory block" | The direct-memory pool is 12 GiB but the recorded allocation retained **11 GiB** (BOOT used 11072 MiB), because page-table pages must also fit. It is donated as 16 KiB blocks concatenated into guest RAM, not one contiguous block | `docs/PS5_PT_CAPACITY_DESIGN.md:152-154`; `core/host/host_mem.c:216-281` |
| 10 | "Userland apps communicate directly with Wayland and Venus via SHM/doorbells" | Not directly. Guest apps talk to the guest's own Wayland/X server and to Mesa, which speaks virtio-gpu/vtest to the core. The core is the only party that talks to the frontend: as one fullscreen Wayland client of `ps5wl` (SHM pool over SCM_RIGHTS), and as the vtest client of `ps5wl-gpud` with SHM blobs and fence pipes. A separate post-BOOT bridge also exposes the outer Wayland socket at `/run/lkl-bridge/wayland-0`. (Shared memory with the frontend is real: the "SHM" half of the draft is right, the "directly" half is not.) | `HEAD:core/dev/dev_gpu_wl.c:2-34`; `HEAD:core/dev/dev_gpu.h:36-49`; `ps5/app/ps5wl_boot_core.c:9-16,492-510`; [05](05-display.md), [06](06-vulkan.md) |
| 11 | "Linux provides a virtual sound card… forwards audio to PulseAudio" | Correct. Frontend's PA sink thread owns `sceAudioOut` (48 kHz S16 stereo) | `core/dev/dev_snd_pa.c:2-34`; `~/ps5_wayland/README.md:123-126` |
| 12 | Userland "run in PS5 System context, backed by Game Context memory" | Process *credentials* are inherited from the `lkl` kproc (`LKL_TARGET_ENDPOINT_CRED_FROM_BOOT=0`), **not** copied from the foreground app that issued BOOT, and endpoint processes are children of that kproc. Guest RAM is direct memory allocated by the foreground (game) app. Calling the first "System context" is consistent with this but the Sony-side label was not verified (`[INFERENCE]`) | `core/include/lkl_target.h:29-31`; `core/proc/proc_core.c:700-705`; `core/host/host_mem.c:216-281` |
| 13 | "Lifecycle handled by Linux" | Linux owns task lifecycle; the native side only mirrors it (endpoint creation, reaping, DEAD sweep). Whole-session lifecycle is owned by the foreground app plus a `process_exit` hook | `core/proc/proc_exit.c:27-81`; [07](07-lifecycle.md) |
| 14 | "Linux features such as storage, networking… backed by the PS5 allowing PS5 drivers to be used" | Right in effect (files and sockets are GameOS's); note the Linux side has only virtio drivers, so no PS5 hardware driver is exposed to Linux | `core/dev/dev_blk_file.c`; `core/net/lkl_net.h:7-25` |
| 15 | Draft implies Linux "dies when switching away" is a suspend-like state | There is no suspended state. Controller process exit (app killed or closed) triggers DEAD and a bounded HALT; foreground *focus loss* only gates input | `core/target/ps5/ps5_exit.c:90-143`; `~/ps5_wayland/compositor/src/backend/ps5/input.c:191-201`; [07](07-lifecycle.md) |

## Deep dives

| Doc | Mechanism |
|---|---|
| [01-process-loading](01-process-loading.md) | exec of a Linux ELF to first user instruction |
| [02-syscall-dispatch](02-syscall-dispatch.md) | syscall/fault entry via `p_sysent`, lease, bind, tables |
| [03-scheduling](03-scheduling.md) | Linux task ↔ native thread mapping |
| [04-memory](04-memory.md) | donation, quartets, projection, windows |
| [05-display](05-display.md) | virtio-gpu to VideoOut |
| [06-vulkan](06-vulkan.md) | Venus and virgl to the PS5 GPU |
| [07-lifecycle](07-lifecycle.md) | process and session state |
