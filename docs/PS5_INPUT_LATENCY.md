# Input latency under load: the path, what waited, what changed

Owner: InputLag (2026-12-20).  User report: "input starts lagging under load; there is a wait somewhere".  Evidence: the pf95b collector log
(`collect-pf95b-20261214T222032Z/logs-9530.log`, the logs of pf lines up to pf220) and the sources named below.  The old log has **no per-stage
input timing**; what it does show is quoted with its numbers.  New per-stage logging is part of the change (section 4).

## 1. The path of one event, and what each hop waits for

| hop | before | waits for | grows with load? | evidence |
|---|---|---|---|---|
| SDK poll (`comp-input` thread, `backend/ps5/input.c`) | `nanosleep(4 ms)` after every poll (cadence = 4 ms + poll + wake), FIFO **700** like every other compositor / gpud thread (`ui sched input: policy=1 priority=700`, log 487524 ms) | a CPU of the compositor's cpuset ({0,1,2,4,6}, `PS5_AFFINITY_ARGUMENT.md` 0) behind equal-priority FIFO threads: FIFO never rotates, so a CPU-bound 700 thread (a render, a gpud worker) keeps its CPU | yes | priorities in the log; scheduler rule in `PS5_SCHEDULER_RE.md` 3-4 |
| hand-off to the compositor | mutex + pipe, applied by the **wayland-dispatch thread** (render, flips, every client, gpud events) | that loop finishing whatever it is in; coalesced meanwhile | yes: unbounded (R19 lost >3 s of presentation to one SDK call on that loop; any render / flip / GPU wait does the same) | `input.c` header comment, R19 |
| mouse, touchpad, pads to the core | `ps5wl_core_ctl(LKL_CTL_BRIDGE)` from the compositor loop | nothing in the core: no lease, no GPU lock | no: `fe: ctl op=bridge` mean 3.5 us (111987 calls, 397565 us), max 65-184 us over whole sessions | log |
| **keyboard** to the core | `wlr_seat_keyboard_notify_key` -> the guest's **Wayland connection** -> `gpu_kq` event -> the core's single **GPU worker** (`dev_gpu_wl.c`, `gpu_worker`) -> `lkl_dev_input_post` | the worker finishing its current job; `gpu_wait_service` serves only cursor jobs while it waits, never wl events | yes: jobs up to 126-267 ms, `gpu.reply_wait` max 66-70 ms, `gpu.queue_wait` p99 42-84 ms in loaded windows, and `PS5_GPU_LANES.md` section 1 documents a 2.7 s block (`vs_settle_all`) with the desktop's work behind it | log `ft` lines |
| virtio-input in the core (`dev_input.c`) | `in_drain` on the poster's thread, one event per guest buffer, interrupt raised by the completion | guest buffers (the driver keeps 64 posted) | no, measured: `held=64 queued=0 dropped=0` in every window, `inp.event` mean 1 us | log |
| interrupt into the guest | `lkl_host_irq_raise` -> lkl-irq pump (13 pumps, FIFO 680) -> `lkl_trigger_irq` -> a free vCPU token, else queued to a busy one | a token holder that is not on a CPU (the "Q" class of `PS5_LEASE_HOLDER_PREEMPTION.md`) | rarely: `irq.ack.input` 43056 interrupts, mean 9.7 us, **3** over 5 ms, 0 over 100 ms; `host.irq_pump` 17085409 dispatches, 1 over 5 ms | log |
| guest evdev -> libinput -> KWin | the KWin thread at the guest's native priority 740 (RR, 4 ms slice) next to every game thread at 740 | a CPU slice behind CPU-bound guest threads | yes | `PS5_GUEST_PRIORITY.md`; **not changed here** (section 5) |

The core's interrupt delivery and the control call were fine in the log; the waits that grow are in the **compositor** (thread priority, the loop) and in
the **keyboard's Wayland route through the GPU worker**.

## 2. What changed

* **Compositor (`ps5_wayland`)**: `backend/ps5/guest_lane.{h,c}`.  The input thread posts the guest's keyboard, mouse, DualSense and rumble straight to the
  core (one `LKL_BRIDGE_A_INPUT` ctl call per virtio-input frame) right after the SDK sample.  No compositor loop, no Wayland connection, no GPU worker, no
  lock shared with rendering: the only lock (`lane_mu`) is held by the input thread around its posts and by the loop for the microseconds of publishing a
  route.  The loop decides who owns the input (`ps5_input_set_route`: guest window focused, no prompt, session alive) and republishes on every change and
  every 100 ms; a device that leaves the guest is released in the guest in the same critical section.  The compositor's chords (Ctrl+Alt+Backspace,
  Alt/Logo+Esc, Logo+Tab/F1) are recognised by the lane with the same table (`keyroute.c`), kept from the guest with their releases, and handed to the loop.
  A poll with nothing for the compositor loop does not wake it.  Keys/buttons are diffed on the input thread so each edge has exactly one owner.
