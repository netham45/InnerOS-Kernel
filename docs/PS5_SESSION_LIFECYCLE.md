# PS5 session lifecycle: how HALT / teardown can refuse, what is logged, what completes

Owner: P-LIFE (SessionOwner). Evidence: `artifacts/ps5-loader-review/r4s4r39-evidence/crash-analysis.md`, `r4s4r43t-evidence/crash-analysis.md`.
Status of every statement: **written code** and **host tests** (listed at the end). Nothing in this file has run on the console.

## 1. The R39 / R43t failure in one paragraph
The compositor's loop ended, `HALT` ran, the device layer closed the GL sockets, the guest RAM was released (`lkl_host_mem_release`: every RAMMAP export revoked, then the frame table freed, so RAMMAP `QUERY` answers ENXIO), and the teardown was then refused at once, on every retry in <1 ms, for ever: best-supported cause `lkl_host_fini` -> `host_stack_live() != 0` (host.c:260), alternative `nparked != 0` (boot.c, the parked check) -- the core's own reason was never read, so this is an inference from timing and from the ENXIO. gpud saw `QUERY rc=-6` and "retained" windows that no longer existed; the compositor refused to exit with "live guest pages" (they were already released). The core's reason was never read: production blobs printed nothing about a refused teardown and the compositor did not drain the ring during HALT.

## 2. Every way the core's HALT/teardown can return EBUSY (or refuse), and what each one now does
`LKL_CTL_HALT` = core/entry/ctl.c `op_halt` -> `halt_state_machine` -> core/entry/boot.c `lkl_core_halt` / `lkl_core_teardown`. `lkl_core_teardown(timeout_ms)` is idempotent: every refusal leaves state the next call finishes (the compositor retries every 100 ms).

| # | Where | Condition | Waits? | Completes how / bounded outcome | Logged (ring) |
|---|---|---|---|---|---|
| 1 | ctl.c `dispatch` | a RESET is in flight (`reset_active`) | no | RESET is short and ends; caller retries | none (cannot be stuck: RESET holds it for one image reset) |
| 2 | ctl.c `halt_state_machine` | state HALTING (another HALT is running) | no | ends with DEAD or HALTED; caller retries | none |
| 3 | ctl.c / boot.c `lkl_core_halt_boot` | BOOTING and the host layer is not up yet | no | BOOT's own claim phase; retries succeed once the host is up (then DEAD drain) | none |
| 4 | boot.c `lkl_core_halt` | `RUNNING -> HALTING` CAS lost | no | the winner's state (DEAD/HALTING) is handled by the next call | none |
| 5 | boot.c `halt_body_bounded` | Linux unmount/sync body (`halt_body`) never returns | yes, bounded: `LKL_HALT_F_BOUND_BODY` timeout (compositor: its HALT budget), else 60 s | the watchdog declares DEAD, the body unwinds, teardown drains; returns the body's errno | `core_halt_timeout` event |
| 6 | boot.c `lkl_core_linux_quiesce` | a thread stays inside Linux | yes, 2 s | DEAD + teardown still runs; returns EBUSY once (the next HALT returns 0 if the drain finished) | quiesce event with the lease brief |
| 7 | teardown `frame` | a FRAME_READ is still running | yes, <=10 s inside `lkl_frame_fini` | reader unwinds on DEAD | `core: teardown refused frame` |
| 8 | teardown `proc` | `lkl_proc_fini`: live processes, queued spawn, orphans, reaper still inside | yes, `timeout_ms` in 10 ms polls | endpoints are woken/dead-swept every poll; bounded, then retried | `core: proc_fini busy ...` (proc layer, on change) + `core: teardown refused proc` + detail |
| 9 | teardown `net` | a request in flight | yes, same budget | closes on DEAD | `refused net` + detail |
| 10 | teardown `bridge` | a bridge call in flight | yes, same budget | withdrawn on DEAD | `refused bridge` + detail |
| 11 | teardown `console` | a console ring user still inside | yes, <=10 s inside `lkl_console_fini` | unwinds on DEAD | `refused console` |
| 12 | teardown `kthreads` | LKL kthreads above the anchor | yes, same budget | finished kthreads are released (`reap_one`) each poll | `refused kthreads a=<nkthread> b=<nparked>` + detail |
| 13 | teardown `parked` | a thread parked by DEAD with no unwind target (`nparked != 0`) | **no** | **cannot complete**: the thread sleeps for ever inside blob text; the blob must not be released under it. Bounded + logged only; RESET/console restart is the way out | `refused parked a=<nkthread> b=<nparked>` + detail |
| 14 | teardown `rammap-quiesce` | the app that holds RAMMAP windows (gpud) has not proven it holds none | yes, 5 s per call (`LKL_TARGET_RAM_QUIESCE_MS`), then EBUSY, retried | completes as soon as gpud detaches (or the compositor process exits: `ps5_ram_quiesce_skip`). **Open decision**: with a wedged gpud (A3: `virgl_lock` held 15 min) this refuses for ever by design (GPU may still read the pages) | `refused rammap-quiesce a=<windows still held>` |
| 15 | teardown, before the RAM release | the proc layer is stopped (`proc_up == 0`) but `ntask_stack != 0`: a task stack still counted as handed out | **no** | **completes**: the accounting is forgotten (`lkl_host_stack_abandon`), logged, THEN RAM is released and the host layer finished. Safe because `lkl_proc_fini == 0` proved nlive == 0, no orphan, no queued spawn, spawner/reaper joined: no endpoint thread can run on those stacks. The pages stay allocated until the next host init (bounded leak) | `core: teardown abandons leaked task stacks: n=N` + detail |
| 16 | `lkl_host_fini` | `host_thread_fini`: more than the anchor kthread after 100 ms | yes, 100 ms | retried | `refused host_fini a=<errno>` + detail |
| 17 | `lkl_host_fini` | `host_stack_live() != 0` | no | see 15 (decided before RAM release) | see 15 |
| 18 | ps5_exit.c process_exit handler | HALT failed while the controller exits | yes, retries for ever | by design ("a stuck exiting process is the lesser evil": donor memory must not go back while a guest may run) | `ps5: process_exit: HALT returned errno ...` every 10th try |

