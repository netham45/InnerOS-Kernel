# PS5 profiling campaign: where Ubuntu and BusyBox spend their time

Status: **plan only.** Nothing in this document has been built, run on the
console, or run on kvmhost. All code locations were read in this worktree at
`c1c5023`, which carries uncommitted changes in `host/freebsd/worker.c`,
`src/lkl/worker_process.c` and other files. `worker.c` and `worker_process.c`
were being edited by another lane while this was written, so line numbers in
those files can drift by tens of lines; re-resolve them by function name.
Statements not verified by reading code or artifacts are marked
**[INFERENCE]**.

Historical-plan note (2026-10-21 umtx cutover): H1's old Prospero polling path
and profile-only K16P/`LKL_PROFILE_FORCE_POLL_NS` configuration are now removed.
The baseline source facts and campaign design below remain historical;
`scripts/run-profile-units.sh` now accepts K4/K16 only. Reproducing the old poll
requires baseline `1e49e8c`, not a runtime fallback. See `PROFILING_RESULTS.md`
for the corrected timeout-ABI probe, measured fix and bounded qualification.

The campaign is one coordinated measurement run. Its job is to explain
**all** wall time on the real PS5, for one Linux syscall and for one second of
guest time, and to say which part comes from a fixable defect and which part
is the inherent cost of MIXED 16 KiB handling.

Architecture rules that every instrument and every fix class below respects:

- guest instructions run natively; nothing emulates them;
- MIXED blocks are handled only by guards plus SHARED_PRE/SHARED_POST;
- no new kernel writes;
- none of 0148, 0149 or `ad26bdb`;
- no dependence on native signals;
- the launcher is not touched.

Contents:

- §0 Evidence and the hypotheses it suggests
- §1 Time-budget model
- §2 Instrumentation points
- §3 Per-endpoint and per-PC/page attribution without overflow
- §4 Microbenchmarks
- §5 The workload set and how the campaign runs
- §6 Decision tree
- §7 Ordering, risks, perturbation, and how the campaign checks that the numbers add up
- §8 Implementation work list for the executing agent
- §9 Code locations verified for this plan

---

## 0. Evidence so far and the hypotheses it points to

### 0.1 Arithmetic from existing artifacts (verified by reading the logs)

**Ubuntu PID1 endpoint, native worker 1545** in
`artifacts/ps5/20261021T165240Z-ubuntu-init/04-payload-log.stdout`. These are
the `ubuntu_control_diagnostic` `control_checkpoint` records:

| ps5log ms | control events | raw requests (`request_head`) | SHARED_PRE | SHARED_POST | syscall events |
|---:|---:|---:|---:|---:|---:|
| 70,051,667 | 65,536 | 505,429 | 32,646 | 32,519 | 210 |
| 70,162,441 | 131,072 | 1,000,421 | 65,379 | 65,231 | 219 |
| 70,381,515 | 262,144 | 1,987,111 | 130,945 | 130,726 | 227 |
| 70,816,752 | 524,288 | 3,960,677 | 262,028 | 261,757 | 236 |

- Between the first and last rows, 458,752 events took 765.1 s. That is
  **1.668 ms per control event**, and the rate holds steady across all rows.
- The 3,455,248 raw requests in that span average **221 µs per raw request**,
  at **7.53 raw requests per event**.
- Almost all events are SHARED_PRE/SHARED_POST pairs. Syscalls are under 0.1%.

**BusyBox `/init`**, `artifacts/ps5/20261021T100713Z-busybox5-captured-init/`:

- The `persistent_shared_alias_counts.control_requests` values over all
  endpoint snapshots sum to about **2.26 M**.
- `BEGIN` to `BUSYBOX_BOOT_PASS` took 477.8 s.
- That is about **211 µs of wall time per raw request** **[INFERENCE: the
  snapshots overlap exec generations, so the sum is approximate]**.

**Generator epoch** (same Ubuntu artifact, `linux-syscall-events.json`):

- Child 36 makes 88 Linux calls between 71,715,022 and 71,812,744 ms.
- Its largest gaps are:
  - 53.7 s after `rt_sigprocmask`, while waiting for child 37;
  - 15.5 s after `read(0)` of 65 bytes, i.e. the parse that Main reported.
- Child 37 is `snapd-env-generator`. It lives 54.5 s and makes only 55 Linux
  calls, including a 17.6 s gap after `rseq`, which is still glibc startup.
- Destroy-time counters:
  - endpoint 1549 (child 36): 18,222 control events, 191,272 raw requests,
    9,066 SHARED_PRE;
  - endpoint 1550 (child 37): 26,445 events, 237,013 raw requests,
    13,114 SHARED_PRE.

**Guard decode fetches** (`ubuntu_fetch_kind`, site `shared_guard_decode`):

| Endpoint | Guard decode fetch attempts | SHARED_PRE | Ratio |
|---|---:|---:|---:|
| 1545 | 1,544,259 | 514,753 | 3.00 |
| 1549 | 27,198 | 9,066 | 3.00 |
| 1550 | 39,342 | 13,114 | 3.00 |

That is **exactly 3 attempts per guard**. LKL-level fetch callbacks
(`page_fetch_callbacks` = 547,954) work out to about **one real LKL fetch per
SHARED_PRE**.

**Prima facie consistency check [INFERENCE].** At about 1.67 ms per event and
about 2 events per guard:

- the 9,066 guards of child 36 come to about 30 s;
- its 15.5 s no-syscall parse corresponds to about 4.6 k guard pairs.

That is consistent with "few guards, but each costs milliseconds". None of
this is yet a measured attribution.

### 0.2 Code facts behind the leading hypothesis (verified)

**Supervisor wait on PS5.** `host/freebsd/control_page.c:239 wait_state()`
spins `RUNNER_CONTROL_SPIN_LIMIT` (= 256, `control_page.h:43`) loads. After
that, under `__PROSPERO__`, it polls with `nanosleep(100 µs)`
(`control_page.c:286-293`), because Prospero rejects the
`UMTX_OP_WAIT_UINT` timeout layout. FreeBSD uses `_umtx_op` WAIT with a
timeout at the same place (`:295-301`).

`wait_state` is the supervisor side of every one of these:

- event claim: `freebsd_control_wait_event`, `:572`;
- every request reply: `publish_requests`, `:832`, used by
  `copy_memory_unlocked`, `freebsd_control_memory`, projection flush and
  apply, and resume;
- fork and thread-create acknowledgements.

**Worker wait.** The worker blocks in a raw `UMTX_OP_WAIT_UINT` without a
timeout (`runner_trampoline.c:2615 service_loop`, about `:2629`) and wakes the
supervisor with `UMTX_OP_WAKE` (`runner_wake`, `:1556`). On PS5 the
supervisor is not sleeping on umtx, so that wake is wasted. The supervisor
only notices the state change at the end of its current nanosleep.

**Raw requests.** One raw request is one `enqueue_request`, which bumps
`request_head` (`control_page.c:795-828`). Fixed-size bulk copies are split
into 64 KiB slots (`RUNNER_CONTROL_BULK_BYTES`, `control_page.h:35`), with up
to 16 slots per publish.

**Projection operations are one round trip per 16 KiB block.**
`freebsd_control_projection_apply_dedicated`, `control_page.c:2255`, is called
from `guest_worker_vm_project`, `worker.c:13410`. Scratch prepare and flush,
`worker.c:15990` and `:16213`, add a SCRATCH operation, a copy, and a PROTECT
or RESERVE operation per block.

**Logging.** The runtime log forwarder sleeps 1 ms after every line
(`ps5/stages/runtime_stage.c:118 forward_logs()`, which calls
`ps5log_flush_wait(1)`, a `nanosleep` at `ps5/probes/ps5log.c:278`).

- The kernel console host op `lkl_service_console_write`
  (`src/lkl/service.c:180`) is a blocking `write()` into the same pipe.
- Lines are capped at 1,023 bytes (`runtime_stage.c:122`), and the ps5log ring
  is 256 × 1 KiB (`ps5log.c:20-22`).

### 0.3 Hypotheses the campaign must discriminate

| ID | Hypothesis | Class |
|---|---|---|
| H1 | Prospero control wait quantum: each raw request and each event claim costs at least one `nanosleep(100 µs)` poll, whose real duration on PS5 is unknown. This dominates guard cost. | defect (transport) |
| H2 | Request multiplicity: about 7.5 raw requests per event (about 15 per guard pair), plus one projection-service round trip per 16 KiB block, are protocol overhead that could be batched. | defect (protocol) |
| H3 | The LKL CPU is held across native control round trips: `vm_project` is called from the LKL `project` callback, and `lkl_ext_user_begin` wraps pin/unpin. Other endpoints queue on `cpu.sem`. | defect (lock scope) |
| H4 | Sticky MIXED blocks: guards repeat on blocks whose missing slots are faultable (`partial_presence`, 66–74 % of unique MIXED in the child census), and the resident allow-list never hits (`already_resident_guards` = 0). | defect (residency/quartet completion) or inherent |
| H5 | Per-guard instruction refetch: each SHARED_PRE fetches guest code through LKL (`shared_guard_decode`, `worker.c` around line 4411), with 3 attempts per guard. | defect (decode caching) |
| H6 | Host scheduling: an endpoint that is "RUNNING", or a supervisor thread, is off-CPU (preempted). Possible causes are PS5 core limits, spinning, or too many threads. | defect (threads/affinity) or environment |
| H7 | Timer/IRQ granularity: LKL timer lateness, `HZ=100` (`vendor/lkl/arch/lkl/Kconfig:132-134`), and timer-thread condvar wake cost stretch Linux sleeps and IRQ delivery. | defect (host timer) |
| H8 | Log backpressure: the 1 ms-per-line forwarder or a full pipe blocks the console writer while it holds the LKL CPU, or blocks diagnostic writers. | defect (logging) |
| H9 | A livelock that consumes events without progress, in the class of the former vDSO seqlock retry. | defect (correctness) |
| H10 | Translator churn: rediscovery or invalidation storms, or repeated authentication fetches of unchanged bytes. | defect or cold-start inherent |
| H11 | Fork/exec cost: a fresh worker per fork (`worker_pool_claim`) refaults everything lazily; reimage costs one round trip per block. | partly inherent (lazy faults are mandated) |
| H12 | Storage: synchronous `pread`/`pwrite` per iovec and double caching (`host/freebsd/lkl_image_file.c:190/221`). | defect or inherent I/O |
| H13 | Translated-native overhead: direct links are disabled (`direct_links` = 0 in `translation_counts`), so every block pays a dispatcher lookup and the pause check. | inherent to the cooperative-pause design, but bounded |
| H0 | After removing defects H1–H12, the remaining guard count × irreducible per-guard cost still exceeds systemd's stock 90 s generator alarm. | **inherent MIXED cost** → user scope decision |

---

## 1. Time-budget model

### 1.1 Entities

- **Endpoint (e):** one native runner thread with its control page, i.e. one
  Linux task that is executing natively. Identified as
  `native_worker`/`native_lwp`/`linux_pid`/`linux_tid`.
- **Driver (d):** the supervisor thread serving that endpoint. This is
  `kernel_driver`, `src/lkl/worker_process.c:2678`, or the event owner.
- **LKL CPU:** the single LKL CPU (`vendor/lkl/arch/lkl/kernel/cpu.c`). It is
  `!SMP` (`Kconfig:3`).
