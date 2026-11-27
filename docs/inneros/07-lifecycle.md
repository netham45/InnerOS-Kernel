# 07 — Lifecycle: processes and the whole InnerOS session

Question: how do Linux processes come and go, and how does the whole session start and stop? Process creation and exit mechanics are in [01-process-loading](01-process-loading.md); this page covers the *session* and *core* lifecycles and how the loader, the foreground app and the core cooperate. Paths are relative to `~/lkl-kernel`; `W/` = `~/ps5_wayland`, `L/` = `~/ps5_module_loader`, `LP/` = `ps5/loader-patches`. Conventions: [README](README.md).

## Three lifecycles, one owner each

| Lifecycle | Owner | States |
|---|---|---|
| Linux process | Linux (endpoints mirror it) | Linux task states; native `EP_EXITED`, zombie reaping ([01](01-process-loading.md#exit)) |
| Core (the installed blob) | Core + loader | `NONE → BOOTING → RUNNING → HALTING → HALTED \| DEAD`, `SEALED` for unload (`core/include/lkl_core_abi.h:182-190`) |
| InnerOS session (one run of the guest) | Foreground app | `IDLE → RUNNING → POWERING_OFF → DONE` (`W/compositor/src/session.h:57-62`) |

The first draft's names map as: **Inactive** = `IDLE`; **Initializing** = the `attach → donate → boot` sequence inside `ps5wl_session_start`, during which the state is still `IDLE` and a `startup_in_progress` flag is set; **Running** = `RUNNING`; **Terminating** = `POWERING_OFF`, then teardown, then `DONE`. I did not find an enum with the names Inactive/Initializing/Running/Terminating; the mapping above is mine and is derived from the code at `W/compositor/src/session.c:172,195-233,256-271`.

## Session state diagram

```mermaid
stateDiagram-v2
    [*] --> Inactive
    Inactive: Inactive (IDLE)
    Initializing: Initializing (attach, donate, boot)
    Running: Running (guest booted, PID 1 up)
    Terminating: Terminating (POWERING_OFF then teardown)
    Done: Done
    Inactive --> Initializing: session start
    Initializing --> Running: BOOT returned
    Initializing --> Inactive: step failed
    Running --> Terminating: Quit
    Terminating --> Done: stopped or deadline
    Running --> Dead: controller exits
    Dead: Dead (core DEAD)
    Dead --> [*]
    Done --> [*]
```

There is **no suspended state**. Nothing in the source freezes a running guest; the guest ends either through an orderly Quit or because the controller process disappears (the DEAD arm above). Focus loss only gates input delivery (`W/compositor/src/backend/ps5/input.c:191-201`). What GameOS itself does to a backgrounded app (suspend, kill) is outside the code I read and is `[INFERENCE]`; the observable consequence is that when the controller exits, Linux dies.

**Orderly Quit.** From `RUNNING`: send `KEY_POWER` into the guest's virtio-input keyboard, enter `POWERING_OFF`, poll the guest state every 250 ms and wait up to 60 s for the guest's own poweroff. A second Quit (force), the deadline, an error or a stopped guest ends the wait. Teardown runs `HALT` (bounded 3000 ms) → `RAM_RETURN` → `DETACH` → `DONE`. If the native HALT is refused the session keeps ownership, forbids `RAM_RETURN`/`DETACH` and invokes process-exit cleanup (`W/compositor/src/session.c:34-38,57-99,113-137,236-281`).

**Start.** `ps5wl_session_start` runs attach → donate → boot; on failure the steps already taken are undone and the state stays `IDLE` (`W/compositor/src/session.h:73-75`; `W/compositor/src/session.c:195-233`). BOOT runs on a compositor worker thread (`W/compositor/src/session_start_async.c:20-24,57-62`). The PS5 recipe requires an earlier PREPARE, opens `/data/lkl/root.img`, passes the disk descriptor and `/sbin/init`, and the core then adopts the host layer, initializes devices, network and Linux, calls `lkl_start_kernel`, mounts root, starts endpoints and PID 1 and CASes `BOOTING → RUNNING` (`ps5/app/ps5wl_boot_core.c:4-10,337,382-385,478-482`; `core/entry/boot.c:902-936,1031-1071,1094-1146`).

## Core state diagram

```mermaid
stateDiagram-v2
    [*] --> NONE: blob placed
    NONE --> BOOTING: INIT or PREPARE
    BOOTING --> RUNNING: BOOT, PID 1 started
    RUNNING --> HALTING: HALT
    HALTING --> HALTED: drained
    RUNNING --> DEAD: controller process_exit
    BOOTING --> DEAD: controller process_exit
    DEAD --> SEALED: FINI after the drain
    HALTED --> SEALED: FINI, no live counters
    NONE --> SEALED: FINI
    SEALED --> NONE: loader re-arm rewrites data, new INIT
```

The core's lifecycle is **one-way**: a core that has BOOTed cannot be booted again from `HALTED`/`DEAD` without a new INIT from the blob's initial data; `hold` cannot help (BOOT would give `EBUSY`), which is why re-arm exists (`LP/README.md:21`). Seal sets `ps5_sealed=1` with the exact FINI result `0x0301060a1f` (`core/target/ps5/ps5_stage.c:935-1009`; `core/target/ps5/ps5_abi.h:21-23`). The `SEALED → NONE` arrow is the loader's re-arm, drawn from the loader's own description ([INFERENCE] about the exact state the module state machine shows internally).

## What happens when the app dies

The controller is the native process that executed BIND; the exit hook stores its `struct proc *` and registers a `process_exit` handler at priority `0x1000`, before direct-memory release. When the controller exits the handler: logs, `lkl_core_set_dead(LKL_HOST_DEAD_CONTROLLER)` → **DEAD**, then a bounded HALT (3000 ms). If HALT fails the exit **retries one bounded HALT at a time until it succeeds** (overall exit is unbounded by design: Sony frees the donor's direct memory the moment the handler returns, and a still-running guest over freed memory would be corruption), then waits for the guest page-table reserve to be released, runs RAM cleanup, and clears the controller (`core/target/ps5/ps5_exit.c:90-143,146-186`; `core/target/ps5/ps5_abi.h:22,123-125`).

Drain order: endpoints → native network → bridge → device workers and descriptors → remaining kthreads → guest RAM → host finalization. RAM cleanup revokes exports, restores switched DMAP entries, returns the donation table and audits taken, export, arena and projector state (`core/entry/boot.c:343-422`; `core/target/ps5/ps5_ram.c:1379-1443`). In DEAD, native endpoints are SIGKILLed, queued creations and orphans cleared and a reaper preserved ([01](01-process-loading.md#exit); `core/proc/proc_core.c:520-526,1269-1304`). The root image is a file: the block layer drains acknowledged writes even under DEAD before closing it (`core/dev/dev_blk_file.c:233-247`; `docs/PS5_BLK_WRITEBACK.md:11-16`).

A new foreground app after a clean Quit takes over the exit registration without a loader re-finalize (`core/target/ps5/ps5_exit.c:155-168`).

## Loader stages

```mermaid
sequenceDiagram
    autonumber
    participant L as Loader (module_loader.elf)
    participant K as GameOS kernel
    participant B as Core blob
    participant A as Foreground app

    L->>K: allocate code, state, clone blocks (kernel malloc)
    L->>K: copy and verify image, publish pages, install CFI landings
    L->>B: syscall 500: INIT (private route, process-local vector)
    L->>B: syscall 504 op 2, stage 2 with PREPARE
    B->>K: create kproc lkl and anchor, install upcall, control and Linux vector routes
    Note over B: state BOOTING, prepared=1, booted=0
    A->>B: attach via embedded loader library (504 CONTROL, ATTACH, BIND)
    A->>B: LKL_CTL_RAM donate, then BOOT
    B->>B: init devices, start Linux, mount root, start PID 1
    Note over B: state RUNNING
    A->>B: HALT, RAM_RETURN, DETACH
    L->>B: re-arm: 504 op 3 FINI
    L->>K: drain, rewrite image or writable data, republish
    L->>B: INIT and stage again
```

- **Cold start.** The standalone loader needs a separately disabled hypervisor and a completed rest/resume, validates firmware and stock syscalls, opens the blob, and if no retained locator exists builds an executable scratch page, allocations and journal, then installs (`L/README.md:48-60`; `L/phase3_runtime1060.c:568-610`). The loader allocates three blocks (64 MiB + 4 KiB code backing, state, clone) (`L/loader_bootstrap1060.inc:614-627`). Loader-private syscall **500** invokes `ps5_init()` (context validation); **504 op 2** invokes `ps5_stage_main()`; stage 1 triggers self-relocation and import validation; stage 2 issues the actual `LKL_CTL_INIT` (`core/target/ps5/entry_ps5.S:26-77`; `core/target/ps5/ps5_stage.c:702-745`). With the `PS5_STAGE_F_PREPARE` flag, stage 2 calls `LKL_CTL_PREPARE`, creating the kproc `"lkl"` and anchor without booting Linux, then installs the upcall, control syscall and Linux-vector routes in that order; the core stays `BOOTING` with `prepared=1` (`core/target/ps5/ps5_stage.c:481-501,799-807`; `core/entry/boot.c:1183-1203`).
- **The app attaches; the loader does not start it.** The user launches the foreground app from the home screen (the launcher's `/launch` handler calls `hbldr_launch`); inside the compositor, `ml_attach()` issues 504 CONTROL|ATTACH|BIND, then it donates and boots (`W/launcher/main.c:175-207,306-315`; `W/compositor/src/session_ps5.c:1031-1040`; `W/compositor/src/session.c:197-228`). This is the main correction to the first draft's loader box ([00](00-overview.md#corrections-to-the-first-draft)).
- **FINI.** Finalizing HALT → lifecycle precheck → unregister and drain the exit hook → detach the caller → verify no live socket upcalls and remove routes → wait for leavers (1500 ms) → lifecycle SEAL (`core/target/ps5/ps5_stage.c:935-1009`).
- **Commit status of the re-arm variants.** Patches `99y` (temp-route trace), `99h` (hold), `99zs` (SOFT re-init) and `99zz` (local TLB sync) and their README rows are in the working tree but untracked or modified, not in `HEAD` 1b66b526a (`ps5/loader-patches/` there ends at `99z-fresh-path-acks`); the traditional re-arm (patch 60) and session mode/loop (70, 80) are committed. The descriptions below follow the working-tree patches and README; treat them as in-flight.
- **Re-arm (traditional).** `ACTIVE → FINALIZING`, 504 op 3 FINI, remove landings, drain until the in-flight counters read zero twice, restore leaves, rewrite image and router, publish leaves and landings, state `PREPARED`, then attached INIT (500) and staged 504. A temporary syscall (**20**) on a process-private cloned vector performs the re-init steps and the original vector is restored before the landing step (`LP/standalone-60-reinit.patch:134-151,209-297,389-399,630-642`; `L/loader_runtime_support1060.inc:19-24,179-203,208-243`). The loader README summarizes the same sequence (`LP/README.md:88-94`).
- **Re-arm (SOFT, same blob).** FINI and drain, then only writable segments are rewritten (each page checked present, writable, NX, not XOTEXT), module goes `FINALIZED → LOADED → PREPARED`, then INIT and stage; no temporary route, no landing or page-table rewrite, no sync (`LP/standalone-99zs-reinit-soft.patch:10-15,47-99`).
- **Hold.** Reattach to the *same* installed blob without re-init: validate the same digest, a LIVE idle router, an ACTIVE idle module and an empty attachment, then return success without FINI, bootstrap or syscall route. Hold does not reset a booted Linux lifecycle (`LP/standalone-99h-reinit-hold.patch:8-42`).
- **Session loop.** With `PHASE3_SESSION_LOOP` one bootstrap serves a whole boot: the loader process stays alive and re-reads `session.cfg` between modules (`LP/README.md:18`).
- **How the app must exit.** The foreground app's own exit is part of the design: the platform guide records that only `sceSystemServiceLoadExec("exit")` or the shipping close helper (`SuspendApp` → SIGKILL → `sceLncUtilKillApp`) ends it cleanly, while a raw `_exit`/SIGKILL leaves an unkillable zombie that blocks restart, and `fork` in a foreground app crashes the console (`W/docs/PS5-DEV-GUIDE.md:130-140`). The `process_exit` hook above fires on whichever of these ends the controller process. This also bears on the "Linux dies when switching away" claim: the source ties the guest's end to controller-process exit, and the guide documents how that process is made to exit.

Safety note that shapes the design: every console run of this path is mediated by `ps5/console.py` and bounded; local-flush replaces Sony's all-CPU visibility handler for installs and re-arms because that handler's unbounded rendezvous wedged the console (`LP/README.md:22`; `~/lkl-freebsd/AGENTS.md:24-35`).

## Storage and network lifecycle

Rootfs is a file descriptor `fget` from the BOOT caller and installed in kproc `lkl`'s descriptor table; reads and writes use `kern_preadv/kern_pwritev`, `FLUSH` → `fsync` (`core/dev/dev_blk_file.c:3-12,65-79,163-188`). Networking uses non-blocking native sockets on kthread `lkl-net`; socket-buffer upcalls raise a host IRQ for `lkl-irq` (`core/net/lkl_net.h:7-25`). FINI verifies no live socket upcalls remain (`core/target/ps5/ps5_stage.c:935-1009`).