Ring format (every build, default on): `core: teardown refused <step> a=<n> b=<n> refusals=<total>` once per CHANGE of (step, a, b), then `... repeats=<n>` every 64th identical refusal (a stuck teardown stays visibly alive); and, for every step except frame/console, `core: teardown detail nkthread=.. nparked=.. ntask_stack=.. nobject=.. live=.. created=.. started=.. failed=.. exits=.. thread_exits=.. reaped=..` (the host layer's counts and the proc layer's balance: what names a leaked object). The compositor drains these lines during HALT retries (compositor/src/session_ps5.c `ps5wl_session_halt_drain`).

## 3. Endpoint creation ENOMEM: which step failed (default off: `-DLKL_PROC_STEPS=1`)
Why a knob: guest-visible ENOMEM is not evidence of an allocation failure. `proc_fork_child` (proc_fork.c) and `proc_new_thread` (proc_thread.c) set the guest's rax to `-ENOMEM` for ANY creation failure; `core: umh endpoint failed err=12` is the real errno of `lkl_endpoint_create`, which can be ENOMEM from nine different places (creator allocations, the LKL task stack incl. the page-table-pool floor refusal, ktask registration, `fork1`, the child's `vmspace_exec` / placeholder / projector, or a Linux-side -ENOMEM in bind/attach/commit).