- **Window (w):** a fixed wall interval, 1 s by default. A window is
  identified by its start TSC.
- **Epoch:** an analysis interval assembled from windows. Examples:
  - BusyBox `BEGIN`→`BUSYBOX_BOOT_PASS`;
  - child 36 `alarm(90)` arming → SIGALRM;
  - `snapd-env-generator` exec → exit;
  - Ubuntu start → systemd banner → "Freezing execution".

### 1.2 Endpoint ledger: an exclusive state partition, so it closes by construction

For every endpoint *e* and window *w*, with wall time *W*:

```
W = R_cpu + R_off + Q + S + K + Z
```

| Term | Meaning | Measured where |
|---|---|---|
| `R_cpu` | Control page RUNNING and the worker thread on a CPU: guest code, guards, dispatcher | Worker. TSC at resume and park; thread CPU clock at resume and park. |
| `R_off` | RUNNING but not on a CPU (host preemption) | `R_wall − R_cpu` |
| `Q` | Event published (PARKED) but not yet claimed by the supervisor (claim latency) | `claimed − published` |
| `S` | SUPERVISOR_BUSY: event claimed, reply not yet published | Supervisor phase ledger (§1.3) |
| `K` | REPLY_READY published until the worker is running guest code again (wake latency plus the worker's post-reply service) | Worker TSC at resume minus the supervisor's reply TSC |
| `Z` | Endpoint does not exist yet or has retired within the window (lifetime edges) | Lifecycle records |

`S` is further split by event kind (SYSCALL, DISCOVERY, SHARED_PRE,
SHARED_POST, FXSTATE, MEMORY, CPU_FAULT, PAUSE, …; `control_page.h:89-100`).
`S` also contains **Linux-blocked** time, `S_blk`: the task sleeps inside LKL
in `waitid`, `nanosleep`, `poll` and similar. That is guest idle, not cost.
§1.3 separates it.

### 1.3 Supervisor phase ledger: exclusive and nested, so `S` and `Q` decompose with no residual

Each driver thread keeps a thread-local phase stack. Entering a phase pauses
the enclosing phase. TSC deltas accumulate into the endpoint whose event the
thread currently owns, under (event kind, phase). The phases:

| Phase | Covers | Bracket location (§2) |
|---|---|---|
| `p_handoff` | Event claimed by the owner or `guest_worker_wait`, until the driver starts `handle_event` | `kernel_driver` / `handle_event` entry |
| `p_lkl_cpu_wait` | Blocked on the LKL CPU semaphore (`cpu.sem`) | `service_sem_down` classified by semaphore (§2, I-14) |
| `p_bind` | `bind_process` minus `p_lkl_cpu_wait` | `worker_process.c:1660` |
| `p_lkl_syscall` | `lkl_ext_user_syscall` or resume, CPU held | `ext_run_job` (`:2130`) |
| `p_linux_blocked` | `sem_down` on a task `sched_sem` while inside an LKL call: the Linux task sleeps and the CPU is released | `service_sem_down` (non-CPU semaphore) |
| `p_lkl_fault` | `lkl_ext_user_page_fault` / `lkl_ext_user_fault` | `ext_run_job` |
| `p_lkl_pin`, `p_lkl_unpin` | `lkl_ext_user_pin_access` / `lkl_ext_user_unpin_access` (`vendor/lkl/arch/lkl/kernel/ext_user/uaccess.c:339/470`) | `ext_complete_shared_access` `:2470`, `ext_retire_shared_access` `:2614`, `ext_release_shared_pin` `:2654` |
| `p_lkl_fetch` | `ext_instruction_fetch` (`:750`), sub-keyed by fetch site (authenticate/discovery/eager/shared_guard_decode) | same |
| `p_lkl_flush` | `lkl_ext_user_flush_projection` after actions | `worker_process.c` around `:2351` |
| `p_lkl_other` | `set_xstate`, signals, exit, bind bookkeeping | `ext_run_job` |
| `p_vm_project` | `guest_worker_vm_project` CPU work (mirror copy and diff, classification, census), excluding nested request waits | `worker.c:13410` |
| `p_map_census` | `projection_native_map_invariant` `KERN_PROC_VMMAP` sysctl (unconditional on PS5) | `worker.c:13055` |
| `p_revoke_stop` | `shared_stop_for_revoke`, waiting for sibling endpoints to park | `worker.c:10840` |
| `p_scratch_io` | `projection_backing_transfer` `pread`/`pwrite` of canonical backing | `worker.c` scratch prepare/flush |
| `p_guard_decode` | Decoder work for the SHARED_PRE footprint, excluding fetch | `worker.c` around `:4395-4440` |
| `p_translate` | `freebsd_translation_worker_resolve`, page-image install, publication | `translation_worker.c:4651` |
| `p_invalidate` | `freebsd_translation_worker_invalidate` | `translation_worker.c:6025` |
| `p_ctl_wait` | `publish_requests` → `wait_state` (`control_page.c:832/239`), sub-keyed by request operation (`control_page.h:102-124`) and split into `spin_hit` / `poll_sleep` / `umtx_sleep` | `control_page.c` |
| `p_fork_spawn` | `worker_pool_claim` wait (`worker_process.c:491`), zygote spawn, child bind | fork paths |
| `p_reimage` | `guest_worker_reimage` (`worker.c:11916`) and `ext_finish_exec` (`worker_process.c:3399`) | exec paths |
| `p_log` | Time blocked in trace/console writes (pipe full) | trace `FILE` wrapper, `lkl_service_console_write` |
| `p_profile` | The profiler's own emission and sampling cost | profiler |
| `p_other` | Anything inside `S` not bracketed above. **Must be ≤ 2 % of `S` per window**; otherwise the instrumentation is extended before any verdict. | difference |

Two flags tag a phase:

- **LKL-held**: the thread owns the LKL CPU. This is true inside `p_lkl_*`
  and inside LKL→supervisor callbacks (`ext_projection_ops`,
  `worker_process.c:708-715`; `ext_native_control_enter`, `:736`).
  `p_ctl_wait` time that runs while LKL-held is additionally counted as
  `ctl_wait_under_lkl`: it is the blame source for H3.
- **endpoint-owned versus vm-owned**: the projection service LWP
  (`projection_service_start`) has its own control channel, and its waits are
  charged to the requesting endpoint's current phase.

### 1.4 LKL CPU resource ledger: a second, orthogonal identity

Per window:

```
W = H_brk + H_kernel + I_idle
```

| Term | Meaning |
|---|---|
| `H_brk` | Σ over supervisor threads of LKL-held time in bracketed `p_lkl_*` phases and callbacks, excluding `p_linux_blocked` and nested `p_lkl_cpu_wait` |
| `H_kernel` | Kernel-internal ownership: timer IRQ and softirq, kthreads, workqueues, ext4/jbd2, mmput. Equals `busy_proc − H_brk`, where `busy_proc` comes from LKL `/proc/stat` `cpu` busy fields (user+nice+system+irq+softirq+steal). |
| `I_idle` | `/proc/stat` idle + iowait |

The identity holds by Linux's own accounting (NO_HZ idle accounting). The
check `H_brk ≤ busy_proc` validates the brackets. `p_lkl_cpu_wait` is then
explained by a **blame matrix**:

- the waiter's phase × the holder's phase;
- the holder's phase is read from a global "current LKL holder phase" word,
  which each bracketed phase publishes on entry;
- holder "none" means `H_kernel`.

### 1.5 Mapping to the requested buckets

Every endpoint-window cell is assigned to exactly one requested bucket. The
mapping is fixed before the run.

| Requested bucket | Ledger terms |
|---|---|
| Native guest execution | `R_cpu`, reported as two numbers: `R_cpu`, and an estimated dispatcher/guard-check share = `dispatches × u_dispatch + guard_checks × u_guardcheck` from microbenchmarks U8 and U2. The second is an estimate inside the bucket, not a separate term, so the sum still closes. |
| Host preemption of a running endpoint | `R_off`, reported separately. H6 needs it, and lumping it into "native" would hide H6. |
| Translator discovery/fetch/invalidation | DISCOVERY-kind `Q+S+K`, plus `p_translate`, `p_invalidate`, and `p_lkl_fetch{authenticate,discovery,eager}` in any event kind |
| MIXED guard round trips | SHARED_PRE/SHARED_POST/FXSTATE-kind `Q+S+K`, split into: (a) control-channel latency = `Q + K + p_ctl_wait`; (b) supervisor handling = `p_guard_decode + p_lkl_fetch{shared_guard_decode} + p_scratch_io + p_vm_project + p_handoff + p_other`; (c) pin/unpin = `p_lkl_pin + p_lkl_unpin + p_bind`; (d) LKL CPU acquisition wait = `p_lkl_cpu_wait` |
| Projection faults and installs | CPU_FAULT/MEMORY-kind `Q+S+K`, plus `p_map_census` and `p_revoke_stop` in any kind. A revoke-parked victim's PAUSE time is charged here too. |
| LKL syscall service | SYSCALL-kind `Q+S+K` minus `p_linux_blocked`, minus the fork/exec phases |
| Linux-blocked (guest idle) | `p_linux_blocked`. This is not a cost bucket, but it is needed for closure and for the "per guest-second" denominator. |
| LKL timer/IRQ and idle | Resource ledger: `H_kernel` (timer/IRQ/kthreads) and `I_idle`. In the endpoint ledger, their impact shows as `p_lkl_cpu_wait` with holder = kernel. |
| Logging | `p_log`, plus the profiler's `p_profile` (reported, and expected near 0) |
| Fork/exec/reimage | `p_fork_spawn + p_reimage`, plus SYSCALL-kind time of clone/fork/vfork/execve and exit |
| Storage I/O | Disk-request time (I-21) charged to the LKL-held phase it occurs in. It is reported as its own bucket, with the same amount subtracted from that phase. |

**Normalizations.** `S_blk` = `p_linux_blocked`, and the runnable time per
endpoint is `W_run = W − Z − S_blk`.

- Per Linux syscall: `cost/syscall = Σ_e W_run(e) / Σ_e syscalls(e)`. It is
  reported per bucket, for the whole epoch and per syscall number (from the
  fixed 513-slot table, I-12).
- Per guest-second: each bucket's share of `Σ_e W_run(e)`. This is "where one
  second of a runnable guest goes".
- Both are reported per endpoint, and summed over endpoints, for each epoch in
  §1.1.

---

## 2. Instrumentation points

### 2.1 Build and enable mechanics

**Compile flag.** A new macro `LKL_PROFILE_LEDGER` defaults to 0. With 0,
every hook in the new header `include/lkl_profile.h` expands to
`((void)0)` or an empty `static inline`, so normal builds are unchanged.
Acceptance for this: rebuild the normal console stages before and after the
instrumentation change, and require identical SHA-256 for every runtime object
and every normal stage ELF. If the build is not bit-reproducible
**[INFERENCE: `--build-id=none` suggests it is]**, compare
`llvm-objdump -d` text instead.

**PS5 build.** Add `ps5/build-console-stages.sh --profile`, parallel to
`--diagnostic`/`--ubuntu-diagnostic` (`:19-22`). It adds:

- `-DLKL_PROFILE_LEDGER=1` to `common` and `compile_s`, for the dispatcher
  mailbox;
- `-DPS5_PROFILE_CAMPAIGN=1` to `build_stage`.

It writes stages under `build/ps5/console-stages-profile/`, so normal and
diagnostic payloads are never overwritten.

**FreeBSD/kvmhost build.** Add a Makefile variable `PROFILE_LEDGER=1`. It
appends `-DLKL_PROFILE_LEDGER=1` and builds separately named binaries
(`build/profile/lkl-process-abi[-ps5profile]`,
`build/profile/lkl-translated-runner[-ps5profile]`), following the existing
`PS5_PROFILE` binary-naming pattern (`Makefile:33-44`).

**Runtime keys.** On PS5, `getenv` is `lkl_config_get`
(`include/lkl_config.h:17-18`). The keys are therefore compiled into the
stage config string in `load_stage_config` (`runtime_stage.c:172-212`), under
`#if PS5_PROFILE_CAMPAIGN`:

```
LKL_PROFILE_LEDGER=1
LKL_PROFILE_WINDOW_MS=1000
LKL_PROFILE_SAMPLE_US=1000
LKL_PROFILE_TOPK=128
LKL_MIXED_CENSUS=1
LKL_PROCESS_TIMELINE=1
LKL_WORKER_POOL_PROFILE=1
LKL_DISK_ATTRIBUTION=1
```

`LKL_UBUNTU_DIAGNOSTIC` is **not** set in the profile build. Its first-PC
tables overflow and its checkpoint dumps write about 1,000 lines in a burst.
The profile build replaces them (§3).

Keys must be read **after** `lkl_config_load`, not in constructors. Existing
`LKL_SWITCH_PROFILE` and `LKL_FIBER_PROFILE` are read by constructors in
`vendor/lkl/tools/lkl/lib/posix-host.c`, built without `lkl_config.h`, so
they are probably unreachable on PS5 **[INFERENCE from the LklCore scout;
verify]**.

**Output path.** All profile output goes through the runtime `trace`
`FILE` (`runtime_stage.c:359-367`), never stderr. Several existing
diagnostics (`lkl_disk_read_attribution`, `zygote_lock`,
`native_control_deadline`) print to stderr, which the PS5 collector does not
capture **[INFERENCE]**. The profile build redirects those to the trace.

### 2.2 Clocks

| Clock | Use | Note |
|---|---|---|
| **TSC** (`lfence; rdtsc`) | Every hot-path pair: phases, states, request waits | Existing reader: `src/lkl/time_page.c:34 read_tsc`. Frequency from `sysctlbyname("machdep.tsc_freq")` (`:43`). The PS5 bootstrap's `time_page` stage needs it and succeeds, so the TSC is probably usable **[INFERENCE]**. U0 must confirm invariance and cross-thread/cross-process monotonicity before the TSC is used for cross-process pairs. |
| `CLOCK_MONOTONIC` | Cross-process pairs if U0 rejects the TSC cross-core; window boundaries; agreement with ps5log ms stamps | Already used everywhere (`control_page.c:205`, `worker.c` `monotonic_nanoseconds`, `service.c:38`). Its cost on Prospero is measured in U0. |
| `CLOCK_THREAD_CPUTIME_ID` (fallback `getrusage(RUSAGE_THREAD)`) | `R_cpu` and supervisor-thread on-CPU time | Called by the worker as a raw syscall only at park and resume. Availability on Prospero is measured in U0 **[INFERENCE: unverified]**. |
| ps5log ms stamp (`ps5log.c:41`, `CLOCK_MONOTONIC`) | Independent wall check | Already on every line |

### 2.3 Instrumentation table

Overhead bounds assume U0 confirms rdtsc ≤ 40 ns and a raw `clock_gettime`
syscall ≤ 2 µs on PS5. Measured event costs on PS5 today are about 1.67 ms,
and on kvmhost about 60 µs (`PROFILE_REPORT.md:46-63`). Bounds are stated per
event and as a fraction of the PS5 event cost.

| ID | File : function | Measures | Kind | Clock | Overhead bound | Enable |
|---|---|---|---|---|---|---|
| I-1 | `host/freebsd/runner_trampoline.c:3084 publish_event()` (worker park) | `R_wall`, `R_cpu` accumulation; park TSC; `run_count` | Per-endpoint accumulators in a new control-page ledger block (single writer) | TSC + thread CPU clock | 1 rdtsc + 1 raw syscall per event: ≤ 2.1 µs (≤ 0.13 % PS5, ≤ 3.5 % kvm) | `LKL_PROFILE_LEDGER` + ABI flag `RUNNER_CONTROL_ABI_PROFILE_LEDGER` (new bit, `control_page.h:45-53`) |
| I-2 | `runner_trampoline.c:2615 service_loop()` at the umtx wake (about `:2629`) and at RESUME publication (about `:2985-3020`) | `K` = resume TSC − supervisor `reply_tsc`; worker umtx-wait time; per-request service time by operation (`runner_requests` already counts) | Accumulators [op] count/TSC | TSC | 2 rdtsc per request: < 0.1 µs | same |
| I-3 | `runner_trampoline.c:2057 execute_projection_queue()` | Native mmap/munmap/mprotect time per projection operation kind (MAP/RESERVE/SCRATCH/PROTECT/UNMAP) | Accumulators [kind] | TSC | < 0.1 µs/op | same |
| I-4 | `host/freebsd/translation_dispatch.S` `DISPATCH_BREADCRUMB` (`:60-78`, site 3 at `freebsd_translation_dispatch_lookup`, about `:951`) | Per-dispatch guest PC mailbox and `dispatch_count`, for the PC sampler and the U8 dispatcher model | Store into a **new** dedicated ledger mailbox, not the latency record that breadcrumbs currently borrow (`:1336/1352/1360`). Breadcrumbs and `EVENT_LATENCY` are mutually exclusive today (`control_page.c:365-367`). | none (a counter) | 1 load + 2 stores + 1 inc per dispatch, about 2 ns. U8 measures it. | Compiled under `#if LKL_PROFILE_LEDGER` (today it is `#if PS5_STAGE_DIAGNOSTIC`) and gated at run time by the ABI flag, as the macro already does (`testl $8, 12(%r10)`) |
| I-5 | `host/freebsd/control_page.c:572 freebsd_control_wait_event()` | `Q` = claim TSC − worker publish TSC (or `claimed_ns − published_ns` monotonic fallback; fields exist, `control_page.h:282-283`) | Accumulator [event kind] plus a log2 histogram (16 bins) | TSC/monotonic | < 0.1 µs | `LKL_PROFILE_LEDGER` |
| I-6 | `control_page.c:239 wait_state()` | Per call: spin iterations until hit; number of `nanosleep` polls (PS5) or umtx waits (FreeBSD); the **actual duration of each poll sleep**; total wait | Accumulators [caller op] + log2 histogram of poll-sleep duration | TSC | 2 rdtsc per poll: < 0.1 µs | same |
| I-7 | `control_page.c:832 publish_requests()` and `:795 enqueue_request()` | `p_ctl_wait` per request op (COPY_IN/OUT, MMAP/MPROTECT/MUNMAP, PROJECTION, RESUME, CODE_MAP, …); requests per publish (batching factor); bytes | Accumulators [op] count/TSC/bytes; histogram per op | TSC | < 0.1 µs | same |
| I-8 | `src/lkl/worker_process.c:4023 handle_event()`, `:2678 kernel_driver()` | Event-scoped phase stack root; `p_handoff`; per-event total `S` by kind | Phase-stack push/pop | TSC | 4 rdtsc per event | same |
| I-9 | `worker_process.c:2130 ext_run_job()` (`lkl_ext_user_syscall` at about `:2170`, page_fault, fault, resume, set_xstate) | `p_lkl_syscall`, `p_lkl_fault`, `p_lkl_other`; LKL-held flag | Phases | TSC | < 0.2 µs | same |
| I-10 | `worker_process.c:2470 ext_complete_shared_access()`, `:2614 ext_retire_shared_access()`, `:2654 ext_release_shared_pin()` | `p_lkl_pin`, `p_lkl_unpin`; pages pinned per access | Phases + counters | TSC | < 0.2 µs | same |
| I-11 | `worker_process.c:750 ext_instruction_fetch()` (+ `worker.c:8642 translation_fetch()`, `:6669 worker_resume_lkl_handoff_locked()`) | `p_lkl_fetch[site]`; EINPROGRESS deferrals and handoff loops per guard (explains the 3.0 attempts per guard) | Phase + counters [site] | TSC | < 0.2 µs | same |
| I-12 | `ext_run_job` exit | Per Linux syscall number: count, `S` total, LKL-held time, `p_linux_blocked` time | **Fixed 513-slot table** (numbers ≥ 512 share slot 512, the pattern of `LKL_GENERATOR_ATTRIBUTION`, `worker.c` about `:2138`): no overflow possible | TSC | < 0.1 µs | same |
| I-13 | `src/lkl/service.c:115 service_cpu_acquire()` (host hook `cpu_acquire`, called at `cpu.c:104 lkl_cpu_get` entry) | Count of LKL CPU acquisitions per phase | Counter | none | about 1 ns | always installed in profile builds (`service.c:364`) |
| I-14 | `service.c:121 service_sem_down()` | `p_lkl_cpu_wait` when the semaphore is `cpu.sem`, else `p_linux_blocked`/scheduler handoff. The `cpu.sem` pointer is identified by wrapping `sem_alloc`/`mutex_alloc` in `service_host_ops`: `lkl_cpu_init` allocates `cpu.lock` then `cpu.sem` first (`cpu.c:283-287`). U4c validates the classification under forced contention. Records the holder phase at wait start for the blame matrix. | Phase + blame matrix [waiter phase][holder phase] | TSC | 2 rdtsc per `sem_down` | profile builds install the wrapper unconditionally. Today the wrapper is installed only for `LKL_TRANSPORT_PHASES`/`LKL_LOCK_ORDER_ASSERT` (`service.c:359-367`). |
| I-15 | `worker_process.c:659 ext_projection_project()`, `:685/695/701` callbacks, `:736/743 ext_native_control_enter/leave` | LKL-held flag for nested native control, i.e. `ctl_wait_under_lkl` (H3) | TLS depth + accumulator | TSC | negligible | same |
| I-16 | `host/freebsd/worker.c:13410 guest_worker_vm_project()`, `:13055 projection_native_map_invariant()`, `:10840 shared_stop_for_revoke()` | `p_vm_project`, `p_map_census` (sysctl time; entries parsed), `p_revoke_stop` (siblings stopped; wait) | Phases + counters | TSC | < 0.2 µs | same |
| I-17 | `worker.c:15990 projection_scratch_prepare()`, `:16213 projection_scratch_flush_impl()`, `projection_backing_transfer` | `p_scratch_io` (`pread`/`pwrite` bytes and time); scratch blocks per guard | Phases + counters | TSC | < 0.2 µs | same |
| I-18 | `worker.c:16382 guest_worker_complete_shared_access()` (`pin_stops++` at `:16464`); SHARED_PRE decode near `:4395-4440` | Per guard: footprint size, MIXED cause of each touched block, whether a new alias was pinned, `p_guard_decode`; **pair cost** = POST resume TSC − PRE publish TSC fed to the guard sketch (§3) | Sketch + exact per-cause totals | TSC | < 0.5 µs | same |
| I-19 | `host/freebsd/translation_worker.c:4651 freebsd_translation_worker_resolve()`, `:3797 authenticate_source_page()`, `:3859 resolve_block()`, `:6025 freebsd_translation_worker_invalidate()` | `p_translate` (split fetch/auth/decode/emit/publish; reuse the existing `LKL_TRANSLATION_PUBLICATION_PROFILE` buckets as accumulators, not per-resolve lines); `p_invalidate` + blocks retired; rediscoveries (key pc → invalidation epoch) | Phases + counters | TSC | < 1 µs per resolve | same |
| I-20 | `vendor/lkl/tools/lkl/lib/posix-host.c:633 timer_alloc()`, `:706 timer_set_oneshot()`, `:580 freebsd_timer_thread()` (host library, not kernel). Wrapped from `service_host_ops` rather than edited: wrap `timer_alloc` to interpose `fn`, wrap `timer_set_oneshot` to record the deadline. | Timer reprogram count; fire lateness (callback TSC − programmed deadline) histogram; callbacks; `lkl_trigger_irq` runs versus deferrals (pending IRQ at put) | Counters + histogram | TSC/monotonic | < 0.2 µs per timer op | profile builds |
| I-21 | `host/freebsd/lkl_image_file.c:190 read`, `:221 write`, `:248 flush` (existing `LKL_DISK_ATTRIBUTION` read buckets, `:161`) | Storage I/O time, bytes and calls for read, write and fsync; caller phase (LKL-held or not) | Accumulators [op][size bucket] | TSC | < 0.2 µs per I/O | `LKL_DISK_ATTRIBUTION=1`, extended to writes/flush; emitted per window to the trace, not at close to stderr |
| I-22 | `service.c:180 lkl_service_console_write()`; trace `FILE` creation in `runtime_stage.c:359-367` (profile build uses `funopen`/`fwopen` with a timed write callback); `runtime_stage.c:118 forward_logs()` | `p_log`: writer-blocked time and bytes; forwarder lines, bytes, `ps5log_flush_wait` sleep total; pipe backlog (`FIONREAD`) high-water mark | Accumulators | TSC | < 0.2 µs per write | `PS5_PROFILE_CAMPAIGN` |
| I-23 | `worker_process.c:491 worker_pool_claim()`, fork child creation (`result->forks++`, about `:3680`), `:3399 ext_finish_exec()`, `worker.c:11916 guest_worker_reimage()`, `host/freebsd/zygote_client.c:543 runner_zygote_spawn()` | `p_fork_spawn` (pool-empty waits, spawn), `p_reimage` (munmap round trips per block), refaults in the first N ms after fork per child | Phases + counters | TSC | < 1 µs per fork/exec | same; `LKL_WORKER_POOL_PROFILE` / `LKL_PROCESS_TIMELINE` also on |
| I-24 | New `src/lkl/profile_ledger.c` emitter/sampler thread (one per runtime; never holds the LKL CPU or resume locks) | Window snapshots and deltas (§3); 1 kHz endpoint-state/PC sampler (control-page `state`, driver phase word, mailbox PC); LKL `/proc/stat` and `/proc/schedstat` every 10 s via `lkl_sys_openat`/`read` (charged to `p_profile`) | Emitter | TSC/monotonic | 1 thread; < 0.5 % of one core at 1 kHz; one LKL entry per 10 s | `LKL_PROFILE_LEDGER=1` |
| I-25 (optional) | `host/freebsd/supervisor_profile.c:442 supervisor_profile_start()` (`profil(2)`, no signals; one 60 s checkpoint from `checkpoint_main` `:417`) | Supervisor on-CPU hot functions | Histogram | statclock | kernel sampling | `LKL_SUPERVISOR_CPU_PROFILE=1`. Whether Prospero supports `profil` is unknown **[INFERENCE]**; run only in W1 first. |

**Not used on PS5:**

- `LKL_WORKER_CPU_PROFILE`. It arms `ITIMER_PROF` and SIGPROF in the worker
  (`runner_trampoline.c:1158-1159`, `setitimer` near `:2490`). That is a
  native-signal mechanism, and the rules forbid relying on one.
- `LKL_EVENT_LATENCY` in long runs. Its per-kind sample arrays grow by
  realloc without bound, and allocation failure drops samples silently
  (LklCore scout, `worker.c` about `:1390`). It may be used in W1 only, as a
  cross-check of I-5/I-6/I-8.

`procctl` profiling does not exist and is forbidden on PS5:

- the only `procctl` in the repository is the `PROC_PDEATHSIG_CTL` refusal in
  the kvmhost restriction shim (`host/freebsd/ps5profile/ps5_profile.c:327`);
- `ps5/compat/include/sys/syscall.h:52-53` marks `SYS_procctl` forbidden
  (LklCore scout).

`make ps5-profile-test` (`Makefile:533-537`) only self-tests that shim. The
shim is used here as intended: as the PS5-restriction emulator for the
kvmhost comparison runs (§4.3).

---

## 3. Per-endpoint and per-PC/page attribution without overflow

**Lesson from the earlier runs.** First-PC tables overflowed:

- `TRANSLATION_DIAGNOSTIC_SLOTS` = 512 (`translation_worker.c:242`);
- `WORKER_DIAGNOSTIC_CONTROL_SLOTS` = 1024;
- `WORKER_DIAGNOSTIC_FETCH_SLOTS` = 256.

Run 165240Z dropped 34,203 first-PC events and 12,619 control events in
endpoint 1549 alone. Lifetime tables keyed by first occurrence cannot cover a
1,900 s epoch. The profile build replaces them with three structures, all
fixed-size and all windowed.

### 3.1 Exact windowed aggregates (closure source)

Per endpoint, per window:

- the §1.2 state terms;
- the §1.3 phase × event-kind matrix: 24 phases × 10 kinds × (TSC sum,
  count);
- the request-op table (19 ops × count/TSC/bytes/spin/polls);
- the per-MIXED-cause guard table (7 causes × count/pair-TSC);
- the fetch-site table (4 sites);
- the syscall table: 513 slots, but only nonzero slots are emitted.

All of these are fixed arrays, about 6 KiB per endpoint, so they cannot
overflow. Each window emits deltas, so a missing window is detected by a
sequence-number gap rather than silently merged.

### 3.2 Streaming top-K sketches (per-PC and per-page cost)

Per endpoint and window, a **Space-Saving** sketch with K = 128 counters
(`LKL_PROFILE_TOPK`) is kept for each of:

| Sketch | Key | Weight |
|---|---|---|
| `guard_pc` | (guard guest PC) | pair TSC from I-18 |
| `guard_block` | (16 KiB block, MIXED cause) | pair TSC |
| `fault_page` | (4 KiB page, fault kind) | `S` of CPU_FAULT |
| `fetch_pc` | (fetch address, site) | fetch TSC |
| `native_pc` | (sampled mailbox PC) | sample count from the I-24 sampler, RUNNING state only |
| `stall_pc` | (event PC, state, phase) | sample count when not RUNNING |

Space-Saving guarantees that every key whose true weight exceeds W/K is
present, and each reported weight has error ≤ W/K. The emitter reports, per
window:

- the exact window total;
- the sum of the listed weights;
- `other` = total − listed, which is explicit rather than dropped;
- the error bound W/K.

The sketch memory is fixed (128 × 32 B × 6 sketches ≈ 24 KiB per endpoint),
and it **resets every window**. Over long epochs the analysis merges windows
offline. Keys that are hot in any window are therefore never lost.

The analysis also needs the exact count of guards on blocks that are already
resident (H4: `already_resident_guards`). A per-window exact counter keyed by
(block, generation unchanged since the last guard on the same block) is
computed with a single-entry "last block" register per endpoint, so it needs
no table.

### 3.3 Sampler (continuous, signal-free time attribution)

The I-24 thread wakes every `LKL_PROFILE_SAMPLE_US`. On PS5 the actual period
is limited by nanosleep resolution; the real interval is measured and
recorded. For each live endpoint it reads, without locks:

- control-page `state`;
- the driver's current phase word (a new atomic per endpoint, written by the
  phase stack);
