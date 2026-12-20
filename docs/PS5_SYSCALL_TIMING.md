# Timing of one guest syscall, stage by stage (PS5), and the entry path that fits the budget

Owner: Ps5Core.  Status: instrumentation measured on the hwgl6 desktop session (section 8); the design below is gated on those numbers (section 5).
User target (via Main): a syscall holds the lease for **hundreds of nanoseconds**, not ~10 us.

## 1. The path of one syscall and where each stage is stamped

| # | stage | where | stamp |
|---|---|---|---|
| 0 | user `syscall` instruction -> Sony's kernel entry -> Sony's dispatch to our sysent hook (vec) | Sony kernel | NOT stampable from inside; = (benchmark's own `rdtsc` pair) - (vec span, row 11) |
| 1 | `pre`: vec entry (`lkl_dispatch`, c->t0) -> before the host call (user-time note, `in_entry` store, `lkl_host_entry_run` frame, stack switch to the task's LKL stack) | core `vec_dispatch.c` | `t0 .. t1` (PERF) |
| 2 | `gap`: `vec_stack_fn` -> the kernel's entry stamp | core -> kernel | `t1 .. ks.enter` |
| 3 | `lease`: `lkl_cpu_get` (uncontended: gate atomics + cpu.lock; contended: sleep on cpu.sem + wake) | kernel `cpu_lease.inc` | `ks.enter .. ks.acquired` |
| 4 | `bind`: `switch_to_host_task` (current != task: `wake_up_process` + `thread_sched_jb` + `schedule()` + baton sem + `schedule_tail`) | kernel `threads.c`, `sched/core.c` | `step[0] .. step[1]` |
| 5 | `import`: `lkl_ext_regs_to_pt`, fs/gs, LDT import, uaccess reset | kernel `ext_user/entry.c` | `step[1] .. step[2]` |
| 6 | `prebody`: ptrace/seccomp/audit enter, kobs | kernel | `step[2] .. step[3]` |
| 7 | `body`: the Linux syscall handler | kernel | `step[3] .. step[4]` |
| 8 | `export`: audit exit, `lkl_ext_finish_user` (signals, exit-to-user work, registers out, uaccess reset) | kernel | `step[4] .. step[5]` |
| 9 | `unbind`: sigstat, stage/step commit | kernel | `step[5] .. ks.released` |
| 10 | `release`: `lkl_ext_user_end_acct` -> `lkl_sched_park` (rq lock, update_curr, freeze exec_start) + `lkl_cpu_put` (hold_end accounting, sem_up of the next sleeper) + return | kernel -> core | `ks.released .. t2` |
| 11 | `post`: stack switch back, frame exit, registers -> trapframe, perf record | core | `t2 .. t3` |
| - | whole vec span | core | `t3 - t0` |
| - | back to user: Sony's return path (`sysret`) | Sony kernel | inside row 0 |

SMP hot path note (2026-11-29): in the 13-vCPU build, a null syscall measured 2.68–2.77 µs in the live guest (`lat_syscall null`, three repeats), against approximately 0.8 µs in the earlier UP build. The SMP token's `lkl_cpu_find()` scans every token's owner on every held-token query, and `lkl_cpu_acct_hold_begin()` scans every token's three waiter counters on **every** hold, including the no-waiter case. The latter scan supplies only a diagnostic histogram; an exact aggregate count is now maintained at the already-serialized registration/acquisition/cancellation transitions, and the former checks the current thread's token first, retaining the full scan for hand-off gaps. These are source-level cost attributions **[INFERENCE]** until a rebuilt blob can measure their contribution; tracefs on the live guest exposes only `nop` (no function tracer or syscall tracepoints), so sched/irq/timer trace-cmd events cannot resolve sub-microsecond token stages.

SMP current lookup (FreeBSD 11/14 and PS5): Linux uses the native kernel `%gs:pc_curthread`, then `td_emuldata`, then the first field of the LKL record (`ti`). The existing native ABI tables supply both offsets to SMP host ops v7 at BOOT. Endpoint records already occupy `td_emuldata`; other LKL threads publish their own record in the native trampoline. An outer BOOT/control entry saves its native caller's field and restores it even after DEAD; nested entries do not replace the record. The owner installs and clears `ti` itself. Scheduler handoff may publish a new token owner before that owner installs its `ti`, so `lkl_cpu_find()` still rescans on a missing or mismatched CPU hint. Exit and DEAD keep the record valid through the last LKL access. On FreeBSD 11, sibling `sv_thread_detach` and a loader `process_exit` hook for the last thread clear native pointers before Linuxulator's global `thread_dtor`; new 11.x SMP cores require that backstop. `CORE_DIAG=1` retains the old radix only to assert agreement on every 1,024th lookup per record. UP current lookup and guest segment/TLS handling are unchanged.

SMP schedule zeroing: a DTrace caller-site sample on the FreeBSD spin-policy eight-CPU burst found 1,712 of 1,716 samples in `lkl_host_memset()` returned to `schedule()`'s 40-byte `sleep_pc[1..]` clear (`kernel/kernel/sched/core.c`, `lkl_note_sleep_site`). The stack census needs a zero tail, but not a fresh 40-byte clear when the previous capture was already the same depth. On SMP, the first missing frame's existing zero sentinel now skips the clear; only a shorter stack clears its stale suffix. UP retains its original eager clear. Caller attribution is for that spin-policy burst, not a claimed before/after improvement on the normal burst.

`step[]`, `ks.*` are the kernel's existing stamps (`lkl_ext_acct_stamps`, `acct_step[]`); the new pieces are (a) the per-stage log-linear histograms (4 buckets per octave) kept for the entries of the thread named `sclat` (`fixtures/sclat.c`; comm checked in `lkl_ext_user_syscall`, knob = profiling group KERNEL+PERF), printed per 15 s window as `ps5: sclat <call> n= <stage>=p50/p99 ...` (cycles at the 1.599 GHz TSC), (b) `ps5: steps` = the exact per-stage means of EVERY syscall hold (existing `lkl_cpu_acct_syscall_steps`, never printed before), (c) `ps5: bind ...` = the decomposition of stage 4: paths (current == task / jump), wake_up_process vs schedule() vs schedule_tail, the jump split (pre / glue / post), the schedule() split (jb = thread_sched_jb + schedule() prologue, pick = put_prev + pick_next_task, sw = psi / switch_mm / prepare_task_switch), who `current` was when a bind had to switch (idle / kthread / parked ext task / other).
Calls: getpid, pipe read 1 byte (write 1 byte timed too), futex WAKE with no waiter, clock_gettime via syscall(2), mmap and munmap of 16 KiB.  Idle = no other load; loaded = the bench image's load.  `sclat` also prints its own total per call (the user-visible latency), so row 0 = total - vec span per percentile pair (medians subtract exactly; p99 only as an estimate).

Reference numbers measured now on this host (AMD Ryzen 9 5900X = Zen 3, WSL2 guest kernel 6.6, `sclat -n 20000`, TSC 4.04 GHz; NOT Zen 2): getpid 156 ns, clock_gettime 229 ns, futex WAKE (no waiter) 156 ns, pipe write/read 1 B 541/513 ns, mmap 16 KiB 1.17 us, munmap 2.28 us (p50; p99: 165, 266, 183, 706, 669, 2621, 8247 ns).  FreeBSD tier: to be run by KvmOps with the same binary (`fixtures/sclat.c`, static).

## 2. What we know today (m3bint11 profile, 600 s, bench load)

Exact stage MEANS over every hold (TSC 1.599 GHz, 1 us = 1599 cycles): bind 36.2M slices x 1.57 us, import 15.4M x 0.29 us, export 15.7M x 0.49 us, unbind 15.3M x 0.42 us, fault body 14.3M x 2.54 us; syscall holds 15.0M x 9.8 us mean, faults 7.6M x 7.6 us; handoff release -> woken holder 13.15M x 3.52 us (7.7% of the run).  Transport (bind+import+export+unbind) = 75 s of ~212 s held (35%).

## 3. Budget vs cost, stage by stage: causes (ranked hypotheses, each with the counter that tests it)

Budget for a trivial syscall (target ~500 ns hold): lease get 60, bind 60, import 40, body 20-300, export 40, unbind 30, release 60 = ~400 + body.

| stage | today (mean) | vs budget | why (hypothesis -> test) |
|---|---|---|---|
| bind | 1.57 us (path-1 binds more) | 25x | the Linux scheduler round trip on every entry whose task is not `current`: `wake_up_process` (pi_lock, ttwu state match), `schedule()` -> `put_prev_task` + `pick_next_task` through the CFS group hierarchy (CONFIG_FAIR_GROUP_SCHED=y, CFS_BANDWIDTH=y: one level per cgroup of the systemd slice chain), PSI (`CONFIG_PSI=y`, default enabled: `psi_task_switch` walks the cgroup chain), `sched_info`, `switch_mm`, `schedule_tail`; plus the host baton (self `sem_up` + `sem_down` on the task's sched_sem, setjmp/longjmp).  Test: `ps5: bind sched` jb/pick/sw split, `bind jump` pre/glue/post, `bind switched from` (idle/kthread/parked), `bind path` counts. |
| import | 0.29 us | 7x | `lkl_ext_regs_to_pt` (21 regs), fs/gs, `lkl_ldt_import`, `lkl_ext_user_uaccess_reset`, native user-time charge (`lkl_account_native_user_time`: cputime + cgroup cpuacct chain), ident gate bookkeeping, 2-3 stage stamps (rdtsc + seg accounting).  Test: `sclat` import p50 vs getpid body. |
| export | 0.49 us | 12x | `lkl_ext_finish_user`: signal/exit work checks, registers out, `lkl_sigstat_syscall_exit`, audit exit; stamps.  Test: sclat export. |
| unbind + release | 0.42 us + ? | 7x+ | `lkl_sched_park` = `task_rq_lock` + `update_rq_clock` + `update_curr` + exec_start freeze per entry, `lkl_cpu_put`: cpu.lock, `hold_end` accounting (rdtsc, histogram, long-hold ring, seg close), fairness pass check, mutex unlock + shutdown_gate atomics, `sem_up` when a sleeper exists.  Test: sclat unbind / release. |
| lease get | ? uncontended; 35.7 us mean over all gets (57% wait) | - | uncontended = gate atomic + cpu.lock sx + hold_begin accounting; contended = queueing behind 9.4 us holds in bursts + 3.5 us handoff.  Test: sclat `lease` p50 (idle) vs p99 (loaded). |
| pre/gap/post | ? | - | entry frame (`lkl_host_entry_run`: global `nentry` atomic, DEAD bookkeeping), two stack switches, seq_cst stores on `kt->in_entry` / `kick_pending` xchg, `vec_note_user_time` CAS, regs <-> trapframe.  Test: sclat pre/gap/post. |
| the profiler itself | ? | - | rdtsc stamps, `sys_record` (7 atomic adds + 3 CAS-max loops on shared cache lines), phase stamps, slice accounting: every profile blob pays them.  Test: the same sclat run on a groups-0 blob (no profiler) via the benchmark's own totals. |
| cache/TLB | ? | - | a switch to another task's mm/stack touches new cache lines and (kernel mm switch) possibly TLB state; visible as loaded-vs-idle difference of body/import/export at equal code.  Test: idle vs loaded p50. |

## 4. Design: the entry path that fits the budget (no spinning anywhere)

Principle: under the lease a syscall of the task's OWN host thread must do only what changes Linux-visible state: (1) take the lease, (2) make `current` the task, (3) run the body with the registers in place, (4) deliver signals/resched work if any, (5) leave `current` parked, release.  Everything else is either deferred (batched, off the hold) or compiled out.

1. **Lease fast path (get/put without cpu.lock).**  One 64-bit state word {owner tid | waiters flag | quiesce flag | gate count}: `get` = one CAS 0 -> tid (no sleepers, no reservation, no quiesce); `put` = one atomic exchange; if the old value carries the waiters flag the slow path (the existing cpu.lock + cpu.sem FIFO protocol, unchanged) runs.  FIFO and the reservation handoff are preserved because any waiter sets the flag first, which forces every later get onto the slow path.  Killability/DEAD: the quiesce flag lives in the same word, so a get during quiesce fails exactly as today.  Replaces: shutdown_gate fetch_add x2, cpu.lock lock/unlock x2, per hold.
2. **Direct bind (no scheduler round trip when the task is parked).**  Ext tasks are parked runnable tasks (`ext_user_parked`, exec_start frozen: the Linux scheduler does not account them).  A bind therefore only needs `current = task`, `rq->curr = task`, the CFS curr bookkeeping and the task's cgroup `cfs_rq->curr`; no `pick_next_task`, no `wake_up_process`, no `schedule_tail`.  Implement as `lkl_sched_switch_parked(prev, next)` in `sched/core.c`: valid only if prev is idle or a parked ext task, next is parked on the same rq and `!lkl_sched_needs_pass()` (no runnable kernel context competes); otherwise the existing full path.  The baton (self `sem_up` + `sem_down`, setjmp) is skipped when `next->tid == thread_self()`.  Model (to be written before any code, `tests/bind_direct_model.py`): states {curr, current, on_rq, in_tree, parked, need_resched} x events {enter(A), release(A), wake(kthread), block(A), signal(A), exec/exit(A)}; invariants: (I1) `schedule()` never runs with `prev != current`; (I2) a task that is current is never picked while current; (I3) after release rq->curr is idle or a parked task and the tree holds every runnable non-curr task exactly once; (I4) a kthread woken during a hold runs no later than the next release pass (today's guarantee); (I5) no wakeup is lost; (I6) the exec_start freeze/thaw pairing of CPU-time accounting is preserved.
3. **Flat scheduler for external tasks.**  Kernel config `FAIR_GROUP_SCHED`, `CFS_BANDWIDTH`, `PSI`, `SCHED_INFO`, `TASK_DELAY_ACCT` off for the PS5 kernel (single user desktop; systemd tolerates a kernel without the cpu controller): removes the per-level cost of every put_prev/set_next/enqueue the remaining slow path still pays.  Config-only experiment first (blob m3bint12c), measured by the bind sched split.
4. **Entry frame without global atomics.**  `lkl_host_entry_run`'s `nentry` counter and DEAD bookkeeping become per-thread flags + per-thread counters summed by the drainer; `in_entry` / `kick_pending` stores use release/acquire instead of seq_cst where the Dekker pairs allow (each pair gets its model).
5. **Accounting off the hold.**  Native user-time charge batched per task (accumulate in the handle, charge at the next real scheduler event or every N ms); step stamps compile out of production (profile-only); `hold_end` long-hold/histogram updates become per-thread and flushed at the next slow event.
6. **import/export fused.**  One register copy each way, ldt/fs/gs only when changed (generation counters), uaccess reset only if the cache is non-empty (already), `finish_user` checks one combined work word.

Expected effect (to be confirmed per gate): lease get/put ~60 ns, direct bind ~60-100 ns, import+export ~100 ns, unbind ~30 ns, release ~40 ns: ~300-400 ns for a trivial syscall; blocking or scheduling syscalls keep the existing path.

## 5. Gates (what the m3bint12 numbers must show before each step is built)

- bind split: if `pick` + `sw` dominate `jb` + glue -> steps 2 and 3 (scheduler); if `jb`/glue/post (setjmp, sem) dominate -> the baton elision alone first.
- `bind switched from parked` share: the fraction of binds step 2 can serve directly; `idle`/`kthread` share needs the full path.
- sclat lease p50 idle vs `steps` means: decides step 1.
- sclat pre/gap/post: decides step 4.

## 6. How to run the microbenchmark

`gcc -O2 -static -o sclat fixtures/sclat.c`; `sclat -n 20000 -p <cpu>` prints `SCLAT <call> n= min= p50= p90= p99= p999= max= mean=` in TSC cycles (+ ns) and the empty timing pair.  The thread is named `sclat`, which is what the profiling blob keys on.  Run once idle and once while the bench load runs; the blob prints the per-window stage percentiles; `tools/ps5-prof-report.py` tabulates them in ns.

## 7. Fixed address-space rows (`ps5: sysfix`, requested by Ps5Mem)

Every 15 s window the profiler prints one line per mmap (9), munmap (11), mprotect (10), brk (12), mremap (25), madvise (28), exit_group (231), exit (60) that was entered in the window (never ranked out by the top-N):

`ps5: sysfix <nr> n= wall_ns= wait_ns= lin_ns= held_n= held_ns= blk_ns= max_wall_us= max_held_us=`

- `wall` = dispatch entry -> return to user mode; `wait` = lease wait; `lin` = lease acquire -> release of the entry (sleeps included, the figure the old `ps5: sys` rows called "lease-hold").
- `held` = what the task itself ran Linux code during the entry: the delta of its `se.sum_exec_runtime` across the entry (the task is parked, `update_curr` runs at the park, so the delta is exact and excludes every sleep, with the lease released or not).  Taken for every task while profiling bit 3 is on (`lkl_ext_user_syscall`, `lkl_sclat_save/done`, out[6] of `lkl_external_task_sclat_get`).
- `blk` = `lin - held` over the entries that have a held figure (`held_n`): the time queued behind other tasks or asleep (mmap_lock, a sleeping call).
- `max_*` are since boot; the others are window means in ns.  The mm projection UNMAP/PROT call and page counts per entry are NOT attributed (an entry can sleep and interleave with others; the global lkl_mm counters stay as they are).

## 8. hwgl6 session profile (blob 9c6ad5bc = hwgl6 d3cc0bb9 core, `g24-hwgl6-r4k3-compositor.log`, one desktop session of ~870 s) against the m3bint11 bench session

Source: `tools/ps5-prof-report.py --elf build/ps5core-hwgl6-final/lkl-core.elf` over the compositor log (the ring lines are relayed through the guest console; 14 sixty-second windows; the cumulative lines are the core's totals since its BOOT = the session).  The m3bint11 figures are from its wayland-bench log (10 windows, bench load: ~12 runnable waiters on average).  The two sessions are NOT the same load: hwgl6 is an idle-ish KDE session with glxgears, m3bint11 a saturating benchmark.  Comparisons of means per entry are meaningful; totals are not.

### 8.1 Priority lend (`ps5: pri entry`, LKL_PRI_ELEVATE=400) -- GATE FAILED for the leave side

| | n | mean | max | gate (~160 cyc) |
|---|---|---|---|---|
| `sched_lend_prio` at every entry | 10,926,721 | **178 cyc** (111 ns) | 60,159 | borderline (1.1x) |
| `sched_unlend_prio` at every leave | 10,926,430 | **2,235 cyc** (1.40 us) | 82,229 | **14x over** |

12,299 entries (0.1%) found the thread already at <= 400 and skipped; `refused=0`, `borrowed=0`.  The pair costs ~2.4k cycles = 1.5 us on every syscall/fault return, ~16 s of host CPU in this 870 s session (and +1.5 us of latency on a syscall whose lease hold is 8.9 us mean).  The unlend is the expensive half (`thread_lock` + the scheduler's `sched_thread_priority` re-queue/preemption check); the lend is a flag + `td_priority` store.  Benefit side: the class-Q share (lease holder preempted by Sony's scheduler) is 1.2% of held samples in the steady windows (windows 1..13: 227..495 of ~3,000 held samples) against 12.6% in m3bint11, but the load is not comparable (avg waiters 0.09 against 11), so no causal claim.  **Decision: the per-entry lend/unlend stays a default-off knob and is not in the performance blobs until a cheaper form exists**: (a) lend only when a waiter is queued on the lease (contention-driven), or (b) a persistent elevated priority per endpoint thread with no per-entry unlend (measure `ps5: pri own` r/q/b first), each gated by `ps5: pri entry` avg <= 160 cyc.

### 8.2 Lease wait vs hold per entry (`ps5: lease`, cumulative)

| | hwgl6 | m3bint11 bench |
|---|---|---|
| gets / waited gets | 11.25 M / 6.56 M (58%) | 45.5 M / 42.3 M (93%) |
| wait per waited get (mean) | 337e9 cyc / 6.56 M = **51k cyc (32 us)** | 10.25e12 / 42.3 M = 242k cyc (151 us) |
| syscall hold (mean) | 9.49 M x 14.2k cyc = **8.9 us** | 10.85 M x 13.9k cyc = 8.7 us |
| fault hold (mean) | 1.45 M x 15.2k cyc = 9.5 us | 34.46 M x 15.4k cyc = 9.6 us |
| irq hold (mean) | 265 k x 79.9k cyc = 50 us | 25 k x 37.7k cyc = 24 us |
| lease busy (held / session) | 112 s / ~870 s = 13% (windows: free 88%) | ~70% |
| waiters histogram (0 / 1 / 2 / 3-4 / 5-8 / 9-16 / 17+) | 70% / 17% / 4% / 4% / 3% / 2% / 0.1% of gets | 10% / 3% / 3% / 5% / 7% / 66% / 6% |

The hold per entry is the same in both sessions (8.7-8.9 us syscalls, 9.5 us faults): the cost per hold is a property of the entry path, not of the load; what the load changes is the queueing (wait per get 151 -> 32 us).  Holds are 14-18x the ~0.5 us target at the top of this document (8.7-8.9 us), so every contended entry pays the sum of the holds queued before it.  The final cumulative `maxw` is 38 waiters (m3bint11: 49).

### 8.3 Where one syscall hold goes (`ps5: steps cls=0`, 8.89 M syscall entries, cycles at 1.599 GHz)

| stage | mean | share |
|---|---|---|
| bind | 4,659 (2.9 us) | 41% |
| import | 295 | 3% |
| prebody | 111 | 1% |
| body | 5,494 (3.4 us) | 49% |
| export | 759 | 7% |
| unbind (inside the lease slices; steps column is 0) | - | - |

Mean sum 11.3k cyc = 7.1 us of the 8.9 us hold (the rest: lease get/put bookkeeping + unbind + sleep-free blocking).  `ps5: runs` lease slices agree: BIND 19.3 M slices / 30.3 s, KTHREAD 13.0 s, FAULT 7.7 s, IDLE 6.7 s, UNBIND 4.7 s, IMPORT 0.7 s, EXPORT 0.1 s (top-8 per window, a lower bound): **bind is the largest single class of lease time (27% of the 112 s held)**.

Binds: 10.95 M calls, entry 10.94 M, `current == task` (free) 2.92 M (27%), the rest 8.03 M go through `wake_up_process` + `schedule()` + baton ("path=1").  Of those 8.03 M, `switched from parked` = 7.385 M (**92%**), from a kthread 0.639 M (8%), from idle 0, other 2,020.  Parked-to-parked is exactly the case the direct bind of section 4 step 2 serves.  Estimated mean cost of a path-1 bind as a hold: 4,659 / 0.73 = ~6.4k cyc (4.0 us); 7.385 M of them = ~29 s of lease hold per session if eliminated (the BIND total above, 30.3 s, is the same figure).  **Bind elision, step 1 (tried: no effect).**  Skipping `wake_up_process` for a queued TASK_RUNNING task (`lkl_sched_wake_needed`) never applies: hwgl8b counts `wake skipped=19 state=1,178,244 notqueued=0` over 1.18 M jump binds, i.e. the entering task is NOT TASK_RUNNING at its bind in 99.998% of the cases (section 9.4).  The wake-up the bind makes is a real one (enqueue + preempt check), ~1,000 cycles, not a no-op `try_to_wake_up`; the elision was wrong about the task state.  It is removed from the commit slice.

The `ps5: bind sched/jump` split (jb 12,777 / pick 748 / sw 818 cyc, jump pre 14,343 / glue 833 / post 614) does NOT add up to the steps figure: it is stamped for every jump bind including those that sleep on the baton, so it is not used for the gate; pick + sw (1.6k cyc) are the scheduler's own work, the rest is host-thread wake/sleep of the baton and ordinary lease waiting.

### 8.4 Address-space syscalls (`ps5: sysfix`, session means over 15 s windows, ns)

| call | n | wall | lease wait | held (the task's own Linux time) | blocked (queued/asleep) | max held us |
|---|---|---|---|---|---|---|
| mmap | 103,987 | 97,355 | 57,386 | **11,916** | 24,689 | 110 |
| munmap | 6,194 | 92,063 | 41,224 | **28,181** | 19,289 | 5,161 |
| mprotect | 46,435 | 57,680 | 34,894 | 8,926 | 11,098 | 1,473 |
| brk | 10,443 | 54,136 | 35,307 | 7,562 | 8,537 | 414 |
| mremap | 11 | 116,279 | 59,472 | 40,455 | 12,447 | 92 |
| madvise | 645 | 56,457 | 29,591 | 9,280 | 14,891 | 217 |

Wall time is ~60% lease wait.  Native baseline: the host numbers of section 1 (Zen 3, WSL2: mmap 16 KiB 1.17 us, munmap 2.28 us) are for a different CPU and kernel; no FreeBSD-tier `sclat` numbers exist yet, so the ratios to native are not claimable: the hold (8-28 us) is 7-12x the WSL2 mmap/munmap totals.  No `sclat` thread ran in this session (desktop run): per-stage percentiles still require the dedicated sclat run.

### 8.5 Block queue waits (`ps5: ft blk`, session totals)

| site | n | total ms | mean |
|---|---|---|---|
| `blk.qw_rd_free` (a clean read waiting in the queue) | 32,794 | 3,460 | **0.11 ms** (max 10) |
| `blk.qw_wr` (a write waiting in the queue) | 5,025 | 143,154 | **28.5 ms** (max 101) |
| `blk.qw_flush` | 401 | 942 | 2.3 ms (max 53) |
| `blk.total` (queue -> host completion) | 38,617 | 164,847 | 4.3 ms |
| `blk.host_preadv` / `host_pwritev` | 33,168 / 11,275 | 12,116 / 17,048 | 0.37 / 1.5 ms |
| `blk.wb_dirty` | 69,022 | 1,242,767 | 18 ms (site total; summed over overlapping requests, not a latency) |

Reads do not queue behind writes in this workload (0.11 ms): the block **read-priority change is dropped**; the writes' own queue wait (28.5 ms, max 101 ms) is bounded by the 100 ms slice and is writeback, not user-visible.

### 8.6 Missed wakes (`ps5: mw`)

Zero missed wakes at every site over the session: blk.worker 308,125 waits (12,560 timeouts), gpu.worker 249,695 (5), gpu.vtest_recv 42.2 M (1), net.worker 86,634 (7,583), snd.worker 2,888 (551), irq.ack.blk 79,426 (7), bridge.worker 8,615 (8,614 timeouts: periodic), host.wait_ms 426,664 (all timeouts: the 100 ms teardown poll).  Nothing to fix on the wake path.

### 8.7 GPU path (function timers, for the hardware-GL work)

`gpu.submit3d_total` (queued -> answered) 8.1 ms mean over 361,759 submits, of which the gpu worker's own processing is 0.40 ms (`gpu.submit3d`) and the wait for the gpud reply 0.24 ms per vtest round trip (1.67 M `gpu.reply_wait`); **`gpu.queue_wait` is 2.6 ms mean over 452,356 jobs** (a job waits for the single gpu worker, which is busy with earlier fenced submits/flushes): the worker is serial.  `gpu.flush_total` 15 ms mean (39,814 flushes), of which `gpu.fbcopy` (the readback of the mirrored 1080p frame, ~7.6 MB) 7.5 ms: scanout readback_avg_ms = 6 over 3.03 GB / 365 frames per 15 s window (24 fps of 3D flushes).  These are the hardware-GL latency terms, not syscall costs.

## 9. hwgl8 greeter profile (blob 2e729b09 = wake skip + bind histogram, `g24-hwgl8-r4k3-greeter-compositor.log`, ~100 s)

### 9.1 Counts (last dump, +90 s)

Binds 2,946,442 (entry 2,939,017): `current == task` 779,257 (26%), scheduler jump ("path 1") 2,167,185 (74%), of which `switched from parked` 2,134,256 (98.5%), from a kthread 31,308.  Switch-count histogram of the jumps (n, share, mean woke -> resumed cycles, total):

| nsw | n | share | mean tot | total cyc | total s |
|---|---|---|---|---|---|
| 1 (the bound task picked first) | 1,303,754 | 60.2% | 1,702 | 2.22e9 | 1.4 |
| 2 | 357,170 | 16.5% | 28,123 | 1.00e10 | 6.3 |
| 3 | 162,952 | 7.5% | 49,293 | 8.03e9 | 5.0 |
| 4-7 | 224,754 | 10.4% | 92,472 | 2.08e10 | 13.0 |
| 8+ | 118,555 | 5.5% | 336,813 | 3.99e10 | 25.0 |

(Totals are the bind thread's elapsed time; for nsw >= 2 they contain the other contexts' lease time, which `ps5: runs` charges to those contexts' keys, not to BIND.)  Lease: 1.94 M syscall holds x 11.8k cyc (7.4 us) + 1.0 M fault holds x 17.1k cyc = 25.6 s held; BIND slices 4.82 M = 8.4 s (>= 33% of the held time; 52.9% of the listed top-8 keys).

### 9.2 Why `wake` is still ~1,250 cycles

hwgl6 (no skip) 1,419 -> hwgl8 962 (+16 s), 1,031 (+46 s), 1,249-1,266 (+90 s): the skip took ~170-450 cycles off, not 1,400.  Two readings fit the data and the counters of blob hwgl8b separated them (`wake skipped= state= notqueued=`): (a) the predicate is false for a minority only (task not TASK_RUNNING / not queued at bind); (b) it is true for (nearly) all but the stamp `woke - start` is dominated by cold cache lines: `start` is taken before the first read of the entering task's `task_struct` (`__state`, then `on_rq` in another line), the task was last touched at its previous entry (hundreds of microseconds ago, after other tasks' work), and a miss to PS5 GDDR is ~250-300 ns = 400-480 cycles; 2-3 misses = ~1,000-1,250 cycles = what remains.  Under (b) the old 1,419 contained the same misses and the elision saved only ttwu's own ~170 cycles; the misses merely move to the next reader of the task (pick/switch: `pick` 516-885, `sw` 622-918, themselves cold-line sized).  Section 9.4 settles it: reading (a) is true and the entering task is a sleeper (so there is a real wake-up); the prefetch experiment that was prepared for (b) (`LKL_BIND_PREFETCH`) was removed unrun.

### 9.3 Sizing the direct switch from the counts

Machinery per clean jump bind (nsw = 1), sum of the means: wake 1,249 + woke->resumed 1,702 (jb 112, pick 516, sw 622, the rest jump glue 908 + post 691 + tail 206 counted in `jump`/`path`) = ~4.3k cycles = 2.7 us, which agrees with the BIND slice mean (8.41 s / 4.82 M slices = 1.75 us, a mix with the cheap `same` binds).  A direct switch (task parked on the same runqueue, `lkl_sched_needs_pass()` false) keeps only the unpark/thaw (`task_rq_lock`, `update_rq_clock`, ~0.5-1k) and `rq->curr` bookkeeping, so it saves ~3.3k of the 4.3k:
- clean jumps: 1,303,754 x 3.3k = 4.3e9 cyc = **2.7 s** of the 25.6 s held (10.5%);
- the multi-switch jumps (40% of jumps, 864,000 binds) go through at least 2.2 M EXTRA switches (sum of (nsw-1) x n with the bucket minima 1, 2, 3 and 7: 357k + 326k + 674k + 830k) at ~2.2k cycles of pure switch machinery each (pick + sw + glue + post) = **>= 4.8e9 cyc = 3.0 s** (11.7%) -- but only if those switches are to tasks that have nothing to run (parked external tasks picked by the scheduler, or idle); if they are real kernel contexts (ksoftirqd, workers, RCU) the work is not removable and only the machinery share is;
- upper bound: ~5.7 s of 25.6 s (22% of the lease hold), lower bound ~2.7 s (10.5%) (more than that if the bucket means, not the minima, of the extra switches are used).  The unknown that separates them is what the intermediate switches go to: blob hwgl8c counts them by kind (`ps5: bind mid switches kthread= parked= idle= other=`) and lists the ten most frequent task names (`ps5: bind mid <comm>=<n> ...`, a space-saving table) next to the `__state` histogram of the woken tasks (`ps5: bind wake n= state:<hex>=<n> ...`).  **Decision (after 9.4): the direct switch is not implemented.**  The entering task is a sleeper at its bind (99.998%), so the wake-up (~1,000 cycles, a quarter of the bind) is real and stays; 30-40% of the binds run ordinary guest tasks that EEVDF picks before the entering one (real work; skipping the pick would reorder them, and the EEVDF pick model is not available in this tree); what a direct switch could remove is the baton and schedule prologue only (glue 929 + post 609 + tail 182 + jb ~110 = ~1.8k cycles per jump bind = ~1.3 s per 100 s of greeter, ~5% of the lease hold) at the price of a forced-pick hook in `__schedule`, a non-jump `__switch_to` and `finish_task_switch` handling for a parked/idle pseudo prev, none of which the host can test.  The lever that remains is the NUMBER of binds that are wake-ups (11.8k/s in the greeter): which threads wake that often (poll/epoll timeouts, futex), not the cost per bind.

### 9.4 hwgl8b counters (greeter, poll 90, `g24-hwgl8b-r4n-bind-greeter-9530.log`)

- `bind wake skipped=19 state=1,178,244 notqueued=0`: the predicate (RUNNING and queued) was true for 19 of 1,178,263 non-fresh jump binds.  Every other entering task had `__state != TASK_RUNNING` at its bind, so `wake_up_process()` is a real wake-up (the remaining ~1,000 cycles of `wake` are enqueue + preempt check + cold task_struct lines, not a skippable no-op).  Reading (a) of 9.2 is therefore true (the skip hits a tiny minority) and the earlier drop 1,419 -> ~1,000 is noise between runs (other loads), not the skip.  Which state the tasks are in (and why a task that returned to user mode is not RUNNING) is not known: the next counter is a histogram of `__state` values at bind.
- `bind mid switches kthread=58,589 parked=0 idle=0 other=309,716` and the first names `ksoftirqd/0=55,859 direxec=815 netplan=819`: the switches during a bind's `schedule()` go to a kernel thread (ksoftirqd) or to ordinary guest tasks, never to a parked task or idle; the total (368k) is below the sum of (nsw-1) x n of the histogram (~1.0 M), so the classification undercounts (the static `bind_target`/`acct_bind` are overwritten by the next bind once the lease changes hands inside the same bind); read it as a lower bound and as the kind mix, not as a census.
- `nsw` (n, mean tot): 1: 831,082 / 1,485; 2: 140,330 / 25,919; 3: 67,533 / 45,316; 4-7: 98,606 / 83,820; 8+: 41,660 / 310,056.  Same shape as hwgl8 (60-70% clean, a heavy tail).  The tail's elapsed time is other tasks running (ordinary guest work after the wake-up), which is lease hold of those tasks, not bind machinery: the direct-switch potential computed in 9.3 for the clean binds (nsw = 1: ~3.3k of ~4.3k cycles, 10% of the hold) stands only for binds that do not need the wake-up; since the task is a sleeper the wake-up (enqueue + pick) cannot be skipped without taking over the runqueue bookkeeping, so the realistic saving is the baton/jump part (glue 929 + post 609 + tail 206 = ~1.7k cycles per jump bind, ~3.7e9 cycles = 2.3 s per 100 s of greeter) and the extra pick/switch cost.

### 9.5 ksoftirqd churn from TINY_RCU (`LKL_RCU_NOWAKE`, blob hwgl8d)

Observation: the guest kernel is UP, hence TINY_RCU.  `rcu_qs()` (every context switch that finds callbacks queued since the last quiescent state, `kernel/rcu/tiny.c`) marks them done and calls `raise_softirq_irqoff(RCU_SOFTIRQ)`; from task context that wakes ksoftirqd (`should_wake_ksoftirqd`), i.e. one more kernel-thread switch (a full bind round trip) per batch.  Seen: ~560 RCU softirqs/s in the hwgl6 greeter (`ps5: sirq` RCU 487,882 per ~870 s), `bind mid kthread` 58,589 of which ksoftirqd/0 55,900 (hwgl8 greeter), ksoftirqd/0 4,850 voluntary switches/s in the first boot minute against 45/s on the native 4-vCPU reference (KvmOps, TREE_RCU: `rcu_qs` there only records the state).

Change (default off, profiling bit 32 / `-DLKL_RCU_NOWAKE=1`): `kernel/kernel/rcu/tiny.c` is an overlay of the pinned upstream file with one difference, `rcu_qs()` calls `__raise_softirq_irqoff()` (pending bit only) instead of `raise_softirq_irqoff()` when `lkl_rcu_nowake` is set.

Why callbacks still run within one tick and no grace period can stall:
- TINY_RCU has no grace-period machinery beyond this: a callback is queued (`curtail`), the next quiescent state moves `donetail` to it and raises RCU_SOFTIRQ, `rcu_process_callbacks()` runs the done list.  The only thing the change delays is the softirq run.  `synchronize_rcu()` on TINY is a scheduling point (UP, no preemption) and is untouched; `rcu_barrier()` queues a callback and waits for it.
- The pending bit is serviced by the next `irq_exit()` (`invoke_softirq()` -> `__do_softirq()` inline: ksoftirqd is not runnable, so `ksoftirqd_running()` does not defer it), by any `local_bh_enable()` outside an interrupt, and by the idle path: `arch_cpu_idle()` (kernel/arch/lkl/kernel/cpu_irq.inc) re-raises a pending softirq WITH the ksoftirqd wake before the CPU goes idle (the existing behaviour for exactly this case).  The scheduling tick is HZ=100 and runs whenever the CPU is not idle (NO_HZ_IDLE stops it only in idle), so the worst delay of a callback behind a quiescent state is one tick (10 ms) while the CPU is busy and ~0 when it goes idle first.
- Effects on others: memory freed by `call_rcu`/`kfree_rcu` is returned up to 10 ms later under continuous load (bounded); a task blocked in `rcu_barrier`/`synchronize_rcu_expedited-like` waits at most one tick instead of one ksoftirqd round trip; nothing waits on the batching itself.
- Not covered by a host test (kernel code; the VM gate is KvmOps'); the console evidence to bank: `ps5: sirq` RCU n/ms, ksoftirqd/0 voluntary switches/s in the idle census, `bind mid kthread`, and the `rcu` stall warnings (none expected: any `rcu_sched detected stall` in the guest console is a regression).

Later NOHZ fix (kernel-lkl): the existing `arch_cpu_idle()` wake is after
`tick_nohz_idle_stop_tick()`, so it cannot prevent a pending-mask warning when
TINY_RCU raises RCU_SOFTIRQ during the final task-to-idle schedule. The
LKL-only scheduler path now drains pending softirqs after releasing the
runqueue lock and before returning to the idle loop; this applies regardless
of the `LKL_RCU_NOWAKE` setting. The `#200` warning denotes RCU (vector 9),
not block I/O (vector 4). VM check (FreeBSD 14.4, stock Kubuntu, no swap):
NOHZ errors in 1 of 4 boots without the change, 0 of 4 with it, and none in
a swap+grow boot (`artifacts/inneros-v1-nohz-resumed-slot6-20261128T065317584718497Z/`).
Console validation is pending.

## 10. Findings that change how the census and the D state are read (hwgl8c/8f, R4o)

- **External tasks run their user code in state D.**  `ps5: bind wake n= state:` (hwgl8c): 16,207,285 of 16,207,379 entries found the entering task at `__state == 2` (TASK_UNINTERRUPTIBLE); the 94 others were RUNNING (parked).  hwgl8f's `ps ... | awk '$2 ~ /D/'` lists exactly the core's ext tasks (idle_host_task, host1, lkl-launcher, lkl-umh) plus whatever task executes user code at that instant.  A guest task in D with `/proc/<pid>/syscall == -1`, an empty `wchan` and no kernel frames is RUNNING USER CODE, not waiting in the kernel.
- **`voluntary_ctxt_switches` of an ext task counts more than blocking.**  An ext task that ends an entry is back in D; if another task is runnable at that moment (a wake-up it just made, a child, a fault that raced) the lease release runs a pass and the D task is deactivated (`nvcsw++`) although it only returned to user mode, and its next entry wakes it again (ttwu ~1,000 cycles).  Measured with fixtures/wakecount.c by KvmOps on the same stock image (native 4 vCPU virtio-gpu vs LKL 6.12 on FreeBSD 14.4, artifacts/kvmops-spin-{native,lkl}-greeter.tsv), voluntary switches per iteration: non-blocking syscalls 0.00 -> 0.00 (so a plain syscall is NOT a switch), sleeps/timeouts (nanosleep, poll, epoll, futex) 1.00 -> 1.00-1.06 (timers are fine; nanosleep_1ms 1075 -> 1162 us), pipe ping-pong between threads 2.00 -> 6.00, condvar ping-pong 2.00 -> 6.00, fork+exit+wait 1.00 -> 14.99, fork+exec+wait 1.00 -> 15.00, fork+pipe-read-EOF+wait 1.99 -> 17.92.  So the multiplier is in every primitive that involves more than one runnable task (wake chains, fork/exec/exit, the COW/page faults that follow a fork): each costs 3-15 context switches where a native kernel does 1-2.  Per-task `vol/s` of the guest census therefore mixes real blocking with this artefact; only the LKL-internal threads (ksoftirqd/0, idle_host_task, kworker/*) are pure wake-ups.
- **The sleep-stack capture is wrong for ext tasks**: `__switch_to(prev, next)` runs on the CURRENT host thread and records that thread's frames into `prev`; for an ext task in user mode `prev` is whichever task was last current, so every such task's record reads `schedule / lkl_ext_user_begin_cpu_held / lkl_ext_user_begin_acct / lkl_ext_user_syscall` (vkcube and fwupd have the identical record).  It is only valid for a context that goes to sleep by calling schedule() itself.
- **`LKL_RCU_NOWAKE` (9.5) is parked**: hwgl8d (RCU no-wake + sleep-stack) stalled the compositor watchdog at guest +33 s; the cause was not isolated (the sleep-stack walk runs on every entry end, twice because of a duplicated hunk, and was also on in that blob).

## 11. Guest frame pacing (VideoOut-phased software vblank)

The PS5 compositor reports each real VideoOut flip-completion time, including idle flips, on version 2 of `ps5_zc_scanout`. The core converts that timestamp to guest `CLOCK_MONOTONIC` time and publishes it in the private virtio-gpu config ABI (version 1 at byte 16, odd/even publication sequence at byte 20, latest vblank nanoseconds at byte 24). Its config-change interrupt schedules a guest process-context read; the fence IRQ never reads virtio config. A disconnect clears the phase.

The guest always initializes DRM vblank. Its software timer runs at the mode refresh period, phased to the latest VideoOut completion; between observed flips the grid free-runs. Only the timer advances DRM's vblank count; phase updates rearm it at the just-observed slot if that slot has not yet been counted (immediately), otherwise at the next slot. A fenced flush still sends the page-flip event as soon as the render is safe to reuse, **not** at the subsequent VideoOut flip. Its sequence and timestamp come from the same last-counted DRM vblank; if the real flip beats the timer, the event uses the previous counted grid slot rather than pairing a newer timestamp with an older sequence. Non-fenced commits arm an event for the next timer vblank. `DRM_VBLANK_PHASE` records the timer's phase error and `DRM_FLIP_EVENT_LATENCY` records the delivery delay against the counted grid. Host tests: `tests/virtgpu_vblank_host.c` and the compositor's `tests/flip-pacing.c`; a PS5/KWin run is needed to measure the on-screen result.

The timer captures its armed slot before forwarding. For late callbacks it publishes the latest elapsed grid timestamp, and the pinned DRM vblank core uses the mode frame duration to advance its sequence across every missed slot with one `drm_crtc_handle_vblank()` call; no catch-up IRQ burst is generated.

## 12. Endpoint probe (`ps5: ept`, knob `-DLKL_EPT_PROBE=1`, default off) and the futex fixture

The vkcube stall (D state, `/proc/<pid>/syscall` = -1, frozen counters, saved PC just after the glibc `syscall` instruction) cannot be told apart from the guest side: `-1` means the task is not inside a Linux
syscall, so it is either running user code, asleep in a native (Sony) wait, or stuck before the lease.  The probe names which, per endpoint thread, from the core (no guest involvement):

| line | meaning |
|---|---|
| `ps5: ept spin <comm>:<pid>` / `ept asleep …` | 8 samples 5 ms apart of the BSD thread run state (`lkl_host_thread_runstate`): on CPU / runnable (user-mode loop) vs asleep in the host kernel |
| `ps5: ept idle <comm>:<pid> st=<s> ms=<n> entries=<n> last=<nr>(<a0> <a1> <a2>) [fast]` | every endpoint not in an entry whose last syscall ended > 2 s ago: its run state, the time since, the entry count and the LAST syscall it issued, recorded at `lkl_dispatch` for every syscall including the ones the core answers from a fast table (`fast`) |
| `ps5: ept stuck <comm>:<pid> phase=1(lkl_cpu_get)\|2(bind) ms=<n> st=<s>` | the kernel's per-entry phase marker (`lkl_external_task_phase_set`, lease-free plain stores; 1 = waiting in `lkl_cpu_get`, 2 = lease held and binding in `switch_to_host_task`, 3 = body, 4 = done) shows a thread waiting > 2 s for the lease or its bind; the lease is never held that long, so this is a lost wake |

Cost when off: one relaxed load per syscall in `lkl_dispatch` and three plain stores per entry for the phase marker.  `td_frame` rip/rsp is not sampled: for a thread preempted in user mode the frame is stale.

`fixtures/memfd_futex.c` (frozen binary sha 7168c2fc…, `./memfd_futex 300`) covers the cross-process futex patterns (shared memfd, shared anonymous, FUTEX_*_PRIVATE through the core's private-wake table, 1200-round
ping-pong).  PS5 hwgl8i, before and during a black vkcube: 0 lost in all four variants, so a lost futex wake is not the vkcube mechanism.

`ps5: bind whoc lkl= kworker= ksoftirqd= idle_host= rcu= other=` counts the switching binds exactly by comm class; the `bind who` space-saving table inherits the evicted minimum, so a flat tail in it (all entries within a few percent) is the inherited floor and carries no information.

## 13. Always-on per-syscall stage profile (`ps5: sysprof`)

Question it answers: where does the ~1.5 us of transport per syscall (section 8.3) go, per syscall number, over a whole session, not just inside a pf window.  Always on in every PS5 build (no knob): a few TSC reads and plain adds
per syscall under the lease, nothing on the lease-free paths.

**Stages** (TSC cycles; stamps are the ones `ps5: steps` uses plus the enter / acquire / release stamps of `lkl_ext_acct_stamps`):

| stage | from -> to | what is in it |
|---|---|---|
| `acq` | enter -> lease acquired | the real-time lend (site 6, `ps5: pri ceiling cycles lock_*`) and the wait for the lease |
| `bind` | lease acquired -> bound (`step[0]`..`step[1]`) | `lkl_ext_user_begin_cpu_held`: ident note, `switch_to_host_task` (path 0 same task; path 1 switch from a parked task, section 9), uaccess reset, the native thread's user time charged to the task (`lkl_account_native_user_time` on a UP guest), phase marker |
| `import` | bound -> imported | the user register frame / `lkl_vec_regs_to_pt_regs` |
| `prebody` | imported -> body entered | syscall-table dispatch glue up to the Linux function |
| `body` | body entered -> body returned | the Linux syscall itself |
| `export` | body returned -> export done | result and registers back to the Sony thread's frame |
| `unbind` | export done -> `lkl_ext_user_end_acct` starts (`released_tsc`) | sclat / commit / stamps |
| `release` | `released_tsc` -> `lkl_ext_user_end_acct` returned | `lkl_sched_park` (the task goes back to its parked state), the lease put, the unlend (site 7, `ps5: pri ceiling cycles end_*`) |
| `bind_sw`, `bind_post` | inside `bind` | `switch_to_host_task` alone / after it up to the end of `bind` (the report prints `bind` minus both as `pre`) |
| `pre_get`, `pre_beg` | the two halves of `pre` | the rest of the acquisition after the hold's start stamp (`lkl_cpu_get_on`: gate decrement, cpu.lock unlock on the slow path, `lkl_cpu_enter` = the second `sleep_pri(6)`, `lkl_thread_token_enter`, `lkl_cpu_note_owner`) / from `lkl_cpu_get` returning to `switch_to_host_task` (hint, phase markers, `lkl_ext_user_begin_cpu_held` preface) |
| `rel_park`, `rel_put` | inside `release` | `lkl_ext_user_end_cpu_held` (`lkl_sched_park`) / `lkl_cpu_put` (the lease release and the unlend); the lend decision and its end are also counted by `ps5: pri ceiling cycles` |

`transport` = bind + import + prebody + export + unbind + release: everything of the call except the lease wait and the Linux body.  `unbind` and `release` are known only after the call returns, so they are parked in the task
(`struct lkl_sysprof_pending`) and added by the same task's next hold to the row of the call they belong to, together with the call's histogram entry and maximum (so the histogram, built from the same total as the means, is
one hold behind the counts).  A hold whose body never returned (exit, a rejected call) is not counted.  The sub-stage stamps cost three extra `rdtsc` per entry (around `switch_to_host_task`, after `lkl_cpu_get`, between park and put); `lkl_ext_user_end_acct` shares one reading for its two markers.

**Tables** (kernel `asm/sysprof.h`, `cpu_snapshots.inc`): one row per syscall number 0..478 (row 479 = every number above), kept per lease token so the update is a plain add under the lease: `n`, fourteen stage sums, the largest
transport of one call, and a histogram of the transport of every call (bucket 0 < 128 cycles, bucket b in [2^(6+b), 2^(7+b)), 24 buckets).  `lkl_sysprof_snapshot` sums the tokens (a snapshot is a few torn reads, which is
fine for a profile; counters only grow).

**Report** (`ps5_prof.c dump_sysprof`, once per stats period, window = difference of two snapshots, MEAN cycles per call; only when the window had calls):

```
ps5: sysprof window seq= ms= calls=
ps5: sysprof call nr= n= share=                       share = per mille of the window's transport (480 = all calls: 1000)
ps5: sysprof stage nr= acq= bind= import= prebody=
ps5: sysprof stage2 nr= body= export= unbind= release= park= put=   park / put = the two parts of release
ps5: sysprof bind nr= sw= post= pre= get= beg=        the bind stage split: switch_to_host_task / after it / before it (= get + beg: the acquisition tail / the entry preface)
ps5: sysprof tail nr= transport= wall= p50= p99= max=  wall = the vec span (`ps5: sys`: dispatch entry -> return to user mode), p50 / p99 = upper bound of the bucket, max = since boot
ps5: sysprof hist b=<first bucket> n=<6 buckets>       four lines, all calls
```

`nr=480` is every syscall of the window, then the top 5 syscalls by their window transport sum.  `wall` minus `acq` and the kernel stages is what the kernel stages do not cover: the Sony trap, the vec pre/post and the
return.  The lend / unlend cost is inside `acq` / `release` and priced separately by `ps5: pri ceiling cycles lock_n= lock_avg= lock_max= end_n= end_avg= end_max=` (the thread-locked part only; the lock-free exits cost
nothing measurable).

pfview: group "syscall transport (sysprof)" in the overview (stages, the bind split, transport / wall / p50 / p99, the heavy syscalls by name, the largest three shares and the number of the largest, the lend cost); syscall
names from `pfview/syscall_names.py`.  Tests: `tests/lkl_sysprof_host.py` (the kernel header and its byte-for-byte mirror), `tests/ps5_prof_host.py` (the report, line lengths with worst-case counters),
`tests/pfview_sysprof.py`, `tests/pfview_overview.py`.  The kernel .inc and `entry.c` hooks were compile-checked (UP and SMP, no errors from the new code) against a cached kernel tree; they have not run in a VM or on the console.

### 13.1 First console numbers (pf117, BL4 gameplay, 600 s of 15 s windows, 1.0-3.6 M syscalls per window, TSC 1.6 GHz) and what they say

All calls, mean cycles per call: `acq` 1.0-1.5 k, `bind` 0.9-1.5 k (of which `sw` 28, `post` 135, `pre` 750-1,380), `import` 310-590, `prebody` 140-250, `export` 580-850, `unbind` 410-570, `release` 3.0-6.6 k, transport 5.6-10.3 k (p50 bucket 4-8 k, p99 32-64 k cycles), `lease: waits` 2,563 in 256 M gets.  Futex (nr 202) is 61 % of the transport, `write` 4 %.  So a guest syscall costs ~5.4 us of transport against ~0.15-0.2 us natively, and the lease is not the bottleneck (it is never waited for), the per-entry work around it is.

`release` is the largest stage and its largest part is the unlend: `ps5: pri ceiling cycles lock_avg=345 end_avg=3,370` over 242 M lend/unlend pairs (`end_max` 131 M).  Why raising is cheap and lowering is not, from the 10.60 image (`kernel_1060.bin`, raw offsets; static, nothing run): both `sched_lend_prio` (0x6d03a0) and `sched_unlend_prio` (0x6d1480) end in `sched_thread_priority` (0x6d03d0).  For the running current thread: raising (new value numerically lower) is `td_priority = prio` and return; lowering stores `td_priority`, **sets TDF_NEEDRESCHED (byte td+0xe6, bit 0) unconditionally** and calls 0x6d19e0, which takes a global spin lock (0x4ef3b0 / 0x4ef760), stores the per-CPU cached priority, peeks the best runnable thread for this CPU (0x6d2110: two-level priority bitmap per CPU at text+0x3794358 + cpu*0x88, queue heads at +0x880 + index*16, affinity and SMT admission via 0x712ee0) and either preempts at once (`mi_switch` 0x60b / 0x60c) or leaves.  The flag stays set when nothing better is waiting, so [INFERENCE, amd64 exit path tests TDF_NEEDRESCHED] every guest syscall may also pay a scheduler pass at its return to user mode, outside every stage above.  The cheapest correct unlend would be the two field writes (`td_flags &= ~TDF_BORROWING`, `td_priority = base`) plus NEEDRESCHED only when the lock-free bitmap says a better thread is queued; it needs facts the firmware registry does not have (the runq bitmap base and layout, the NEEDRESCHED bit, the SMT-flag byte td+0xed bit 7, the stopped-scheduler global) and, by the discovery rule (AGENTS.md "Kernel-image discovery"), a recipe for each, including a 13.60 alternate, or the table stops resolving there.  NOT implemented; policy (lend at 680) unchanged.

### 13.2 Cuts behind kill switches (pf118): cheap unlend, lock-free park, one lend per acquisition

Each is OFF by default since 2026-12-20 (section 13.3) and is enabled without a rebuild on the guest command line (the recipe's `cmdline.extra`); each has its own console verdict.  All of them are UNPROVEN on the console.

| cut | what changed | kill switch | verdict line |
|---|---|---|---|
| **cheap unlend** | the lease release lowers the lent priority with the kernel's resched tail replaced by what it does when nothing is queued for the CPU (docs/PS5_UNLEND_CHEAP.md; 18 new firmware facts, recipes for 10.60 and 13.60) | `ps5_unlend=1` (default 0; `3` also drops the stale TDF_NEEDRESCHED) | `ps5: pri ceiling cycles end_avg=` (was 3,370), `ps5: pri unlend ...` |
| **lock-free park** | `lkl_sched_park(current)` no longer takes the task's runqueue lock (a running task cannot be dequeued, migrated or woken by anyone else) | `lkl_park_fast=1` (default 0) | `ps5: sysprof stage2 ... park=` (rel. `REL_PARK`) |
| **one lend per acquisition** | `lkl_cpu_enter` skips its second `sleep_pri(6)` when the same get made the lend before its attempt and never slept (the host op's thread lookup and priority test, ~100 cycles) | `lkl_lend_once=1` (default 0) | `ps5: sysprof bind ... beg=` / `pre=` |

VM check (kvmhost slot 4, SMP guest, 4 vCPUs, `scripts/core-vmastorm.py` gate `vs-knobs`, `fixtures/vma_fault_storm.c sys`: 8 threads of getpgid / times / getrusage / sched_yield, 6 s runs, knob off / on / off / on, `artifacts/vmastorm-14-4d.jsonl`): the whole suite (the fault storm matrix, the 24 s soak, the knobs) qualified with the new park and lend code on, no kernel splat, the knobs flip.  Throughput: `lkl_park_fast` off 2.05 / 2.09 M ops/s, on 2.10 / 2.06 M; `lkl_lend_once` off 2.10 / 2.13 M, on 2.13 / 2.22 M (the VM has no `sleep_pri` host op, so `lkl_lend_once` can only be a no-op there).  **No measurable difference in the VM**: its syscalls do not pay the console's per-entry costs; this run proves the code is correct and switchable, not that it is faster.  The console verdict is the sysprof split above.
Looked at and NOT done: the lifetime gate `cpu_shutdown_gate` (four contended atomic RMWs per syscall: add / sub in `__cpu_try_get_lock` / `__cpu_try_get_unlock`, add / sub in `lkl_cpu_release`) shares one cache line between all endpoints.  Sharding it needs a Dekker-ordered close (per-thread counters, a `closing` flag, the shutdown waiting for the sum to drain) at ~15 sites, including HALT; that is not something to ship blind.  The sysprof `get=` / `put=` split of the first pf118 console log says whether it matters (`get=` minus the lend cost, `put=` minus park).

### 13.3 The five console-unproven cuts were ON by default and the app died (2026-12-20)

**Symptom.** "I can't even launch bazzite at 4 GB RAM, it crashes to the PS5 dash constantly", after the user cleared the launch flags (`lkl_vma_lock=0 blk_read_lanes=2 ps5_unlend=0 lkl_park_fast=0 lkl_lend_once=0` in the install's `cmdline.extra`).

**Evidence (collector log `collect-pf95b-20261214T222032Z`, launcher pf233, kernel pf166, frontend pf292).** Every boot of the 5 sessions before had the five switches on its command line (`mem=6094848K`): 5 of 5 ran 190-3326 s.  The 3 boots without them died: `manager error: Compositor pid=9117 terminated by signal 9 (wait status=0x9)` at up_ms 45,699 (`mem=3997696K`), pid 100 at 69,452 (`mem=3997696K`) and pid 1516 at 79,477 (`mem=7143424K`), each `reason=none` / `Compositor did not write a session result` (the sessions that end well are also status 9, with `reason=shutdown` / `guest_poweroff`).  No `FATAL`, no `core: FAULT`, no `EXIT n` line (`ps5_process_exit` was not reached), no guest oops, the core's ring shows `process_exit: the controller process ... exited (core state 2): DEAD + bounded HALT` as the first sign, the manager survived, the console did not reboot.  So the same build with the same disk dies in the first 45-80 s on the three boots with the defaults on, whatever the guest RAM (4 GB or 7 GB), and lives with them off: the cause is one of the five, not the RAM size.  The core counters of the 69 s boot confirm which paths ran: `pri unlend mode=1 calls=6,734,521 hit=5,158,028`, `fsplit mm ... vma=1341096/49028/238`.

**What is not known.**  Which of the five.  The log has no kill reason (the console's own SIGKILL is not logged), and none of the five ever ran on a console before: each was committed `UNPROVEN on the console` (pf118 cheap unlend / park / lend-once, pf117-pf120 per-VMA lock, pf150 20 read lanes) and was on by default.  The suspects by what they touch: the cheap unlend writes the host scheduler's own thread and run-queue words by firmware offsets without the run-queue lock (docs/PS5_UNLEND_CHEAP.md, "the lock-free read is argued, not exercised against a live scheduler"); the 20 read lanes put up to 25 (plain) / 28 (striped) host file calls in flight where `DEV_BLK_STRIPE_HOST_CALLS` records that three of four earlier no-precursor console crashes ended with 19-36 in-kernel `pwritev` calls in flight; the per-VMA lock projects guest pages into host pmaps without the mmap lock.

**Change.**  The repository rule is that a new feature is behind a default-OFF knob.  All five are now default OFF, which is exactly the configuration of the long console sessions: `ps5_unlend=0` (enable with `1` or `3`), `lkl_vma_lock=0` (`1`), `lkl_park_fast=0` (`1`), `lkl_lend_once=0` (`1`), `DEV_BLK_READ_LANES` 2 (`blk_read_lanes=N`).  The user needs no flags.  Host tests: `tests/ps5_pri_unlend_cheap_host.c` checks the default (mode 0, the cheap path never entered) and still proves the cheap path equal to the stock one when switched on; the dev_blk lane tests use the symbolic `DEV_BLK_READ_LANES`.

**To find the culprit (console, one boot each, never all at once):** add one of `ps5_unlend=1`, `lkl_vma_lock=1`, `lkl_park_fast=1`, `lkl_lend_once=1`, `blk_read_lanes=20` to `cmdline.extra` and boot at 4 GB; a boot that is killed inside 80 s names it (the manager's `terminated by signal 9` with `reason=none`).

