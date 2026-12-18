# Guest thread priority on the PS5: born priority (`LKL_PRI_GUEST`) and holder rescue (`LKL_PRI_RESCUE`)

Owner: Ps5Core.  Status: implemented and host-tested (`tests/ps5_pri_guest_host.py`, mutant-checked); **never run on the console**; both knobs default OFF.  This file is the starvation / killability argument AGENTS.md requires before a run that changes scheduling priority.

## 1. Why (evidence, R20b 2026-11-23, Geekbench 6 CPU "Ray Tracer")

At host t = 2050.8 s every core counter stops (bind calls, idle wakeups, fx wakes, irq counters, GPU request counter) and stays frozen for the remaining 300 s of the log.  The lease profiler (20 ms ticks) reports for every later window `free=0 R=0 Q=29487 B=0 O=0`, top entry `Q Compositor:203`: the lease is owned by the host thread of one guest task, and that thread is runnable but never on a CPU.  The same log has `ps5: pri own 700/700/10 q=7373` (the holder runs at td_priority 700) and `ps5: pri ept 255/255/10/255 n=88` (88 guest endpoint threads at 255, the best user priority; class 10 = realtime FIFO, [UNCONFIRMED] decode).  Sixteen CPU-bound Ray Tracer threads at 255 on the payload's 2-3 CPUs are never preempted by a priority-700 thread; the holder cannot run; the whole guest waits for the lease.  The console died 4-5 minutes later (link UNPROVEN, see §5).

Where the 255 comes from is open: no core code writes an endpoint's priority; a forked or cloned thread copies / inherits its creator's tuple and `sched_fork_thread` runs.  The creation observer (`-DLKL_PRI_BORN=1`) prints creator / child tuples before and after; it is on in the same run as the policy below.

## 2. The two policies

**Born priority** (`-DLKL_PRI_GUEST=740`): every NEW guest endpoint thread (fork1 child or clone thread) is stored at 740 at the creation observer's stage 1, i.e. after `sched_fork_thread`, before `sched_add`.  The child is on no run queue and visible to nobody, so the four u16 fields (`td_base_pri`, `td_priority`, `td_user_pri`, `td_base_user_pri`) are written directly: no scheduler call, no lock.  `sched_userret` restores `td_user_pri` (740) at every return to user mode, so the value persists.  A thread already worse than 740 is untouched; a thread whose 0x5a8 word is negative (sched_prio would cap it at 255) is left alone and counted.  The class is not changed.

**Holder rescue** (`-DLKL_PRI_RESCUE=710`, mutually exclusive with ELEVATE / CLAMP): the lease profiler already samples the owner every 20 ms.  When the SAME owner is class Q (runnable, not on a CPU) for 5 consecutive ticks (100 ms), the sampler takes the owner's thread lock, re-reads `td_state` (2 or 3 = still waiting for a CPU) and calls the kernel's own `sched_lend_prio(td, 710)`; the holder ends the lend itself with `sched_unlend_prio` when it leaves the entry that holds the lease (the entry hook returns 1 so the LEAVE hook runs; the LEAVE hook costs one compare unless this thread was lent).  One lend at a time; a holder at 710 or better, with the 0x5a8 cap, or already lent by a turnstile is left alone and counted.  It is rare by construction: the common entry costs one hook call and one compare, unlike LKL_PRI_ELEVATE (a lend + unlend per entry, 2.4k cycles, rejected).

## 3. Priority table (lower number = better; PS5 user scale 256..767, default 700)

| threads | priority | who beats whom |
|---|---|---|
| core kthreads (workers, sampler, gpu, blk) | 68 | beat everything below |
| Sony system / SDK threads, compositor, gpud, payload manager, ps5ctl's kill path | 700 default | beat every guest thread |
| the rescued lease holder (while lent) | 710 | beats all guest threads (740), loses to Sony / compositor / gpud (700) |
| every guest endpoint thread, born | 740 | loses to all of the above |