- the mailbox PC (I-4) and the event PC.

It increments exact per-window counters `samples[state][phase]` and feeds the
`native_pc`/`stall_pc` sketches. This answers Main's request for the whole
`alarm(90)` epoch, with no overflow, and separates:

- native execution (RUNNING with `R_cpu` share), split by PC;
- RUNNING but preempted (`R_off`);
- parked awaiting claim (`Q`), split by PC;
- supervisor handling, by phase;
- LKL CPU wait;
- Linux-blocked.

Sampler fractions must agree with the exact ledger fractions within 3σ of the
binomial error. This is closure check C5 (§7.3).

### 3.4 Emission budget and transport

- Phase rows also expose `count`, the window delta of the existing phase-entry
  counter, alongside `ns` and `held_ns`; count-only changes still emit a row.
  This is existing instrumentation data, not a new timer or runtime hook.
  Per-invocation `p_vm_project`/`p_lkl_fault` service cost must use the matching
  phase population, not a multi-loop U5 fixture's whole-operation duration.
  A scope can cross a window edge, so individual-window time/count ratios are
  not completed-call latency measurements; retain that boundary limitation.
- Structured ledger and host-unit records use the profile-only
  `lkl_profile_record_write`/`lkl_profile_record_printf` path: one underlying
  `write(2)` for the entire newline-terminated JSON record, bounded by
  `min(900, PIPE_BUF)` including the newline. The SDK declares `PIPE_BUF=512`;
  a sub-900-byte `fwrite` is **not** an atomic-write guarantee. The raw units
  capture `artifacts/ps5/20261021T192943Z-b301ffa4-profile-campaign/001-units/04-payload-log.stdout`
  lines 4177–4178 and 4791–4792 contains guest sample records inserted between
  ledger prefixes and suffixes by SDK stdio splitting. Original captures are
  unchanged; this emission change does not repair old logs.
