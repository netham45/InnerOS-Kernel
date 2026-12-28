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
| the core's kthreads: the timer / IRQ pump, the workers (they carry the lease token while they run Linux), the rescued / lent token holder, the halt boost | **680** (`LKL_PRI_REALTIME`, the real-time level; lent to a guest endpoint only while it holds the token) | beat every guest thread; better than Sony's default 700; never in the kernel range (Sony's own kernel threads sit at 68 and still preempt ours) |
| Sony system / SDK threads, compositor, gpud, payload manager, ps5ctl's kill path | 700 default | beat every guest thread |
| the guests' Linux real-time priorities (`ps5_guest_prio`, FIFO/RR 1..101) | 719..711 | worse than the 680 holders, better than nice |
| every guest endpoint thread, born | 740 | loses to all of the above |

### Linux nice and RT/PI priority mirroring

The SMP host priority hook maps effective Linux priority (including futex PI
boosts and deboosts) to the PS5's existing RR endpoint class.  **Only real
Linux real-time (SCHED_FIFO/RR priorities 1..99, deadline, and a PI boost to
RT) is a strict priority here: `719..711`.  Every SCHED_NORMAL / BATCH / IDLE
thread gets the same native priority `LKL_PRI_HOST_NICE_BASE` (740, RR),
whatever its nice.**  Linux nice is a CFS weight: a nice -5 thread gets a larger
share of a CPU but can never starve a nice 0 thread, while Sony's priorities
are strict.  Until 2026-12-19 nice -20..19 mapped to `720..759` and SCHED_IDLE
to 765, so a negative-nice thread (Wine maps ABOVE_NORMAL / HIGHEST /
TIME_CRITICAL to negative nice when allowed) that spin-waits for a nice 0 thread
kept it off every CPU for ever (a livelock Linux does not have), and any
SCHED_IDLE or positive-nice thread starved behind a spinner.  The 2026-12-19
BL4 census had 5 endpoints at 729 / 730 (nice -11 / -10) and 53 at 743 / 759.
The old strict band (nice 720..759, SCHED_IDLE 765) is back with `ps5_nice_prio=1`
in the guest command line (kill switch, default off).  By default nice affects
nothing natively, and threads of the same priority share a CPU by the 4 ms RR
slice (docs/PS5_SCHEDULER_RE.md section 8).
The one build-time knob `LKL_PRI_HOST_NICE_BASE` moves the base (default 740)
within the safe guest band; never cross the native 710 lease/halt ceiling or
Sony's 700 threads. The guest remains RR, not FIFO: a CPU-bound RT guest cannot
run forever ahead of another equal-priority guest. Native core workers at 68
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

### A woken thread goes ahead of computing ones (739)

Guest threads share 740, and equals never interrupt each other: a thread that was asleep waited until a computing one stopped or its 4 ms turn
ended, where Linux runs it at once. In the v0.1.365 trace of Borderlands 4 it took Xwayland (740) 221 us on average from its wake to running, one
time in ten more than 617 us, and kwin (711) 10 us. The game's file reader asks wineserver one question per 256 KiB piece, which is two such
wakes, and each disk read ends in one: in the load bursts of v0.1.367 the questions took 0.5 to 0.9 ms each, 2 to 4.6 ms while shaders were built,
and 25 to 40 % of the reader's time.

Threads that load files get past that line, whatever program they belong to (`lkl_wakes_first()`, `kernel/arch/lkl/kernel/threads.c`): those that wait
for the disk (Linux's `in_iowait`), those that wait for the answer to a question they asked over a pipe right after a file read, as every program
under Wine asks wineserver, and those that gave such an answer in the last 20 ms. `kernel/fs/pipe.c` sees the last two by what they do: who has read
a file, written to one pipe and then sleeps in a read from another waits for an answer; who writes to that other pipe after reading from the first
gives it. Any other thread wakes as an equal, as before.

Such a thread, when it releases its token to sleep (`lkl_cpu_put_blocked`, `sleep_pri` site 8), lowers its 680 lend to 739 instead of ending it. It wakes
at 739, is lent 680 again when it asks for a token, and runs user code at 740: the level lasts from the wake to the token, a few microseconds of
running. It is worse than Sony's 700 and the guests' real-time 711..719. Only threads whose own priority is 740 get it.

That happens only while a computing thread waits in the line of the CPU it goes to sleep on: with CPUs to spare a woken thread runs soon anyway, and
interrupting another one only costs. Threads that sleep often could so keep a computing one waiting for ever. `lkl_wake_first()` (`core/include/lkl_wake_first.h`) therefore counts, for
each CPU, how long such threads ran between waking first and sleeping again. While a computing thread waits in that CPU's line they may take half of
every 8 ms; then they wake as equals at the end of the line. `tests/wake_first_sim.py` runs that rule on a simulation of Sony's scheduler: in a game's
mix the threads that may wake first run at once, and with far more of them than the CPUs can serve a computing thread waits 10 ms at most and gets at
least 0.44 CPU; with the rule taken out (always first) it gets nothing. `scripts/core-first-use.py` measures it in the core VM with the
console's rules. Kill switch: `ps5_wake_first=0` in the guest command line.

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

## HALT-time boost (`LKL_PRI_HALT_BOOST=680`; read the 710 below as 680, see the last section)

Problem (R20i teardown): the compositor, killed after the Geekbench abort, stayed in `process_exit` (the controller-exit handler loops HALT until it succeeds: `ps5_exit.c`, by design, the donor's memory must not go back to Sony under a live guest).  HALT kills the guest with `proc_dead_sweep` (SIGKILL of every live endpoint process, `tdsignal` on the process's first thread, `exit1` then single-threads the siblings): every thread of the process has to RUN to die.  A guest thread that is runnable but not on a CPU behind CPU-bound threads of its own priority (class FIFO, no rotation; Mesa's `stuck in fence wait` loops at 740) never does, so the drain fails for ever.  14k's RR class removes the cause for new threads; the boost is the independent belt for the teardown path.

Mechanism: `proc_dead_sweep` calls `lkl_host_pri_hook(first_thread, LKL_PRI_ROLE_DYING)` under the process lock right before `tdsignal`.  The PS5 policy walks the process's thread chain (`td_plist.tqe_next` = td+0x10, the helper binding of `docs/PS5_RESEARCH_ANSWERS.md`; at most 4096 threads, a corrupt chain cannot loop) and lends every thread whose priority is worse than 710 the priority 710 (`thread_lock`, `sched_lend_prio`, the entries the console already ran; the lock order process lock -> thread lock is the kernel's own).  Threads that are better (host threads at 700 or better, kthreads), capped (0x5a8 < 0: sched_lend_prio would cap them at 255) or already lent by the kernel are left alone and counted.  The lend is never ended: the thread is being killed (if the kill fails the thread stays at 710, worse than every host thread, better than every guest thread: it can never starve a host thread).  The sweep repeats every pass: a second pass finds nothing to do (`better`).  Ring: `ps5: pri halt boost to=710 procs= threads= lent= better= refused= borrowed= bounded=`, cfg `haltboost=710`.  Default off; needs the import bind like the other policies (no text read).  Tests: `tests/ps5_pri_guest_host.py` `halt_boost` (+7 mutants: better/capped/lent threads, first thread only, unbounded walk, no thread lock, role ignored) and `core/proc/test/proc_host.c` (the sweep calls the hook with the first thread of every killed process, before the signal; mutant killed).  Not claimed: that it frees a thread stuck inside Sony's kernel, or one whose process lock is never available.

## Core kthreads out of the kernel priority range (default; `LKL_PRI_REALTIME` = 680)

Starvation / killability argument AGENTS.md requires.  **Never run on the console.**  Facts: [STATIC] kernel_1060.bin, [OBSERVED] collector logs, [INFERENCE].  User ruling (18 Dec): real-time is 680; token holders are lent real-time, not 710; none of our threads is ever at 68.

**Why ours were at 68.**  [STATIC] Every LKL kthread is created by `kproc_kthread_add` into the one kproc "lkl" (`host_thread.c`: `lkl-irq`, `lkl-task`, `lkl-umh`, `lkl-hlock`, `lkl-wait`, `lkl-launcher`, `lkl-prof`, `lkl-pdump`, `lkl-modules`, `lkl-halt`, `lkl-gpu`, the pf and hostwait threads: one code path).  The kproc's first thread comes from Sony's `kproc_create` (`0x92ae20`), which does `sched_prio(td, 0x44)` = 68 (PVM, the kernel range 64..103 of this scale; user 256..767) and user priority 0x2bc, and `kthread_add` (`0x92b300`) copies the creator's priority and class: [OBSERVED] `ps5: pri thr lkl-task pri=68 base=68 cls=10` (class 10 = realtime + FIFO bit).  Sony's own 47 `kproc_create` kernel threads (SceGcWatchdog `0x52e1c0`, SceIccThermal `0x686b70`, acpi_thermal, SceAudit, ...) are therefore at 68 too.  [STATIC] `sched_rt.c` preempts only for a STRICTLY better priority and never rotates a FIFO thread (`docs/PS5_SCHEDULER_RE.md` sections 3 and 4), and a kernel thread never returns through `userret`: a CPU-bound guest-carrying kthread (kcompactd0, kswapd, rcu on `lkl-task`) kept its CPU against Sony's equal-priority kernel threads.  [OBSERVED] such runs exist: `lease-long ... comm=kcompactd0 held_ms=257 st=4` with `on_ms=251 desched_ms=0` on a `lkl-task` at 68 (collect-pf95b); 2031 of its 4551 `lease-long` records are 68 holders (cumulative holds, not continuous runs).  [INFERENCE] a Sony keep-alive that waits behind them is what a watchdog resets on; no log line shows a Sony thread that did not run.

**The mapping applied (`ps5_pri.c`, all in the user range 256..767; lower = better).**

| level | who |
|---|---|
| 68 | Sony's kernel threads (kproc_create default).  None of ours. |
| **680** | the core's real-time level (`LKL_PRI_REALTIME`): every LKL kthread at its start (`LKL_PRI_ROLE_KTHREAD`, `sched_prio` under the thread lock), the timer / IRQ pump (`lkl-irq`) included; the lease ceiling a guest endpoint is lent while it holds the token (`-DLKL_PRI_CEILING=680`: `lkl_cpu_enter` site 6, `ceiling_sleep`); the halt boost (`-DLKL_PRI_HALT_BOOST=680`); the rescue (`-DLKL_PRI_RESCUE`, off).  A kthread is never lent the ceiling (only endpoints are), so its own priority is the real-time one while it holds the token. |
| 700 | Sony's default user priority (SceShellUI, SceSysCore, the compositor, gpud, Payload Manager). |
| 711..719 | the guests' Linux real-time priorities (FIFO/RR 1..101, `ps5_guest_prio`). |
| 720..759 | the guests' nice band (740 + nice), born 740 (`LKL_PRI_GUEST`, RR class). |
| 765 | SCHED_IDLE guests. |
| 767 | the pf threads (`ps5_pf_priority`). |

There is no `680..719` table in the tree: the code defined 710 (lease / halt / rescue) and 711..719 (guest real-time); the 680 level replaces the 710, and the guest real-time band is unchanged (it stays inside 680..719).  Compile rules: `LKL_PRI_KTHREAD` (default `LKL_PRI_REALTIME`) in 256..710, `LKL_PRI_HALT_BOOST` in 256..710, exclusive with ELEVATE / CLAMP (which set kthread priorities themselves and switch the default off).  A thread the kernel caps (td+0x5a8 < 0) or is lending to is left alone, so it keeps its priority.  Counters: `ps5: pri kthread to=680 n= set= irq= already= refused=` in the 15 s dump and the exit dump.  Tests: `tests/ps5_pri_kthread_host.py` (placement of every thread name, build rules, the release flags), the existing pri host tests (their mechanism tests choose their own flags and pin the kthread policy off) and `tests/lease_pi_model.py` (CEIL = 680).

**What this does for Sony.**  Sony's kernel keep-alives (68) now strictly preempt every thread of ours.  It does NOT protect Sony's user threads at 700 (SceShellUI, SceSysCore): 680 is better than 700 by the ruling, so a CPU-bound token holder or kthread keeps its CPU against them as it did at 68.  Said plainly because that was the other half of the starvation hypothesis (`PS5_CPU_RESEARCH.md` section 3: loading every payload CPU made system services stop responding).

**Halt boost and killability.**  Dying guest threads are lent 680 (was 710): they now outrank Sony's default-700 threads and the compositor until they die; the lend is never ended, as before.  The controller's kill path (700) is no longer ahead of them, which matters only if a dying guest thread spins on a CPU the kill path needs.  A core thread never spins on another's progress: no new deadlock, the exposure is latency.

**Verification (not done).**  A console run through a game load (SotTR, BL4): `pri thr` lines (nothing at 68), `pri kthread`, `pri ceiling` and `pri halt boost` lines, `lease-long` / `irq-stuck`, hung-task lines, SceShellUI restarts and silent resets.

## A guest thread that stays on a run queue for hours (`ps5: eptwatch` td / census lines)

Seen in about 10 boots (25 reports, always the `wine64-preloader` family, once an `apt.systemd.daily` shell): a guest endpoint whose native thread is `st=3` (TDS_RUNQ), `cpu=255`, outside the entry, with no progress for 10 s, 60 s, 300 s, then every 600 s.  In the 2026-12-19 BL4 boot it was ntid 103239 (the GameThread, queued since ~1181 s, 5.1 M ms at the last report) and, later, `apt.systemd.daily` ntid 102751.

**What the existing logs already rule out.**  (1) Only that one endpoint was reported stranded; the other 14 BL4 tasks that `/proc` shows `R` (hangsnap 065925Z) are not on a run queue by the watch's test, so they are host-RUNNING user code (the guest charges a task's user time only at its next entry: 0 ticks in `thread-activity-3s`).  (2) Not the cpusets: `cpu-game fork1 seen=213392 inside=213392 outside=0 cur=fff8`, `thread seen=2162 inside=2162`, the guest's `sched_setaffinity` is not bridged on the PS5 (`cpuset_setthread` import NULL).  (3) Not a missing slice: guest endpoints are class 2 (RR), `pri ept 740/740/2/740 n=650`, 743 (35), 759 (18); only 38 long-lived early endpoints are FIFO 700.  What the logs cannot say: which CPUs run what; nothing logged reads Sony's run queue.

**The probe** (`core/target/ps5/ps5_rqprobe.inc`, hooks `lkl_host_td_sched_read` / `lkl_host_rq_cpu_read`, read-only; the only call is Sony's lock-free admission predicate) adds to the report of a `why=user` endpoint (docs/PS5_SCHEDULER_RE.md: ONE shared queue of 1024 priority lists, a per-CPU eligibility index, the chooser takes the first entry that is pinned to its CPU or has it in its cpuset AND that admission 0x712ee0 accepts):

* the `ps5: eptwatch l=.. why=user ...` line: `pri= cls= lcpu= cpuset=` (priority, class, last / pinned CPU, kernel cpuset mask); when the thread sleeps on something the wait fields stay and the new ones may be cut by the 200-byte log record (the td line has them all).
* `ps5: eptwatch td ntid= pri= base= user= cls= qpri= lcpu= pin= slice= sb= nr= cm= cpuset= gate= admit= elig=`: `qpri` the priority it was queued with, `pin` the pin count (nonzero: only CPU `lcpu` may take it), `slice` the RR counter (a fresh slice is 4), `sb` td+0x108 (bit 1 slice ended, bit 2 sibling busy), `nr` td+0xe6 (bit 0: told to reschedule), `cm` CPU-mode class / flags / override sum, `cpuset` / `gate` (the core's model) / `admit` (Sony's predicate, per CPU, evaluated now), `elig` = what the chooser would accept.
* `ps5: eptwatch census pri= elig= seen= better= equal= worse= cpus=` and one `ps5: eptwatch cpu=<n> cur_pri= pend= sum= bit= sel= occ=<pid>/<ntid>:<comm> [o_pri= o_cls= o_slice= o_sb= o_nr=]` per CPU, at most once per 10 s: the running priority of each CPU, the coalesced-IPI byte, the eligibility summary, whether the thread's priority bit is set, the thread chosen for that CPU (`sel`), and, when the running thread is one of our endpoints (matched by pointer VALUE against the registry, never dereferenced), its slice counter and reschedule bits.

**How to read it.**

| observation | meaning |
|---|---|
| `elig=0` | no CPU may take the thread: `cpuset`, `admit` (CPU-mode gate / overrides `cm`) or `pin` + `lcpu` leave nothing; the empty factor is the defect (a class / override / pin that is not ours to set, or a gate model that is wrong) |
| `elig!=0`, `seen=0` | the scheduler's eligibility index does not know the thread: it was queued with an empty mask (`qpri != pri` says the priority changed without a requeue) |
| `elig!=0`, `seen!=0`, every elig CPU `better`/`equal` and the occupants' `o_slice` stuck / `o_sb` bit 1 + `o_nr` bit 0 set for a long time | the slice expires but the occupant is never switched out: equal-priority RR rotation does not happen for threads that stay in user mode (the hypothesis of the 2026-12-19 discussion) |
| the same with `o_slice` cycling 4 -> 1 and the occupant changing between reports | rotation works; the thread is starved by priority (`better` on every elig CPU, e.g. 680 lease holders or 700 Sony / compositor / gpud threads) |
| some CPU `sel=ep<pid>` = this thread, `pend=1` | the thread is reserved for a CPU that never takes it (lost or coalesced IPI) |
| elig CPUs `worse` or idle (`cur_pri` 1023 / idle) yet `seen!=0` | the chooser skips it: admission differs from the probe's call (flag), look at `sb` bit 2 |

Not claimed: that any of these is the cause; this is the instrument that names it on the next occurrence.  Nothing here writes kernel state, boosts a priority or requeues a thread (no `LKL_PRI_RESCUE`).

### Static audit, 2026-12-19: can our code make a 740 guest thread ineligible, or keep it behind our own threads?

**Admission predicate `0x712ee0(td, cpu, td+0x602, &flag)` decoded** (10.60; the chooser calls it per candidate; 13.60 has the same code at 0x6f7dd0).  By the thread's CPU-mode class word `td+0x384`:

| class bits | result |
|---|---|
| `& 0x30` | every CPU admitted |
| `& 0x40` | only CPU 0, and only in the mode its global allows; every other CPU refused |
| 2 (a title's threads, and our guest threads) | CPUs 5, 7..15 always; 4 and 6 while a title has them, or in its time slice (docs/PS5_SCHEDULER_RE.md section 2) |
| none (class 0: system processes) | CPUs 5, 7..15 (every CPU but 0, 3, 4, 6): **always admitted**.  CPU 0, 3, 4, 6: mode-dependent (globals at 0x19c1de4 / 0x19c1d5a / 0x308cda2, `td+0xee & 0x20` admits, the three signed overrides at `td+0x10a/0x10c/0x10e` summing > 0 admit) |

So no mode bit, `td+0xee` flag or override can make a class 0 or class 2 thread ineligible on all of the game cpuset's CPUs (internal 3..15 minus the gated pair): CPUs 5 and 7..15 admit both unconditionally.  A class word with `0x40` (and no `0x30`) would strand it (CPU 0 is outside the game set), and so would a nonzero pin count (`td+0x13c`: then only CPU `td+0x602` may take it).  The core writes `td+0x384` once, class 2 on a new guest thread before it is queued (`ps5_cpu.inc`), and none of `td+0xee`, `td+0x10a..0x10e`, `td+0x13c`, `td+0x602`, `td+0x60`, `td+0x600`, `td+0x608` of an endpoint (grep of core/: they are only read, by `ps5_cpu.inc` and `ps5_rqprobe.inc`); the endpoint hooks `LKL_CPU_ROLE_FORK1/THREAD` only read the inherited cpuset, `cpuset_setthread` is called only by a kthread on its own tid, the core imports no `sched_pin` / `sched_bind`, `cpu-game` counts `eligible_unknown=0` (no class 0x40 among the hooked threads), and `unlend_cheap` / the lend path write only `td_flags` bit 0 (the lend bit, as the stock tail), `td+0xe6` bit 0, `td+0x108` bit 2 (the admission flag, as the stock tail), the per-CPU cached priority and the pending byte.  Eligibility is therefore not something our code can leave wrong.

**Our threads above 740.**  Every thread of the compositor / gpud processes starts at Sony's default (700, class 10 = FIFO: never rotates) unless it lowers itself (`ps5_ui_thread_priority`: RR 705; `pf-hcpu`: timeshare lowest); the core's kthreads are FIFO 680.  Audited for a loop that can run without ever blocking: the gpud ring thread (`vkr_ring_thread` + patches 0143 / 0167: a 20 us `pause` spin on the tail, a bounded `VKR_RING_HEAD_IDLE_NS` spin before publishing a lazy head, then `clock_nanosleep` 25 / 50 us, then the guest-armed idle condvar), the venus lane and stream workers (condvar waits), the fence thread (`poll(-1)`), the render-wait, audio, input (4 ms nap), flip (kevent wait, 100 ms), safety, sysevent (20 ms naps), pf, native_cpu sampler, venus_place probe (bounded, 100 ms) and the PC-profile calibration spinner (bounded rounds, then `stop`), the RADV PS5 winsys (`radv_ps5_queue_wait_seq`: `pause` spin for 1.5 ms, then 1 ms sleeps, 10 s stall bound; the stall monitor 100 ms sleeps; the kick thread blocks on a condvar), and in the core the mutex spin (128 polls), the lease `thread_yield` (a timed sleep), `gft_detach` (a few hundred instructions) and the native lease spin (5 us sleeps, 27 s in total over the whole 2 h 20 min boot).  **No loop that spins when there is nothing to do was found**; every idle path blocks or sleeps within microseconds to milliseconds.  Not covered: Mesa / virglrenderer / PulseAudio code that is not patched by us, and the shader-side GPU hang (a different subject).  A FIFO 700 thread that wakes every 50 us (the idle ring thread) preempts a 740 thread for microseconds, not for hours.

What this leaves for the next occurrence's census: better-priority GUEST threads (Linux RT / negative nice map to 711..739; the 2026-12-19 census printed `ept other=11` tuples it had no room for: `TUP` was 6, now 16), or a user-mode spin of the guest itself on every eligible CPU.  The per-CPU `cur_pri` / occupant lines name them.
