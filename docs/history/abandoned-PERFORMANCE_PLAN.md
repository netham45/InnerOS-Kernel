# Performance redesign plan: LKL external-user runtime

Status: this is a plan. Nothing in it has been run unless it cites a measured
artifact. It was written 2026-10-17.

Inputs:
- six subsystem reviews: transport (`PerfReviewTransport`), translator
  (`PerfReviewTranslator`), memory (`PerfReviewMemory`), lifecycle
  (`PerfReviewLifecycle`), kernel I/O (`PerfReviewKernelIO`) and fast paths
  (`PerfReviewFastPaths`);
- `artifacts/BLOCKER.md`, sections "PID1 boot time analysis", "Exec overhead",
  "Translation performance" and "Performance — exec attribution and first
  accepted fixes";
- `AGENTS.md`, `IMPLEMENTATION_PLAN.md` and `PS5_PLAN.md`.

Unmeasured statements are marked `[INFERENCE]` or `[estimate]`.

The user's mandate: many subsystems were built to be implementable, not fast,
and they were never meant to last. Replace them, with full rewrites where
needed. The targets are a multitasking Linux desktop on FreeBSD and, later, on
the PS5. The PS5 constraints are 16 KiB host pages, no `execve`, 510 threads
per process and about 6 GiB of memory.

### Review amendments (PerfPlanReview, 2026-10-17)

An independent review found ten blocking problems. Each one is fixed in place
by a block marked **Review amendment R*n***. These amendments override the
text they annotate. The review's evidence was gathered on the `ps5-p3`
worktree at `3209ca4`. The reviewer ran no builds and no VMs.

| ID | Blocking change | Where |
|---|---|---|
| R1 | Integrate in a clean worktree, freeze PS5 edits until P0.3, and record a PID1 baseline before the cutover | P0.1 |
| R2 | Complete the single-backend cutover before performance work | D13, P0.2 |
| R3 | A move-only proof that actually proves move-only | P0.3 |
| R4 | Replace the T1 per-process-driver interim with the kernel doorbell that P4 keeps | D1, P1.T |
| R5 | Correct lane start points, cross-owner edits and LKL patch numbering | P0, §7.2, §7.3 |
| R6 | Translator ↔ revocation ordering protocol, control-page ownership and lock order | D7, P1.X4, P2.X, §7.2 |
| R7 | A real page pin for asynchronous retirement | D9, P1.M, P2.L |
| R8 | Sleep legality: a debug-atomic-sleep CI profile and fail-closed bounded waits | D8, P4 |
| R9 | Restrict page-cache content identity to never-writably-mapped folios | D5, P2.X |
| R10 | PS5 boundary: G-PS5 is unavailable until it stops using `~/ps5_wayland`; no console probes without user permission | §5.1, §10 |

---

## 1. Where the time goes today

### 1.1 Measured state

The `perf` branch is unpublished. It contains `3e2de5f`, `ef48d82`, `98aa10e`,
`6d7a20c`, `219c91a` and `0937064`. The `ps5-p3` branch contains `6f53de5`,
`925f712` and `0ca13db`. Both branch from `9985068`.

| Metric | Value | Source |
|---|---:|---|
| Direct dynamic `/bin/true`, warm cache | 35.9 ms mean (it was 206 ms) | BLOCKER "Performance — exec attribution" |
| Direct static self-exec | 7.1 ms mean | same |
| `/bin/true` inside booted PID1 | unmeasured after the 4 KiB projection correction; the latest run failed before the timing probe (~930 ms is the stale pre-PerfFix/PerfXlate value) | `artifacts/ubuntu-pid1-acceptance/20261018T033704158754Z/` |
| Cross-process translation-cache hit rate | 99.0 % | BLOCKER "Translation performance" |
| Discovery stops per warm exec | 66 | same |
| Decode/emit calls per exec | 50.9 | same |
| LKL semaphore handoffs per 100 execs | 1.63 M (16.3 k per exec) | `LKL_SWITCH_PROFILE` |
| Timer-thread waits per 100 execs, against callbacks | 844 k waits for 781 callbacks | same |
| Supervisor samples in scheduler/idle and timer, before the cache | 13.4 % + 9.4 % | BLOCKER "Exec overhead" |
| Warm supervisor samples after the cache | `sha256_transform` 20.3 %, `record_cache_load` 9.0 %, `publish_code_batch` 8.0 %, `resolve_block` 7.1 %, `record_offset_compare` 3.7 % | BLOCKER "Translation performance" |
| PID1 SSH availability | `ssh.socket` listening at 184.953 s; `ssh.service` not reached/measured before the translation-fetch failure | `artifacts/ubuntu-pid1-acceptance/20261018T033704158754Z/run-1/guest-runtime.log` |
| PID1 window of 104 s | 9,974 discovery stops; 43.8 s discovery wall against 3.9 s decode/emit; 86.4 s owner-lock hold (legacy lock) | same |
| Exec retirement outliers | 9.98 s and 7.33 s, both just under `WORKER_BOOT_TIMEOUT_MS` = 10 s | same |
| Ext-user null-syscall latency | **unmeasured** (the legacy path is 550 µs) | BLOCKER:2581-2610 |

### 1.2 Causes, cross-checked between reviews

1. **Serial event detection and handling.**
   - In ext-user mode, `direct_control` is forced false (`worker_process.c:2292,4445`).
   - The event owner therefore round-robins `guest_worker_wait(...,1)` over the running processes. A timeout counts as progress, so the owner never sleeps.
   - Discovery and lifecycle finishes run inline on that thread.
   - Every event in the system queues behind every other. [INFERENCE, strong] This explains most of the 930 ms against the direct figure.
2. **Too many LKL entries per syscall.**
   - Each syscall does about 3 bind/unbind pairs and about 14 `lkl_cpu_get`. Several of the matching puts are rescheduling puts.
   - It also copies the 16 KiB xstate twice, does an O(N) `ext_sweep_reaped`, and calls `getenv` three times.
   - In addition there are at least 5 cross-thread handoffs: runner→owner, owner→driver, driver→owner, owner→runner, plus the RUNNING acknowledgement.
3. **LKL host scheduling churn.**
   - Every LKL task is a host thread, and the baton is passed with semaphores.
   - There is an `idle_host_task` hop on every idle cycle.
   - A fairness pass runs at every put.
   - The timer thread is condvar-based and is woken on every reprogram.
   - Together: 24.7 k host switches per exec and 22.8 % of supervisor CPU.
4. **Discovery is mostly waiting, not translating** (43.8 s of wall against 3.9 s of work).
   - Fetching an instruction takes the LKL CPU.
   - Cache hits are installed lazily, per thread and per process.
   - Translation domains are per thread, and a fork starts with an empty table.
5. **Native death is awaited inside critical sections.**
   - in the mm release notifier, with the LKL CPU held;
   - in exit commit, under `task_bind`;
   - on the event owner.
6. **Memory transactions are synchronous and per page.**
   - One host round trip per fault, with the LKL CPU held.
   - The `runner_mapping` registry is O(N).
   - The notifier issues whole-range UNMAPs, so fork makes the parent re-fault its whole working set.
   - Ops are applied one per ring request even though the ring can merge them.
7. **Fixed resource shapes.**

   | Resource | Size |
   |---|---|
   | translator, code memfd and island | one per thread, 256 MiB each |
   | control page | 1.1 MiB, fully memset |
   | `RUNNER_CONTROL_MAX_THREADS` | 64 |
   | host pthreads | one per Linux task, and one per kthread |

   These do not fit the PS5.

---

## 2. Target architecture

```mermaid
flowchart LR
  subgraph Worker["Native worker process (one per Linux mm)"]
    W1["Linux thread LWPs: translated code\n+ in-worker fast paths"]
    PL["projection-service LWP"]
  end
  subgraph Sup["Supervisor (constant thread count)"]
    EX["LKL executor thread\n(all LKL tasks are fibers;\nidle wait = timer)"]
    TP["translator pool (≤4)"]
    IO["I/O pool (2–4): block, console"]
    SL["host-socket readiness thread"]
    SP["spawner + reaper threads"]
  end
  W1 -- "control page (SPSC) + kernel doorbell" --> EX
  W1 -- "discovery events + translation doorbell" --> TP
  EX -- "REPLY_READY + MAP/UNMAP ops on ring" --> W1
  EX -- "revoke ops" --> PL
  TP -- "publish code + table entries,\nresume worker directly" --> W1
  IO -- "MPSC completion queue (IRQ)" --> EX
  SL -- "MPSC (IRQ)" --> EX
  SP -- "pooled workers / death notices" --> EX
```

**One LKL executor thread runs all Linux kernel code.**
- Linux tasks and kthreads are fibers: per-task stacks switched by a user-space register swap.
- There are no per-task host threads, no baton semaphores, no `task_bind`, no bind/unbind, no per-process `kernel_driver` threads and no event owner.

**Workers publish into their control page and ring a hint-only doorbell.**
- The executor drains every hinted channel on each wakeup.
- An event wakes the fiber of its Linux task.
- On return to user, that fiber runs the Linux exit work, writes regs and `xstate[0..size]` plus any projection ops into the control page, and publishes `REPLY_READY`.

**Anything that can block a host thread happens off the executor.** This covers:
- translation;
- spawn and reap;
- disk, console and network I/O.

Completions come back through an MPSC queue that the executor drains as IRQs.

**Memory.**
- The Linux mm stays authoritative.
- LKL emits a batched journal: installs, protects, replaces, unmaps.
- The supervisor applies the journal to a page-table-shaped projection table, which is its one host-side authority.
- Install ops ride on the faulting worker's resume.
- Revocations are batched per flush.

**Translation.**
- One translation domain per process.
- Code reaches its context through `%gs`.
- Fork shares the parent's code.
- Content-keyed records are installed eagerly when executable pages are projected.
- Later, shared read-only module images.
- Workers never hold writable code.

**Supervisor thread budget** (PS5 limit 510 per process):

| Thread | Count |
|---|---:|
| LKL executor | 1 |
| translator pool | ≤ 4 |
| I/O pool (block) | 2–4 |
| console writer | 1 |
| host-socket readiness | 1 |
| spawner + reaper | 2 |
| display/presenter (existing) | ≤ 4 |
| main/service | ≤ 2 |
| **Total** | **≤ 19, independent of the number of Linux tasks** |

Today the count is (kthreads + Linux tasks + processes + timer + idle).

---

## 3. Decisions

Where the six reviews conflict, the decision and its reason are recorded here.
Later phases implement these decisions, not the individual review proposals.

### D1. LKL execution model: a single executor thread with fibers

- **Adopted.** Transport §3a and kernel-I/O §3A agree on this, and so does lifecycle §E. All LKL tasks, kthreads included, become fibers on one dedicated executor thread.
  - A fiber has a kernel stack: 64 KiB with a 16 KiB guard (PS5 granule), demand-paged.
  - Switching is a hand-written x86-64 callee-saved register and stack swap. It is not `swapcontext`, which makes a signal-mask syscall.
- **Rejected: "any carrier holding the token runs kernel code"** (kernel-I/O §3A).
  - It keeps token handoffs between host threads.
  - It keeps per-host-thread TLS ambiguity (`task_key`).
  - It requires every carrier to be safe for arbitrary kernel code.
  - A single executor makes "exactly one host thread executes kernel code" a structural fact instead of a locking discipline, and makes host-thread identity checks trivial.
- **Rejected as end state: per-worker event-driven drivers** (lifecycle §D, transport M1). They still use one host thread per Linux process, and every LKL entry is still a cross-thread handoff.
  - They are **adopted as the P1 interim**, because the `direct_control` path already exists and is tested in legacy mode.
  - In the interim they remove the 1 ms round-robin poll and two handoffs per syscall now.
  - They are deleted in P4.

> **Review amendment R4 (blocking):** the "already exists and is tested in legacy mode" premise fails on three counts.
> - `direct_control` is computed as `!runtime->ext_user && …` (`worker_process.c:2292,4445`), so the ext-user path has never run it.
> - `driver_can_own_event` returns false whenever `LKL_CALL_ATTRIBUTION=1` (`:1492-1493`), and accepts only `ENTRY` and `SHARED_ACCESS` (`:1494-1510`). Discovery, FX and fault events are not driver-ownable today.
> - P0.2 removes the legacy mode, which takes the path's only coverage with it.
>
> Replace the interim with the D2 **kernel doorbell, consumed by the existing event owner** (P1.T, T1′). P4's executor consumes the same doorbell, so nothing is thrown away. Per-process event-driven drivers are no longer an interim. They return only if P0.5 shows that owner *handling*, not detection latency, dominates M-exec-pid1. In that case P0.2 must keep `direct_control` and ext-user coverage must be added for it before T1 lands.

- **Rejected: LKL on worker threads (Starnix style).** It would map kernel memory into guest-controlled processes.
- **Rejected: SMP LKL now.** LKL-CPU wait is 0.64 ms per exec and about 3.16 s of a 132 s PID1 run.
  - Revisit if executor busy stays above 60 % in desktop traces, or p99 executor queueing exceeds 1 ms after P4.

### D2. Event transport: SPSC control page, hint-only doorbells, asynchronous resume