- Numbered window parts carry separate timing/state fields, two event rows,
  byte-budgeted sketch entries, and ordered sampler-list chunks. The existing
  analysis merges list chunks in emission order and checks part completeness.
  Host-unit histograms/affinity lists are assembled before writing, not emitted
  through multiple stdio calls. No measured values or clocks change.
- The helper locks the real `FILE`, flushes prior buffered bytes, and calls the
  real `(fileno)` function rather than the SDK's FILE-layout macro. Ordinary
  source stdio wrappers retain their libc delegation and return/errno behavior.
  Structured-write bytes/errors contribute to their existing statistics.
  A failed begin is returned to the caller; later ledger failures increment
  `lost_lines`; host-unit failures propagate through the harness return value.
- Oversized/truncated formatting is rejected before writing. A failed flush,
  interrupted/nonblocking failed write, zero write, or positive short write is
  an error, never success; no retry appends a suffix after other writers.
  Positive short bytes are counted but cannot be rolled back. Atomicity covers
  successful bounded writes to the pipe, not arbitrary non-pipe destinations,
  other writers' partial records, guest/kernel output, downstream forwarding,
  ps5log ring loss, process termination, or transport disconnects. Raw failures
  cannot portably set `ferror(FILE *)`; consumers must check returned errors and
  `lkl_profile_stdio_stats.errors`, not just libc flush/close status.
- The forwarder still splits at 1,023 bytes and the ps5log ring line is 1 KiB.
  Forwarder delay, normal-build runtime, timers, and existing payload binaries
  are unchanged. These source changes require a profile-only rebuild to take
  effect; none is performed by the infrastructure edit.