* **Priority**: the input thread asks for Sony FIFO **680** (`ps5_rt_thread_priority`; then 690, 699), the core's real-time level.  Cadence is on an absolute
  schedule (no drift), a poll more than 100 ms late re-anchors instead of bursting.
* **Core (`dev_input.c`)**: the `input.queue` latency site: time from `lkl_dev_input_post` to the event sitting in a guest buffer (a `ps5: mw input.queue` line
  appears only for events that waited >= 5 ms: no buffers, or a drainer that was preempted).  Host test: `core_snd_host.py --only input_events` (fails on the old
  `dev_input.c`).

## 3. Starvation / killability argument for the FIFO 680 thread (AGENTS.md: scheduling changes)

* It runs for tens of microseconds per 4 ms poll and sleeps in `nanosleep` between; it never spins and never waits on another thread (the lane lock is taken
  by the compositor loop only for a route publish).  A refused `pthread_setschedparam` leaves the thread at 700 (logged, nothing else changes).
* It outranks the compositor's 700 threads and the guest (711+) but not Sony's kernel threads (68), and ties with the core's kthreads (680).  The compositor's
  cpuset is {0,1,2,4,6} (`PS5_AFFINITY_ARGUMENT.md` section 0); whether the core's kthreads share those CPUs depends on the affinity policy of the release
  [INFERENCE: not read from a log].  Worst case the thread delays a 700 thread by one poll (< 100 us) every 4 ms, and ties (never preempts) a 680 kthread.
* Kill / exit: `ps5_input_destroy` stops the thread within one poll (flag), or leaves it if an SDK call is blocked (unchanged); the exact-PID kill path
  does not depend on it.  A blocked SDK call blocks only this thread (unchanged: the 4 ms cadence re-anchors afterwards).
* **Unproven on the console**: Sony's `pthread_setschedparam` accepting 680 for this process.  The first line of the next run, `rt sched input: ...`, answers it.

## 4. Per-stage logging (compositor log, every 10 s window that carried input)

`input latency 10s: polls= guest_posts= loop_applies= us(p50/p99/max) wake= sdk= lane= post= loop=` (`input_latency.h`): `wake` the input thread waking late
against its deadline (priority / CPU), `sdk` one poll's Sony calls, `lane` the whole guest hand-off of a poll, `post` one ctl call into the core, `loop` the
compositor-bound residue waiting for the loop (a stalled loop shows here and no longer delays the guest).  The core's side: `ps5: mw irq.ack.input`
(post -> guest interrupt handled), `ps5: mw input.queue` (post -> guest buffer), `ps5: ft inp.event`.

## 5. Not changed, and why

* KWin / libinput scheduling inside the guest (740 RR beside CPU-bound game threads, `PS5_GUEST_PRIORITY.md`): a strict boost for the compositor thread can
  starve games and was not designed or measured here.  If `wake` / `post` / `irq.ack.input` stay flat under load and the lag remains, this is the stage left.
* The core's lkl-irq pumps and vCPU token hand-off (measured fine above).
* The compositor-bound keyboard path (native windows): still through the loop; the guest's does not need it.

## 6. A controller under Wine: reports that queue without a limit

A game under Proton gets a controller through SDL in Wine's driver process (`winedevice.exe`): every axis that moved is a report of its own, and each one goes through that process and wineserver to
the game, about 17 waits. Two moving sticks are up to 1000 reports a second. Reports that come faster than they are worked off are queued without a limit, so with every CPU busy the game sees the
controller seconds late, while the event itself reaches evdev in time. A mouse has no such queue.

* **`kernel/drivers/input/evdev.c` (`wine_sticks`)**: that process gets the sticks only as fast as it works them off. Until it is done with what it read last, new stick positions replace the unread
  ones, for at most 50 ms. Buttons, the d-pad and the triggers are never held or merged. Only a reader named `winedevice.exe` that never waits for input is treated so; every other program reads as
  before. The threads that carry a controller's report (that process, wineserver, and the thread XInput or DirectInput has in the game) run at the lowest Linux real-time priority, like KWin.
  Off at run time, for Wine started afterwards: `echo 0 > /sys/module/evdev/parameters/wine_sticks`.
* **`virtio_input.c`, `virtio_rawhid.c`**: a controller's events reach evdev on the interrupt, as a mouse's always did, and no longer through the CPU's shared worker. Only plugging in and out does.
* Tests: `scripts/core-pad-lag.py` (to evdev and a program, beside a usbipd mouse), `scripts/core-wine-pad.py` (to XInput under Proton's Wine).