- Each LWP's control page remains its mailbox.
- Two supervisor-wide doorbell pages are added: a **kernel doorbell** (executor) and a **translation doorbell** (translator pool). Each holds a sequence word, a `sleeping` flag and a ready-hint bitmap. The runner picks the doorbell by event kind.
- Workers can write the doorbells, so the supervisor treats them as hints only. It trusts only a CAS claim on the page's own state word, followed by a single validated snapshot.
- Resume is asynchronous: store `REPLY_READY`, wake if the waiter flag is set, return. The supervisor does not touch the page again until it sees `PARKED`.
- `WAKE` and `clock_gettime` are issued only when a waiter or tracing exists.
- Spinning is adaptive and bounded:
  - start at 2–5 µs and tune from measurement;
  - only the executor spins;
  - workers spin only when there are fewer runnable LWPs than CPUs;
  - spinning is never on every core (PS5 rule).

### D3. Syscall entry is one LKL entry per event

- `lkl_ext_user_run(handle, regs, xstate_in, xstate_out, size, &signals, &lifecycle)` replaces separate `begin`/`set_xstate`/`syscall`/`get_xstate`/`take_*`/`end` calls.
- xstate is copied at its actual size: 832 B on the PS5 instead of 16 KiB.
- The completion is written by the task's own return-to-user path (kernel-I/O §3A, transport §3a), so it does not matter which context finishes it.
- P2 lands this API on the current threading model. P4 calls it from the task's fiber.

### D4. Translation stays out of the worker, and off the event path

- **Adopted.** A translator pool runs in the supervisor and serves discovery and FX events directly from the translation doorbell.
  - Source bytes are read from LKL RAM through the projection table, using its physical address and generation, validated after the copy. No LKL CPU is taken.
  - Results are published into the process's domain, and the pool resumes the worker itself.
- **Rejected for now: in-worker JIT** (translator §3C).
  - The measured discovery cost is waiting and serialization (43.8 s of wall against 3.9 s of decode/emit). D4, D5 and D1 remove that without putting a writable code alias into guest-reachable address space.
  - Whether a PS5 payload may hold RW+RX aliases of one shm object is unknown.
  - Keeping workers free of writable code preserves the current W^X-across-processes property, and with it the plan's "no guest-originated native syscall" reasoning. That property is already weak, because guest stores can reach the RW context page [INFERENCE from the translator review], but this plan does not weaken it further.
  - **Revisit trigger:** after P4, warm discovery stops above 10 per exec, or cold application-start translation above 20 % of desktop app-start wall.

### D5. One translation domain per process, shared by fork, filled eagerly

- Steal the native GS base as the per-thread context pointer; emitted context references become `%gs:off`. One table, one code memfd and one decoder per vmspace. Per-thread state is only the context, the shadow stack and the stack.
- Fork shares the parent's code memfd read-only and clones the table metadata copy-on-write.
- When a page becomes projected executable in a process, eagerly install every cached record for that page's content.
  - This attacks the 66 stops per exec directly: 99 % of lookups already hit, but each hit costs a stop today.
- Content identity comes from LKL page-cache identity: (sb, inode, i_generation, index, folio write sequence).
  - SHA-256 runs only for persistence. It uses SHA-NI with a portable fallback; Zen 2 on the PS5 has SHA-NI.

> **Review amendment R9 (blocking):** page-cache identity is not content identity once any writable native mapping can exist.
> - Native stores through a projected writable `MAP_SHARED` file page never enter LKL.
> - Linux has no "folio write sequence"; it would be a new counter.
>
> Rule:
> - The identity key may stand in for a content hash only for folios with `!mapping_writably_mapped()` and no native-W projection anywhere (I2).
> - The new per-folio sequence must be bumped on every LKL write path: `write_begin`, `page_mkwrite`, truncate/punch, DIO invalidation and `access_process_vm` writes.
> - Every other executable page keeps the current-bytes hash (I6).
> - The translator cannot enter LKL, so the executor captures the identity at MAP time into the projection leaf (D7). It is never looked up by the translator.

- Persisted records are authenticated by HMAC under a supervisor-private key. Loading becomes mmap plus a check, not regeneration.
- Shared position-independent module images (translator §3D, lifecycle §F) come later, in P5. They are justified by memory pressure and by the cost of the second process, and they need a VA-reservation design first.

### D6. Dispatcher redesign

Adopt translator §3A:
- a flag-free hit path that saves only the registers it uses;
- direct JMP and CALL become linkable (CALL pushes the guest return address);
- RET is predicted by a per-thread shadow stack, used only as a predictor;
- indirect branches use per-site monomorphic inline caches;
- the full save/restore runs only on a miss, a syscall or a trap.

Delete from the hot path the `check_memory` range loops, the canary, the `incq` counters and the phase stores. Phase becomes classification of dispatcher code by PC range.

### D7. One host-side projection authority

The memory review's journal v2 and radix projection table are adopted. They also serve the translator's "per-vm executable map" (§3C/F). There is one structure.

**LKL side** (`ext_user/mm.c`):
- capture installs at `update_mmu_cache_range`, including fault-around;
- honour PROTECT;
- add REPLACE;
- on overflow, drain the queue instead of collapsing it into one span;
- never queue whole-VMA notifier ranges;
- issue no ops once the mm is dying.

**Host side:**
- One radix table per external mm. Each 4 KiB leaf holds phys, prot, present, an exec-source bit and a "translated" bit.
- It replaces the `runner_mapping` registry and `accessible_prefix`.
- It also replaces the storage of the PS5 16 KiB block table. EMPTY/DIRECT/MIXED become a computed view over four leaves.
- A read-only mirror for workers, covering only exec and MIXED state, is published behind a seqlock.
- The translator reads the same table.

> **Review amendment R6 (blocking):** the projection table is written on the LKL side and read concurrently by translator threads (P2.X onward), and P1.X4 makes revocations skip stops based on the translated bit. Both need this ordering, written into the D7 contract before P1.X4 lands:
> - **Translator:** set the leaf's translated bit (seq_cst) → read the leaf generation → copy the bytes → re-read the generation → publish under the domain publication lock, rejecting the publication if any source generation changed.
> - **Revoker:** bump the generation and clear or modify the leaf → read the translated bit → if it is set, stop and invalidate under the same domain lock.
> - With this order, either the revoker sees the bit or the translator sees the new generation.
> - Radix nodes and leaves read without a lock are reclaimed by epoch or RCU. They are never `free`d while a translator may be walking them.

### D8. Revocation waits may sleep only in blockable contexts

The transport review proposes that every revoke becomes a fiber sleep (§3f). That is unsafe as stated. With UP LKL and NO_PREEMPT, spinlocks compile away. A fiber that sleeps inside `ptep_clear_flush` under the page-table lock would let another fiber mutate the same page tables.

Rule:
- From a blockable context, the revoking fiber sleeps on a completion and the executor keeps running. Blockable means `mmu_notifier_range_blockable(range)`, or the explicit munmap/mprotect/exit_mmap flush points outside the page-table lock.
- In atomic context, the executor waits synchronously, bounded, for the projection LWP's acknowledgement. This covers PTE-hook flushes under the page-table lock, COW REPLACE, and reclaim `try_to_unmap`.
- Atomic-context waits are counted and kept rare and short. P0 measures them by call site.

> **Review amendment R8 (blocking):**
> - **The kernel cannot detect an illegal sleep today.** The effective LKL configuration is `PREEMPT_NONE`, `TINY_RCU`, and `# CONFIG_DEBUG_ATOMIC_SLEEP is not set` (`artifacts/lkl-systemd/effective-lkl.config:75,91,1899`). So `PREEMPT_COUNT` is off and `might_sleep()` cannot detect atomic context. Under Tiny RCU every context switch is a quiescent state, so a fiber sleeping inside `rcu_read_lock()` is a use-after-free, not merely a stall.
> - **D8 covers every new sleep point.** That includes the D8 revocation sleeps and every P4 blocking-call conversion: any host wait that becomes a fiber sleep.
>   - Each such point calls `might_sleep()`.
>   - A CI LKL profile with `CONFIG_DEBUG_ATOMIC_SLEEP=y`, plus `PROVE_RCU` if LKL builds it, runs G-mm and G-life in P2.M and P4.
>   - Sleep points are classified by call site, never by a runtime `preemptible()` test.
> - **When a bounded atomic-context wait expires, it fails closed.**
>   - The supervisor sends `SIGKILL` to the worker and takes a folio reference on every PFN in the unacknowledged range.
>   - The reaper drops those references after native death.
>   - The flush never returns into `folio_put` with a PFN that may still be mapped (I2).
>   - The bound and the expiry count are recorded by call site.

### D9. Lifecycle

- **Asynchronous retirement.**
  - The release notifier only enqueues.
  - The mm's physical pages stay pinned until the *earlier* of two events: the runner's munmap acknowledgement of the guest range (the same trust as every revocation today) or native death seen by the reaper.
  - This combines lifecycle §A with memory §3 (teardown).

> **Review amendment R7 (blocking):** `mmgrab` pins the `mm_struct`, not its pages.
> - Today the release notifier sets `dying`, and `dying` suppresses every later projection op (`ext_user/mm.c:416-418,443`). The notifier runs at the start of `exit_mmap`, before `unmap_vmas` and `tlb_finish_mmu` free the pages.
> - Today's synchronous retire is therefore the *only* thing that keeps a still-running worker from touching freed PFNs. An enqueue-only notifier with an `mmgrab` pin reuses natively mapped PFNs: a cross-process use-after-free.
>
> The pin must prevent the frees. Use one of:
> - (a) **Preferred.** The native projection holds an `mmget` (mm_users) reference from attach. The reaper drops it with `mmput` (an executor request after P4) after the munmap acknowledgement or native death. `exit_mmap` then runs only after the native side is gone, and the release notifier has nothing to wait for.
>   - Retirement can no longer be triggered by the release notifier, because it cannot fire while this reference is held. It is triggered instead when the last Linux task detaches from the mm: the exit-commit and exec lifecycle events the supervisor already receives.
>   - The Linux-visible delay must be tested: busy unmount, executable and file-reference lifetime, and the PID1 halt order in IMPLEMENTATION_PLAN "Reference-backend retirement and worker-process split".
> - (b) At release, take a folio reference on every PFN the host records as natively present, and drop them at acknowledgement or death.
>
> P1.M's "no appends once `dying`" is safe only while release remains synchronous; it is safe after P2.L only together with (a) or (b).

- **Pre-warmed worker pool** with the projection LWP already created; **`pdfork` zygote**; reaping by procdesc.
- **Exec re-images the leader in place.** Exec from vfork or a non-leader thread takes a pool worker.
- Spawn, kill and reap never run on the executor.

### D10. Fast paths

- A per-thread **eligibility word**, written by LKL and mapped without write permission in the worker. It is clear when the task has a seccomp filter (until a cBPF export exists), ptrace, audit, a pending signal or notify-resume, or is freezing.
- In-worker handlers:
  - raw `clock_gettime`/`gettimeofday`/`time` against the projected vvar;
  - the identity page (pid family, uid family, with a seqlock generation);
  - `sched_yield` as a native yield.
- A **native per-mm private-futex domain**, only after P0/P5 measurements show futex share in desktop traces. P4 already removes the "one pinned host thread per blocked waiter" motivation.
- **Topology:** expose N logical CPUs at the ABI boundary (`sched_getaffinity`, sysfs online/possible, `/proc/cpuinfo`, getcpu from native `RDPID`/`TSC_AUX`) while LKL stays UP internally. `rseq` returns ENOSYS until real CPU ids exist. If `CONFIG_RSEQ` is enabled today, this is a correctness fix in P1.

### D11. Nothing blocks the CPU owner on host I/O

- The timer becomes kqueue `EVFILT_TIMER` in P1, then is folded into the executor's idle wait in P4.
- Block I/O moves to a pool with `FLUSH`, `SEG_MAX` and queue depth. `FLUSH` is a correctness fix in P1.
- Console output goes through a ring and a writer thread, with 64 KiB chunks.
- Host-socket readiness batches kqueue events before waking LKL waiters.

### D12. Measurement and configuration are one subsystem

- All `LKL_*` attribution knobs are read once into a `perf_config`: environment on FreeBSD, `/data/lkl/config` on the PS5 (PS5_PLAN §12).
- Counters are compiled in and cost at most one predictable branch when disabled.
- `getenv` is removed from every hot path.

### D13. Legacy cutover complete

- External-user parity passed 48/48 cases and 62/62 fixtures
  (`artifacts/ps5-p2-zygote-parity-final.json`).
- The deprecated syscall-substitution backend, legacy syscall dispatcher,
  generated bridge, selector, and reference-only gates are deleted before the
  performance rewrite.
- `src/lkl/worker_threads.c` and `worker_futex.c` remain because the
  external-thread-group path links them.
- The clock-page fastcall remains translated-path infrastructure; it reduces
  `clock_gettime` from tens of microseconds to sub-microsecond latency.

### Conflict ledger

| Conflict | Proposals | Decision |
|---|---|---|
| Who runs LKL code | fiber executor (T) / carriers + MPSC (K) / 1:1 drivers then M:N (L) | D1: single executor with fibers; 1:1 drivers as P1 interim only |
| Where translation runs | in-worker JIT (X) / translator pool (T) / shared RO cache (L) | D4+D5: supervisor pool off the event path, per-process domain, eager install, shared images later |
| Executable map vs projection table | per-vm exec map (X) / radix table (M) / PS5 block table (Ps5Projection) | D7: one radix table; exec map and 16 K blocks are views of it |
| Revoke waits | fiber sleep (T) / synchronous (today) | D8: sleep only in blockable contexts |
| Teardown | pin until death (L) / sync munmap then async kill (M) | D9: pin released at the earlier of munmap acknowledgement or death |
| Futex | native domain (F) / fibers remove pinned threads (K, T) | D10: fibers first (P4); native domain only if measured share justifies it (P5) |
| uaccess software TLB | memory §F and fast paths §F | one implementation, memory lane, P3 |
| Timer | kqueue (K-B) / executor idle wait (K-A) | kqueue in P1, folded into executor in P4 |