- The original planning estimate was about 40 lines/s for ten live endpoints;
  it is not a bound on actual sparse window/phase/sketch output. Smaller atomic
  parts can increase line count. The unchanged 1 ms-per-line forwarder sleep
  and 256-line ring require measured rate/backlog/loss evidence before treating
  any captured window population as complete.
- If the measured forwarder backlog (I-22) ever exceeds 50 % of the pipe, the
  emitter switches to 5 s windows and counts that as `profile_degraded` in
  the next record.
- Writes come from the emitter thread only. Hot paths only update memory.
- Window boundaries carry the ps5log ms stamp, the TSC, `CLOCK_MONOTONIC`,
  and the LKL `uptime`.

---

## 4. Microbenchmarks (unit costs on the real PS5)

### 4.1 Payloads

**`lklfb-profile-units.elf`** is a new stage kind 8 in
`ps5/stages/runtime_stage.c`, on port 9629 (unused today; kinds 1–7 use
9621–9628, `:43-73`). It runs **host-only** units first, then **guest** units
from a new freestanding fixture `fixtures/ps5_unit_costs.c`. The fixture is
built like `ext_user_file_refault.c` (clang `-ffreestanding -nostdlib`;
`build-console-stages.sh` around `:140-152`), with one case per `argv`, the
same pattern as `fixtures/perf_benchmarks.c:604-636`.

Guest timing:

- the guest uses `rdtsc` natively, with a TSC frequency passed in via argv
  from the stage. U0 confirms that `rdtsc` is not trapped in workers
  **[INFERENCE: user-mode RDTSC works on PS5 because `time_page.c` uses it in
  the supervisor]**;
- it falls back to the `clock_gettime` syscall (as `perf_benchmarks.c:144`
  does) around the whole loop only, never per iteration.

Each unit runs warm-up × 3, then 10 samples. It reports mean, p50, p99 and
max as `perf_sample`-style JSON. The ledger (§1) runs during the units, so
every unit also yields its own phase decomposition. That is how pin/unpin and
the LKL wait are isolated without separate harnesses.

### 4.2 Units, expectations and interpretation

Notation:

- `t_sl` = measured PS5 `nanosleep(100 µs)` p50, from U0;
- `t_srv` = worker-side request service time, from I-2;
- `n_req` = requests per event, from I-7;
- kvm = the comparable value on kvmhost (§4.3).

The kvmhost translated references come from `PROFILE_REPORT.md:15-36`
(4 KiB normal build, slot H): getppid 56.6 µs mean; anon_first_touch 72.3 µs;
fork_exit_wait 5.77 ms; fork_exec_static 12.5 ms; compute_loop 1.00×.

**U0 — host primitives** (no LKL; supervisor threads only):

| Measure | Expected | If it reads… |
|---|---|---|
| rdtsc cost; `clock_gettime(MONOTONIC)` cost; `CLOCK_THREAD_CPUTIME_ID` availability and cost | 10–40 ns; 20 ns–2 µs; available | `clock_gettime` > 2 µs means it is a real syscall on Prospero, so use TSC everywhere. No thread CPU clock means fall back to `getrusage` every 64 parks. |
| `machdep.tsc_freq` vs MONOTONIC over 10 s; 4-thread cross-thread monotonicity (shared atomic sequence); and the same across the supervisor and a zygote child (shared memfd) | < 100 ppm; no inversions | Inversions mean TSC is used per-process only, and cross-process pairs (`Q`, `K`) use MONOTONIC. |
| **`nanosleep(100 µs)` × 10,000**: p50, p99, histogram | FreeBSD-like 110–150 µs **[INFERENCE]** | p50 ≥ 180 µs with requests at about 221 µs means **H1 is strongly supported** before any LKL measurement. |
| `nanosleep(1 ms)`, `pthread_cond_timedwait(100 µs/1 ms)` lateness | < 10 % over | Large lateness supports H7. |
| `UMTX_OP_WAKE`→`WAIT_UINT` (no timeout) ping-pong, thread↔thread and cross-process over a shared memfd; probe whether `UMTX_OP_WAIT_UINT` with the `_umtx_time` struct form (size = `sizeof(struct _umtx_time)`) is accepted on Prospero | 2–10 µs; reports `EINVAL` or OK | Tells the fix class for H1: an untimed umtx wait plus a deadline thread, or a corrected timeout ABI. |
| `hw.ncpu`, `kern.smp.cpus`, `cpuset_getaffinity` of the payload | — | Few cores plus many spinning threads means watch H6. |
| `sysctl KERN_PROC_VMMAP` on a 300-mapping worker | 50–500 µs **[INFERENCE]** | Multiply by the census count (892 `native_map_invariant` records in 165240Z) to get its bucket bound. |
| `pread`/`pwrite` 4 KiB/64 KiB and `fsync` on `/data` | — | Storage unit for H12. |
| Pipe + `forward_logs` throughput: 2,000 lines of 200 B | ≤ 1,000 lines/s (1 ms sleep each) | Writer-blocked time > 0 at Ubuntu log rates supports H8. |

**U1 — one control request** (pure transport):

- The stage spawns a runner via the zygote (`guest_worker_spawn_external`,
  `worker.c` around `:3548`) running a trivial static fixture.
- It claims the runner's first parked event with the existing low-level
  `guest_worker` API, as bootstrap does.
- It then issues 10,000 × `freebsd_control_copy_from` of 8 bytes, 1,000 ×
  MPROTECT no-op (`freebsd_control_memory`), and 1,000 × projection RESERVE
  on an unused block (`freebsd_control_projection_apply_dedicated`).

Expected on PS5 under H1: ≈ `t_sl` + `t_srv`. On kvm: 2–10 µs.

Interpretation:

- If U1 ≈ 221 µs and U1 − `t_sl` < 30 µs, the wait primitive is the request
  cost (**H1 confirmed**).
- If U1 ≫ `t_sl`, the cost is worker service or wake: look at I-2/I-3.

**U2 — one SHARED_PRE/SHARED_POST pair.** The fixture case `mixed_load`:

- `mmap` a 16 KiB-aligned anonymous region, touch all 4 pages, then
  `mprotect` page 3 to `PROT_READ`. That forces `permission_split` MIXED,
  which census I-18 verifies.
- Then 2,000 × an 8-byte load from page 0 in a loop. Each load is a guarded
  COPY-class instruction.

Variants:

- `mixed_store`;
- `mixed_rep_movsb_64k`: chunks bounded at 4 KiB edges (`translation_dispatch.S:387-418`), so it gives
  pairs per operation;
- `direct_load` on an untouched-permission DIRECT block, as the control;
- `mixed_same_pc_alternating_blocks` (two MIXED blocks, A/B/A/B), for
  residency (H4).

Expected: PS5 ≈ 2 × (`Q` + `K`) + `n_req,pair` × U1 + pin + unpin + guard
decode + scratch I/O. Under H1 this is ≈ 3.3 ms per pair. kvm 16 KiB: tens of
µs. `direct_load`: about 1 ns.

The ledger splits each pair into the §1.5 sub-buckets (a)–(d):

- (a) dominant means **H1/H2**;
- (c) pin/unpin dominant means LKL-entry cost;
- (d) > 10 % in this single-endpoint unit means a kernel-internal holder
  (timer or kthread);
- `p_lkl_fetch{shared_guard_decode}` > 20 % means **H5**;
- `mixed_rep` giving one pair per 4 KiB chunk confirms the REP cost model.

**U3 — one pin/unpin.** Extracted from U2's ledger: `p_lkl_pin` and
`p_lkl_unpin` per pair, including `lkl_ext_user_begin`/`end` CPU get/put.
Cross-checked by a supervisor-only loop of 10,000 pin/unpin calls on one page
of U2's process while it is parked in a blocking `read`.

- Expected: kvm 2–10 µs.
- PS5 > 5 × kvm, scaled by the U8 CPU ratio, means LKL entry or host
  primitive cost (sem/mutex) on Prospero.

**U4 — one LKL syscall:**

- (a) a supervisor host thread calls `lkl_sys_getpid` 100,000 times: LKL
  entry plus CPU get/put, no worker;
- (b) guest `getpid` 10,000 times: full round trip;
- (c) four host threads call `lkl_sys_getpid` concurrently. This forces
  `cpu.sem` contention and validates the I-14 classification
  (`p_lkl_cpu_wait` > 0, holder = sibling).

Expected:

- (a) ≈ 1–3 µs (`PROFILE_REPORT.md:55-56`: about 2.7 µs on kvm);
- (b) on kvm ≈ 56 µs; on PS5 ≈ `Q` + U1·`n_req,syscall` + `K` + (a).

(b) − (a) is the pure transport tax per syscall.

**U5 — one projection fault:**

- `anon_first_touch`: 1,000 fresh 16 KiB-aligned blocks, write the first
  byte. Expected: quartet fault-around, DIRECT, one fault per block.
- `file_first_touch`: a 64 MiB file on tmpfs and on ext4. Expected:
  16-page fault-around (`ext_user/mm.c:29`).

Expected kvm ≈ 72 µs. PS5 ≈ `Q` + `K` + `p_lkl_fault` + 1 PROJECTION round
trip per changed block + `p_map_census` per `vm_project`.

- If `p_map_census` > 30 % of the fault cost, the census frequency is a
  defect on PS5 (`worker.c:13055`, unconditional under `__PROSPERO__`).
- If faults per block > 1 for anonymous memory, quartet grouping is failing.

**U6 — one fetch/discovery and one invalidation:**

- The fixture contains 512 distinct 4 KiB code pages, each ending in a jump
  to the next.
- Pass 1 is cold: one discovery plus authenticate fetch per page.
- Pass 2 is warm: no stops expected.
- Pass 3 follows `mprotect(PROT_READ|PROT_WRITE)` → `PROT_READ|PROT_EXEC` of
  the region: invalidation plus rediscovery.

Reported per page: `p_translate`, `p_lkl_fetch{authenticate}`, `p_invalidate`,
and DISCOVERY `Q+K`.

- Pass 2 > 0 stops means a cache defect (H10).
- Pass 3 cost per page ≫ pass 1 means invalidation scans are too expensive:
  the O(block_count) scans in `freebsd_translation_worker_invalidate`
  (Translator scout).

**U7 — fork and exec:**

- `fork_exit_wait` × 50;
- `fork` + `execve` of the static fixture itself × 20;
- `vfork` + `execve` × 20.

The ledger splits `p_fork_spawn` (pool claim and wait), first-N-ms refault
counts per child, and `p_reimage` round trips. Expected kvm: 5.8 ms and
12.5 ms.

- PS5/kvm ratio ≫ U1 ratio means a fork-specific path (zygote vmmap
  `prepare_guest_guards`, `runner_zygote.c` around `:97`; pool empty).
- Refaults per child × U5 > 50 % of fork cost means H11, which is inherent
  given lazy faults.

**U8 — native baseline:**

- `compute_loop`: a large straight-line body, as in `perf_benchmarks.c:590`;
- `dispatch_loop`: a 3-instruction body × 10 M iterations, so one dispatch
  per iteration because direct links are disabled;
- native `rep movsb` of 1 MiB on DIRECT memory.

Expected: compute ≈ native (kvm 1.00×). Interpretation:

- `dispatch_loop` per iteration minus native gives `u_dispatch`. It is
  combined with I-4 `dispatch_count` to bound the dispatcher share of `R_cpu`
  (H13).
- The PS5/kvm compute ratio is the CPU-speed scale used for every other
  expectation.

**U9 — timers:**

- guest `nanosleep(1 ms)` × 1,000 and `alarm(1)` × 5: lateness;
- the I-20 timer fire-lateness histogram during an idle 10 s;
- an idle LKL CPU check: the `/proc/stat` idle share should be ≥ 95 %.

p99 lateness > 2 ms means **H7**.

**U10 — storage:**

- sequential read of 64 MiB from an ext4 file after
  `echo 3 > /proc/sys/vm/drop_caches` inside LKL;
- write 64 MiB + `fsync`.

I-21 provides time per I/O. If MB/s ≪ U0's `pread` throughput, LKL block
layer overhead dominates rather than the device.

**U11 — logging:** the guest writes 2,000 lines of 100 B to `/dev/console`.
Measures forwarder throughput, writer-blocked time, and LKL-held blocked time
in `lkl_service_console_write`. Blocked time > 0 at ≤ 100 lines/s means
**H8**.

### 4.3 Comparison runs on FreeBSD kvmhost (4 KiB and 16 KiB)

These use the same `ps5_unit_costs-linux` fixture, built as
`build/boundary-fixtures/ps5_unit_costs-linux`, and the same profile-ledger
build (`PROFILE_LEDGER=1`). The units not tied to the PS5 stage (U2, U4b–c,
U5–U11) run through the process ABI binary. U0/U1/U3/U4a run through a small
host harness, `probes/profile_units_host.c`, that links the runtime objects.

| Config | Command (slot H, after it is released) | Purpose |
|---|---|---|
| K4: 4 KiB normal | `python3 scripts/test-in-vm.py --name profile-units-4k --timeout 1200 'cd /home/builder/lkl-freebsd && gmake PROFILE_LEDGER=1 build/profile/lkl-process-abi build/profile/lkl-translated-runner build/boundary-fixtures/ps5_unit_costs-linux build/boundary-fixtures/process_exec_abi-linux && ./scripts/run-profile-units.sh 4k'` | 4 KiB pages: MIXED cannot occur, so U2 measures the DIRECT path. Gives the transport cost with umtx waits. |
| K16: 16 KiB PS5 profile | same with `PS5_PROFILE=1` (`Makefile:33-37`: `lkl-process-abi-ps5profile`, `lkl-translated-runner-ps5profile`, `LD_PRELOAD=build/ps5profile/libps5profile.so`) | Same MIXED protocol and request count as PS5, with umtx waits: the **per-guard cost without H1** |
| K16P: K16 + emulated Prospero wait | K16 + config `LKL_PROFILE_FORCE_POLL_NS=100000`. This is a new **profile-build-only** knob that makes `wait_state` use the `__PROSPERO__` poll branch on FreeBSD. | Reproduces H1 off-console. If K16P/K16 ≈ PS5/(K16 × CPU ratio), the poll alone explains the gap. |
| K16 BusyBox and generator | `PS5_PROFILE=1` + profile ledger: BusyBox `/init` boot via the existing host BusyBox path, and `snapd-env-generator` via the existing `build/lkl-ubuntu-runtime` with `build/ubuntu-rootfs.ext4` (`Makefile:1227`, `scripts/probe-exec-performance.sh` pattern) | Workload-level kvm reference for the same budget model |

Collect with `scripts/collect-kvm-results.py` into
`artifacts/kvm/<stamp>-profile-{4k,16k,16kpoll}/`. Slot H rules from the
handoff apply: hold `/root/slotH.lock` (agree on it first with the current
owner), never `rsync --delete`, keep ≥ 10 GB of host free space, and use
disposable images via `rootfs_isolation.py`.

---

## 5. The workload set, run in one session

### 5.1 Build (local, no console)

```sh
# Profile payloads (normal/diagnostic payloads untouched):
ps5/build-console-stages.sh --profile
# → build/ps5/console-stages-profile/lklfb-profile-units.elf      (kind 8, port 9629)
#   build/ps5/console-stages-profile/lklfb-busybox-init.elf       (kind 5, port 9625)
#   build/ps5/console-stages-profile/lklfb-profile-ubuntu-exec.elf (kind 9, port 9630)
#   build/ps5/console-stages-profile/lklfb-ubuntu-init.elf        (kind 7, port 9628)
# Normal-build invariance check:
ps5/build-console-stages.sh && sha256sum build/ps5/console-stages/*.elf > build/ps5/normal-after.sha256
#   compare with the pre-change normal-before.sha256 (must be identical)
```

**Stage kind 9, `profile-ubuntu-exec`.** It boots LKL on the Ubuntu root
image and the CIDATA seed exactly as kind 7 does (`runtime_stage.c:378-392`),
including `mem=512M loglevel=7 vdso=0`. Then it runs, in sequence as
`lkl_worker_process_run` programs:

1. `/usr/bin/true`: the glibc dynamic-startup baseline.
2. `/usr/lib/systemd/system-environment-generators/snapd-env-generator`
   standalone, with systemd's generator environment. The path is verified in
   the canonical image (`debugfs`: inode 16279, 14,488 B, dynamic PIE; a copy
   is at `build/ps5/ubuntu/snapd-env-generator`).