### Linux nice and RT/PI priority mirroring

The SMP host priority hook maps effective Linux priority (including futex PI
boosts and deboosts) to the PS5's existing RR endpoint class. `nice -20..19`
maps to native `720..759` (`740 + nice`); FIFO/RR priorities 1..99 and
deadline/PI map into `719..711`; SCHED_IDLE maps to 765. The one build-time knob
`LKL_PRI_HOST_NICE_BASE` moves the nice range (default 740) within the safe
guest band; never cross the native 710 lease/halt ceiling or Sony's 700
threads. The guest remains RR, not FIFO: a CPU-bound RT guest cannot run
forever ahead of another equal-priority guest. Native core workers at 68
outrank all guests.

`set_user_nice`, `sched_setscheduler`/`sched_setattr`, and
`rt_mutex_setprio` publish only actual priority changes. Notification on
return to user applies them outside Linux scheduler locks; changed-priority
IRQ work also attempts remote delivery, on FreeBSD only. The worker holds a
Linux task reference but identifies the native endpoint only by handle plus
generation. The core resolves that pair under its endpoint-table lock.
Orderly EXIT unlinks under the same lock before native exit; DEAD blocks
priority delivery under that lock but leaves the endpoint linked so the
reaper releases it. A native SIGKILL can bypass both hooks.
FreeBSD therefore calls `tdfind(tid, pid)` to pin the native thread under
its process lock, compares the cached pointer, then takes its thread lock.
Before endpoint-table teardown the core closes priority admission and waits
for in-flight lookups, so a late IRQ work item cannot lock a freed mutex.
A direct rt_mutex/futex wake attempts delivery before posting the native
wait semaphore. A newly forked endpoint drops its parent's native identity
and resets inherited priority notification before its first user return.
The native thread lock serializes simultaneous boost/deboost delivery,
reading the latest value inside it; unchanged syscalls never call the
priority setter. An existing native turnstile lend is not overridden.

PS5 has no imported native TID lookup/pin; its setter checks that the
endpoint is the **calling** native thread and its TID matches before
dereferencing it. A remote PI boost, `renice`, or rtkit policy change stays
pending until the target's next kernel return. A user-mode spinner that
never makes a syscall has no remote boost guarantee. A waking thread cannot
reprioritize its target before posting its semaphore on PS5, but the target
applies the pending value before returning to user. A thread changing its
own priority applies it on that same return. The PS5 remains in its
time-sliced RR class, below the 710 lease-rescue ceiling.

The FreeBSD VM uses its ULE **timeshare**, never its realtime class (the
latter outranks kernel workers). Linux RT/PI and negative nice are persistent
per-thread ULE user-priority lends; positive nice and SCHED_IDLE temporarily
set the native base user priority and restore the saved base when that guest
policy ends. Positive nice is best effort because ULE can periodically
recompute a thread's base from its native process's shared `p_nice`.
The PS5 RR policy above is the product priority guarantee.

## 4. Arguments

**No starvation of Sony, the compositor, gpud or the core.**  A guest thread is born at 740 and `sched_userret` restores 740 on every return to user mode.  Sony's default threads (700), the compositor and gpud workers (700) and the core's kthreads (68) are strictly better, so a guest thread, however long it spins in user mode, can be on a CPU only when no thread of those classes is runnable.  The lend of the rescue policy is capped at 710: it is worse than 700, so even a lent holder never outranks Sony's or our own host threads.  The one way for a guest thread to get better than 740 is the kernel's own turnstile lend (priority inheritance for a lock it holds), which is bounded by the lock's hold and which the policy never touches.