---

## 4. Global invariants

Every phase preserves these. A violation is a release blocker, not a
performance trade-off.

- **I1 — Linux semantics are authoritative.**
  - PIDs, threads, wait, signals, procfs, cgroups, namespaces, seccomp and exec are LKL's.
  - Every mediated syscall enters `lkl_ext_user_syscall`/`_run` through the x86-64 table.
  - Every slow-path entry runs the seccomp, ptrace and audit hooks, and runs signal delivery on return to user.
- **I2 — the mm is authoritative.** These rules are always true:
  - native prot ⊆ PTE prot ∩ VMA prot;
  - installs may lag but never lead;
  - no native mapping references a PFN once Linux can free it, so revocations complete before `tlb_finish_mmu`/`folio_put`;
  - native W is never granted for a `!pte_write` PTE;
  - PFN replacement is atomic.
- **I3 — revocation is scoped.** Revocations stop only the workers projecting that mm, and only when the range intersects translated-source or MIXED blocks. There is no global projection barrier.
- **I4 — trust.** The supervisor never trusts memory a worker can write, except as a single validated snapshot. Doorbells are hints. A runner acknowledgement has the same trust level as today's revocation acknowledgements.
- **I5 — no stall under the LKL CPU.**
  - Before P4: no supervisor thread waits on a worker, on native death or on host I/O while it holds the LKL CPU.
  - After P4: the executor makes no host call that can block for an unbounded time. The only exception is the D8 atomic-context acknowledgement, which is bounded and counted.
- **I6 — code integrity.**
  - W^X holds per mapping, and workers never map writable code.
  - Translated code is produced only from content-authenticated bytes.
  - Guest bytes never execute natively without translation.
  - Guest bytes never produce a native `syscall`.
  - Guest PROT_EXEC is checked at fetch.
  - CPUID filtering is preserved.
- **I7 — precise state.** Guest PC and registers are precise at every native fault and asynchronous stop. The shadow stack and inline caches are predictors only.
- **I8 — fast paths are invisible to Linux.** A fast path is either a pure read of state LKL has published or an operation Linux cannot observe. It runs only while eligible. A guest memory fault inside a fast path returns FALLBACK, never `-EFAULT`. Fast-path calls are folded into rusage and syscall accounting.
- **I9 — process creation (PS5).** The supervisor never forks; only the zygote forks. Nothing depends on `execve`, `ptrace`, `PROC_PDEATHSIG_CTL` or `getppid`.
- **I10 — PS5 resource limits.**
  - Every native mmap/mprotect/munmap is 16 KiB-aligned.
  - No permission widening, and no native EXEC on source pages.
  - VA below `0xff00000000`.
  - Supervisor and worker threads stay within budget (≤ 510; EAGAIN, not a crash).
  - Memory within about 6 GiB.
  - No busy-waiting on every core.
- **I11 — exit and memory reuse.** Exit status and zombie visibility do not depend on native death. Page reuse does (D9).
- **I12 — `host/freebsd` boundary.** Native platform details stay under `host/freebsd`. PS5 differences are a build profile of the same code.

---

## 5. Gates and metrics used by every phase

### 5.1 Test gate sets

All gate sets run on the FreeBSD 14 VM normal build. Any phase touching native
mappings, threads, spawn or xstate also runs under the PS5 emulation profile
(PS5_PLAN "Testing strategy", level 2).

| Gate | Contents |
|---|---|
| **G-parity** | `gmake ext-user-parity` (48 cases / 62 fixtures, `scripts/run-ext-user-parity.py`). PASS requires every case at status 0, complete coverage, a stable fingerprint, and a trace proving external-user entry. |
| **G-life** | `probe-ext-user-lifecycle`, `probe-translation-lifecycle-stress` (12 translated rounds), `probe-ext-user-thread-lifetime` (73/73), `probe-ext-user-thread-signals`, `probe-ext-user-thread-exec-fork`, `probe-ext-user-spawn-vfork`, `probe-ext-user-vfork-pause-exec` (50 iterations), `probe-ext-user-pause-state`, `probe-ext-user-sigchld-suspend`, `probe-ext-user-nested-clone3`, `probe-ext-user-real-threads` |
| **G-mm** | `probe-ext-user-mm`, `probe-ext-user-reclaim-refault`, `probe-ext-user-cross-process-read`, `probe-revoke-concurrency-stress`, `probe-shared-page-concurrency`, `probe-read-coherence`, `probe-ext-user-island-map-fixed`, a PID1 boot excerpt with `LKL_NATIVE_MAP_INVARIANT=1`, and `fixtures/ext_user_projection_16k.c` under the PS5 profile |
| **G-xlate** | `probe-isa-runtime`, `probe-translation-faults`, `probe-translation-fxstate`, `probe-translation-record-cache`, `probe-translation-cache-lifecycle`, `probe-signal-matrix`, `probe-decoder-reuse`, `probe-ubuntu-isa-census` |
| **G-abi** | `probe-futex-abi`, `probe-poll-abi`, `probe-socket-abi`, `probe-time-abi`, `probe-ext-user-vdso`, `probe-seccomp-namespaces-abi`, `probe-task-metadata`, `probe-thread-abi`, `probe-procfs-abi` |
| **G-PS5** | `gmake ps5-cross-census` (0 failures), plus the G-life/G-mm subsets under the PS5 profile, plus the thread-cap and alignment trace checks |
| **G-perf** | `gmake perf-suite` (P0, §6) on the fixed perf slot; compared against `artifacts/perf/baseline.json` |
| **G-PID1** | `scripts/run-ubuntu-pid1-acceptance.py` on slot C (exact command in BLOCKER "PID1 SSH integration state"), plus `scripts/pid1-timeline.py` (P0) |
| **G-desktop** | `probe-ubuntu-desktop` (E) and `probe-ubuntu-drm-desktop` (G), with the exact commands in BLOCKER "Desktop pause" |

> **Review amendment R2c (blocking) — gate definitions after the cutover.** As defined today, G-abi, and every G-life/G-mm/G-xlate target that runs `syscall-bridge`, the legacy dispatcher or a `reference` half, cannot run after P0.2. P0.2 migrates each such Makefile target to an ext-user-only invocation (or to its `scripts/run-ext-user-parity.py` case) in the same change and records the old-to-new mapping in IMPLEMENTATION_PLAN "Migration, parity and deletion". A gate that still names a deleted path is a P0.2 failure, not a skipped check.
>
> **Review amendment R10 (blocking) — PS5 boundary (user rule, PS5_PLAN "Repository and console boundaries").**
> - `gmake ps5-cross-census` runs `$(PS5_WAYLAND_ROOT)/env/run` and links `$(PS5_WAYLAND_ROOT)/build/ps5/runtime/libps5compat.a` (`Makefile:22-51`). That is now forbidden.
> - G-PS5, the PS5 emulation profile runs and every P0 gate naming `ps5-cross-census` (P0.2, P0.3) are unavailable until the census and profile use only the in-repo copies (`ps5/from-ps5_wayland/`, `3209ca4`) and never write into `~/ps5_wayland`.
> - That conversion is a P0 item owned by the integration owner, and it precedes P0.2.
> - No PS5 console action happens without the user's explicit permission. That includes the GS-base, RW+RX-alias, `pdfork`, `EVFILT_PROCDESC` and `EVFILT_TIMER` probes in §10 and P3.X/P3.L.
> - Until permission is given, each PS5 design proceeds on its stated fallback: the per-thread code alias, SIGCHLD auto-reap, and relative timers.

### 5.2 Metrics

The metrics are defined once here, all produced by the P0 tooling. Every exit
criterion below refers to them.

| ID | Metric | Today |
|---|---|---|
| M-exec-d | Direct dynamic `/bin/true` mean / p95 (100 iterations, warm cache) | 35.9 / 48.4 ms |
| M-exec-s | Direct static self-exec mean | 7.1 ms |
| M-exec-pid1 | `/bin/true` mean inside booted PID1, 100 iterations, run over the acceptance SSH session after `ssh.service` | unmeasured after the 4 KiB projection correction; ~930 ms is stale |
| M-null | Ext-user `getpid` round trip p50 / p99 (100 k calls) | unmeasured |
| M-nscale | M-null p50 with 40 busy background workers ÷ M-null p50 with 0 | unmeasured |
| M-disc | Discovery stops per warm exec | 66 |
| M-disc-svc | Discovery service time per stop p50 (publish→resume) | ~4.4 ms in PID1 (stale) |
| M-sw | Host voluntary switches per mediated event, supervisor + worker | ~24.7 k per exec (≈700 per event) |
| M-sem | LKL semaphore handoffs per exec | 16.3 k |
| M-timer | Timer wakeups ÷ timer callbacks | 1,081 |
| M-entry | LKL CPU acquisitions and bind pairs per mediated syscall | ~14 / 3 (from code) |
| M-busy | LKL CPU (later executor) busy % over the PID1 boot and over desktop runs | unmeasured |
| M-fault | Fault latency breakdown p50; Linux faults per exec; projection transactions per fork, COW and munmap | unmeasured / 125.8 native minor faults per dynamic exec / ≥1 per VMA / 3 / 2 |
| M-thr | Supervisor host threads with 1,000 Linux tasks; supervisor bytes per Linux thread | ≥ 1,000 [from code: one host thread per Linux task plus kthreads; unmeasured] / ~6–10 MiB + 256 MiB VA |
| M-disp | `fib(30)` and virtual-call-loop slowdown against native-on-same-host; full-dispatcher exits per 1 k guest instructions | unmeasured |
| M-ssh | PID1 `ssh.service` started (Linux monotonic), plus its runtime-attributable share from the timeline tool | `ssh.socket` at 184.953 s; `ssh.service` unmeasured because run `20261018T033704158754Z` failed at 251.531 s |

**PID1 boot targets** apply to the *runtime-attributable* critical path. That
is the time critical-path processes spend runnable but not running guest code:
- waiting for claim;
- waiting for the LKL CPU or the executor;
- in discovery;
- in fault handling;
- in spawn/retire.

