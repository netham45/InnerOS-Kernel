# Lease priority ceiling (LKL_PRI_CEILING, blob 14i): a guest thread lends ITSELF a priority before it sleeps on a lease hand-off

Owner: Ps5Core.  Review: FableReview-2 (`fable-14i-review.md`: GO-WITH-CHANGES; this document is the revised design it asked for).  Companion of `docs/PS5_GUEST_PRIORITY.md` (born priority 740, in blob hwgl14h-safe).  Default OFF (`-DLKL_PRI_CEILING=<prio>`, 710 for the console).  Not run on a console yet.

## 1. The inversion

The guest has ONE Linux CPU = one lease (`kernel/arch/lkl/kernel/cpu_lease.inc`).  Guest user code runs natively on host threads at 740 (FIFO class: equal priorities never preempt each other, no time slice).  CPU-bound guest threads can therefore keep every payload CPU.  Every inversion has one shape: **a guest thread goes to sleep inside the core and is made the lease owner while it sleeps, then wakes at 740 behind the spinners.**  Three transfers do this (Fable A1):

1. `lkl_cpu_get` slow path: registered sleeper on `cpu.sem`, granted by `lkl_cpu_put` (`cpu.handoffs` reservation, the lease is free-but-reserved until the sleeper runs);
2. `__switch_to` (non-jump path): the previous task sleeps on its `sched_sem`; the next task owns the lease from `lkl_cpu_change_owner` on, with no `put`/`get` (the normal wake of every guest thread that blocked in a syscall: R19 bind path 1 is 4.09 M of 6.17 M binds);
3. the bind wait in `thread_bind` (path 1: `thread_sched_jb()` then `sem_down(task->sched_sem)`): the same wait from the binder's side.

## 2. Mechanism

* **Before** each of those three `sem_down` calls the thread, which is RUNNING, calls the new optional host op `lkl_ops->sleep_pri()` (NULL on every tier but the PS5 with the knob; one pointer test).  `cpu.lock` is not held at any of the three sites.  The PS5 handler `ceiling_sleep` (`core/target/ps5/ps5_pri.c`) lends THE CALLING THREAD'S OWN td `710` (`thread_lock_flags_`, `sched_lend_prio`, `mtx_unlock_spin_flags_`: the three entries the console executed 10.9 M times each in the ELEVATE session, always on the calling thread) and sets `kt->pri_slept = 1` in its own endpoint record.  Refused (counted, nothing flagged): the 0x5a8 cap (`refused`), already at or better than 710 (kthreads at 68, `better`), the kernel is lending to it (`borrowed`), not a registered endpoint (`foreign`).
* **After** the entry, `vec_dispatch` (every path that returns from the frame, DEAD and EXIT unwinds included) calls `LKL_PRI_ROLE_LEAVE` when `kt->pri_slept` is set; the thread ends its own lend (`sched_unlend_prio(td, 0x3ff)`) and clears the flag.  Nothing else ever unlends it.  Outside the hold: after the last `put` of the entry (the unlend cost is not inside the lease: the 2.2 k cycles of §8.1 of `PS5_SYSCALL_TIMING.md` are paid after the hand-off).
* **Leak check:** at the START of the next entry `vec_dispatch` calls `LKL_PRI_ROLE_LEAK` if the flag is still set (LEAVE was missed): the policy ends the lend and counts `leaked`.  `ps5: pri ceiling to= sleeps= lent= ended= leaked= better= refused= borrowed= foreign=`; `lent == ended + leaked` is the accounting; success on the console is `leaked=0`.
* No cross-thread scheduler call anywhere, no target-lifetime question (a thread only touches itself), no hook under `cpu.lock`, no change to the semaphore, no `host_sem_head`.  `sched_userret` is NOT relied on (a `sched_lend_prio` lend is not cleared by it: `PS5_LEASE_HOLDER_PREEMPTION.md:43`).

## 3. Why it is enough and safe

* **Coverage.** A reserved sleeper (state B), a switched-to owner (A1) and a bind waiter wake at 710, strictly better than every guest thread (740: `LKL_PRI_GUEST`).  A barger that took the lease first leaves the reserved sleeper asleep again still lent (no second lend: already 710).  The model proves it for all interleavings below.
* **Not covered (said plainly):** an owner that never slept in this entry, was running when it got the lease and lost its CPU to a BETTER thread (a Sony/compositor/gpud thread at 700 is the only possibility: guests cannot outrank a lent thread at 710, and 740 cannot preempt 710).  So the remaining case is a Sony-priority thread running; it is not a guest starvation.  The sampler rescue (`LKL_PRI_RESCUE`) stays as a backstop and covers a holder that is runnable-not-running for 5 ticks; it is now validated against a stale pointer (§5).
* **Priority argument.** Nothing is ever raised above 710; Sony (700), the compositor, gpud and the core kthreads (68) keep their standing, so a bug in this policy can starve only the guest, and the guest can still be killed (stops are carried by threads at 700 or better; a lent thread is killed at its next AST like any thread; the lend ends at LEAVE on the DEAD/EXIT unwinds).
* **A lend that survives:** impossible by construction at one place: no thread passes LEAVE with the flag set; a violation is a nonzero `leaked`.  The model's `leave_skipped` mutant shows what the invariant catches.
* **ctl waiter.** The control thread's budgeted wait (`lkl_cpu_get` ctl path, `cpu_lease.inc:176-216`) never registers as a sleeper and never calls `sem_down` on the lease semaphore, so it never lends: intended, it is bounded and interruptible and must not change priority.
* **Cost.** One lend (178 cycles) plus one unlend (2.2 k cycles) per entry that slept in the core, both outside the hold except the lend itself (before the sleep); at the R19 rates (7.8 k waited gets/s plus blocking syscalls) about 1.5-2 % of one CPU `[INFERENCE: rates x §8.1 costs]`.  Gate (console): the mean hold in `prof` must not rise by more than the lend (178 cycles); `leaked=0`; `Q` near zero under spin16.