**The holder always gets a CPU.**  Every guest thread is at 740; the rescued holder is at 710 for as long as it is lent.  A starved holder is detected within 5 ticks (100 ms) and from then on beats every spinning guest thread on any CPU the guest threads occupy (FIFO among equals does not apply: 710 < 740).  Worst case latency to lend: one sampler window (a 20 ms tick; the sampler is a core kthread at 68) plus the 100 ms observation.  A holder that is not Q (running, or blocked in the host) is never touched.  A lent holder that blocks (host sleep) keeps the lend while asleep, which only matters when it becomes runnable; its LEAVE ends it.

**The payload stays killable.**  A stop is carried out by threads of OTHER processes (ps5ctl's HTTP handler in the payload manager, the kernel's signal path) at Sony priority (700 or better), which beat every guest thread (740) and the rescued holder (710).  The exiting process's own threads must be able to run to reach `exit1`: guest threads at 740 are runnable whenever no better thread is, and Sony's own threads do not spin, so a SIGKILLed spinner is interrupted at the next clock interrupt (AST at return to user mode) and exits.  The core's own exit handler (`process_exit`, DEAD + bounded HALT) runs in the exiting controller's thread and calls kthreads at 68.  Nothing here raises a priority above 700 or touches any thread that is not a guest endpoint thread or the current lease holder.

**What is NOT claimed.**  (a) That the console death after the guest froze was caused by the starvation: the log shows a 60 Hz compositor to the last line, so Sony's watchdog-class thread that starved, if any, is unidentified [INFERENCE].  (b) That 740 is the right absolute number: it is "worse than the default 700 and better than the idle / background classes" on the 256..767 scale; the observer (`ps5: pri born ...`) and `ps5: pri ept` print the actual tuples.  (c) That the scheduler class decode (10 = realtime FIFO) is right.  (d) That a pure user-mode spinner never entering the kernel is rescued by anything other than its birth priority: it is covered because every thread is born at 740.

## 4a. Risks (reviewed before the run)

* The console crash history of `ps5_pri_bind` (R2 of m3bint11, unexplained: a hang in stage 2 after the bind print) applies to any build with the bind's import step (RESCUE needs `thread_lock_flags_` / `mtx_unlock_spin_flags_` and the three raw scheduler entries).  `LKL_PRI_GUEST` alone needs no import, no raw offset and no call; its stores are plain u16 writes into the not-yet-visible child.  The bundle run therefore has two separable switches; the guest priority alone can be run first.
* The rescue lends a priority through `sched_lend_prio` to a thread that is not the caller, under `thread_lock_flags_`: this is the entry the kernel's turnstiles use for exactly this case (a runnable owner), but the console has not exercised it for a thread other than the caller.

## 5. Observability (all in the ring, 15 s cadence)

`ps5: pri cfg elev= clamp= state= guest= rescue=`; `ps5: pri guest to= set= worse= refused=`; `ps5: pri rescue to= lent= ended= running= better= refused= borrowed= busy=`; with `-DLKL_PRI_BORN=1` `ps5: pri born path= creator= t0= t1= n=`; the existing `ps5: pri own`, `ps5: pri ept`, `ps5: prof w=` windows (`Q=` is the starvation signal; a healthy run has Q a few percent of held samples).

## 6. Verification after the fix (not before)

`artifacts/ps5-loader-review/spin16.c`: 16 CPU-bound threads without syscalls plus one probe thread that does `getpid()` every 10 ms and prints probes per second.  Before the fix on the console the probe counter freezes; after it, the counter stays at ~100/s and the ring shows `pri rescue lent=` only if a hold starved.  Host tests: `python3 tests/ps5_pri_guest_host.py` (policy, refusals, one lend at a time, LEAVE ends it exactly once, kthreads untouched, 7 mutants), the existing `ps5_pri_host.py`, `ps5_pri_born_host.py`, `ps5_pri_clamp_host.py`, `ps5_prof_host.py`.

## Round-robin class (`LKL_PRI_GUEST_RR=1`)