3. A **fork-parse proxy**: `/usr/lib/systemd/systemd --version` is too small.
   Instead it runs `/bin/sh -c '/usr/bin/env -0 | /usr/bin/xargs -0 -n1
   /usr/bin/printf "%s\n"'` as a single program, exercising fork, exec, pipe
   and string parsing in dynamic glibc **[INFERENCE: proxy only; the real
   child-36 parse runs in PID1's forked image and is measured in W4]**.

The root image is mounted **read-only** (`MS_RDONLY` through the image-hook
mount; `service.c:464` mounts with flags 0 today, so the hook needs a flag),
with tmpfs `/run` and `/tmp`. The canonical root therefore stays at SHA-256
`4d43fde7…` and W3 needs no restore.

Bounds: runner 600 s per program, watchdog 1830 s, collector 1860 s. This is a
new diagnostic stage; it is not a raised acceptance bound.

### 5.2 Console session (one `flock`, one payload at a time)

The driver is a new script, `ps5/run-profile-campaign.py`:

- It takes `flock ~/.ps5-console.lock` **once**.
- It runs `ps` before and after every payload.
- It uploads unique `lklfb-prof<stamp>-<name>.elf` names and launches each
  payload through the existing `ps5/run-probe.py` machinery, imported
  in-process rather than as a subprocess that flocks again.
- It never calls `ps5/run-ubuntu.py`, because that script takes the same
  `flock` again (`run-ubuntu.py`, `fcntl.flock(lock, LOCK_EX)`) and would
  deadlock. It reuses that script's SSH observer function, factored out, or
  omits SSH for the profile run; SSH readiness is not a goal here.

| Order | Workload | Payload | Bounds (runner/watchdog/collector) | Stop condition |
|---|---|---|---|---|
| W0 | Pre-flight `ps`, inventory, then `python3 ps5/storage/transfer.py --ubuntu-manifest build/ps5/ubuntu/receiver-manifest.json`. That command has no check-only flag (`transfer.py:249-263`); being digest-bound and resumable, it should only re-send differing content **[INFERENCE]**, and it records the root and seed SHA-256. | — | existing | root or seed ≠ canonical after the transfer → stop |
| W1 | Units U0–U11 | `lklfb-profile-units.elf` | 600 / 630 / 660 | all units reported or watchdog |
| W2 | BusyBox `/init` | profile `lklfb-busybox-init.elf` | 900 / 930 / 960 (unchanged approved BusyBox bounds) | `EXIT` |
| W3 | Ubuntu dynamic: `true`, `snapd-env-generator`, proxy | `lklfb-profile-ubuntu-exec.elf` | 600 per program / 1830 / 1860 | `EXIT` |
| W4 | Ubuntu PID1 to the generator timeout | profile `lklfb-ubuntu-init.elf` | existing diagnostic 3600 / 3630 / 3660 (`runtime_stage.c:158-159,472-473`; `run-ubuntu.py:32`), plus a profile-only early stop: `LKL_PROFILE_STOP_AFTER="Freezing execution"+60s` makes the stage request its normal timeout teardown 60 s after systemd's freeze line | freeze + 60 s, or 3600 s |
| W5 | Restore the canonical root (PID1 mounted it read-write) | `python3 ps5/storage/transfer.py --ubuntu-manifest build/ps5/ubuntu/receiver-manifest.json` | existing | root/seed SHA match |
| W6 | Post-flight `ps`; compare PID sets | — | — | added PID → documented `~/ps5_wayland/tools/ps5ctl kill PID` only, with the receipt |

Expected console time: W1 about 10 min, W2 about 8 min, W3 at most 30 min,
W4 about 35 min with early stop, W5 about 15 min **[INFERENCE: prior restore
durations]**. Total ≲ 1 h 40 min.

### 5.3 Artifact layout

```
artifacts/ps5/<stamp>-profile-campaign/
  campaign.json            # source SHA, dirty-file digests, build flags, config strings,
                           # payload SHA-256s, bounds, order, lock/ps statuses, TSC freq
  00-processes-before.{stdout,stderr}
  10-units/                # run-probe layout: 02-upload…, 03-launch…, 04-payload-log.stdout,
                           # 05-processes-after…, manifest.json, STATUS.txt
  20-busybox/
  30-ubuntu-exec/
  40-ubuntu-init/
  50-root-restore/
  99-processes-after.{stdout,stderr}
  analysis/
    windows.jsonl          # every ledger window record, parsed, with ps5log ms
    budget.json            # §1.5 buckets per epoch × endpoint, per syscall, per guest-second
    closure.json           # C1–C7 results (§7.3)
    units.json             # U0–U11 PS5 values + K4/K16/K16P values + ratios
    sketches.json          # merged top-K per epoch with error bounds
    blame.json             # LKL CPU wait blame matrix
    verdict.json           # decision-tree path, thresholds, outcome per hypothesis
artifacts/kvm/<stamp>-profile-{4k,16k,16kpoll}/   # same analysis subtree
```

Analysis is a new script, `scripts/profile_budget.py`. It replaces the ad hoc
`analysis.json` generation, which has no script in the repository (LklCore
scout). It:

1. reads the raw logs;
2. rejects windows with sequence gaps or `profile_degraded`, and reports them;
3. builds the epochs: BusyBox from `BEGIN`/`BUSYBOX_BOOT_PASS`; the generator
   epoch from the `ubuntu_linux_syscall` `alarm` record to child 36's exit
   (the existing anchors, `analysis.json` `alarm_events`/`guest_exits`);
   Ubuntu start→banner→freeze from kernel log lines;
4. evaluates §6.

---

## 6. Decision tree

```mermaid
flowchart TD
  V[C1–C7 closure + overhead OK?] -- no --> FIX0[Fix instrumentation; no verdict]
  V -- yes --> L{Livelock window?<br/>events>1000, no syscall progress,<br/>top-1 PC >80% with retry shape}
  L -- yes --> D9[H9 defect: protocol/correctness fix]
  L -- no --> E{Largest share of ΣW_run}
  E -- R_off or supervisor off-CPU >20% --> D6[H6 host scheduling]
  E -- R_cpu >50% --> N{dispatch share >30% of R_cpu?}
  N -- yes --> D13[H13 dispatcher cost]
  N -- no --> INH1[Native compute: inherent]
  E -- guard round trips --> G{control-channel a >50% of guard time?}
  G -- yes --> H1{poll sleeps per request ≥0.9<br/>and U1−t_sl <30µs?}
  H1 -- yes --> D1[H1 defect: Prospero wait primitive]
  H1 -- no --> W{K or Q dominated?}
  W --> D6b[wake/claim path: H6 or H3]
  G -- no --> P{pin/unpin c, LKL wait d,<br/>decode fetch, scratch I/O?}
  P --> D3[H3 if d with holder=ctl_wait_under_lkl]
  P --> D5[H5 if shared_guard_decode >20%]
  P --> D2[H2 if requests per pair >4 and batching model saves >50%]
  E -- faults/installs --> F{census sysctl >30%?<br/>faults per block >1?}
  E -- translator --> T{rediscovery or invalidation churn?}
  E -- LKL syscall service --> Y{p_lkl_cpu_wait >15%?}
  Y -- holder kernel --> D7[H7 timers/IRQ/kthreads]
  Y -- holder other endpoint --> SER[LKL single-CPU serialization: architecture scope]
  E -- log >1% --> D8[H8 log backpressure]
  E -- storage >10% --> D12[H12 storage]
  D1 & D2 & D3 & D5 --> CNT{After modeled fix: guard count × residual unit cost<br/>within the 90 s generator alarm?}
  CNT -- yes --> DEF[Verdict: defect-dominated]
  CNT -- no --> H4{H4: >50% of guards on partial_presence blocks<br/>with faultable neighbors, or resident misses<br/>with unchanged generation?}
  H4 -- yes --> D4[H4 defect: quartet completion/residency]
  H4 -- no --> H0[H0 inherent MIXED cost → user scope decision]
```

### 6.1 Thresholds and fix classes

Shares are of `ΣW_run` in the epoch unless stated otherwise.

| Node | Measured condition | Verdict | Fix class within the rules |
|---|---|---|---|
| H9 | A window ≥ 30 s with > 1,000 events, 0 new syscalls, top-1 `stall_pc` weight > 80 %, the same guard PC repeating with an unchanged translation generation | Livelock defect (as with the vDSO seqlock) | A correctness fix of the specific protocol or ABI interaction. Never a timer change or workload trim. |
| H1 | Guard control-channel share (a) > 50 %; I-6 poll sleeps per request ≥ 0.9; U0 `t_sl` p50 ≈ U1 − `t_srv`; K16P/K16 reproduces the PS5/K16 ratio within ±30 % after CPU scaling | **Transport wait primitive defect** | Host-side wait: block in untimed `UMTX_OP_WAIT_UINT` (it works on Prospero, `runner_trampoline.c:2629`), with deadlines enforced by a separate watchdog wake or the corrected `_umtx_time` ABI if U0 accepts it; or `kqueue` `EVFILT_USER`. Calibrate the spin limit to U1's service time. No change to guest execution. |
| H2 | Requests per guard pair > 4 and the batching model (one publish per PRE: SCRATCH+COPY+PROTECT+RESUME; one per POST: COPY+RESERVE+RESUME) predicts > 50 % fewer waits | Protocol defect | Batch slots in one `publish_requests` (it already supports up to 16 queued slots, `control_page.c:996-1024`); merge projection operations (`projection_mergeable`, `control_page.c:2096`). Still guards plus SHARED_PRE/POST. |
| H3 | `p_lkl_cpu_wait` > 15 % of guard or syscall time and blame holder = `ctl_wait_under_lkl` > 50 % | Lock-scope defect | Perform native round trips outside LKL CPU ownership using the existing out-of-lock handoff pattern (`worker_resume_lkl_handoff_locked`); keep authoritative Linux pins. |
| H4 | > 50 % of guard weight on `partial_presence` blocks whose absent slots lie in the same VMA and are faultable, **or** consecutive guards on one block with no generation change and `already_resident` = 0 | Residency or quartet-completion defect | On SHARED_PRE, fault the block's remaining slots through Linux (legitimate fault-around, as the native fault path already does with 16 pages, `ext_user/mm.c:29`) so the block becomes DIRECT. Fix resident publication. Never expose absent pages or widen permissions (`ad26bdb` stays banned). |
| H5 | `p_lkl_fetch{shared_guard_decode}` + `p_guard_decode` > 20 % of pair cost, with 3.0 attempts per guard | Defect | Carry the translator's already-decoded footprint metadata (keyed by guard PC + translation generation) in the SHARED_PRE event, so no LKL fetch is needed; invalidate with the generation. This is metadata, not emulation. |
| H6 | `R_off` > 20 % of `R_wall`, or supervisor-thread off-CPU > 20 % of `S` | Host scheduling | Reduce runnable threads and spinning; size the pool (`PROCESS_WORKER_POOL_CAPACITY` = 4) to the cores from U0; set affinity if Prospero allows it. |
| H7 | Timer lateness p99 > 2 ms, or kernel holder > 10 % of `H` | Timer/IRQ granularity | Host timer primitive (the condvar thread, `posix-host.c:580`): spin the last part or use umtx. Guest and systemd timers are never changed. |
| H8 | `p_log` > 1 %, or forwarder backlog > 50 % of the pipe | Log backpressure | Non-blocking log ring with drop counters; remove the per-line 1 ms forwarder sleep (`runtime_stage.c:141`); keep `loglevel` unchanged. |
| H10 | Rediscoveries > 10 % of discoveries, or invalidations without projection changes, or U6 pass 2 stops > 0 | Translator defect; otherwise cold-start inherent | Invalidation precision or scan cost; the persistent record cache (`LKL_TRANSLATION_RECORD_CACHE`) for cold start |
| H11 | Per-fork refaults × U5 cost > 50 % of fork cost | Inherent: lazy fault-driven installs are mandated | Only per-fault cost (H1/H2/census) is improvable |
| H12 | Storage > 10 % | I/O | Batched or asynchronous image I/O; the double-cache policy |
| H13 | Dispatcher share > 30 % of `R_cpu` | Inherent to cooperative pause polling, bounded | Cheaper pause check or lookup (out of scope unless dominant) |
| H0 | After subtracting modeled savings of every confirmed defect, the generator epoch's projected guard time stays > 90 s | **Inherent MIXED cost** | Report the measurements and request a user scope decision. No timer increase, unit trimming or MIXED shortcut. |

### 6.2 The "modeled fix" computation

The model is explicit so the verdict can be reproduced:

```
T_guard_after = N_pairs × (n_req_after × U1_after + pin + unpin + decode_after + scratch_io + Q_after + K_after)
```

- `U1_after`, `Q_after`, `K_after` = K16 measured values × the PS5/kvm CPU
  ratio (U8). This is the transport without the poll quantum.
- `n_req_after` comes from the H2 batching model.
- `decode_after` = 0 if H5 is confirmed.
- `N_pairs` is reduced only for H4 blocks that become DIRECT.

`verdict.json` records every term and its source unit.

---

## 7. Ordering, risks, and confirming that the numbers add up

### 7.1 Order of work

1. **Implement** the instrumentation (§8) on a branch from current `HEAD`,
   after the other lanes' uncommitted `worker.c`/`worker_process.c` changes
   land. Coordinate with Main; those files are actively edited.
2. **Host gates** (local, no console):
   - normal-build invariance (§2.1);
   - unit tests for the sketch (error bound) and the ledger closure, as an
     injected synthetic event stream;
   - the `funopen` trace wrapper;
   - `scripts/profile_budget.py` on a synthetic log.
3. **kvmhost K4/K16/K16P** (§4.3), only after slot H is released by its
   current user. This validates closure C1–C7 off-console, fixes the
   thresholds, and makes the K16P H1 prediction **before** spending console
   time.
4. **PS5 session** W0–W6 (§5.2), in one lock.
5. **Analysis and verdict.** The verdict states measured versus inferred for
   each hypothesis.

### 7.2 Risks and mitigations

| Risk | Mitigation |
|---|---|
| Console stability: new code in the worker | The only worker-side additions are TSC/`clock_gettime` raw syscalls and stores into the control-page memfd (non-executable). The dispatcher mailbox reuses the existing breadcrumb macro shape, which already ran on the console in `--diagnostic` builds (`INTEGRATION_16K.md:41-45`). No new executable aliases: an ordinary shared RX alias previously took the console offline (`ps5/README.md:917-921`). |
| Lock handling | One `flock` for the whole session; no nested `run-ubuntu.py`; `ps` before and after every payload; unique `lklfb-prof…` uploads with receipts; cleanup only via `~/ps5_wayland/tools/ps5ctl kill PID [--force]` under the documented receipt rules. |
| Root image | W3 mounts read-only; W4 is followed by the W5 restore with SHA verification. W0 verifies the root before starting. |
| Known teardown defects | W4 still hits the known PARKED SHARED_POST / scratch-retire cleanup defect, so expect runtime `-110` and possibly hard-watchdog `EXIT 124` (`artifacts/ps5/ubuntu-pid1-stage-status.json` blocker). The campaign records these, never treats them as acceptance, and does not count teardown windows in epochs. |
| Diagnostics masking races | Profile builds are never acceptance evidence. Full diagnostic logging previously masked the cleanup race (PS5Ubuntu3 report). |
| PS5 limits | Fixed per-endpoint ledger (about 30 KiB), plus one emitter/sampler thread. Far below 6 GiB of reservations and 510 threads per process. The U1 harness spawns one extra runner. |
| Emission loss | Ring of 256 × 1 KiB with 16 clients (`ps5log.c:20-22`); a client > 256 lines behind is disconnected (LklCore scout, `ps5log.c` `serve` `:126-129`). Budget ≤ 40 lines/s (§3.4). Sequence numbers detect gaps, and the analysis rejects affected windows rather than interpolating. |
| Perturbation by instrumentation | (1) Per-event overhead ≤ about 2.5 µs against about 1.67 ms (≤ 0.15 %). (2) W2 BusyBox wall must be within ±3 % of the accepted 477.8 s (or of a fresh normal-build W2 run if time allows). (3) The units run with the ledger compiled in and runtime-disabled versus enabled, and differences > 3 % are reported per unit. (4) The sampler thread's own CPU share is measured (`p_profile`). (5) The worker's extra raw syscalls show as a separate `ledger_syscalls` count, so their cost can be subtracted from `R_cpu`. |
| Perturbation of timing-sensitive races | Instrumentation changes no protocol ordering, uses no locks in hot paths (single-writer relaxed atomics), and adds no waits. |
| TSC not usable across processes | U0 decides first. Cross-process pairs fall back to `CLOCK_MONOTONIC` fields that already exist (`published_ns`/`claimed_ns`). |
| Unreachable config keys (constructor-time `getenv`) | All new keys are read lazily after `lkl_config_load`. `LKL_SWITCH_PROFILE`/`LKL_FIBER_PROFILE` are not relied on. |
| Two agents on the console or slot H | This plan runs nothing until Main assigns the console and slot H. |

### 7.3 Confirming that the measurements add up

| Check | Definition | Pass |
|---|---|---|
| C1 endpoint identity | `R_cpu + R_off + Q + S + K + Z = W` per endpoint-window | residual ≤ 0.5 % (boundary rounding only) |
| C2 phase coverage | `p_other ≤ 2 % of S` per endpoint-epoch | otherwise add brackets and rerun the host gate |
| C3 LKL CPU identity | `H_brk + H_kernel + I_idle = W` and `H_brk ≤ busy_proc` per 10 s window | ±5 % (10 ms tick granularity) |
| C4 count × unit cost | Σ over request ops of `count × U1-equivalent unit` ≈ `p_ctl_wait`; `N_pairs × U2` ≈ guard bucket; `faults × U5` ≈ fault bucket | each within ±20 %; a larger gap is itself a finding (contention or nonlinearity) |
| C5 sampler agreement | Sampled state/phase fractions vs ledger fractions | within 3σ binomial |
| C6 independent clocks | Σ window walls vs ps5log ms span vs LKL uptime span | ±0.5 % |
| C7 anchors | Child 36 `alarm(90)` → SIGALRM measured as 90.03 s in 165240Z; generator epoch wall from the ledger matches the syscall-record timestamps; BusyBox `BEGIN`→`PASS` matches ps5log | ±1 s |

Only after C1–C7 pass is §6 evaluated. Each failed check is reported with the
affected windows.

---

## 8. Implementation work list for the executing agent

These are planned edits; none of them is made by this plan. No launcher file
(`ps5/launcher/*`) changes, and no LKL kernel source changes. The only
`vendor/lkl` contact is wrapping host-library ops from `service_host_ops`.

1. `include/lkl_profile.h` and `src/lkl/profile_ledger.c`: phase stack,
   accumulators, sketches, emitter/sampler thread (I-8…I-24), lazy key
   parsing.
2. `host/freebsd/control_page.h`: a ledger block, the mailbox, and the ABI bit
   under `#if LKL_PROFILE_LEDGER`, with static-assert offsets as for the
   breadcrumb offsets (`control_page.h:741`).
3. `host/freebsd/control_page.c`:
   - I-5, I-6, I-7;
   - the K16P poll knob (profile builds only);
   - `freebsd_control_page_create` sets the ABI bit (`:326-367` pattern).
4. `host/freebsd/runner_trampoline.c`: I-1, I-2, I-3 (raw-syscall thread CPU
   clock; TSC).
5. `host/freebsd/translation_dispatch.S`: I-4. The mailbox macro switches from
   `PS5_STAGE_DIAGNOSTIC` to `LKL_PROFILE_LEDGER` and to new offsets.
6. `host/freebsd/worker.c`: I-11, I-16, I-17, I-18, I-23 (exec), census
   timing.
7. `host/freebsd/translation_worker.c`: I-19.
8. `src/lkl/worker_process.c`: I-8–I-12, I-15, I-23.
9. `src/lkl/service.c`: I-13, I-14 (`sem_alloc`/`mutex_alloc`/`sem_down`
   wrappers), I-20 (timer wrappers), I-22 (console write).
10. `host/freebsd/lkl_image_file.c`: I-21 (writes/flush, window emission).
11. `ps5/stages/runtime_stage.c`:
    - stage kinds 8 and 9;
    - the `PS5_PROFILE_CAMPAIGN` config string;
    - the `funopen` trace wrapper;
    - forwarder counters;
    - the read-only Ubuntu root for kind 9;
    - the profile-only freeze-plus-60 s early stop.
12. `ps5/build-console-stages.sh`: `--profile`.
13. `ps5/run-profile-campaign.py`: the single-lock driver.
14. `scripts/profile_budget.py`: the analysis.
15. `scripts/run-profile-units.sh` and `probes/profile_units_host.c`: kvmhost
    units.
16. `fixtures/ps5_unit_costs.c` and its Makefile rule.
17. Makefile: `PROFILE_LEDGER=1` binaries.

Docs after execution: results go into `PROFILE_REPORT.md` (a new "PS5 profile
campaign" section), plus `ps5/README.md` and
`artifacts/ps5/ubuntu-pid1-stage-status.json` pointers. This plan file is then
updated or retired.

---

## 9. Code locations verified for this plan

**Control channel**

- `host/freebsd/control_page.c`:
  - `wait_state` `:239-311`, with the Prospero `nanosleep(100 µs)` at
    `:286-293`;
  - `control_wake` `:193`;
  - `freebsd_control_page_create` env/ABI flags `:326-367`;
  - `freebsd_control_wait_event` `:572`;
  - `enqueue_request` `:795`;
  - `publish_requests` `:832`;
  - `copy_memory_unlocked` `:983-1076`;
  - `freebsd_control_projection_apply_dedicated` `:2255`.
- `host/freebsd/control_page.h`:
  - `RUNNER_CONTROL_SPIN_LIMIT` `:43`;
  - ABI flags `:45-53`;
  - event kinds `:89-100`;
  - request operations `:102-124`;
  - `runner_control_profile` `:251-267`;
  - `runner_control_event` timestamps `:278-319`.
- `host/freebsd/runner_trampoline.c`:
  - `runner_monotonic_nanoseconds` `:87`;
  - `runner_read_tsc` `:437`;
  - `runner_wake` `:1556`;
  - `fill_translation_event` `:1767`;
  - `execute_projection_queue` `:2057`;
  - `service_loop` `:2615`;
  - `publish_event` `:3084`;
  - `runner_trampoline_park` `:3103`;
  - SIGPROF profile install `:1158-1159`.
- `host/freebsd/translation_dispatch.S`: `DISPATCH_BREADCRUMB` `:60-78`;
  lookup breadcrumb about `:951`.

**Supervisor**

- `host/freebsd/worker.c`:
  - `worker_diagnostic_enabled` `:202`;
  - `guest_worker_wait` `:4724`;
  - `control_wait_event` `:5434`;
  - `worker_resume_lkl_handoff_locked` `:6669`;
  - `translation_fetch` `:8642`;
  - `vm_invalidate` `:9063`;
  - `shared_stop_for_revoke` `:10840`;
  - `shared_pin_access` `:11233`;
  - `guest_worker_reimage` `:11916`;
  - `projection_census_apply` `:12403`;
  - `worker_diagnostic_flush_requests` `:12607`;
  - `worker_diagnostic_control_event` `:12671`;
  - `projection_native_map_invariant` `:13055`;
  - `guest_worker_vm_project` `:13410`;
  - `projection_scratch_prepare` `:15990`;
  - `projection_scratch_flush_impl` `:16213`;
  - `guest_worker_complete_shared_access` `:16382`, with `pin_stops++` at
    `:16464`;
  - shared-guard decode fetch around `:4410-4420`.
- `host/freebsd/translation_worker.c`:
  - `TRANSLATION_DIAGNOSTIC_SLOTS` `:242`;
  - `translation_diagnostic_guard` `:445`;
  - `authenticate_source_page` `:3797`;
  - `resolve_block` `:3859`;
  - `freebsd_translation_worker_resolve` `:4651`;
  - `capture_shared_pre` `:4923`;
  - `freebsd_translation_worker_resume` `:5644`;
  - `freebsd_translation_worker_invalidate` `:6025`;
  - `freebsd_translation_worker_observe_stop` `:6322`.
- `src/lkl/worker_process.c`:
  - `release_projection_pin` `:230`;
  - `worker_pool_claim` `:491`;
  - `ext_projection_project` `:659`;
  - projection ops table `:708`;
  - `ext_native_control_enter`/`leave` `:736/743`;
  - `ext_instruction_fetch` `:750`;
  - `bind_process` `:1660`;
  - `unbind_process` `:1691`;
  - `ext_run_job` `:2130`;
  - `ext_complete_shared_access` `:2470`;
  - `ext_retire_shared_access` `:2614`;
  - `ext_release_shared_pin` `:2654`;
  - `kernel_driver` `:2678`;
  - `reclaim_reaped_images` `:3052`;
  - `ext_finish_exec` `:3399`;
  - `handle_event` `:4023`;
  - env knobs about `:4735-4770`.
- `src/lkl/service.c`:
  - `service_monotonic_nanoseconds` `:38`;
  - `service_cpu_acquire` `:115`;
  - `service_sem_down` `:121`;
  - `lkl_service_cpu_wait_begin`/`end` `:136/143`;
  - `lkl_service_console_write` `:180`;
  - host-op wiring `:358-367`.
- `src/lkl/time_page.c`: `read_tsc` `:34`; `query_tsc_frequency`
  (`machdep.tsc_freq`) `:43`.
- `host/freebsd/lkl_image_file.c`: `LKL_DISK_ATTRIBUTION` `:161`; read `:190`;
  write `:221`; flush `:248`.

**LKL**

- `vendor/lkl/arch/lkl/kernel/cpu.c`:
  - `__cpu_try_get_lock` `:56`;
  - `lkl_cpu_get` `:104` (`cpu_acquire` hook; `sem_down(cpu.sem)`);
  - `__lkl_cpu_put` `:136`;
  - `lkl_cpu_init` `:283-287`.
- `vendor/lkl/arch/lkl/Kconfig`: `HZ` default 100 `:132-134`. The built
  config is `build/ps5/lkl-systemd/.config:210 CONFIG_HZ=100`.
- `vendor/lkl/arch/lkl/configs/defconfig:2-3`: `NO_HZ_IDLE`,
  `HIGH_RES_TIMERS`.
- `vendor/lkl/tools/lkl/lib/posix-host.c`: `freebsd_timer_thread` `:580`;
  `timer_alloc` `:633`; `timer_set_oneshot` `:706`.
- `vendor/lkl/arch/lkl/kernel/ext_user/uaccess.c`: `lkl_ext_user_pin_access`
  `:339`; `lkl_ext_user_unpin_access` `:470`.

**PS5 stages and logging**

- `ps5/stages/runtime_stage.c`:
  - stage kinds and ports `:35-73`;
  - `forward_logs` `:118-152`;
  - `hard_watchdog` `:154-170`;
  - `load_stage_config` `:172-212`;
  - Ubuntu environment `:332-335`;
  - trace pipe `:355-375`;
  - command lines `:391/400/402`;
  - runner bounds `:469-481`.
- `ps5/probes/ps5log.c`: ring `:20-22`; `ps5log_flush_wait` `:278`.
- `ps5/build-console-stages.sh`: flags `:19-22`; `build_stage` `:152-180`;
  stage list `:182-190`.
- `include/lkl_config.h:17-18`: `getenv` → `lkl_config_get` on Prospero.
- `Makefile`: `PS5_PROFILE` `:33-44`; `ps5-profile-test` `:529-537`.
- `host/freebsd/ps5profile/ps5_profile.c:327`: the `procctl` restriction shim.
- `fixtures/perf_benchmarks.c`: `monotonic_ns` `:144`; case dispatch
  `:604-627`.

**Artifacts read**

- `artifacts/ps5/20261021T165240Z-ubuntu-init/` (`04-payload-log.stdout`,
  `analysis.json`, `linux-syscall-events.json`);
- `artifacts/ps5/20261021T100713Z-busybox5-captured-init/04-payload-log.stdout`;
- `artifacts/ps5/ubuntu-pid1-stage-status.json`.

Locations reported by read-only scouts and not re-opened by the author (the
`ext_user/mm.c` fault-around constants, `ps5log.c` `serve` disconnect,
`ps5/compat/include/sys/syscall.h` `procctl`, `zygote_client.c:543`,
`runner_zygote.c:97`, `supervisor_profile.c` checkpoint behavior) are cited
as given by those scouts. The executing agent re-reads them before editing.