The timeline tool separates this from guest-side waits, such as pollinate's
153 s of wall for 2.8 s of CPU if that turns out to be a network timeout. Stock
units are never masked and timeouts are never extended (BLOCKER "PID1 SSH
integration state").

**Measurement protocol:**
- one fixed slot (H) with a fixed VM configuration;
- three runs, reporting mean, p50, p95 and the run-to-run spread;
- a change counts as an improvement only beyond the spread.

---

## 6. Phases

```mermaid
flowchart TD
  P0["P0 Foundation: integrate, legacy cutover,\nmechanical splits, measurement"] --> P1
  P1["P1 Cheap high-confidence wins\n(lanes K T X D L M F in parallel)"] --> P2
  P2["P2 One entry per event · async retire ·\njournal v2 batching · fetch w/o LKL CPU ·\neager install · I/O off CPU"] --> P3
  P2 --> P4
  P3["P3 Rewrites in parallel: projection table +\nuaccess TLB (M) · per-process domain +\nfast decoder (X) · dispatcher (D) · pool +\nre-image + thread scaling (L) · fast-path plumbing (F)"] --> P5
  P4["P4 Executor: fibers + doorbells +\ntranslator pool; delete drivers/owner/task_bind"] --> P5
  P5["P5 Scale: shared images/AOT (X) · reservations\n+ PS5 DIRECT/MIXED (M) · futex domain (F) ·\nRAM/net/topology (K,F)"] --> P6
  P6["P6 Acceptance: PID1 ×2, desktop, flags removed"]
```

P3 and P4 run concurrently: P3 lanes M, X, D, L and F, alongside the merged
executor lane E. Inside each phase, lanes are independent unless stated
otherwise.

### P0 — Foundation

**Goal:** one integrated base, one transport, small files that lanes can own
without colliding, and the missing data. The measurement work (P0.4) does
**not** block the P1 work of lanes K, X and D, whose metrics already exist
(`LKL_SWITCH_PROFILE`, `probe-exec-performance`, `LKL_TRANSLATION_PROFILE`).
Lanes T, L, M and F start P1 after P0.3.

> **Review amendment R5 — lane start points.** The cutover retains the
> translated clock fastcall in `translation_emit.c`, `runner_trampoline.c`, and
> `src/lkl/time_page.c`; later performance lanes build on that plumbing.
>
> Corrected start points:
> - **After P0.1:** K1–K3 and K5; X1–X3; D1, plus D2 limited to `translation_dispatch.{S,c}`.
> - **After P0.3:** K4, X4 and D2's pause classification.
> - **After the P0.4 counter hooks land:** T, L, M and F.

**P0.1 Integration** (integration owner)
- Wait for `Ps5Projection` to land its in-flight projection commit.
- Create `perf-next` from the `ps5-p3` tip and merge `perf`.
- Carry `patches/lkl/pending/0101-ps5-16k-projection.patch` exactly as the P3 owner promotes it.
- Build. Run G-parity, G-life and `probe-exec-performance`.
- Record baseline numbers in `artifacts/perf/baseline-pre-cutover.json`.

> **Review amendment R1 (blocking) — integration hygiene and the pre-cutover baseline.**
> - **Use a separate worktree.** The `ps5-p3` worktree has uncommitted edits: `PS5_PLAN.md`, `README.md`, both desktop probe scripts, `ps5-cross-census.sh` and `summarize-performance.py`. It also has untracked `fixtures/exec_microbenchmark.c` and `scripts/probe-exec-performance.sh`. `perf` adds both untracked files, and the probe script differs from `perf`'s copy. Do the merge in a separate worktree from committed tips only. The owners of the dirty files commit or hand them over first (AGENTS: preserve uncommitted work). The `ps5-p3` tip is now `3209ca4`.
> - **Freeze PS5 edits.** From P0.1 until P0.3 lands, the PS5 lane makes no edits to `worker.c`, `control_page.{c,h}`, `runner_trampoline.c` or `ext_user/mm.c`. The remaining PS5_PLAN P3 work is handed to lane M (P5.M).
> - **Record a PID1 baseline now.** `artifacts/perf/baseline-pre-cutover.json` must also contain one G-PID1 boot and one 100-iteration `exec_microbenchmark` inside PID1. Use only existing switches: `LKL_TRANSPORT_PHASES`, `LKL_EVENT_LATENCY`, `LKL_SWITCH_PROFILE`, `LKL_EXEC_ATTRIBUTION` and `LKL_PROCESS_TIMELINE`. Otherwise the cutover and the split land with no PID1 number to regress against: P0.5's baseline is taken after them.

**P0.2 Legacy cutover** (completed)
- Moved external-console and clock-page code needed by the translated runtime
  into `src/lkl`.
- Deleted the old syscall dispatcher, generated bridge, selector, native
  debugger backend, and reference-only harness legs.
- Retained `worker_threads.c`, `worker_futex.c`, and the clock fastcall because
  the external-user runtime links or executes them.
- External-user execution and the control-page transport are unconditional.
- Gates: translated parity, lifecycle, ABI, PS5 cross census, and performance.


**P0.3 Move-only splits.** Zero behaviour change, landed while no other lane edits these files.
- `src/lkl/worker_process.c` is split as specified in IMPLEMENTATION_PLAN "Control-page cutover and worker-process split":
  - `worker_process.c`: construction, event loop, shutdown
  - `worker_process_driver.c`: bind/unbind, driver jobs, completion, signals
  - `worker_process_lifecycle.c`
  - `worker_process_revoke.c`
  - `worker_process_trace.c`
  - `worker_process_internal.h`
- `host/freebsd/worker.c` (13.7 k lines) is split behind a new `worker_internal.h`:
  - `worker.c`: core, wait, pause, resume, CPU/xstate, `guest_worker_wait`/`resume`/`reply`
  - `worker_spawn.c`: spawn, spawn_external, clone, spawn_external_thread, exit/kill/retire, zygote glue
  - `worker_projection.c`: `guest_worker_vm_project`, the registry, map/unmap/protect/map_shared/remap/advise/lock, accessible, copy_from/to, mincore, snapshots, shared aliases/revoke
  - `worker_translation.c`: instruction fetch, translation reservation/overlap/relocation, invalidation glue
  - `worker_trace.c`: transport latency, attribution
- `host/freebsd/runner_trampoline.c` is split into:
  - `runner_trampoline.c`: publish/service loop/resume/fault and pause handlers
  - `runner_projection.c`: projection service LWP and op apply
  - `runner_fastcall.c`: the fastcall entry
- **Gate:** the move-only matrix. Build both profiles, G-parity, `ps5-cross-census`, and `git diff --stat` showing moves only.

> **Review amendment R3 (blocking):** `git diff --stat` cannot show that a change is move-only. The gate instead compares every function definition before and after the split, for example with `clang -Xclang -ast-dump` or a ctags-extracted body hash. Bodies must be byte-identical apart from the added `static`/extern linkage, `#include` lines and the new internal headers. The comparison script and its output are committed with P0.3.

**P0.4 Measurement infrastructure** (lane P)
- `perf_config`: D12, read once. Delete per-call `getenv` (`worker_process.c:396,1724,560`; `control_page.c:295-296`).
- **Per-syscall-number histograms.** Replace the scalar `runtime->result->calls` (`worker_process.c:3871`) with an array of `[nr] {count, e2e_ns, lkl_ns, cpu_wait_ns, log2 latency buckets}`.
  - e2e runs from the runner publish timestamp, taken only when enabled, to the runner's RUNNING state.
  - Emitted per process at exit and as a run total.
- **Event decomposition** for each event kind (syscall, fault, discovery, FX, pause, lifecycle):
  - publish→claim
  - claim→LKL entry, with CPU wait separated
  - LKL run
  - LKL exit→reply publish
  - reply→runner RUNNING

  This unifies `LKL_EVENT_LATENCY` and `LKL_TRANSPORT_PHASES`.
- **Fault counters, per mm.**
  - Linux faults by class: native first touch, COW, fault-around.
  - Projection transactions; ops and stops per transaction.
  - Atomic-context against blockable revocation waits, with call site (D8).
  - Fault latency split: signal→event, event→LKL, LKL fault, project, resume.
  - `mapping_count`; FreeBSD vm_map entry count (sampled `kinfo_vmentry`); uaccess page walks per syscall (LKL counter).
- **LKL CPU busy %.** Extend patch 0110 with:
  - token hold ns, acquisitions and contended acquisitions;
  - handoffs by reason (exit fairness, block, IRQ, idle);
  - idle entries; timer reprograms by caller;
  - the count, ns and maximum of host calls made while holding the token, with the slowest call sites logged (the input for P4's blocking-call census).
- **Per-process wait attribution.** Split each Linux process's wall into: native guest running, waiting for claim, waiting for the LKL CPU, in LKL, blocked in Linux (sleeping), discovery, fault, and spawn/retire.
- **Thread census.** Sample the supervisor and worker thread counts once per second, plus voluntary switches per thread.
- **`scripts/pid1-timeline.py`.** Join `guest-runtime.log` systemd records with the per-process records on Linux monotonic time.
  - Outputs: the critical chain to `ssh.service`; wall, CPU and runtime-attributable time per unit; each gap classified as runtime-bound or guest-wait; per-second executor busy %.
  - Writes JSON and a text table, and becomes part of G-PID1.
- **New fixtures**, as `fixtures/perf_*.c` built through the existing fixture pipeline:
  - `perf_syscall`: getpid/gettid/getuid/raw `clock_gettime`/`sched_yield`, 100 k each
  - `perf_nscale` harness: perf_syscall with 0/10/40 compute-loop workers
  - `perf_futex_pingpong`: 2 threads
  - `perf_pipe_pingpong`: 2 processes
  - `perf_fork_touch`: N MB; fork; child exits; parent re-reads, then re-writes
  - `perf_mmap_churn`: 1 GiB reserve/munmap; `madvise(DONTNEED)` re-touch
  - `perf_first_touch_mt`: 16 threads
  - `perf_fault_scale`: fault cost at 1 k / 10 k / 100 k resident pages
  - `perf_getdents`: 10 k entries
  - `perf_thread_create`: 1,000 create/join; 200 and 500 concurrent
  - `perf_dispatch`: fib(30), virtual-call loop, switch jump table, longjmp/exception-heavy loop
  - `perf_identical_threads`: N threads running the same code
  - `perf_fsync`: proves host `fsync`/`fdatasync` is reached
  - `perf_stdout`: one 64 KiB write
  - `perf_exec_loop`: a reusable exec_microbenchmark for in-PID1 use

  Native-Linux numbers for the same fixtures, from the reference Linux machine, are context only, never a gate.
- **`scripts/perf-suite.py` + `gmake perf-suite`.** Runs the fixed suite on slot H, writes `artifacts/perf/<sha>/*.json`, and diffs against `artifacts/perf/baseline.json` with per-metric thresholds.

> **Review amendment R5b (blocking):** no counter or trace switch may change the control path. Today `LKL_CALL_ATTRIBUTION=1` makes `driver_can_own_event` refuse every event (`worker_process.c:1492-1493`), so attributed runs measure a different routing. P0.4 removes that gate. It also checks that each perf-suite metric is the same, within the spread, with attribution on and off.

**P0.5 Baseline.** Run `perf-suite`, one PID1 boot with full attribution plus the timeline, and one `perf_exec_loop` inside PID1. Commit `artifacts/perf/baseline.json` and a BLOCKER section. These open questions must be answered with numbers:
- ext-user M-null and M-nscale;
- how much of M-exec-pid1 is poll latency, and how much is discovery serialization;
- M-busy;
- the origin of the remaining ~530 voluntary switches per warm child (BLOCKER "Translation performance");
- Linux faults per exec and fault latency;
- atomic-context revoke frequency;
- the per-syscall-number distribution of the PID1 boot;
- zero ext-user use of the bounce slots.

**P0 exit criteria**
- Counters present.
- `probe-exec-performance` with all counters disabled within 2 % of P0.1.
- Baseline committed.
- Every open question above answered.
- G-parity green on the cut-over base.

**Expected gain:** none; this is the enabling phase. The cutover removes
legacy branches from the hot path, which should be measurable as a small M-null
improvement.

### P1 — Cheap, high-confidence wins

**Goal:** remove the measured waste that needs no architectural change. Each
item is one small commit with its own before/after numbers.

**P1.K — LKL host scheduling and timer** (patches `0112`–`0119`)

| Change | Where | Expected gain and basis |
|---|---|---|
| **K1** Replace the condvar timer thread with kqueue `EVFILT_TIMER` (`NOTE_NSECONDS`). The caller re-arms through a `kevent()` changelist and never wakes the waiter. Skip the re-arm when the new deadline is not earlier than the armed one (firing early is safe: `hrtimer_interrupt` reprograms). PS5: FreeBSD 11 has no `NOTE_ABSTIME`, so use relative deadlines. | `tools/lkl/lib/posix-host.c` `timer_alloc`/`timer_set_oneshot`/`timer_free` (patch 0005 code) | M-timer 1,081 → ≤ 1.2; −8.4 k wakes per exec; most of the 9.4 % timer bucket |
| **K2** Delete `idle_host_task`. The swapper parks the `lkl_run_kernel` thread inside `arch_cpu_idle` while it is logically current: one wake per idle cycle instead of two. | `arch/lkl/kernel/syscalls.c` (`idle_host_task_loop`, `wakeup_idle_host_task`), `cpu.c:216-234` | Swapper/idle pairs ~8.1 k → < 100 per exec; most of the 13.4 % scheduler/idle bucket; [INFERENCE] 5–10 ms per exec |
| **K3** Preserve the external-task unbind fairness pass. Patch `0111`'s unconditional `lkl_cpu_put_external()` substitution is rejected: after a vfork child completed, the newly runnable parent remained stopped in syscall 58; systemd's generator manager timed out and surfaced `EPROTO`. A future optimization must be task-aware and must keep both the vfork x50 gates and stock PID1 generator execution green. | `cpu.c`, `entry.c`, `external_tasks.c:2962` | Correctness constraint; no switch reduction is accepted from skipping the required reschedule |
| **K4** Quiet console: `loglevel=4` outside diagnostics, and an external-console chunk of 64 KiB instead of 256 B. | `src/lkl/console_bridge.c`, `external_tasks.c:66`, cmdline in `lkl_ubuntu_runtime.c` | A 64 KiB write: 256 → 1 host writes |
| **K5** Correctness: advertise `VIRTIO_BLK_F_FLUSH` and map it to `fdatasync` (`fsync` on the PS5). | `tools/lkl/lib/virtio_blk.c`, `src/lkl/image.c`, `host/freebsd/lkl_image_file.c` (`freebsd_lkl_image_file_flush`) | Guest `fsync` currently never reaches the host |

**P1.T — Event detection and redundant entries** (lane T)

| Change | Where | Expected gain and basis |
|---|---|---|
| **T1** Interim per-process event-driven drivers. Set `direct_control` for ext-user. The driver blocks on its own control page with a long deadline and uses kqueue `NOTE_EXIT` for liveness. Discovery, FX and fault events are handled on the driver. Lifecycle events still go to the owner (`driver_can_own_event`). The owner blocks on process events; a timeout is no longer progress. Delete the ext-user round-robin `guest_worker_wait(...,1)`. | `worker_process.c` (event loop), `worker_process_driver.c` (`kernel_driver`, `start_driver`), `worker.c` `control_wait_event` | M-exec-pid1 930 ms → near M-exec-d [INFERENCE: the poll adds N_running ms per event × ~100–300 events]; M-nscale → ≤ 1.25; removes the owner→driver condvar and the driver→owner pipe handoffs |
| **T2** Remove `handle_event`'s bind/unbind for ext-user (`ext_capture_event` makes no LKL call). Remove `ext_instruction_fetch`'s EPERM-then-bind from `ext_prepare_stopped_state`: the driver already projected RIP and can return the byte. | `worker_process_driver.c` `handle_event`, `ext_finish_job`, `ext_prepare_stopped_state`, `ext_instruction_fetch` | Bind pairs per syscall 3 → 1; [INFERENCE] about two thirds of the remaining bind cost |
| **T3** Copy xstate at its real `size` (`entry.c:265-300`). Replace `ext_sweep_reaped` (per syscall, under the global `task_bind`) with a reaped list fed by exit events. | `entry.c` (0100 follow-up patch `0130`), `worker_process_driver.c` | Removes 2 × 16 KiB memcpy and an O(N) locked walk per syscall |
| **T4** Waiter flags: the runner issues `WAKE` only when the supervisor is waiting, and vice versa. `publish_event` calls `clock_gettime` only when latency tracing is on. | `runner_trampoline.c` (`publish_event`, `runner_wake`, `service_loop`), `control_page.c` (`freebsd_control_wait_event`, `publish_requests`) | −2 FreeBSD syscalls per event |

> **Review amendment R4 — T1 is replaced by T1′ (kernel doorbell on the current threading model).**
> - **Runner:** `publish_event` sets the worker's hint bit in the supervisor-wide kernel doorbell, increments its sequence, and issues `WAKE` only if `owner_sleeping` is set (T4's waiter flag).
> - **Owner:** it blocks with `UMTX_OP_WAIT_UINT` on the doorbell sequence, with a kqueue `NOTE_EXIT` source for liveness. On wakeup it drains the hinted pages with the existing CAS claim and snapshot validation.
> - **Deleted:** the ext-user round-robin `guest_worker_wait(…,1)` (`worker_process.c:4593`) and "timeout counts as progress" (`:4597-4605`).
> - **Unchanged:** syscall jobs still go to the existing per-process drivers.
> - **Files:** `worker_process.c` (event loop), `runner_trampoline.c`, `control_page.{c,h}` (the doorbell page, with a control ABI bump). T owns all of them.
> - **Gain:** the same detection gain as T1. M-nscale ≤ 1.25 and M-exec-pid1 ≤ 3 × M-exec-d remain the exit criteria.
> - **Not attempted here:** removing the owner↔driver handoffs is left to P4. They cost microseconds; the poll costs milliseconds.
> - **P4:** the executor takes over this doorbell unchanged.

**P1.X — Translation pipeline CPU** (lane X)

| Change | Where | Expected gain and basis |
|---|---|---|
| **X1** SHA-NI SHA-256 with a portable fallback, selected by CPUID at startup | `translation_worker.c` (`sha256_transform` users) | `sha256_transform` is 20.3 % of warm supervisor CPU; [estimate] SHA-NI is 5–10× faster |
| **X2** Remove the per-miss `getrusage(RUSAGE_THREAD)` ×2 and `clock_gettime` ×2 unless attribution is on | `translation_worker.c:2381-2408` | Syscalls per miss 4 → 0 |
| **X3** Page-indexed record table: buckets keyed by (page digest, offset); no per-page `qsort` in eager publication; one copy from record to memfd instead of three | `translation_worker.c:331-347,714-795,735-743,2563-2566,2020` | `record_cache_load` 9.0 + `record_offset_compare` 3.7 + `publish_code_batch` 8.0 % → [estimate] halved |
| **X4** Invalidation early-out: a per-domain translated-source page bitmap. A projection change touching no translated source skips both the park and the scan. | `translation_worker.c` `freebsd_translation_worker_invalidate` (3786-3984), `worker_projection.c` park path | Invalidation was 72.1 % of samples once (BLOCKER 4190-4211); removes the park for data-only changes. This extends `0ca13db`'s MIXED/exec-only barrier to FreeBSD. |

> **Review amendment R6:** X4 may land only with the R6 ordering in place. The translated bit is set before the source fetch, not at publication. Otherwise a revocation that runs between fetch and publish takes the early-out and leaves code translated from stale bytes.

**P1.D — Dispatcher hit path** (lane D)
- **D1** Flag-free hash probe: `shrx`/`movzwl` mask/`lea`/`jrcxz`.
  - A hit saves only the 2–3 registers the probe uses.
  - `pushfq`/`popfq` and the 15-GPR save move to the miss, syscall and trap paths.
- **D2** Delete from the hot path:
  - the `check_memory` island/shared-range loops (`dispatch.S:398-433,722-735`); the dispatcher's labelled guest loads (`:642,694`) take faults precisely instead;
  - the canary (`:138-140`) and the zeroing stores (`:142-149`);
  - `incq` counters, which become sampled counters under `perf_config`;
  - phase stores, replaced by PC-range classification of dispatcher code in the pause handler.
- **Files:** `translation_dispatch.S`, `translation_dispatch.c`, recovery classes in `translation.h`, pause classification in `runner_trampoline.c` (one function, coordinated with lane T).
- **Measure first:** `perf_dispatch` and per-exit-kind sampled counters (P0.4).
- **Expected gain:** [estimate] ~150–180 → ~40–60 instructions per RET or indirect exit; M-disp improves 2–3× on call-heavy code.

**P1.L — Lifecycle polling and setup waste** (lane L)
- Control pages: drop the full `memset` (memfd pages are already zero). About 600 supervisor faults per spawn removed.
- Thread exit: the runner calls `thr_exit(&page->exit_word)` and the supervisor `UMTX_OP_WAIT_UINT`s on that word. This replaces the 1 ms `thr_kill2(...,0)` poll (`control_page.c:1972-2032`).
- Zygote `REAP`: replace the EBUSY `usleep(1000)` poll (`zygote_client.c:748-790`) with a blocking reply.
- Drop the per-child NSIG `signal()` loop in the zygote child (keep default dispositions).
- Register `NOTE_EXIT` at spawn, not after `SIGKILL`.
- Instrument retirement first. [INFERENCE] The 9.98 s and 7.33 s outliers are deadline expiries of 10 s waits, not work.
- Replace `runtime->processes`, which is never pruned, with a pid hash plus intrusive run lists, freeing entries at reclaim.
- Confirm that the elfldr-emulator close-loop fix (`3e2de5f`) covers `ps5profile` `elfldr_emulator.c:205-208`.

**P1.M — Projection batching** (lane M; patches `0120`–`0129`)
- Apply ring ops with `count = N` per flush instead of `apply_dedicated(...,1)` per op (`control_page.c:1736-1797,1882-1895`).
- Honour PROTECT as native `mprotect` instead of rewriting it as UNMAP (`mm.c:189-193`).
- On queue overflow, drain the queue. Never collapse to a lowest-to-highest UNMAP span (`mm.c:160-208`).
- No appends once the mm is `dying` (`mm.c:363-377`).
- Use `MAP_PREFAULT_READ` on projection mmaps.
- Expected gain: fork read re-faults → 0 (the parent's resident pages are protected, not unmapped); N ops cost 1 round trip instead of N.

> **Review amendment R7:** "No appends once `dying`" relies on today's synchronous release (see D9, R7). The P1.M patch states that dependency, and P2.L may not land without the R7 pin.

**P1.F — Correctness first** (lane F)
- Verify `CONFIG_RSEQ` in the shipped profiles. If it is on, `rseq` registration returns ENOSYS until real CPU ids exist (D10).
- Record the vDSO clock mode at startup, so that missing an invariant TSC is visible (PS5/nested KVM risk).

**P1 invariants:** I1, I2, I5 and I9 in particular.
- T1 must keep the lifecycle-on-owner routing, the vfork CPU snapshot rules and the PARKED/pause_pending race handling (`runner_trampoline.c:2245-2302`).
- K2 must keep IRQ draining at put. Deferring the IRQ drain was measured as a regression (130 ms).
- D2 must keep every precise-fault PC labelled.

**P1 exit criteria** (perf-suite on H, plus one PID1 boot):

| Metric | Target |
|---|---|
| M-timer | ≤ 1.2 |
| M-sem | ≤ 3,000 per exec (from 16.3 k) |
| M-entry bind pairs | 1 per syscall |
| M-nscale | ≤ 1.25 |
| M-exec-d | ≤ 28 ms mean |
| M-exec-s | ≤ 7.5 ms (no regression) |
| M-exec-pid1 | ≤ 3 × M-exec-d |
| Warm supervisor `sha256_transform` share | ≤ 4 % |
| `perf_fork_touch` parent re-read faults | 0 |
| `perf_stdout` | 1 host write |
| `perf_fsync` | host flush observed |

**P1 tests:** G-parity, G-life, G-mm, G-xlate, G-abi and G-PS5, each for the
lanes that touched that subsystem, plus G-perf. Every A/B is the commit against
its parent; no runtime flag.

### P2 — One entry per event, asynchronous retire, batched journal, discovery without the LKL CPU

**Goal:** remove the remaining per-event structural waste before the rewrites.
The lane-T API and lane-L asynchronous retirement are prerequisites of P4.

**P2.T — `lkl_ext_user_run` and the asynchronous transport** (patches `0130`–`0139`)
- **New entry point** `lkl_ext_user_run(handle, regs, xstate_in, xstate_out, size, &signals, &lifecycle)`:
  - bind, set xstate, syscall/fault/pause, flush projection, take lifecycle, get xstate, take signals, unbind;
  - all under **one** `lkl_cpu_get`.
- **The binding is embedded in the handle:** no `kzalloc`/`kfree` per bind.
- **Delete** the separate `lkl_ext_user_begin`/`end` pairs from every caller (`entry.c:213-253`).
- **Asynchronous resume:** `publish_requests` (`control_page.c:649-688`) stops waiting for the runner's RUNNING acknowledgement. The supervisor does not touch the page again until it is PARKED.
- **Adaptive bounded spin** before blocking, on the driver side only for now.
- **Invariants:**
  - the PARKED/pause_pending race handling is unchanged;
  - the vfork CPU snapshot rules are unchanged;
  - seccomp, ptrace and audit hooks and signal delivery run inside `_run` exactly as before (I1).
- **Gain:** M-entry ~14 → ≤ 2 acquisitions per event; one fewer sleep/wake pair per event (removing the acknowledgement).

**P2.L — Asynchronous retirement** (patches `0150`–`0159`; `worker_process_lifecycle.c`, `worker_spawn.c`)
- The mm release notifier (`ext_user/mm.c:434-463`) stops calling `guest_worker_retire`. It enqueues the worker on a lock-free retire list and pins the mm's pages: an `mmgrab` plus a "pages in flight" count on `lkl_ext_mm`.
- A **reaper thread** owns one kqueue. It requests the projection-LWP munmap of the guest range, sends `SIGKILL`, and observes `NOTE_EXIT`.
- The pin is released (a short LKL CPU section) at the earlier of the munmap acknowledgement or death (D9).
- `exit_commit` no longer runs under `task_bind`. Fix `external_tasks.c` so exit commit cannot hand the CPU away while it is held.
- Replace the waiting parents' `exit_generation` re-poll herd (`try_bind` + `wait4(WNOHANG)`) with a wakeup only of the actual parent, from LKL's `wait_chldexit` path.
- Group pause: send to all LWPs first, then wait for all, not serially with 10 s each.
- **Invariant:** I11. No PFN is reused while a native mapping may exist. Add a fixture that kills a worker during `exit_mmap` (NOTE_EXIT race).
- **Gain:** the 17.3 s of early-exec retirement outliers in the instrumented PID1 run disappear. An exit no longer stalls every other bind.

> **Review amendment R7 (blocking):** the pin in the first bullet is replaced by R7 option (a) or (b) in D9. An `mmgrab` alone is not a pin. The NOTE_EXIT-race fixture must also prove the following: a worker LWP that is still running after the release reads a page whose PFN Linux has reallocated, and it observes either the old contents or a fault, never the new owner's data.

**P2.M — Journal v2, part 1** (patches `0120`–`0129`; `worker_projection.c`, `runner_projection.c`)
- **Notifier rationalisation.** For PROTECTION_* and CLEAR events, rely on the PTE hooks and flush once at `invalidate_range_end` or the TLB flush. Never queue whole-VMA ranges.
- **Add REPLACE** (MAP_FIXED over a present mapping) for PFN changes. A COW break becomes one op issued before the old folio is put. This needs the `wp_page_copy` ordering audit as a written proof in the patch description.
- **Install capture.** `update_mmu_cache_range(addr, nr)` queues MAP ops for exactly the installed PTEs, fault-around included, coalescing contiguous PFNs. Add a prefault window: every present PTE in an aligned 64 KiB window within the same VMA and PMD.
- **Faults carry their MAPs on the resume.** The fault path enqueues PROJECTION slots plus RESUME on the faulting worker's own ring in one publish; `service_loop` already handles multiple slots per wake.
- **Revocations** batch per flush onto the projection LWP. The D8 waiting rule is implemented now (atomic-context waits counted).
- **Invariants:** I2 and I3. Every PTE writer still goes through `set_ptes`/`pte_clear`; audit and record the list in the patch.
- **Gain** (basis: memory review §4):

  | Event | Transactions now | After P2.M |
  |---|---|---|
  | fork | ≥ 1 per writable VMA | 1 |
  | COW | 3 | 1 |
  | munmap | 2 | 1 |

  Native faults after exec drop [estimate] 4–16× for file-backed and sequential access (today 125.8 per dynamic exec). One fewer round trip per fault.

**P2.X — Discovery off the LKL CPU, and eager installation** (lane X; `translation_worker.c`, `worker_translation.c`)
- **Fetch without the LKL CPU.** `authenticate_source_page` reads source bytes from LKL RAM using the projection's physical address and generation.
  - The read is validated after the copy (seqlock).
  - Only a not-yet-projected page posts an ordinary fault.
  - Delete the `ext_instruction_fetch` → `lkl_ext_user_begin` path (`worker_process.c:290-316`, `uaccess.c:254-258`).
- **Eager installation.** When a page is projected executable in a process, look up its content key and install every cached record for it into that process's table and code memfd before the worker reaches it. The 64-record same-page walk becomes a whole-page install from the record table.
- **Invariants:** I6 (the content key is recomputed from current bytes; disk records stay untrusted until P3 adds HMAC) and I7.
- **Gain:**
  - M-disc 66 → ≤ 15 per warm exec. Basis: 99 % hit rate; stops come from lazy installation.
  - M-disc-svc p50 ~4.4 ms → ≤ 200 µs (no LKL CPU, no owner).

> **Review amendments R6 and R9:** the fetch follows the R6 translator ordering. Eager installation keys records on the current-bytes content key only (R9 applies from P3). The translator-pool resume and the executor's pause or signal path both act on the same control page; R6's ownership contract in §7.2 governs both.

**P2.K — I/O off the CPU owner** (patches `0112`–`0119`, `src/lkl/image.c`, `lkl_image_file.c`, `src/lkl/netdev.c`, `socket_passthrough.c`)
- **Block.** `blk_enqueue` only queues. A 2–4 thread pool does `preadv`/`pwritev` directly into LKL RAM and completes in batches through `lkl_trigger_irq`. Advertise `SEG_MAX` ≥ 126, `SIZE_MAX`, `BLK_SIZE`, and queue depth 128.
- **Console.** printk and external-console writes go into a lock-free ring drained by one writer thread. Backpressure blocks the *task*, never the CPU.
- **Sockets.** Batch native kqueue readiness before waking LKL waiters.
- **Invariants:**
  - FLUSH ordering is honoured before completion;
  - no request touches LKL RAM after completion;
  - halt drains the pool;
  - DNS and DHCP behaviour unchanged.
- **Gain:**
  - boot: about 0 (disk is 0.6 % of dispatch);
  - removes kernel-wide stalls of ~1.7 ms per > 64 KiB read;
  - [INFERENCE] 5–20× bulk network throughput.

**P2 exit criteria**

| Metric | Target |
|---|---|
| M-entry | ≤ 2 LKL CPU acquisitions and exactly 1 bind pair per syscall |
| M-null p50 | ≥ 3× better than the P0 baseline |
| M-disc | ≤ 15 |
| M-disc-svc p50 | ≤ 200 µs |
| Retirement | no event waits on native death; no exec entry→first event > 100 ms attributable to retirement over one PID1 boot |
| Projection transactions per fork / COW / munmap | 1 / 1 / 1 |
| Tokens held across a blocking host call longer than 50 µs | 0, except the D8 allowlist |
| M-exec-d | ≤ 20 ms |
| M-exec-pid1 | ≤ 1.5 × M-exec-d |
| M-ssh | ≤ 250 s, with the timeline showing the runtime-attributable share |

**P2 tests:**
- G-parity, G-life (including the new NOTE_EXIT-race fixture), G-mm (run with the native-map invariant checker), G-xlate, G-abi, G-PS5;
- an iperf3 baseline before and after;
- G-PID1, one run, for the timeline.

### P3 — Subsystem rewrites (parallel lanes, concurrent with P4)

**P3.M — Projection table and uaccess** (lane M)
- **Radix projection table.** Replace `runtime_registry`/`runtime_commit`, the per-page `runner_mapping` array and `accessible_prefix` (`worker_process.c:1803-1866`) with a 4-level radix per external mm (D7).
  - Updates are O(1); range ops walk only present leaves.
  - The PS5 16 KiB block table becomes a view of it: in-place deltas and an undo log instead of O(B) copy and diff.
  - The worker mirror for exec and MIXED is dynamically sized.
- **Supervisor copies to external pages** (signal frames, procfs) become a memcpy through the LKL RAM direct map, with a generation check. Delete the control-copy round trip and, once coherence tests pass, the signal-frame refresh (`worker_process.c:1597-1715`).
- **uaccess software TLB** (the memory and fast-paths reviews merged):
  - A per-task cache {va page → kaddr, prot, mm_gen} with 16–64 entries, used by `user_access_begin`/`unsafe_get_user` and the copy loops.
  - `mm_gen` is bumped by downgrade/unmap hooks and the notifier.
  - Multi-page copies take one `mmap_read_lock`.
  - User copies drop `set_page_dirty_lock`/`mark_page_accessed`; PTE young/dirty is set via `ptep_set_access_flags` as hardware does.
  - Files: `ext_user/uaccess.c`, arch `uaccess.h`.
- **Code-only stops.** Revocations stop siblings only for ranges intersecting translated-source or MIXED leaves (generalises `0ca13db`).
- **Invariants:** I2 and I3. Partial-copy and `-EFAULT` semantics are unchanged; the KUnit tests at `uaccess.c:585-700` are the gate. The TLB without `mmap_lock` relies on UP LKL, and this is recorded as an SMP blocker.
- **Exit:**
  - `perf_fault_scale` per-fault cost grows ≤ 10 % from 1 k to 100 k resident pages;
  - `perf_getdents` uaccess walks are 1 per page, not per field;
  - G-mm and the uaccess KUnit tests pass.
- **Delete:** the `runner_mapping` registry, `mapping_sources`, and the shared alias/lease/canonical-window machinery and `shared_ranges` once G-mm passes (AGENTS.md:21).

**P3.X — Per-process translation domain and decoder** (lane X, with D for the emitter)
- **GS-relative context and domain.**
  - The worker sets the native GS base per LWP. Emitted context references become `%gs:off`. Guest GS-prefixed operands are rewritten to `ctx.gs_base`.
  - There is one table, one code memfd and one decoder per vmspace. A clone of a thread gets a context and stacks only.
  - Invalidation runs once per vm, through a page→block index. That makes it O(affected) instead of O(blocks × members × ops).
- **Fork.** The child maps the parent's code memfd read-only and copy-on-write clones the table metadata. Delete the `table_mode=fresh` rediscovery.
- **Supervisor code mapping.** Map the code memfd in the supervisor only through bounded RW windows, created on demand. This removes the 256 MiB × (2 + threads) of supervisor VA, which breaks the PS5 VA ceiling after about 1,000 threads.
- **Fast table-driven decoder** for length, flow class, rel target, RIP-displacement offset and admission class. Capstone remains only for fault/shared-access operand recovery and diagnostics. Delete the global shared decode cache and its mutex (`x86_decoder.c:1548-1582`).
- **Content identity** from LKL page-cache identity (D5). Persistence uses an HMAC under a supervisor-private key, so warm becomes cheaper than cold.
- **Invariants:** I6 and I7. Recovery metadata covers every new inline sequence, using the `TRANSLATION_PC_*` classes.
- **Measure first:** `perf_identical_threads`; per-thread supervisor RSS; the GS-prefix census over Ubuntu and Wine binaries via `probe-ubuntu-isa-census`.
- **PS5 probe first:** can a payload set the GS base? If it cannot, fall back to a per-thread code alias of the shared code: share the table and the content-addressed records, duplicate only the island pages.
- **Exit:**
  - `perf_identical_threads` discoveries for N threads ≤ 1.05 × those for 1 thread;
  - a fork child without exec takes ≤ 2 discovery stops on parent-translated code;
  - supervisor memory per extra Linux thread ≤ 256 KiB;
  - persistent warm M-exec-d < cold;
  - G-xlate passes, including `probe-ubuntu-isa-census` agreement between the fast decoder and Capstone on every Ubuntu binary.

**P3.D — Control-flow redesign** (lane D)
- Direct JMP becomes linkable, with a recovery case for linked single exits; this removes `direct_link_safe=false` (`translation_emit.c:338`).
- Direct CALL: `push $guest_ret`, then a linkable jmp.
- RET: a per-thread shadow stack {guest_ret, host_ret} checked with a flag-free `lea`/`jrcxz` compare. A mismatch (longjmp, exceptions, coroutines) falls back to the lookup.
- Indirect JMP/CALL: a monomorphic per-site inline cache, then an inline flag-free table probe.
- Shrink exit stubs and move exit records out of line, out of the i-cache path.
- **Invariants:** I7. The shadow stack is a predictor only. Signals, longjmp and unwinding are exact.
- **Exit:**
  - M-disp: `fib(30)` ≤ 1.5× native; virtual-call loop ≤ 2×;
  - full-dispatcher exits per 1 k guest instructions reduced ≥ 10×;
  - G-xlate, the dash vfork async-pause case and the signal matrix pass.

**P3.L — Worker pool, re-image and thread scaling** (lane L; `worker_spawn.c`, `zygote_client.c`, `runner_zygote.c`, `runner.c`, `worker_process_lifecycle.c`)
- **Spawner thread** keeping K pre-warmed workers parked at the bootstrap pause, with the projection LWP created. K = 4 on FreeBSD and 2 on PS5, adaptive to the fork rate. Spawns are batched.
- **`pdfork` zygote.** The procdesc is passed over `SCM_RIGHTS`, killed with `pdkill`, waited on with `EVFILT_PROCDESC`, and reaped by `close()`.
  - Delete the REAP protocol and `zygote_lock`.
  - Base descriptors (backing, report, fork) are inherited per supervisor; each spawn carries only control and island fds.
  - PS5 fallback if `pdfork` is blocked: SIGCHLD auto-reap in the zygote with unsolicited (pid, status) records.
- **Exec re-image** for the leader LWP after `de_thread`. `RUNNER_REQUEST_REIMAGE`:
  - munmaps the guest range outside the private range;
  - resets signal state and the alternate stack;
  - resets the island cursor;
  - bumps `integrity_generation`;
  - rotates the cookie.

  The supervisor attaches the new `lkl_ext_mm`. vfork and non-leader exec take a pool worker.
- **Thread scaling.**
  - Control page = a header plus regs/xstate plus bulk slots allocated on demand (from ~1.1 MiB).
  - Replace the static `.data` slots of `RUNNER_CONTROL_MAX_THREADS` with dynamically mapped per-slot stacks and control maps.
  - The limit becomes a budget: 508 Linux threads per process under the PS5 profile, with EAGAIN beyond it.
- **Invariants:**
  - I9 and I11;
  - the new image never runs code translated from old-image bytes unless content-authenticated;
  - no old projection survives a re-image (a debug check through `kinfo_vmentry`).
- **Exit:**
  - fork without exec (new `perf_fork` loop) ≤ 1.5 ms excluding LKL time;
  - M-exec-s ≤ 5 ms [estimate; lifecycle review predicts 6–8 ms from a 16 ms base, and the base is now 7.1 ms];
  - `perf_thread_create` ≤ 1 ms per thread;
  - 500 concurrent threads pass under the PS5 profile;
  - G-life passes, plus exec-from-thread, the de_thread fixture and an exec security fixture.

**P3.F — Fast-path plumbing and handlers** (lane F; `runner_fastcall.c`, patches `0140`–`0149`)
- Rename `time_fastcall_pc` to `syscall_fastcall_pc`, report it in `runner_external_report`, and validate it (`worker.c:1831-1849`).
- Classify the syscall site at translation time: emit the fastcall sequence only where RAX is a block-local constant in the fast set, or unknown. This keeps the fastcall target context-relative, and the decoder policy key includes fast-path enablement.
- **Eligibility word.** LKL writes it in the seccomp attach, ptrace attach/detach, `signal_wake_up` (ext-user tasks), audit and freezer hooks, into a page the worker maps without write permission.
- **Handlers:**
  - raw `clock_gettime`/`gettimeofday`/`time` through `lib/vdso` math on the projected vvar, honouring time namespaces;
  - the identity seqlock page (getpid/gettid/getppid/get*id/getres*id), written by `commit_creds`, reparenting, `de_thread`/exec, setns and `copy_process`;
  - `sched_yield` as a native yield, counted in nvcsw.
- A guest fault inside a handler returns FALLBACK; fix `time_copy_output`, which returns `-EFAULT` today.
- **Measure first:** the per-number histogram for PID1 and desktop, to confirm the families' share.
- **Exit:**
  - raw `clock_gettime` ≤ 100 ns; `getpid` ≤ 50 ns; `sched_yield` ≤ 2 µs;
  - `seccomp_abi.S`, `vdso_abi.S` raw-syscall variants, `namespaces_abi.S`, `probe-task-metadata` and setuid-in-threads all pass;
  - G-abi passes.

### P4 — The LKL executor (lane E = merged lanes T and K)

**Prerequisites:** P2.T (`lkl_ext_user_run`), P2.L (no retire in the notifier),
P2.K (no blocking host I/O under the CPU), and P1.K.

**Goal:** D1 and D2 in full.

**Measure first:**
- **Blocking-call census.** Run one PID1 boot with the P0 token-held host-call log, and list every host call over 50 µs made while holding the CPU, with its call site. Each must be removed or moved off the CPU before cutover.
- **Stack depth.** Paint stacks on the current pthread kernel stacks over PID1 plus the desktop probes, to size the fiber stacks.
- **Review amendment R8:** every blocking call that the census converts into a fiber sleep follows D8/R8: it calls `might_sleep()`, is classified by call site, and is run under the `CONFIG_DEBUG_ATOMIC_SLEEP` CI profile.
- **Review amendment R6:** list every supervisor thread that enters LKL other than the drivers: `lkl_sys_*`, `lkl_cpu_get` and `lkl_trigger_irq` callers in `service.c`, `image.c`, `netdev.c`, `procfs.c`, the reaper pin release, and probes. Each becomes an executor request before cutover.

**Changes** (patches `0160`–`0169`, `src/lkl/worker_process_driver.c`, `host/freebsd/control_page.{c,h}`, `runner_trampoline.c`):

1. **Fibers.** A new host-op pair `fiber_create`/`fiber_switch` in `tools/lkl/lib/fiber.c`, with an x86-64 asm switch that saves callee-saved registers and rsp, and no signal-mask syscalls.
   - `threads.c` `__switch_to` becomes a fiber switch. Delete `sched_sem`, `thread_sched_jb` handoffs and the per-kthread `thread_create`.
   - `arch_alloc_thread_stack_node` allocates demand-paged stacks with a guard.
   - The `TIF_EXT_USER_EXIT_JB` and sched jmp_bufs become fiber continuations.
   - `task_key` TLS moves into `thread_info`.
   - The lock-order assert hook (`service.c:98-108`) moves to the executor.
   - Staged: kthreads first, gated, then external tasks.
2. **Executor loop.** It drains, in order:
   - the MPSC IRQ queue (timer, I/O pool, host-socket readiness, reaper and spawner completions, projection acknowledgements);
   - the kernel-doorbell hints: claim, snapshot, validate, wake the task's fiber;
   - the LKL scheduler until idle.

   When idle it computes the next timer deadline, sets `sleeping`, re-checks the doorbell sequence and the queue, spins within its budget, and then `UMTX_OP_WAIT_UINT`s on the doorbell sequence with the timer deadline as its timeout. Delete the timer thread and the swapper host thread.
3. **External task fiber.** It loops:
   - wait for an event;
   - run the body of `lkl_ext_user_run`;
   - on return to user, write regs, `xstate[0..size]` and projection ops into the control page, publish `REPLY_READY`, and `WAKE` if the runner waits.

   Signals for a natively running task still use `thr_kill2` pause, sent by the executor.
4. **Translation doorbell.** It is served by the translator pool, from P2.X code moved off the driver threads. The runner selects the doorbell by event kind.
5. **Revocations** follow D8. Blockable contexts sleep on a completion signalled by the projection-LWP acknowledgement via the MPSC queue. Atomic contexts wait inline, bounded and counted.
6. **Delete:**
   - the `kernel_driver` threads, `start_driver`, the `task_bind` mutex;
   - `lkl_external_task_bind`/`unbind` and `try_bind` for ext-user;
   - the event-owner loop and the `process_events` pipe;
   - `idle_host_task` remnants;
   - hot-path `lkl_cpu_get`/`put`.

   `lkl_cpu_get` survives only for the init and halt paths, if those need it.

**Invariants:**
- I1, I5 and I10.
- Exactly one host thread executes kernel code.
- IRQs run only on the executor, with IRQs enabled.
- Every fiber stack has a guard.
- Linux-visible task state while a task executes natively matches today's `external_tasks` representation.
- Supervisor thread count is independent of the number of Linux tasks.

**Exit criteria:**

| Metric | Target |
|---|---|
| M-thr | ≤ 24 supervisor threads with 1,000 Linux tasks (new 1,000-task fixture) |
| M-sw | ≤ 2 host switches per blocking mediated syscall, ~0 when the spin hits |
| M-null p50 | ≤ 10 µs blocking, ≤ 3 µs on a spin hit [estimate; basis: gVisor systrap shape, 2 switches] |
| `perf_futex_pingpong` through LKL | ≤ 30 µs per handoff |
| Executor busy-section p99.9 | ≤ 1 ms |
| Host calls > 50 µs on the executor | 0 outside the D8 allowlist |
| M-exec-d | ≤ 10 ms |
| M-exec-pid1 | ≤ 1.2 × M-exec-d |
| M-ssh | ≤ 120 s, or a runtime-attributable critical path ≤ 30 s, whichever the timeline makes decidable |
| M-busy | reported for the boot and desktop runs (input to the SMP decision) |

**Tests:**
- G-parity, G-life, G-mm, G-xlate, G-abi;
- an LKL scheduler stress test (many kthreads plus external tasks, sleeps, timers);
- G-PS5 (thread census under the 510 cap);
- G-PID1, two runs.

**Expected gain:** these are what remain of items 1–3 in §1.2:
- the semaphore baton (16.3 k handoffs per exec before P1);
- per-task host threads;
- the driver hop.

Basis: UML's and gVisor's switch counts, and the measured 22.8 % of supervisor
CPU in scheduler and timer before P1.

### P5 — Scale features

Each item is gated on P0/P4 measurements showing it matters.

- **P5.X — Shared module images and AOT** (translator §3D, lifecycle §F)
  - Place each module's island at a fixed offset K from its mapping base. LKL reserves the shadow range as an `[lkl-native]` VMA; the design must be written and reviewed before code.
  - Exit records hold PC deltas. Images are content-addressed sealed memfds mapped RX into every worker.
  - A background AOT pass translates `.text` from `.eh_frame` FDE starts (`elf_unwind.c`).
  - **Trigger:** code memory per process > 8 MiB, or publish/relocate > 10 % of supervisor CPU in desktop runs.
  - **Exit:** the second process of a binary takes ≤ 2 discovery stops; its added code memory is ≤ 10 % of the first's; cross-process identical-mapping, two-base ASLR and persistence-tamper tests pass.
- **P5.M — Contiguous reservations and PS5 DIRECT/MIXED** (memory §3, PS5_PLAN P3)
  - `vm_reserv`-style order-k reservations for ext-user anonymous memory and page cache, so quartets land DIRECT.
  - 16 K-aligned `get_unmapped_area`.
  - Copy-to-align private read-only text whose VA ≢ file offset (mod 16 K).
  - MIXED by adaptive lowering: retranslate the faulting block with a mirror-checked slow path, instead of fault-and-emulate at 1.66 ms per access.
  - **Exit:** under the PS5 profile, DIRECT ≥ 90 % of resident 16 K blocks for PID1 plus the desktop; MIXED faults per second bounded and reported; internal fragmentation reported against the 6 GiB budget.
- **P5.F — Native per-mm private-futex domain** (fast paths §3E)
  - **Trigger:** futex calls ≥ 5 % of mediated calls, or ≥ 10 % of the e2e time, in G-desktop histograms.
  - Scope: private futexes in single-process mms. Shared and PI futexes stay on the slow path.
  - Implementation, from fast paths §3E:
    - LKL-originated wakes use a bucket generation and broadcast;
    - an `lkl_waiters` counter;
    - a REALTIME generation;
    - pause deferral inside bucket critical sections.
  - **Exit:** contended handoff ≤ 10 µs; `thread_abi.S` (clear-TID, robust owner death), `ext_user_lifecycle.S`, `probe-futex-abi` and the EINTR/restart signal matrix pass; the 400-blocked-thread PS5 gate passes; a written race argument or model check for the waiter ordering.
- **P5.F — Topology** (D10)
  - N logical CPUs at the ABI boundary.
  - `sched_setaffinity` maps to native `cpuset_setaffinity` with a side mask.
  - **Exit:** `nproc`, `sched_getaffinity`, getcpu and sysfs agree; rseq tests pass, or rseq remains ENOSYS by decision.
- **P5.K — Memory and network**
  - Size `mem=` per platform: 2–4 GiB on FreeBSD; 4–5 GiB of 6 on the PS5, decided with lane M.
  - Free-page reporting that deallocates shm ranges; feasibility on PS5 FreeBSD 11 is open.
  - **Exit:** a desktop run with no OOM kills or reclaim storms; iperf3 ≥ 5× the P2 baseline.
- **SMP decision record.** If M-busy stays above 60 % in desktop runs, write the SMP design: one executor per vCPU, real spinlocks, per-CPU timers, host IPIs. Otherwise record the decision not to do it, with the data.

### P6 — Acceptance and deletion

**Acceptance:**
- G-PID1 twice in a row on C, then on `sshlogin` (BLOCKER commands).
- G-desktop E and G, then the held-open runs.
- The nightly ledger shows real zero statuses.

**Cutover prerequisite:**
- The alternate backend and reference-only gates were removed in P0.2.
- P6 removes only the remaining A/B flags and PS5 environment knobs.

Update `README.md`, `IMPLEMENTATION_PLAN.md`, `PS5_PLAN.md` (thread and memory
sections) and the BLOCKER perf section.

**Exit:**
- retired backend symbols are absent from both the FreeBSD and PS5 builds;
- G-parity and G-PS5 green after the deletions;
- the final `artifacts/perf/<sha>` committed.

---

## 7. Lanes, ownership and concurrency

### 7.1 Lanes

There is one implementing agent per lane. The integration owner (Main) merges
lanes and runs the cross-lane gates.

| Lane | Phases | Owns: files and functions after P0.3 | LKL patch range |
|---|---|---|---|
| **C** cutover | P0.2 | `src/lkl/console_bridge.c`, control-page-only branches, cutover docs | — |
| **P** perf infra | P0.4–0.5, then on request | `scripts/perf-suite.py`, `scripts/pid1-timeline.py`, `fixtures/perf_*`, `src/lkl/worker_process_trace.c`, `host/freebsd/worker_trace.c`, `host/freebsd/supervisor_profile.c`, `src/lkl/perf_config.{c,h}` and `src/lkl/perf_counters.h` (new; append-only counter enum), Makefile `perf-*` targets | `0110` (extend) |
| **K** LKL host | P1.K, P2.K, P5.K; joins E | `arch/lkl/kernel/{cpu,threads,syscalls,irq,time,setup}.c`, `tools/lkl/lib/{posix-host,virtio,virtio_blk,virtio_net*,jmp_buf,fiber}.c`, `src/lkl/{image,netdev,service,console_bridge}.c` (console after C), `host/freebsd/{lkl_image_file,socket_passthrough}.c`, LKL config fragments | `0112`–`0119` |
| **T** transport | P1.T, P2.T; joins E | `src/lkl/worker_process.c`, `worker_process_driver.c`, `host/freebsd/process_events.c`, `control_page.{c,h}` (event, resume, doorbell, ABI version), `worker.c` (core), `runner_trampoline.c`, `arch/lkl/kernel/ext_user/entry.c`, the bind/entry parts of `external_tasks.c` | `0130`–`0139` |
| **E** executor = T + K | P4 | union of T and K, plus `tools/lkl/lib/fiber.c` | `0160`–`0169` |
| **X** translation pipeline | P1.X, P2.X, P3.X, P5.X | `host/freebsd/{translation_worker.c,translation_worker.h,x86_decoder.{c,h},elf_unwind.c,worker_translation.c}` | — |
| **D** dispatcher and codegen | P1.D, P3.D | `host/freebsd/{translation_dispatch.S,translation_dispatch.c,translation_emit.c,translation.h,runner_trampoline.S}` | — |
| **M** memory | P1.M, P2.M, P3.M, P5.M | `arch/lkl/kernel/ext_user/{mm,uaccess}.c`, arch `uaccess.h`, `arch/lkl/mm/mmu_mem.c` (PS5 containers, with `Ps5Projection`), `host/freebsd/{worker_projection.c,runner_projection.c}`, the projection-ring section of `control_page.c`, `src/lkl/worker_process_revoke.c` | `0120`–`0129` |
| **L** lifecycle | P1.L, P2.L, P3.L | `host/freebsd/{worker_spawn.c,zygote_client.c,runner_zygote.{c,h},runner.c,runner_protocol.h}`, `host/freebsd/ps5profile/*`, `src/lkl/worker_process_lifecycle.c`, `arch/lkl/kernel/ext_user/process.c`, the release-notifier function in `mm.c` (by agreement with M) | `0150`–`0159` |
| **F** fast paths | P1.F, P3.F, P5.F | `host/freebsd/runner_fastcall.c`, `arch/lkl/kernel/ext_user/vdso*`, eligibility/identity hooks in `kernel/{seccomp,cred,ptrace,signal}.c` and `kernel/futex/*` | `0140`–`0149` |

### 7.2 Which lanes run in parallel

```mermaid
flowchart LR
  P01[P0.1 integrate] --> P02[P0.2 cutover C] --> P03[P0.3 split] --> P04[P0.4 perf infra P]
  P01 --> K1[P1.K] & X1[P1.X] & D1[P1.D]
  P03 --> T1[P1.T] & L1[P1.L] & M1[P1.M] & F1[P1.F]
  T1 --> T2[P2.T] --> E4[P4 E]
  K1 --> K2[P2.K] --> E4
  L1 --> L2[P2.L] --> E4
  M1 --> M2[P2.M] --> M3[P3.M] --> M5[P5.M]
  X1 --> X2[P2.X] --> X3[P3.X] --> X5[P5.X]
  X2 --> E4
  D1 --> D3[P3.D]
  L2 --> L3[P3.L]
  F1 --> F3[P3.F] --> F5[P5.F]
  E4 --> F5
```

- **Can start immediately after P0.1:** K, X and D (P1). Their files are untouched by the cutover and the split.
- **Can start after P0.3:** T, L, M and F (P1).
- **Fully parallel:** K, X, D, M and L through P2. T is parallel with all of them, and its P2.T is the prerequisite of E.
- **P3 lanes** M, X, D, L and F run in parallel with each other and with P4 (E).
  - **Cross-touch 1:** P3.X and P4 both touch translator scheduling. X owns the pool's code; E owns how it is woken (the translation doorbell).
  - **Cross-touch 2:** P3.M "faults carry MAPs" (from P2.M) and E both write the resume publish. E owns `control_page` publish code; M supplies the op batch through a function interface.
- **Contracts fixed at the start of P2**, by the integration owner, in `worker_process_internal.h` and `control_page.h`:
  - `lkl_ext_user_run` signature (T);
  - projection-table read API `projection_lookup(mm, va, &phys, &prot, &gen)` and a translated-bit setter (M ↔ X);
  - op-batch-on-resume interface `projection_take_batch(mm, ring)` (M ↔ T/E);
  - retire-queue enqueue and pin release (L ↔ M);
  - eligibility-page layout (F ↔ T).
  - **Review amendment R6 (blocking)** — three further contracts are fixed at P2 start:
    - **Translator ↔ revocation ordering:** the R6 protocol and its reclamation scheme (M ↔ X).
    - **Control-page ownership:** the page state word encodes which consumer kind may claim it (kernel or translation). A claim grants exclusive ownership until `REPLY_READY`. A pause or signal request against a page claimed by the translator is queued as `pause_pending` and is never applied concurrently. A spurious hint in the wrong doorbell can never make the other consumer claim the event (T/E ↔ X).
    - **Lock order:** no supervisor thread blocks on the LKL CPU or the executor while it holds a lock that kernel-context callbacks can take. That covers the worker, domain, projection-table and registry locks (all lanes).

### 7.3 Collision rules

- **One owner per file**, from §7.1. A lane needing a change in another lane's file sends the owner a patch or a request (`write agent://<owner>`) and does not edit the file directly.
  - `translation.h` belongs to D.
  - `control_page.h` and the control ABI version belong to T, later E. ABI version bumps are serialized through that owner.
- **LKL patches.** Each lane adds patches only in its numbered range. A patch must apply to the pinned LKL plus every lower-numbered patch. `scripts/build-lkl.sh` recreates the tree when the patch-set hash changes.
  - Nobody regenerates `0100` (BLOCKER "PS5 P3 16 KiB projection handoff").
  - The integration owner may squash lane patches into `0100` at P6.
- **`Makefile`.** Lanes add targets only in their own block. Perf targets belong to P.
- **`artifacts/BLOCKER.md`.** Each lane appends its own section; never edit another lane's section.
- **Branches.** Each lane works on `perf/<lane>-p<N>`, rebases daily on `perf-next`, and lands one merge commit per item. Only the integration owner merges into `perf-next`.
- **VM slots.** One slot per active lane: H for perf, C for PID1, A for parity, E/G for desktop. Slot assignments are recorded in the lane's BLOCKER section. Perf numbers come only from H.
- **Review amendment R5 (blocking) — cross-owner edits.** These plan items edit files outside their lane. The file owner lands each one, or the integration owner sequences it.

  | Item | File | Owner |
  |---|---|---|
  | P1.L control-page memset, thread-exit wait | `control_page.c:281-366,1972-2032` | T |
  | P1.K4 console chunk | `external_tasks.c:66` | T |
  | P2.X fetch deletion | `worker_process.c:290-316` | T |
  | P2.X fetch deletion | `uaccess.c:254-258` | M |
  | P1.T2 | `ext_instruction_fetch` (shared with P2.X) | T |
  | P2.M faults carry MAPs | resume publish in `control_page.c` (already in P2, not only in P3/P4) | T |
  | P3.M | `accessible_prefix` in `worker_process*.c` | T |
  | P3.F report validation | `worker.c:1831-1849` | T |
  | P3.F fastcall rename | `translation_emit.c`, `translation.h` | D |
  | P3.L control-page shrink | `control_page.{c,h}` | T |
  | P2.L exit commit | `external_tasks.c` | T |
- **Review amendment R5 (blocking) — LKL patch order.** Patches apply in number order, not landing order. When K (`0112`–`0119`), T (`0130`–`0139`), L (`0150`–`0159`) and F all touch `external_tasks.c` (from `0002`), `entry.c` or `mm.c` (from `0100`), a lower-numbered patch that lands later can break a higher-numbered patch that has already landed. Replace the lane ranges with a single monotonic sequence that the integration owner assigns at merge time. Lanes use branch-local names until then. Each merge re-applies the full series from the pinned tree.

---

## 8. Rollback and feature flags

- **Rollback is through git.** Every item lands as one merge commit on `perf-next`. A G-gate failure or a perf regression beyond the spread on `perf-next` triggers `git revert -m1` of that merge, and the lane fixes forward on its branch. LKL patches revert by removing the patch file.
- **No runtime fallbacks are shipped.** The executor (P4) has no flag: you cannot keep two schedulers, so it is A/B'd by branch, using P4 `perf-suite` against the P3 tip.
- **Flags are allowed only for in-build A/B measurement or policy tuning.** They are read through `perf_config`, never per call.

  | Flag | Lane |
  |---|---|
  | spin budget | T/E |
  | prefault window size | M |
  | worker pool size K | L |
  | translator pool size | X |
  | eager-install on/off | X, only until its exit numbers are recorded |

  Each flag is deleted, or turned into a fixed constant, as part of its phase's exit criteria. P6 verifies none remain.
- **Persistent translation records** carry a version bump whenever the key or layout changes (D5 HMAC, P3.X `%gs` code). Old files are rejected; they are never migrated.

---

## 9. Deletion ledger

| Phase | Deleted |
|---|---|
| P0.2 | legacy syscall dispatcher and generated bridge; alternate backend and native capability probes; backend selector and reference-only harness legs. Retained `worker_threads.c`, `worker_futex.c`, and the translated clock fastcall. |
| P1 | `idle_host_task`; the condvar timer thread; the ext-user round-robin owner poll; `handle_event` bind/unbind for ext-user; the finish-time `ext_instruction_fetch` bind; `ext_sweep_reaped`; dispatcher counters, canary, phase stores and `check_memory` loops; zygote REAP polling; thread-exit polling; the control-page memset; `projection_collapse`; PROTECT-as-UNMAP |
| P2 | separate `lkl_ext_user_begin/end`/`set_xstate`/`get_xstate` call sequences; the RUNNING-ack wait; `guest_worker_retire` from the mm release notifier and from under `task_bind`; the `exit_generation` re-poll herd; whole-VMA notifier UNMAPs; `ext_instruction_fetch`'s LKL-CPU fetch; synchronous image I/O under the CPU; the per-256 B console write |
| P3 | the `runner_mapping` registry, `runtime_registry/commit`, `accessible_prefix`, `mapping_sources`, shared alias/lease/canonical-window, `shared_ranges`; supervisor control-copy to external pages and the signal-frame refresh; per-thread translation workers, islands and Capstone decoders; `table_mode=fresh`; Capstone on the translation path and the global decode cache; `direct_link_safe=false` for JMP/CALL; REAP protocol and `zygote_lock`; static 64-slot runner `.data` |
| P4 | `kernel_driver` threads and `start_driver`; `task_bind`; ext-user bind/unbind/try_bind; the event-owner loop and `process_events` pipe; per-task host threads and `sched_sem`; the timer thread; hot-path `lkl_cpu_get/put`; the P1 interim direct-control driver waits |
| P6 | all A/B flags; PS5 env knobs (the config file replaces them) |

---

## 10. Risks and open questions

| Risk | Phase | Mitigation |
|---|---|---|
| A missed blocking host path on the executor stalls the whole kernel | P4 | P0 token-held host-call log; the P4 blocking-call census as a gate; an executor stall watchdog (busy section > 10 ms logs the fiber's stack); kthreads converted before external tasks |
| Fiber stack overflow (ext4, network stack, seccomp BPF) | P4 | stack painting on current kernel stacks first; 64 KiB stacks with a 16 KiB guard; `CONFIG_FRAME_WARN` audit |
| Sleeping in atomic context during revocation | P2/P4 | D8 rule; atomic waits counted per site; native-map invariant checker in G-mm |
| Asynchronous resume races with pause_pending and the vfork CPU snapshot | P2 | `probe-ext-user-vfork-pause-exec` (50 iterations), `probe-ext-user-pause-state`, the dash vfork async-pause case |
| uaccess TLB and notifier-free PROTECT rely on UP and on every PTE writer using the hooks | P2/P3 | audited writer list in the patch; invariant checker in CI; recorded as an SMP blocker |
| COW REPLACE ordering against `folio_put` in `wp_page_copy` | P2 | a written ordering proof before landing; fork/COW fixtures under the invariant checker |
| Can PS5 set the GS base, hold RW+RX aliases, use `pdfork`, use `EVFILT_PROCDESC`, use `EVFILT_TIMER` semantics on FreeBSD 11? | P1/P3 | bounded console probes (PS5_PLAN rules) before the dependent PS5 build; each has a stated fallback (P3.X alias fallback, P3.L auto-reap fallback, K1 relative timers) |
| Wine/Proton use GS; cost of rewriting GS-prefixed operands | P3 | census first; slow-path rewrite only for GS-prefixed ops |
| Spinning burns PS5 cores | P2/P4 | only the executor spins; adaptive budget; disabled under oversubscription; measured on the PS5 profile |
| Pinning mm pages until death raises memory under 6 GiB | P2 | the pin is released at the munmap acknowledgement (usually µs); reaper latency is measured |
| Shadow stack, linking and inline caches lose precise state | P3 | recovery metadata for every new sequence; signal matrix; longjmp/exception fixtures |
| Persistence key management (HMAC) | P3 | the key is created per supervisor install and stored outside the guest image; a tamper test |
| Futex domain races (waiter ordering, realtime clock jumps, pause in critical section) | P5 | gated on measured need; a model check or stress test; spurious wake is allowed by futex(2) |
| Topology change affects cgroups, cpusets and LKL per-CPU assumptions | P5 | its own design review; rseq stays ENOSYS until native CPU ids are real |
| PID1 boot target bounded by guest-side waits (pollinate, cloud-init, udev) that the runtime cannot remove without masking | all | judge by the timeline tool's runtime-attributable share; never mask units or extend timeouts |
| VM noise hides small wins | all | fixed slot H, three runs, spread reported; claims only beyond the spread |
| Lanes collide in large files | all | P0.3 split, one owner per file, patch ranges, contracts fixed at P2 start |
| Review amendment R10: PS5 gates and console probes unavailable under the user's boundary rule | P0–P5 | in-repo PS5 toolchain/shim copies (`ps5/from-ps5_wayland/`) before any G-PS5 run; console probes only with explicit user permission; fallbacks are the default designs |
| Review amendment R8: illegal sleeps are invisible (`PREEMPT_NONE`, `TINY_RCU`, no `DEBUG_ATOMIC_SLEEP`) | P2/P4 | `CONFIG_DEBUG_ATOMIC_SLEEP` CI profile; `might_sleep()` at every new sleep point |
| Review amendment R7: asynchronous retirement frees still-mapped PFNs if the pin is only `mmgrab` | P2 | `mmget`-held projection or folio references on present PFNs; reallocation fixture |

Open questions that P0 must answer before the dependent phase starts:
- ext-user M-null;
- how much of M-exec-pid1 is poll latency versus discovery;
- M-busy during boot;
- Linux faults per exec and their latency;
- the frequency of atomic-context revokes;
- the per-number syscall mix of PID1 and the desktop (futex, poll, yield, identity shares);
- the origin of the remaining ~530 voluntary switches per warm child;
- zero use of the bounce copy slots.

---

## 11. Target summary

Each target is the exit criterion of the phase named in the column. Values
marked [estimate] come from the review cost models and must be re-based on the
P0 numbers, keeping the stated ratio, if P0 shows a different starting point.

| Metric | Today | P1 | P2 | P3 | P4 |
|---|---:|---:|---:|---:|---:|
| M-exec-d (mean) | 35.9 ms | ≤ 28 ms | ≤ 20 ms | ≤ 14 ms | ≤ 10 ms |
| M-exec-s | 7.1 ms | ≤ 7.5 ms | ≤ 7.5 ms | ≤ 5 ms | ≤ 5 ms |
| M-exec-pid1 | ~930 ms (stale) | ≤ 3 × M-exec-d | ≤ 1.5 × | ≤ 1.5 × | ≤ 1.2 × |
| M-null p50 | P0 | improved | ≥ 3× vs P0 | — | ≤ 10 µs (≤ 3 µs on a spin hit) [estimate] |
| M-disc (warm) | 66 | 66 | ≤ 15 | ≤ 5 (forked child ≤ 2) | ≤ 5 |
| M-sem per exec | 16.3 k | ≤ 3 k | ≤ 3 k | — | ~0 (no semaphores) |
| M-timer | 1,081 | ≤ 1.2 | ≤ 1.2 | — | timer thread gone |
| M-entry (LKL entries / bind pairs per syscall) | ~14 / 3 | — / 1 | ≤ 2 / 1 | — | 1 / 0 |
| Projection transactions fork/COW/munmap | ≥1 per VMA / 3 / 2 | — | 1 / 1 / 1 | — | — |
| M-thr (supervisor threads, 1 k tasks) | ≥ 1 k [from code] | — | — | — | ≤ 24 |
| M-disp `fib(30)` vs native | P0 | improved 2–3× [estimate] | — | ≤ 1.5× | — |
| M-ssh | 488–602 s (stale) | timeline | ≤ 250 s | — | ≤ 120 s, or runtime share ≤ 30 s |