## 4. Tests (host, each fails without its guard)

* `tests/ps5_pri_guest_host.py`: `ceiling` and `ceiling_with_rescue` builds (one lend, thread locked, own td, base/user priority untouched, second sleep no-op, LEAVE ends once, LEAK counts, refusals, accounting, rescue never lends an already-lent thread, one unlend in total) and nine ceiling mutants.
* `core/vec/test/vec_host.c` `t_pri_hook`: LEAK before ENTRY, LEAVE after a frame that flagged the thread although ENTRY declined, EXIT unwind; two mutants (no LEAK call, LEAVE not taken for the flag).
* `tests/lease_pi_model.py` (run as `tests/lease_model.py --pi`): exhaustive interleavings of cpu.sem sleepers/handoffs/barge, the sched_sem switch (owner change without a put, switch back) against CPU-bound spinners on 2-3 CPUs with the FIFO class (equal never preempts): clean; mutants `no_lend` and `switch_no_lend` STARVE, `leave_skipped` LENT_IN_USER.  Honest limits: a thread's first user-mode wait for a CPU behind a spinner is outside the model; the scheduler is the abstract FIFO-by-priority one, Sony's real preemption of a running 740 thread by a runnable 710 thread on another CPU is UNCONFIRMED (spin16 on the console is the test).

## 5. The rescue's thread-pointer lifetime (FableReview-2 B6, fixed before any run)

The sampler locks a thread pointer sampled up to 100 ms earlier.  Before `thread_lock` it now checks, in this order: the td is still a registered endpoint (`vec_ktask_of`), it is still the lease owner (a fresh `lkl_cpu_lease_peek`, `ps5_prof_owner_now`), its `td_state` is still runnable (lock-free); then it locks and checks the state again.  Counters `stale`, `running`.  Tests: `rescue: no owner re-check`, `rescue: no lock-free state check` mutants.

## 6. Console ladder (FableReview-2 D8, one knob per run, each with spin16 and a compositor kill while the spinners run)

1. hwgl14h-safe: born 740 alone (no imports); gate: `pri guest refused=0` and no endpoint thread left at 255 (`pri ept`).
2. rescue alone (`-DLKL_PRI_RESCUE=710`).
3. ceiling (`-DLKL_PRI_CEILING=710`), with or without the rescue; bisect by the knob.
The R2 stage-2 hang does not apply: the bind has no text read (docs/PS5_FIRST_CORE_RUN.md, tests/ps5_text_noread_guard.py).

## 7. R20g / R20h results and the two follow-ups (blob 14k)

Evidence: `artifacts/ps5-loader-review/r4s4r20{f,g,h}-evidence` (g and h are thin: one to three sampler windows each).

* R20h (ceiling alone): `sleeps=4301886 lent=2064064 ended=2056910 leaked=4434 better=2237805 refused=0 borrowed=17 foreign=0`; the window at 7348 s has the holder running (`pri own 710/740/10 r=3104 q=334`, prof Q=904 of 11242 held = 8 %) where R20f's spin window had Q=9907 R=850 (92 %).  R20g (rescue alone): `lent=5 ended=4 busy=446`, window `740/740 r=418 q=2283` (Q 85 %): the rescue did not help.
* **Leaks (4434, 0.21 % of lends).** The sleep happens in frames that are not the dispatcher's main entry (the lifecycle frame after the main entry's LEAVE, `lkl_vec_run_frame`, the proc start and thread bodies); the LEAK role ended the lend at the next entry, but the thread returned to user mode lent in between.  Fix: `lkl_vec_pri_end(kt)` (one relaxed load) after every such frame returns: `lkl_vec_run_frame`, the lifecycle frame, `proc_start`, `proc_thread`.  Tests: vec_host (lifecycle frame for hook results 0 / NORETURN / DONE, run_frame), proc_host `t_start_frames_end_lend` (thread-start frame), mutants killed.
* **spin16 probes=0 is not a lease measurement.** Sony's scheduler does not rotate FIFO threads (docs/PS5_SCHEDULER_RE.md section 3: `sched_clock` `test al,8; jne return`, class 0xa), and every guest thread is class 10; the probe is a 740 FIFO thread behind 16 spinners.  Fix `LKL_PRI_GUEST_RR=1`: born in class 2 (round robin, a four-tick slice, tail insertion), priority untouched; plain u16 store in the unborn child (`ps5: pri guest ... rr= rr_other=`, `pri cfg ... rr=1`).  Test `tests/ps5_pri_guest_host.py` `guest_rr` (FIFO 255/700/740/760/capped -> RR, timeshare/idle/RR untouched, no scheduler call) with four mutants.  `pri own`/`pri ept` show the class column (2 instead of 10).
* Gate for the console run (blob 14k = ceiling + RR + leak fix + the fence-latency histogram): spin16 probes > 0, `leaked` ~ 0, no long `lease: longest`, console alive and killable.