Sony's scheduler never accounts a time slice to a FIFO thread (class 0xa; `docs/PS5_SCHEDULER_RE.md` section 3), so equal-priority guest threads (all class 10, all 740) never rotate: N CPU-bound guest threads on fewer CPUs hold their CPUs for ever and any other guest thread at that priority (the lease holder; the thread that wants the lease) is runnable-never-running (R20f/g/h `spin16 probes=0`).  With the knob the born hook stores td_pri_class = 2 (realtime round robin) next to the priority stores: a four-statistical-tick slice (4 ms nominal), tail insertion at expiry; the priority stays 740, inside the accepted realtime range 256..767; timeshare (class 3) is not used (it recomputes the priority from the interactivity score).  Threads that are not FIFO-realtime (timeshare, idle, already RR) are left alone and counted `rr_other`.  Starvation/killability: unchanged (the priority is untouched; only guest threads of equal priority now share CPUs); cost: a 4 ms preemption only when more equal-priority guest threads are runnable than CPUs; risk: unobserved on the console (a class store on an unborn td; no scheduler call, no lock).

## HALT-time boost (`LKL_PRI_HALT_BOOST=710`)

Problem (R20i teardown): the compositor, killed after the Geekbench abort, stayed in `process_exit` (the controller-exit handler loops HALT until it succeeds: `ps5_exit.c`, by design, the donor's memory must not go back to Sony under a live guest).  HALT kills the guest with `proc_dead_sweep` (SIGKILL of every live endpoint process, `tdsignal` on the process's first thread, `exit1` then single-threads the siblings): every thread of the process has to RUN to die.  A guest thread that is runnable but not on a CPU behind CPU-bound threads of its own priority (class FIFO, no rotation; Mesa's `stuck in fence wait` loops at 740) never does, so the drain fails for ever.  14k's RR class removes the cause for new threads; the boost is the independent belt for the teardown path.

Mechanism: `proc_dead_sweep` calls `lkl_host_pri_hook(first_thread, LKL_PRI_ROLE_DYING)` under the process lock right before `tdsignal`.  The PS5 policy walks the process's thread chain (`td_plist.tqe_next` = td+0x10, the helper binding of `docs/PS5_RESEARCH_ANSWERS.md`; at most 4096 threads, a corrupt chain cannot loop) and lends every thread whose priority is worse than 710 the priority 710 (`thread_lock`, `sched_lend_prio`, the entries the console already ran; the lock order process lock -> thread lock is the kernel's own).  Threads that are better (host threads at 700 or better, kthreads), capped (0x5a8 < 0: sched_lend_prio would cap them at 255) or already lent by the kernel are left alone and counted.  The lend is never ended: the thread is being killed (if the kill fails the thread stays at 710, worse than every host thread, better than every guest thread: it can never starve a host thread).  The sweep repeats every pass: a second pass finds nothing to do (`better`).  Ring: `ps5: pri halt boost to=710 procs= threads= lent= better= refused= borrowed= bounded=`, cfg `haltboost=710`.  Default off; needs the import bind like the other policies (no text read).  Tests: `tests/ps5_pri_guest_host.py` `halt_boost` (+7 mutants: better/capped/lent threads, first thread only, unbounded walk, no thread lock, role ignored) and `core/proc/test/proc_host.c` (the sweep calls the hook with the first thread of every killed process, before the signal; mutant killed).  Not claimed: that it frees a thread stuck inside Sony's kernel, or one whose process lock is never available.

## Core kthreads below Sony's keep-alives (`LKL_PRI_KTHREAD=705`, default OFF)

Starvation / killability argument AGENTS.md requires.  **Never run on the console; not in `ps5/release/core.env`.**  Facts: [STATIC] kernel_1060.bin, [OBSERVED] collector logs, [INFERENCE].