With the knob on, `core/proc/proc_start.c` counts each failed step (memory only, relaxed atomics, nothing printed from the fork path) and the core's periodic stats line (`lkl_target_stats_line`, every 15 s) writes:
```
ps5: stats: proc-steps asked proc=P thread=T fork1_n=N avg_us=A max_us=M failmax_us=F fails=K
ps5: stats: proc-steps fail <step>=<count>/err<errno> ...            (only steps that failed)
ps5: stats: proc-steps last step=<step> err=<e> procs=<live processes> stacks=<LKL task stacks> threads=<endpoint threads> kthreads=<LKL kthreads> objects=<host allocations> tsc=<rdtsc>
```
Steps: `pr_alloc ep_alloc ep_sem ep_stack ep_ktask` (creator side, `lkl_endpoint_create` / `proc_ep_new`), `fork1` (the BSD call, with its duration: a fork1 that fails after seconds is a different problem from an instant refusal), `thr_alloc` (`kern_thr_alloc`), `vm_exec vm_insert vm_proj` (parts of the child's vmspace, also counted as `vm`), `signals regs bind attach xstate abi notifier commit inject frame start_dead fork_other`. `ep_stack` includes the ptpool-floor refusal of `lkl_host_stack_alloc` (core/host/host_stack.c); cross-check `ps5: stats: ptpool ... refused=`.

## 4. Tests (host; written and run, not console-proven)
- `tests/core_entry_host.py` (-> `tests/core_entry_k1_host.c` `test_teardown_refusals`): refusal records (once per change, repeat line, detail line), leaked-stack abandon ordering and its proc-layer gate.
- `tests/core_host_ops_host.py` (`test_stack_abandon`): `lkl_host_fini` completes after the abandon; the next init starts with clean accounting.
- `core/proc/test/run.sh -DLKL_PROC_STEPS=1` and default: every creation step named (t_spawn_failures STEP_CASE, t_threads); knob off leaves every counter zero.
- Mutation checks that must all die: `tests/core_teardown_mutation.py`, `tests/core_proc_steps_mutation.py`.

## 5. Background, close, power off, rest mode: what the console does to the app and what the guest's disks get

Read in SceShellCore, SceSysCore and libSceSystemService 10.60 (there is no 13.60 copy of them; the 13.60 kernel has the same suspend phases). Timings: 42 background events in the console logs, and the core ring of pf290 as the next loader session dumped it.

| What happens | What the app gets | Time |
|---|---|---|
| To the background (PS button, home screen) | `isInBackgroundExecution` in `sceSystemServiceGetStatus`; no event | the app and the guest go on at full speed (2 s to 3 min seen) |
| Close | with `sceSystemServiceEnableSuspendNotification`: event `0x20001000`, then the suspension, then SIGKILL | up to 15 s, until `sceSystemServiceDeclareReadyForSuspend`; no answer within 15 s: the app is crashed, which is a kill. Without the notification: killed 0.9 to 1.4 s after it went to the background |
| Power off | the same as Close (`systemShutdown` calls `forceSuspendAllApps`), then the reboot call; the app is not killed, so there is no `process_exit` | the same; then until `kern_reboot` calls the `shutdown_pre_sync` handlers |
| Rest mode | the same event and suspension, no kill; event `0x10000000` on resume | the same |

The event does not say which of the three follows. The core's kernel threads, the guest and the disk workers are not part of the app: only the kill stops them, through the `process_exit` handler, or the reboot. The handler runs before the kernel frees the app's memory and holds the exit (pf290: 10.3 s).

What we do (`LKL_CTL_STORAGE`, `kernel/arch/lkl/kernel/storage.c`):
- **Background:** SYNC is started. The guest goes on.
- **Pre-suspend event:** FREEZE, at most 12 s, then the answer. Every filesystem on a disk is synced and frozen: the journal is empty and the filesystem is marked clean. A freeze that takes longer goes on in the core. Then the guest's drawing stops, because the GPU server is suspended and killed with the app: what the server already has is finished (at most 1 s), and what the guest asks for after that waits in the core, so nothing is refused when the server is gone.
- **Resume event,** or 10 s of running on after the answer: SYNC, which thaws, and the drawing goes on where it stopped.
- **Kill:** the `process_exit` handler freezes a guest that still runs (at most 30 s) before it declares the core DEAD. A guest that is frozen already costs nothing. The virtio disk then writes and fsyncs what it has acknowledged.
- **Reboot** (power off): the `shutdown_pre_sync` handler freezes a guest that still runs, at most 30 s; not after a panic (`RB_NOSYNC`). 10.60 `kern_reboot` is at 0x7fd250, 13.60 at 0x7e4870; both call the handlers before they sync the buffers.
- **A disk that hangs or fails** (a USB stick that was pulled out) holds up neither the freeze of the others nor their thaw. A core whose disks a newer one took gets errors for its writes, and the freeze ends with EIO.
- **A filesystem in a file** (loop device) is frozen before the disk that holds the file; that disk is synced meanwhile.
- **A second warning** is answered like the first; the disks stay frozen.
- **HALT of a guest that still runs** (Force off): frozen after the unmounts.

A full guest shutdown does not fit: it took 20 to 59 s on the console, and before rest mode it would end the session. Programs in the guest are cut off, so journald still reports its open files as not closed.
