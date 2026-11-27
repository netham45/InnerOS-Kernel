# Guest nice / scheduling policy -> host thread priority (DESIGN ONLY: nothing implemented, nothing run)

Status: for review.  No code, no blob, no console run until reviewed (console rules).

## Evidence

`artifacts/wayland-bridge/futex-tail/report.txt` (FreeBSD 14.4 VM tier, 2 host CPUs, 10 guest CPU burners, 1200 futex round trips per case): all burners guest-nice 0 and host-nice 0: p99 14.6 ms, 47-163 trips > 10 ms; **guest** nice 19 on the burners (host nice still 0): p99 **30 us**; host-only nice 19 on the burners' LWPs (guest nice 0): p99 **30 us**.  So either ordering fixes the tail, and **a guest nice already fixes it today without any host mapping** (the guest scheduler orders the burners; the host sees fewer simultaneously runnable endpoint threads).  The >10 ms windows had no lease holder: the loss is host (ULE) dispatch starvation of the endpoint threads when many runnable threads compete for the host CPUs, not the lease.  On the PS5 the loaded desktop shows the same class in the lease profile (class Q: the lease holder preempted by the host scheduler, ~8% of samples).

**Consequence for this design**: mapping guest nice to the host only adds value for guests that do NOT nice their burners and for the host share between a niced and a nice-0 *process* (the guest scheduler cannot order work that is running natively on different host CPUs).  The measured case (all nice 0, 10 burners) is not improved by a nice mapping at all.  The design is kept below because of the cases it can help, but the recommendation is NOT to implement it until a PS5 profile shows a class-Q / futex-tail cost that a nice mapping would remove (the Firefox / llvmpipe / Plasma threads of the user's session run at nice 0 and compete with each other, which a nice map cannot fix either).

## What is a host thread here

Every guest process is a FreeBSD process of the core (`proc` layer) and every guest thread a FreeBSD thread of it (the endpoint thread).  That thread runs the guest's user code natively AND runs the Linux kernel code of its own syscalls/faults while it holds the CPU lease.  Core threads (lkl-irq, blk/gpu/net/snd/bridge workers, the sampler, the lease control threads) are not guest tasks and are never touched.

## Design

1. **Which guest state maps**: only a *positive* guest nice (1..19: "run less") and SCHED_BATCH/SCHED_IDLE (as nice 19 for IDLE, nice +10 for BATCH).  Negative nice, SCHED_FIFO/RR and deadline are **not mapped** (host real-time priorities would let a guest process starve the console: out of scope, ignored).  Host class stays timeshare; never the host idle class; the mapped value is capped at the host's nice 19 equivalent.
2. **Event source**: one choke point in the guest kernel, `set_user_nice()` / `__setscheduler()` (called from setpriority, nice, sched_setscheduler, sched_setattr, and at fork for inheritance), under the lease.  The hook only appends `(task handle, nice)` to a small lock-free ring and wakes the prio thread; it never calls a host scheduler function (those take host locks and can sleep: not allowed with the lease held).
3. **The prio thread** (a core kthread of the kproc, normal priority, outside the lease): pops events and applies them to the FreeBSD *process* of the task with the host's per-process nice (`sched_nice(p, n)` / `kern_setpriority`: one call, takes proc + sched locks).  A FreeBSD process has one nice for all its threads; Linux nice is per thread.  Rule: the process nice is the nice of the thread-group leader unless a non-leader thread is lowered and *all* live threads are lowered (then the smallest); threads of one process with different nice are therefore only approximated (the common cases: `nice`, systemd `Nice=`, `renice`, a burner process, are whole-process).  At endpoint creation (fork/clone) the child gets the parent's mapped nice (a host fork from the kproc starts at 0 otherwise).
4. **When does it change relative to task switches**: never at a task switch.  Nice changes only through the events above; host scheduling between the changes is the host's own.  No work is added to the syscall/entry hot path (52k entries/s): the cost is one ring append per guest nice change.
5. **Opt-in and kill switch**: BOOT flag `LKL_BOOT_F_PRIO_MAP` (default off).  A ctl op can switch it off at runtime (sets every mapped process back to nice 0).

## Starvation argument

* A lowered thread stays runnable at ULE timeshare priority; ULE's calendar queue bounds the wait of a runnable timeshare thread by its nice (a bounded number of ticks), it is never indefinitely starved by timeshare peers.  The host idle class and real-time classes are never used.
* **Priority inversion on the CPU lease** is the real hazard: a lowered thread that holds the lease and is preempted by nice-0 burners delays every guest thread (including nice-0 interactive ones) until ULE runs it again.  Today the same thing happens at equal priority (class Q, ~8%), but a lowered holder would be preempted *longer*.  Required mitigation before any implementation: **lease-hold boost**: a thread whose host priority was lowered runs at default (nice 0) priority while it holds the lease and is restored on release (cost: two host scheduler calls per lease hold of a *lowered* thread only; burners rarely enter the kernel; a thread whose priority was never lowered pays one flag load).  The boost is a host `sched_prio`-class change of the holder's own thread done by itself at lease acquire/release (outside `cpu.lock`, in the same places the lease code already runs host calls); if the host primitive needed (the PS5 kernel image has to be surveyed: `sched_nice`, `sched_prio`, `sched_lend_user_prio`, `rtprio_thread`) is not callable from there, the design degrades to "do not lower threads that ever took the lease more than N times per second" or is dropped.
* Waiter side: unaffected (a waiting thread sleeps on a host semaphore; its priority is irrelevant until it is woken).

## Killability argument (console must stay killable)

* **Kill of the app / loader kill**: before HALT/DEAD the exit hook (`ps5_exit.c`, the same place that runs `process_exit: DEAD + bounded HALT`) resets every mapped process to nice 0 (one pass over the process list, bounded), so teardown threads do not wait behind burners.  SIGKILL of a lowered runnable thread is delivered when it next runs (bounded by ULE as above); a sleeping lowered thread is woken at user priority by the host's own SIGKILL path.
* The prio thread's calls are best effort: an error is counted (`ps5: stats` line) and ignored, never fatal, never retried in a loop, never under the lease.
* The kernel never sees a priority above default from this feature; nothing here can raise a thread above what an ordinary process has, so it cannot make the console less responsive than today's equal-priority behaviour, and it cannot be used to wedge the system with real-time priority.
* Default off, runtime off switch, resets to nice 0 on off and on exit.

## What must be known before implementing (no console contact needed)

1. Which of `sched_nice`/`sched_prio`/`sched_lend_user_prio`/`rtprio_thread` exist in the 10.60 kernel image and their addresses/ABI (read-only survey of `~/ps5_kernel/kernel_1060.bin`, like the other adapters).
2. Whether a per-thread host priority change is legal for kproc threads of the core's process (same process, td_lock) and what ULE does with `sched_prio` on a timeshare thread (recomputed at the next tick: then the lease-hold boost must use the lend/rtprio route).
3. A measurement on the PS5 of the Q class (preempted holder) and of the futex/wake latency with the burners at the host level, using the existing `ps5: lease`/`ps5: fx` lines, before/after: only after this design is approved and the survey done.