**Problem (a hypothesis for the silent resets and the SceShellUI restarts).**  [STATIC] `kproc_create` (`0x92ae20`) gives every kernel process thread `sched_prio(td, 0x44)` = 68 and user priority 0x2bc; `kthread_add` (`0x92b300`) copies the creator's.  Sony's own keep-alive kthreads (SceGcWatchdog `0x52e1c0`, SceIccThermal `0x686b70`, acpi_thermal, SceAudit, SceSwapDev, ... 47 `kproc_create` sites) are therefore at 68, and ours are the same: [OBSERVED] `ps5: pri thr lkl-task pri=68 base=68 cls=10` (class 10 = realtime + FIFO bit).  [STATIC] Sony's `sched_rt.c` preempts only for a STRICTLY better priority (`docs/PS5_SCHEDULER_RE.md` section 4: "a wake of an equal-priority thread does not win the strict priority comparison, although idle CPUs can pick it") and never rotates a FIFO thread (section 3), and a kernel thread never returns through `userret`.  So a CPU-bound guest-carrying kthread keeps its CPU against Sony's 68 kernel threads, and against every Sony user thread (default 700: SceShellUI, SceSysCore).  [OBSERVED] such runs exist: `lease-long ... comm=kcompactd0 held_ms=257 st=4` with `on_ms=251 desched_ms=0` on a `lkl-task` at 68 (collect-pf95b, first lines), and 2031 of the 4551 `lease-long` records are 68 holders (rcu_exp_gp_kthr, kcompactd0; the long ones accumulate over minutes, so they are not continuous run lengths).  The external evidence is the public PS5LM measurement `docs/PS5_CPU_RESEARCH.md` section 3: loading every payload CPU made system services stop responding.  [INFERENCE] a Sony keep-alive queued on every CPU it may use behind such threads is what a watchdog resets on.  Not shown: any log line of a Sony thread that did not run.

**Policy.**  At its start (`LKL_PRI_ROLE_KTHREAD`) every LKL kthread except `lkl-irq` is set to 705 with `sched_prio` under its thread lock (the pattern of `ps5_pf_priority`); a thread already at or worse than 705 (the pf threads at 767), capped (td+0x5a8 < 0) or lent to by the kernel is left alone.  705 is worse than Sony's 700 and 68, better than the 710 of the lease ceiling, the halt boost and the rescue, and than the guests (740): the 710/740 ordering is unchanged.  Compile errors outside 701..709 and with ELEVATE/CLAMP.  Counters: `ps5: pri kthread to= n= set= irq= already= refused=` in the 15 s dump and the exit dump.  Host test `tests/ps5_pri_kthread_host.py`.

**Cost, said plainly.**  A runnable Sony or compositor/gpud thread at 700 now takes a CPU from a guest-carrying kthread (before: never).  `lkl-task` hosts every Linux kernel thread: workqueues, RCU, kswapd, virtio-gpu fence and flip work.  If a 700 thread is runnable on the CPUs the core may use, that work, and so guest time, hung-task timers and the vsync/flip path, are delayed for as long as it runs.  The timer tick and interrupts stay with `lkl-irq` at 68 (the pump, [OBSERVED] `pri thr lkl-irq pri=68`), but the re-steered IRQ threads and the net workers are `lkl-task`s.  A false hung-task report would look like this cost.  Equal-or-better Sony threads can now hold every core against `lkl-task`, which was true only the other way round before.

**Killability.**  The controller kill path (Payload Manager, ps5ctl: 700 or better) now also beats the core threads.  HALT: the kthreads are mostly asleep at HALT, and dying guest threads keep the 710 boost, which stays better than every guest and now sits behind the 705 kthreads only in the sense that those are better still.  A core thread never spins on another's progress, so there is no new deadlock; the exposure is latency, not a cycle.

**Verification (not done).**  A console A/B with the knob on and off through a game load (SotTR, BL4): `pri kthread` counters, `lease-long` and `irq-stuck` counts and hold times, hung-task lines, frame pacing, and whether SceShellUI restarts or silent resets change.  Turning it on in `ps5/release/core.env` is a decision for that run, not a default.
