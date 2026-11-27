# Fork, exec and thread creation at native order: design

Status: design only. Nothing here was built or run for this document. Every
number is either cited to a measurement or marked **[estimate]** (derived from
cited numbers by stated arithmetic) or **[INFERENCE]** (reasoned from code or
reports, not measured). Code citations are relative to `~/lkl-perf-exec` unless
prefixed; kernel citations are to the patched main tree
`~/lkl-freebsd/vendor/lkl/...` because this worktree carries the LKL changes
only as `patches/lkl/0002-external-worker-tasks.patch` and
`patches/lkl/0100-ext-user.patch`.

Abbreviations used for sources:

| Tag | Source |
|---|---|
| PR | `PROFILE_REPORT.md` (this tree; baseline table, getppid hops, lane F exec attribution) |
| PR-spawn | `~/lkl-perf-spawn/PROFILE_REPORT.md:364-466` (PerfSpawn / PerfSpawn2 lifecycle lane) |
| PR-fast | `~/lkl-perf-fastcalls/PROFILE_REPORT.md:368-471` (PerfFutex lane) |
| PR-mem | `~/lkl-perf-memory/PROFILE_REPORT.md:368-448` (PerfMemory lane) |
| PLAN | `PERFORMANCE_PLAN.md` (D1–D13, phases P0–P6, amendments R1–R10) |
| BLK | `~/lkl-freebsd/artifacts/BLOCKER.md` |
| h://X | `history://X` / `agent://X` transcripts and yields |

---

## 0. Bottom line

Today every fork, exec and thread creation **builds and later destroys native
machinery on the critical path**: a native process (zygote fork) or LWP, a
256 MiB code memfd and island, a 1.125 MiB control page, a translator with an
8 MiB dispatch table and a Capstone handle (twice), a projection LWP (which is
itself a full thread-create round trip), a per-task driver pthread, a
synchronous bootstrap with two synchronous page faults, and — at the end — a
synchronous kill-and-wait with 1 ms polls. The new image then starts with an
**empty translation table** and pays ~66 discovery stops of 162–249 µs each even
though 99 % of its code is already in the supervisor-wide record cache.

No amount of shaving these steps reaches ~0.1–0.4 ms, because the steps
themselves are each 0.6–3 ms. The design below removes them from the critical
path entirely:

1. **Pre-bound worker pool** (processes) and **per-worker LWP pool** (threads):
   fork/clone binds an LKL task to an already-attached idle endpoint
   (~10 µs) instead of creating one (~0.7–3.1 ms).
2. **Exec re-images the existing worker in place** when credentials do not
   change and the mm is not shared; otherwise it binds a pool worker. No
   native process is created on the exec path.
3. **One translation domain per vmspace** (threads and fork share code), then
   **content-addressed, position-independent, immutable module images** in a
   supervisor-owned shared arena mapped read-only/executable into every worker,
   reached through a per-mm, worker-read-only **exec map** filled at projection
   time. Cached code needs **no discovery stop** — the in-worker dispatcher
   finds it.
4. **Lifecycle decoupling and asynchronous retirement**: the parent resumes as
   soon as LKL returns from `clone`; the child binds concurrently; exit status
   never waits on native death; retirement is a reaper's job under an `mmget`
   pin (PLAN R7a).
5. **Projection seeded in batches** riding on the first resume (stack top,
   vDSO/vvar, file fault-around, parent hot set for fork children) instead of
   synchronous bootstrap faults.

With the transport targets that other lanes already own (blocking mediated
syscall ≤ 10 µs, fault ≤ 10 µs, futex handoff ≤ 30 µs — PLAN P4 exit table,
`PERFORMANCE_PLAN.md:1043-1052`), the end-state budgets are
**thread create+join ≤ 100 µs, fork+exit+wait ≤ 250 µs, static fork+exec
≤ 500 µs, dynamic `/bin/true` ≤ 1.2 ms, and `/bin/true` inside PID1 ≤ 1.2×
direct** — 2–4× native rather than 55–126×. Without those transport targets,
this design alone still takes dynamic exec from ~39 ms to ~10 ms and fork from
~5.8 ms to ~0.8 ms (§3), because it deletes the creation and discovery costs
outright.

---

## 1. Cost model of today's paths

### 1.1 Measurement sources and caveats

| Operation | Native (FreeBSD, slot H) | Translated today | Source |
|---|---:|---:|---|
| thread create + join | 24.199 µs | 2,721.542 µs suite baseline; **2,158.799 µs** warm after PerfSpawn2 (exit word + thread-translator recycling) | PR:35, PR-spawn:427-434 |
| fork + exit + wait | 103.244 µs | **5,766.888 µs** warm (6,601.488 after the syscall fast path, same suite; 7,159–7,884 on slot C) | PR:25, PR:254-255, PR-mem:398-399 |
| fork + exec static | 207.637 µs | 12,465.339 µs baseline; **10,868.661 µs** warm after PerfSpawn2 | PR:24, PR-spawn:447-450 |
| fork + exec dynamic `/bin/true` | 373.511 µs | 46,966.192 µs baseline; **39,198.236 µs** warm after PerfSpawn2; 45.675 ms on lane F's slot | PR:23, PR-spawn:447-450, PR:371-376 |
| `/bin/true` inside booted Ubuntu PID1 | — | **~110 ms** (task statement). No primary artifact found: the only written source is LoginProfile's "observed ~110 ms /bin/true startup envelope" (h://LoginProfile); PLAN lists M-exec-pid1 as unmeasured with a stale ~930 ms (`PERFORMANCE_PLAN.md:58,488`) | h://ForkExecDesign.HistFutexLogin |

Caveats:

- The lifecycle phase captures (`LKL_LIFECYCLE_HOPS=1`, `LKL_CONTROL_TRACE=1`)
  are instrumented and inflate end-to-end time (profiled thread
  create+join 5,162 µs vs 2.2–2.9 ms in the suite; PR-spawn:376-381,
  427-434). They are used for **proportions**, not absolute sums.
- The first phase capture ran on a 3 GiB VM and is diagnostic only
  (PR-spawn:372-375).
- `~/lkl-perf-exec` does not contain PerfSpawn2's retained changes (exit word,
  idle zygote child, thread-translator recycling); it still has the 1 ms
  `thr_kill2`/`nanosleep` poll at `host/freebsd/control_page.c:2188`
  (h://ForkExecDesign.HistSpawn). Code citations below describe the
  pre-PerfSpawn2 path; measured "today" numbers use the retained results.

### 1.2 Per-event unit costs that every path pays

| Unit | Today | Breakdown / note | Source |
|---|---:|---|---|
| Mediated syscall round trip (getppid) | 56.6 µs warm → **38.5 µs** with continuation fast path | publish→claim 1.7, claim→dispatch wake 11.2, syscall body 2.7, exit→completion 12.9, completion→reply 28.5 (→1.66 after fast path) | PR:50-63, PR:189-233 |
| Blocking syscall (futex wait/wake) | 375.2 µs per call; ping-pong 186–300 µs | body 149.8 µs = ~30 LKL host semaphore handoffs per round trip (`__switch_to` = `sem_up(next)`/`sem_down(prev)`); exit→completion 118.4 µs = flush 22.9 + xstate 28.8 + signal check 27.7 + unbind 21.3 + driver→owner 12.0 | PR-fast:402-437, `patches/lkl/0002-external-worker-tasks.patch:4147-4180` |
| LKL guest page fault (read / write / COW) | 37.7 / 65.1 / **382.3** µs | projection callback ~10–11 µs of a ~20 µs LKL fault; the rest is transport | PR:490-494, PR-mem:411-420 |
| Native first touch (untraced) | 72.3 µs anon | file first touch 64 → 4.8 µs after 16-page file fault-around | PR:17, PR-mem:388-406 |
| Cached discovery stop (zero decode) | 249 µs → **162 µs** after bulk install | trap→sup 2.7, sup→lookup 14.3, fetch 3.5, auth 34.2 (→3.8 with exact-byte reuse), record lookup/copy 25.1, reloc 9.3, code copy 5.1, dispatch insert 11.6, link patch 9.6, remaining 45.3, return→resume 16.4; ~72 blocks installed per stop | PR:423-481 |

The discovery stop is the single most important unit: it is paid for code that
is **already translated** (4,755 cache hits, zero decode misses in 66 stops;
PR:423), purely because each new table starts empty and each block must be
relocated into a per-thread island (`host/freebsd/translation_emit.c:937-1000`,
`host/freebsd/translation_worker.c:2595-3025`).

### 1.3 Thread create + join (CLONE_VM|CLONE_THREAD)

Path: guest `clone` → LKL `copy_process` → `lkl_ext_user_post_syscall`
sets `NEW_THREAD` (`vendor/lkl/arch/lkl/kernel/ext_user/process.c:157-203`) →
`ext_finish_child` (`src/lkl/worker_process.c:3384`) on the event owner, fully
serial, parent stopped throughout.

| # | Step | Code | Measured | Class |
|---|---|---|---:|---|
| T1 | `clone` syscall transport + LKL `copy_process` | `entry.c:496`, `kernel/fork.c:2828` | ~40–60 µs transport (getppid unit); LKL body unmeasured | transport: artefact above ~3–10 µs; LKL body: inherent |
| T2 | Native child: slot scan, `vm_collect_private`, new **256 MiB code memfd + island**, new **1.125 MiB control page**, projection configure, SCM_RIGHTS, `THREAD_CREATE` request, runner `create_native_thread` (control-page mmap, 2 guarded stacks, `thr_new`), wait PARKED + PAUSE reason 3 | `host/freebsd/worker.c:9720` (`guest_worker_clone`), `control_page.c:1548`, `runner_trampoline.c:1835` | **721.434 µs** native child spawn | artefact (only `thr_new` ≈ native cost is inherent) |
| T3 | Translator creation, then `guest_worker_set_translation_reservation` **destroys and recreates it** (Capstone `cs_open`, 8 MiB entries `calloc`, 1 MiB `incoming[]`, scratch) | `worker.c:11443-11458`, `translation_worker.c:1652-1697`, `x86_decoder.c:1798-1815` | **796.884 µs** reservation; first translator 644.541 µs | artefact |
| T4 | Bound image: bind, identity, `ext_bound_image` (attach, native reservation, **two synchronous faults**: entry RIP + RSP-1), flush, xstate, unbind | `worker_process.c:3084-3127` | **1,092.192 µs** attach; report/bind 18.3; identity 69.9 | artefact (for CLONE_VM the mm is already attached and projected) |
| T5 | `start_driver`: one `pthread_create(kernel_driver)` per Linux task | `worker_process.c:2518-2545` (`:2537`) | 26.8 µs | artefact (PLAN P4 deletes it) |
| T6 | Child starts with an **empty per-thread table** → discovery stops on every block it runs | `worker.c:10330-10347`; PLAN cause 4 (`PERFORMANCE_PLAN.md:88-91`) | count unmeasured; 162–249 µs each | artefact |
| T7 | Thread exit: pause signal, `runner_thread_exit` → `thr_exit`; supervisor polled `thr_kill2(…,0)` every 1 ms | `control_page.c:2188-2252`, `runner_trampoline.c:163-185` | **1,094.6 µs** p50 1,093.8 (fixed poll) → 26.6 µs with exit word (first version, reverted) → bounded 100 µs re-arm (retained) | artefact |
| T8 | Join: parent `futex` wait, child `clear_child_tid` wake through LKL | LKL futex | ~300 µs per handoff (ping-pong) | transport artefact; Linux work inherent |

Retained so far: exit word (−24.9 % warm), thread-translator recycling
(2,853 → 2,159 µs, −24.3 %) (PR-spawn:401-434). A deferred-translator
experiment regressed and was reverted (h://PerfSpawn exp2).

**Inherent floor** [estimate]: `thr_new` + LKL `copy_process`/exit +
two syscalls + one futex handoff ≈ 25 + 40 + 2×5 + 30 ≈ 100 µs with target
transport. Everything in T2–T7 beyond `thr_new` is implementation.

### 1.4 Fork + exit + wait

Path (ext-user): `FORK_CHILD` → `ext_finish_child` → **a fresh zygote child**
via `guest_worker_spawn_external` (`worker_process.c:3421-3425`,
`worker.c:3329-3500`). The in-runner native `RUNNER_REQUEST_FORK` path
(`control_page.c:1463`, `runner_trampoline.c:2172`) is reached only from the
legacy caller (`worker_process.c:2719`).

| # | Step | Code | Measured | Class |
|---|---|---|---:|---|
| F1 | `fork` transport + LKL `dup_mmap`; parent write-protect goes through the notifier as **one whole-range UNMAP per range with a synchronous flush**, so the parent re-faults its working set afterwards | `ext_user/mm.c:407-432`, PLAN cause 6 (`PERFORMANCE_PLAN.md:96-100`) | ≥ 1 projection transaction per writable VMA (`PERFORMANCE_PLAN.md:498`) | LKL COW inherent; whole-range UNMAP artefact |
| F2 | Native spawn: dup backing fd, 256 MiB island, control page, kqueue, `request_zygote_runner` under the global `zygote_lock` (zygote `socketpair` + `fork()` + NSIG handler loop + 16 KiB stub mmap/mprotect + `dup2`), report read + EOF, `control_page_bind`, wait PAUSE reason 4 | `worker.c:2607`, `zygote_client.c:688-783`, `runner_zygote.c:353-419`, `runner.c:81-169` | **3,098.279 µs** native spawn (`CONTROL_TRACE`); zygote child **954.839 µs**; translator creation **680.258 µs** | artefact (FreeBSD `fork` itself ≈ 50 µs [INFERENCE from the 103 µs native fork+exit+wait]) |
| F3 | `projection_service_start`: a **second** 256 MiB island + control page + a full thread-create round trip for the projection LWP — on every process spawn | `worker.c:3248`, slot `WORKER_PROJECTION_THREAD_SLOT` (`worker.c:85`) | inside F2 | artefact |
| F4 | Translator destroy + recreate (reservation) | `worker.c:11443` | **866.604 µs** | artefact (PerfSpawn3 is removing the recreate: h://PerfSpawn3 IRC) |
| F5 | Bound image: attach vmspace (`mmu_notifier_get`), native reservation, 2 synchronous faults, flush | `worker_process.c:3084-3127`, `ext_user/mm.c:477-522` | **619.649 µs** | artefact except the attach bookkeeping |
| F6 | Driver pthread, `processes` list append (never pruned), ack (`lifecycle_started`, CPU taken twice), resume parent **then** child | `worker_process.c:2518`, `process.c:267-315` | 19.3 µs driver start; 5.5 µs identity; 11.1 µs bind | parent waiting for the child's endpoint is an artefact |
| F7 | Child runs from an empty table (discovery) and takes COW faults (382 µs each) | — | unmeasured count | artefact |
| F8 | Child `exit_group` → `ext_finish_exit` → **synchronous** `guest_worker_retire`: SIGKILL, EVFILT_PROC wait, `runner_zygote_reap` loop `REAP`→`EBUSY`→`usleep(1000)` holding `zygote_lock` | `worker_process.c:3509-3583`, `worker.c:7546-7660`, `zygote_client.c:785-823` | **972.615 µs** retirement | artefact (I11 only requires pages not be reused while mapped) |
| F9 | Parent `wait4` completion | `worker_process.c:2958`, `external_tasks.c:4165` | exit→reap **1,895 µs** (incl. F8) | Linux work inherent; wait on native death artefact |

Diagnostic first capture: child attach 3,404.6 µs, native process spawn
1,995.6 µs, retirement 972.6 µs of 6,787.7 µs (PR-spawn:376-381).

**Inherent floor** [estimate]: LKL `copy_process`+`dup_mmap` (~50–60 µs,
native-Linux-like), one bind (~10 µs), child exit (~30 µs), wait wake (~10 µs),
four transports (~20 µs) ≈ 120–150 µs. Native: 103 µs.

### 1.5 Exec

`execve` is an ordinary ext-user syscall; stock `begin_new_exec` is the point of
no return (`fs/exec.c` has no ext-user hooks; h://ForkExecDesign.CodeLkl §3).
`start_thread` sets `EXEC_IMAGE_READY` (`ext_user/process.c:86-111`), the old
mm's release notifier **synchronously retires the old worker under the LKL CPU**
(`ext_user/mm.c:434-456` → `worker.c:12465` → `guest_worker_retire`), and
`ext_finish_exec` (`worker_process.c:3267-3381`) is a resumable state machine:
spawn replacement → attach → retire old → ack → release leader/vfork parent →
resume.

| # | Step | Measured | Class |
|---|---|---:|---|
| E1 | parent `clone` entry → child `execve` entry (= §1.4 F1–F6) | **4,374 µs** (dynamic) | see §1.4 |
| E2 | `execve` → replacement worker ready: full zygote spawn + projection LWP + translator ×2 | **3,058 µs**; unbind→resume 3,550.8 µs static (external spawn 2,128.8, reservation 760.6, CPU redirect 371.2) / 4,732.5 µs dynamic (spawn 2,813.7, reservation 883.5, redirect 561.0) | artefact |
| E3 | worker ready → first translated event (ld.so) | **1,919 µs** | artefact [INFERENCE: bootstrap stop, first discovery, resume] |
| E4 | 66 cached discovery stops | **16,456 µs** (249 µs each) → 10,693 µs (162 µs) after bulk install | artefact: 99 % hits |
| E5 | 77 guest faults (56 read 37.7 µs, 18 write 65.1 µs, 3 COW 382.3 µs) | **4,430 µs** | per-fault transport artefact; ~20 COW/zero-fill copies inherent |
| E6 | 49 untraced native first touches (126 rusage minor faults − 77) | **3,542 µs** [authors' estimate at 72.3 µs] | artefact |
| E7 | 28 loader/app syscalls (`set_tid_address` 832 µs, `brk` 651, `munmap` 604, `mprotect` 3×209, `mmap` 8×63.5, …) | **3,867 µs** | transport artefact; bodies inherent |
| E8 | `exit_group` → parent `wait4` reap | **1,895 µs** | see §1.4 F8–F9 |
| E9 | translated execution + gaps (main bounded at 3,583 µs incl. 12 stops = 1,751 µs and one COW = 945 µs) | 6,134 µs | mostly stops/faults/transport |
| | **reconciled warm total** | **45,675 µs** | PR:396-421 |

Two eager-publication experiments were **rejected**: publishing every newly
projected executable mapping (47.45 → 67.58 ms) and publishing the next page
on each discovery (→ 62.39 ms), because both relocated and published more
blocks than the process executed (PR:529-538). PerfExec2 concluded the 30 µs
per-stop target "requires a pre-relocated page image … not another cache-lock
tweak" (PR:476-481). §2.4 is that, taken to its conclusion: no relocation and no
per-block install at all.

`uname -a` has the same shape at a larger scale: 40 syscalls, 95 stops,
89 faults, 49.7 ms (PR:520-527).

### 1.6 `/bin/true` inside PID1

There is no primary decomposition. The available evidence:

- PID1 104 s window: 9,974 discovery stops, 43.8 s discovery wall vs 3.9 s
  decode/emit, 86.4 s owner-lock hold; M-disc-svc ~4.4 ms/stop vs
  0.16–0.25 ms direct (`PERFORMANCE_PLAN.md:67,492`).
- 31 instrumented boot execs: entry → first guest event 656.7 ms mean,
  93.6 ms median; retirement 17.44 s total with two 10 s-deadline outliers
  (h://Pid1BootTime via h://ForkExecDesign.HistFutexLogin).
- Cause, as the plan reads it: ext-user forces `direct_control` off
  (`worker_process.c:2292,4445`), so one event owner round-robins every process
  and runs discovery and lifecycle finishes inline (`PERFORMANCE_PLAN.md:73-77`,
  [INFERENCE, strong]). Spawns and reaps are also serialized by `zygote_lock`
  (`zygote_client.c:32-35`).

So the PID1 multiplier over direct (~110 / ~39 ≈ 2.8×) is **queueing behind
other processes' discovery stops and lifecycle work**. Removing the stops
(§2.4) and moving creation/retirement off the event path (§2.1–2.3, §2.7)
attacks it directly; the remaining serialization is PerfDispatch's and P4's.

### 1.7 Inherent vs artefact, summarized

| Inherent to the architecture (stays) | Artefact (removed by this design) |
|---|---|
| LKL `copy_process`, `dup_mmap` COW, `do_execve`/ELF load, `do_exit`, `wait4` bodies | Native process creation per fork/exec (zygote fork 955 µs, report, bootstrap pause) |
| One supervisor round trip per non-fast-pathed syscall (floor ~3–10 µs after P4) | 256 MiB memfd + island + control page per thread/process; projection LWP thread-create per process |
| A native address space per Linux mm; a native LWP per running Linux thread | Translator creation (×2) per spawn; empty tables per thread/fork/exec |
| Translation of **never-seen** code (cold only) | 66 discovery stops for cached code; per-block relocation and install |
| Projection of pages actually touched (batched) | Synchronous bootstrap faults; whole-range UNMAP at fork; per-op ring requests |
| Revocation before page reuse (I2/I11) | Synchronous retirement, 1 ms polls, `zygote_lock` serialization |
| COW copies of written private pages | Parent waiting on the child's native endpoint; per-task driver pthreads |

---

## 2. Target design

### 2.0 Rules for the critical path

A fork, exec or clone critical path may contain only:

- the Linux syscall(s) themselves, executed by LKL;
- O(1) supervisor bookkeeping (bind a task to an existing endpoint; write
  registers; publish one resume);
- O(touched pages / batch) projection, with ops riding on the resume they
  belong to;
- O(1) per module for code (one exec-map fill, at most one shadow mmap).

It may not contain: native process or LWP creation, memfd or island creation,
translator or decoder creation, pthread creation, discovery stops for content
already translated, synchronous waits on native death, or polls.

```mermaid
flowchart LR
  subgraph Sup["Supervisor"]
    LKL["LKL (authoritative task/mm/fd)"]
    POOL["Pool manager\n(K pre-bound workers)"]
    REAP["Reaper (kqueue/procdesc)"]
    XL["Translator\n(builds images)"]
    ARENA[("Code arena memfd\nsupervisor RW alias")]
  end
  Z["Zygote template\n(arena mapped RX,\nhandlers installed)"] -- "fork() off-path" --> POOL
  POOL -- "bind task → idle worker\n(regs + MAP batch + exec map)" --> W
  subgraph W["Worker (one per Linux mm)"]
    L1["guest LWPs"] --- LP["idle LWP pool"]
    PL["projection LWP"]
    EM[("exec map\nRO, per mm")]
    IM[("module images\nRX, shared")]
  end
  XL --> ARENA
  ARENA -. "inherited RX mapping" .-> IM
  LKL -- "exit / exec commit" --> REAP
```

### 2.1 Element A — pre-bound worker pool (processes)

**What.** A pool manager keeps K workers that are *fully* attached and parked:

- native side (built off-path by the zygote and the child itself): runner
  initialized, signal handlers and sigaltstack installed, private stacks
  mapped, the shared code arena mapped RX (§2.4), control page bound,
  **projection LWP already running**, PAUSE reason 4 published and consumed;
- supervisor side: `struct guest_worker` and `worker_vm` allocated, control
  channel bound, NOTE_EXIT (or procdesc) registered, empty projection table and
  empty exec-map page allocated, and — until P4 removes them — a pooled driver
  thread assigned instead of `pthread_create` per task
  (`worker_process.c:2537`).

**Bind** (fork child, vfork-exec, credential-changing exec): attach the child mm
(`lkl_ext_user_attach_vmspace`, `ext_user/mm.c:477`) to the pooled worker,
write pid/tid/identity, write the child register/xstate image, fill the exec
map (§2.4), and publish one RESUME carrying the initial MAP batch (§2.6).
[estimate] ≤ 10–20 µs of supervisor work plus one transport.

**Replenish** off-path. The zygote's only serial work is `fork()` of a
pre-initialized template (≈ 50 µs [INFERENCE from native fork+exit+wait
103 µs]); per-worker setup (control memfd creation and SCM_RIGHTS from the
supervisor, projection LWP `thr_new`, handler install) runs in the child and on
a spawner thread in parallel with guest execution. K adapts to the measured
spawn rate (K = clamp(rate × replenish latency × 2, 1, Kmax); Kmax 8 on
FreeBSD, 2 on PS5). An empty pool makes the requester wait on the *same*
replenish path; there is no second spawn implementation. PerfSpawn2's one-deep
idle zygote child already showed the shape: an 8-fork burst went 17.5 →
9.8 ms per fork (PR-spawn:436-442); a pre-*bound* pool also removes the
bootstrap, translator and projection-LWP costs that the idle child did not.

**Saves** [estimate from §1.4]: F2+F3 (3,098 µs) + F4 (867 µs, already being
removed by PerfSpawn3) + most of F5 (bootstrap faults, part of 620 µs) + driver
start (19 µs) ≈ **3.5–4.3 ms per fork**; E2 (3,058 µs) for execs that need a
fresh worker.

**Invariants.**
- I9 (`PERFORMANCE_PLAN.md:437`): the supervisor never forks; only the zygote
  forks. Pool workers come from the zygote exactly as today.
- **Taint rule (security):** a pool worker has never executed guest code. A
  worker that has executed guest code of Linux process P is never returned to
  the pool and never bound to another process; it can only continue as P
  (exec in place, §2.5) or be retired. Guest-to-runner isolation inside a
  worker is best-effort (guest stores can reach the RW context page:
  `PERFORMANCE_PLAN.md:247`), so reuse across processes would let one
  process's guest code tamper with another's runner.
- Pool workers hold no LKL handle and no mm, so shutdown and
  `lkl_external_task_release_mm` (`external_tasks.c:4585-4627`, which returns
  `-EBUSY` while handles remain) must not count them; the pool is drained by
  kill + reap at shutdown. (PerfSpawn2's idle child broke `process-poweroff`
  through exactly this class of accounting: h://ForkExecDesign.HistSpawn §4.)

**PS5.** No `execve` is needed anywhere (PS5 has none: PS5_PLAN.md:54).
`fork` works in payloads and the zygote is a payload (guide L139,148, via
h://ForkExecDesign.HistPs5). Each pool worker is a separate process, so idle
workers do not consume the 510-thread budget of any guest process; they do
consume memory, hence Kmax = 2. `pdfork`/`EVFILT_PROCDESC` are unprobed; the
PLAN fallback (SIGCHLD auto-reap in the zygote) applies (`PERFORMANCE_PLAN.md:946-949`).

**Risks.** Idle-worker memory (runner RSS + two control pages + projection LWP
stacks; unmeasured); bursts larger than K fall back to replenish latency;
template staleness if the arena is remapped (the arena is mapped once at full
capacity, §2.4).

### 2.2 Element B — per-worker LWP pool and threads without native creation

**What.** Each worker keeps 0–2 parked spare LWPs, each with its control slot,
service and signal stacks already mapped (today `create_native_thread` builds
these per thread: `runner_trampoline.c:1835-1935`). `clone(CLONE_VM)` binds the
new Linux task to a spare: write registers, TLS (`fs` base), set the per-thread
context in `%gs` (§2.3), publish RESUME. A Linux thread exit does **not** end
the LWP: the LWP is already parked in the exit stop, so the supervisor marks it
idle. Retirement work for threads becomes zero; the lost-pause-signal race that
sank the first exit-word version (h://ForkExecDesign.HistSpawn §4) cannot occur
because no native exit happens. A spare is replenished with `thr_new` on the
worker's projection LWP, off-path.

For CLONE_VM, `ext_bound_image`'s attach and bootstrap faults are skipped: the
mm is already attached and the child's stack is projected or will be faulted
like any other page.

vfork / `CLONE_VM` without `CLONE_THREAD` (glibc `posix_spawn`, dash) uses the
same pool, because today such a child is already an LWP in the parent's worker
(`worker_process.c:3424-3434`).

**Saves**: T2 (721 µs), T3 (797 µs), T4 (most of 1,092 µs), T5 (27 µs),
T7 (26–100 µs), T6 (all stops, once §2.3 lands).

**Invariants.**
- Slot reuse uses an incarnation/epoch word per control slot instead of the
  `event_sequence == 1` heuristic (ShmRingEval recommendation,
  h://ForkExecDesign.HistPs5); any pause signal pending on a recycled LWP is
  drained before rebind.
- A parked LWP executes no guest code, so the joiner may unmap the dead
  thread's stack as soon as LKL completes `clear_child_tid` (Linux semantics).
- LWPs of one worker are one trust domain (same mm), so reuse inside a worker
  needs no taint rule.

**PS5.** Spares count toward 510 (`ps5profile/ps5_profile.c:32`): keep at most
one spare per worker and none when the process is within 8 of the cap; the
cap becomes Linux `EAGAIN` (PLAN I10). Per-thread `fsbase`/`gsbase` passed on
hardware (guide L224-226).

**Risks.** The static `runtimes[64]` and `control_reservation` slots
(`runner_trampoline.c:90-114`) limit spares until PLAN P3.L "thread scaling"
lands.

### 2.3 Element C — one translation domain per vmspace

**What.** PLAN D5/P3.X, adopted unchanged in mechanism: per-thread context via
the native GS base and `%gs:off` references instead of
`TRANSLATION_RELOC_RELATIVE_CONTEXT` (`translation.h:149`); one dispatch
structure, one code store and one decoder per vmspace; a thread gets a context
and a shadow stack only. A fork child inherits the parent's code: it has the
same guest layout, so the parent's translations are valid for it until either
side changes a mapping.

The change from the PLAN is *what fork shares*: instead of copy-on-write
cloning an 8 MiB dispatch table (`TABLE_SLOTS = 262144`,
`translation_worker.c:26`), the child copies the parent's **exec map** — one
entry per executable 4 KiB guest page, not per block (§2.4). /bin/true + libc +
ld.so is on the order of 500 executable pages [INFERENCE], i.e. ~8 KiB.

**Saves**: per-thread and per-fork-child discovery (T6, F7: unmeasured counts ×
162–249 µs); translator creation (T3, F4); per-thread 256 MiB memfd and island.

**Invariants.** I6 (no writable code in workers), I7 (precise state). Each mm
owns its exec map; neither side of a fork can make the other execute code
translated from bytes it no longer maps (the copy, not sharing, guarantees it).

**PS5.** GS base settable on hardware (guide L224-226). The PLAN fallback
(per-thread code alias) is no longer needed for that reason.

**Risks.** Guest GS-prefixed operands (Wine) must be rewritten (PLAN P3.X
census).

### 2.4 Element D — shared, content-addressed module images; in-worker lookup

This is the element that turns cached code into **zero discovery stops**.

**Image.** For each executable file content (per 8 KiB source window, as today:
`RECORD_CACHE_SOURCE_BYTES`, `translation_worker.c:43-53`) and decode policy,
the translator maintains an **immutable, append-only image**: translated
blocks plus a per-guest-page entry table (open-addressed, ~128 slots, page
offset → code offset). Images are grouped per module (file identity + content
digests of its text pages) and stored in one **supervisor-owned code arena**
(a memfd the supervisor maps RW; never mapped writable anywhere else).

**Position independence.** The four relocations that make records per-process
today (h://ForkExecDesign.CodeTranslator §10) are removed:

| Today | In the image |
|---|---|
| `RELATIVE_CONTEXT` (per-island context) | `%gs:off` (§2.3) |
| `RELATIVE_DISPATCHER` (per-island dispatcher copy) | dispatcher at a fixed runner VA, identical in every worker (the private range is identical across workers: h://ForkExecDesign.CodeNative §G) |
| `RELATIVE_GUEST` rel32 to absolute guest targets, depending on load bias | the module image is mapped as a **shadow at guest base + K** in each process, so every rel32 between code and guest data is a constant (PLAN P5.X's "island at fixed offset K"); K is a function of the module's PT_LOAD span only |
| `ABSOLUTE_GUEST` imm64 in exit records | deltas relative to the record's own address minus K |
| per-process direct-link patching | intra-module links pre-linked at image build; cross-module branches go through the dispatcher/inline caches whose mutable state lives in per-thread data via `%gs`, never in code |

**Lookup in the worker.** The dispatcher probes, in order: the per-thread inline
cache; the per-mm **exec map** (guest page → entry-table address + generation),
which the supervisor writes and the worker maps read-only; the image's entry
table. A hit jumps to code. Only a miss *within an image* (new entry point) or
a page with no image (never-seen content, JIT/anonymous code) stops.

**Eager, but O(pages), not O(blocks).** When LKL projects a page as executable
source (the MAP capture of PLAN D7/P2.M), the supervisor writes one exec-map
entry pointing at the existing image page (or a "translate on demand" marker).
This is why it does not repeat the rejected eager experiments (PR:529-538):
those *relocated and published every cached block* of every executable mapping
(4,756 blocks for /bin/true), while this writes ~one 16-byte entry per page and
relocates nothing. The shadow mmap is one native `mmap` per module, batched into
the resume.

**Building images.** On a miss the translator decodes (or loads a trusted
record), emits position-independent code, appends it to the image beyond any
published byte, writes the entry-table slot with release ordering, and resumes.
The block is then available to **every** process. The record cache becomes the
image store; persistence is the arena file plus an HMAC under a
supervisor-private key (PLAN D5/R9), so a warm restart is an `mmap` and a check.

**Invalidation.** A process unmapping, reprotecting or replacing an executable
page clears its own exec-map entries (generation bump) and runs today's
scoped stop of that mm's LWPs (I3) so no LWP continues in a block it no longer
maps; an LWP found executing inside the image is redirected through precise
recovery metadata. The shared image is never patched or freed while referenced
(refcount per image; reclaimed by epoch when unreferenced).

**Saves.** E4: 66 × 162–249 µs = **10.7–16.5 ms** per warm dynamic exec →
[estimate] ≤ 100 µs (one exec-map fill per page, ≤ 5 shadow mmaps). Part of E3
(first translated event). In PID1, the 9,974 stops in 104 s
(`PERFORMANCE_PLAN.md:67`) mostly disappear, removing the main source of
event-owner queueing.

**Security boundary.**
- Workers never hold a writable mapping of code: the arena is mapped RX by the
  **zygote template before it forks**, so pool workers inherit the mapping and
  never receive an fd. On FreeBSD 13+ the mapping uses
  `PROT_MAX(PROT_READ|PROT_EXEC)` so a compromised runner cannot `mprotect` it
  writable; where `PROT_MAX` is unavailable (PS5, FreeBSD 11 base) the
  template maps from a read-only `shm_open` descriptor and closes it [needs a
  probe]. Either is stronger than today, where each worker receives its RW
  code memfd as fd 6 (`runner_protocol.h`; h://ForkExecDesign.CodeNative §A).
- Exec maps and entry tables are worker-read-only; the supervisor never reads
  them back as trusted input (I4).
- Code is produced only from content-authenticated bytes (SHA-256, or LKL
  page-cache identity only for never-writably-mapped folios per R9); guest
  bytes never execute natively (I6).
- **Confidentiality:** the arena is readable by every worker, and translated
  code reveals the source. Only content from files readable by every user
  (mode `o+r`, captured by LKL at MAP time) goes into the shared arena; other
  content uses a per-uid arena or per-process islands as today.
- Persisted images are untrusted until the HMAC verifies (today loaded records
  are re-decoded: `translation_worker.c:2779-2812`).

**PS5.** Cross-process `SHM_ANON` mapped RX in another process executes
(RESULTS L117); RX sharing into *fork children* and many-worker coherence are
unprobed (h://ForkExecDesign.HistPs5). 16 KiB native alignment: a shadow at
base + K must be 16 KiB-aligned, so images exist in up to four variants by
(base mod 16 KiB); with PLAN P5.M's 16 KiB-aligned `get_unmapped_area` this is
one variant in practice. VA: shadows cost roughly 3–4× text VA below
`0xff00000000` [estimate].

**Risks.** (1) The shadow range must be reserved in Linux as an
`[lkl-native]` VMA next to each executable mapping, which is guest-visible in
`/proc/pid/maps` and changes layout (precedent: island reservations,
`worker_process.c:435-480`). (2) Guest `MAP_FIXED` over a shadow must demote
that module to per-process islands (reuse the island-overlap path,
`worker.c:11531-11620`). (3) Emitter changes are invasive (P3.D/P3.X
territory). (4) Arena growth: mapped once at fixed capacity (sparse) so
templates never need remapping.

### 2.5 Element E — exec re-images the worker in place

**When.** At `EXEC_IMAGE_READY`, LKL reports whether the exec may stay in place:

- the old mm has no other user (no vfork parent, no `CLONE_VM` non-thread
  sharer), and
- credentials are unchanged: `bprm->secureexec == 0` and uid/gid, capability
  sets and LSM label equal to the old ones (no setuid/setgid/file-caps
  transition).

Otherwise the exec binds a pool worker (§2.1) and the old worker retires
(§2.7). The credential rule is a security boundary: the pre-exec image may
have corrupted its runner (taint rule, §2.1), which is harmless only while the
process keeps the same privileges.

**How (in place).** One control-page transaction to the exec'ing LWP (it is
already parked in the `execve` stop; de_thread'ed siblings are parked and join
the LWP pool):

1. `munmap` the old guest range (outside the runner private range) — this is
   also the old mm's revocation;
2. reset the per-thread contexts, inline caches and shadow stacks; bump the
   integrity generation and rotate the control cookie (PLAN P3.L
   `RUNNER_REQUEST_REIMAGE`, `PERFORMANCE_PLAN.md:950-957`);
3. apply the initial MAP batch (§2.6) and the shadow mmaps of the new image's
   modules (§2.4); the supervisor has already filled the new exec map;
4. load the new registers and enter the dispatcher.

**Linux-semantics invariants.**
- **Atomicity:** everything fallible on the Linux side happens before
  `begin_new_exec`'s point of no return, exactly as today; the native work
  happens after commit. A native failure after commit is reported as a fatal
  signal through LKL — the same thing Linux does for post-commit failures.
  Pool-worker execs reserve their worker at `execve` entry, so no native
  allocation can fail after commit.
- **Old-mm pages:** the native projection holds an `mmget` from attach
  (R7a, `PERFORMANCE_PLAN.md:340-344`); the release notifier no longer retires
  synchronously (`ext_user/mm.c:434-456` → `worker.c:12465`). The pin is
  dropped when step 1 is acknowledged; `exit_mmap` runs afterwards. No PFN of
  the old mm is reused while natively mapped (I2, I11).
- **Signals:** handlers, alternate stack, pending set and mask are LKL state
  and follow Linux exec rules; the runner's own handlers (translation faults,
  pause signal) are process-wide and unchanged.
- **close-on-exec:** Linux descriptors are LKL's (`do_close_on_exec`); native
  host-bridge descriptors (console, DRM, shm aliases) held by the worker are
  closed unless the supervisor marks their Linux descriptor as surviving.
- **vfork:** the parent is released at `exec_mm_release` time
  (`ext_release_vfork_parent`, `worker_process.c:3136`), which is now before
  any native work instead of after the replacement worker is ready.
- **ptrace:** guest-level ptrace is LKL's (exec stops are syscall-path stops);
  native ptrace stays absent (`ptrace_calls = 0`).

**Saves.** E2 (3,058 µs) → [estimate] ~50 µs (one `munmap` of a small range, a
handful of `mmap`s, one resume); the synchronous old-worker retirement (part of
E8 and the 9.98 s / 7.33 s deadline outliers, `PERFORMANCE_PLAN.md:68`).

**PS5.** Exec no longer needs any native process creation, which on the PS5 is
only possible through the zygote. All re-image ops are 16 KiB-aligned
(the guest range and private range already are: PS5_PLAN P2).

#### R1 implementation contract (perf-exec-inplace)

Lifecycle patch registry (allocated from `FORK_PLAN.md` §4.3):

| Number | Patch | Owner |
|---|---|---|
| 0150 | `0150-exec-inplace.patch` | ExecInPlace: projection pins and exec eligibility |
| 0151 | `0151-async-projection-release.patch` | ExecInPlace: last-user projection teardown and bounded explicit-release work |

The kernel pins each attached projection with `mmget`, indexed by its monotonic
mm identity. When the final non-projection mm user is dropped, the projection
callback synchronously proves native unmapping and removes that pin, so stock
`exit_mmap` runs before a zombie can be observed or exec returns. The callback
is detached before the final `mmput`, so an old image cannot retire a re-imaged
endpoint. This also covers failed-fork cleanup; `mmput_async` performs the same
sequence on its normal per-mm work item rather than sleeping in its caller.
`begin_new_exec` compares real/effective/saved/fs IDs, capability sets, user
namespace and LSM identity before the old mm is switched. Shared old mms and
credential transitions retain the fresh-worker path. An LSM whose security
storage changes without a comparable label conservatively requires a fresh
worker.

The runner's `REIMAGE` transaction switches to its private bootstrap context,
updates its GS-context cache, and rotates the control cookie. The supervisor
then unmaps only tracked guest projections and translator ranges; sweeping
address-space gaps would also remove native loader and signal machinery.
It resets pending per-LWP syscall state, decoder, both the supervisor and
shared native execution translation tables, private-range and projection
metadata before attaching the new mm. Clearing only supervisor entries leaves
old guest-PC hits able to branch into an unmapped previous-image island.
The runner image, time page, native service stacks and native-library mappings
survive.
Native LWPs and images retaining bridge/mapping-source capabilities use a fresh
worker rather than attempting to transfer those capabilities. No tainted
worker is returned to the pool or assigned to a different Linux process.

This describes the implementation, not a qualification verdict. Keep/reject
requires the R0 harness and the external-user, exec-credential, vfork,
PFN-reuse, lifecycle, signal and PID1 gates.


**Risks.** Leftover native state from the old image (mappings, fds, LWPs) —
gate with a `kinfo_vmentry` scan that no guest-range entry survives
(PLAN P3.L invariant) and an fd census.

### 2.6 Element F — projection seeded in batches

**What.** Pages the new endpoint will certainly touch are projected in the
resume that starts it, never through synchronous bootstrap faults
(today: two faults in `ext_bound_image`, `worker_process.c:3084-3127`):

- **exec:** the top stack pages (argv/envp/auxv, written by LKL, so PTEs
  exist), vDSO and vvar, and — through the existing 16-page file fault-around
  (`0120-perf-memory.patch`, PR-mem:374-406) — the first data/rodata windows.
  Guest text needs **no** native mapping to execute (translated code runs from
  images; the translator reads source from LKL RAM, PLAN P2.X); text is mapped
  only if read as data.
- **fork child:** the stack window around the child's RSP, and the parent's
  most recently faulted pages (a per-mm ring the supervisor already sees), all
  read-only — their PTEs exist after `dup_mmap`. Further child read faults use
  a post-fork fault-around over present COW PTEs (unlike the rejected anonymous
  fault-around, which scanned absent PTEs: PR-mem:424-427).
- **fork parent:** `dup_mmap`'s write-protection becomes PROTECT ops (not
  whole-range UNMAP; PLAN P1.M/P2.M) applied by the parent's own LWP on its
  resume when the parent is single-threaded; a multi-threaded parent keeps the
  synchronous scoped stop of its siblings (D8: `dup_mmap` is blockable), which
  is Linux's `flush_tlb_mm` at the end of `dup_mmap`.

**Saves** [estimate]: the 2 bootstrap faults per endpoint; most of E5's 56 read
faults (2.1 ms) and E6's 49 native first touches (3.5 ms); the parent's
post-fork re-faults (unmeasured; whole-range UNMAP today). Write and COW
faults stay (Linux takes them natively too) but become ~10 µs each with the
transport work.

**Invariants.** I2: installs may lag, never lead; native prot ⊆ PTE prot.
Every seeded page has a present PTE in the target mm at the time the batch is
built, and the batch is generation-checked against concurrent revocation
(PLAN R6 ordering).

**PS5.** Batches are 16 KiB blocks; a COW of one 4 KiB page makes its block
MIXED (PS5_PLAN P3), so fork-heavy PS5 workloads need P5.M order-2
reservations to stay DIRECT.

**Risk.** Over-seeding wastes projection work (the eager-publication lesson);
seed sets are capped and measured (seeded-but-untouched ratio).

### 2.7 Element G — decoupled lifecycle and asynchronous retirement

**What.**
- `ext_finish_child` no longer runs the child's native setup before resuming
  the parent: the parent resumes as soon as LKL returns the child pid (Linux
  makes no promise that the child ran first); the child's bind runs
  concurrently. The child is committed (`CHILD_SETTID`, state LIVE:
  `external_tasks.c:3899`) before it runs, as today.
- Exit status, zombie state and `wait4` never wait on native death (I11).
  `ext_finish_exit` and `ext_finish_exec` enqueue the worker on the reaper:
  `munmap` of the guest range (or SIGKILL), then NOTE_EXIT /
  `EVFILT_PROCDESC`, then close — all off the event path (PLAN D9/P2.L with the
  R7a `mmget` pin). `zygote_lock` and the `REAP`→`EBUSY`→`usleep(1000)` loop
  (`zygote_client.c:785-823`) go away with `pdfork`.
- The `ext_exec_siblings_exited` / leader EAGAIN gates
  (`worker_process.c:3640-3680`) wait only for siblings to be *parked* (LWP
  pool), not natively dead.

**Saves**: F8 (973 µs) and most of F9/E8 (1,895 µs); parent-side fork latency
no longer includes the child's bind.

**Invariants.** I11; revocation before `folio_put` (I2) through the pin.
`process-poweroff` and PID1 halt order: pinned mms must be released before
`lkl_external_task_release_mm` (the hang PerfSpawn3 is bisecting is the same
interaction; h://ForkExecDesign.HistSpawn §4).

#### R2 implementation boundary (perf-exec-inplace)

The asynchronous queue owns only parked, independent pool process endpoints.
`ext_finish_exec` queues a replaced endpoint and continues the new image;
`ext_finish_exit` queues native retirement before acknowledging the Linux exit.
Linux's last real mm user first synchronously releases the native projection
and its pin, then completes stock VMA/file teardown. Native process death is
not required for that proof. A completed old exec image is reclaimed while
its Linux process remains alive.

Native threads, shared-VM workers, native-child links and vfork endpoints keep
their existing synchronous teardown. Those paths mutate shared arena ownership
or synchronize the vfork parent's projection; they cannot safely be moved to
this independent-endpoint queue. This is an explicit implementation boundary,
not a claim that every shared-thread exit is asynchronous.

The native queue is capped at 32 entries; overflow retires inline, applying
backpressure to the exit/exec caller. Explicit host pin releases (for example,
forced shutdown) detach the old notifier callback and queue `mmput` on a
dedicated Linux workqueue, also capped at 32 pending releases. A full release
queue, or a pin already owned by queued `mmput_async`, returns `EAGAIN`; the
host waits outside the LKL CPU and retries under a bounded deadline. A bare
`lkl_cpu_get` never sleeps while borrowing another task's Linux context.
Shutdown drains the native queue, then flushes explicit release work from a
bound cleanup task before releasing the root mm and halting LKL.

Qualification includes `exec_memory_churn-linux`: 10,000 fork/exec/exit/wait
cycles, Linux `sysinfo` free-memory observations initially and every 1,000
cycles, plus untimed supervisor RSS sampling. Keep/reject also requires the
48-case external-user suite, thread ABI ×20, lifecycle ×12, vfork ×50, poweroff
×100, signal/credential/PFN-reuse coverage, two PID1-to-`ssh.service` boots,
and paired performance/control measurements. No result is implied here.

`make probe-exec-seal-churn` additionally exercises 1,000 fork/exec/exit/wait
cycles with an inherited writable memfd VMA in the old image and a new writable
VMA in the exec image. `F_SEAL_WRITE` is checked immediately after each wait,
without draining native retirement: a projection pin must not keep Linux
writable-file counts alive after wait reports the child exited.


### 2.8 Option considered: native fork of the parent worker

Instead of a pool worker plus seeded projection, the parent's runner could
`rfork` itself (the legacy path exists: `control_page.c:1463`,
`runner_trampoline.c:2172`), so the child inherits every native mapping —
projections, shadows, arena — copy-on-write for free.

Requirements if adopted:
- every control page, doorbell and foreign fd is `minherit(INHERIT_NONE)` /
  closed, so a child cannot forge events on its parent's channels (the child
  may drop privileges after fork);
- the child's native mappings must equal the child mm's PTEs: `dup_mmap` skips
  PTE copies for file VMAs without `anon_vma`, `VM_DONTCOPY`, `VM_WIPEONFORK`
  and DMA-pinned pages (copied eagerly to a new PFN), so LKL must either copy
  those PTEs for projected mms or emit a child-side UNMAP/REPLACE list applied
  before the child runs — otherwise a later truncate/reclaim of a file page
  leaves a stale native mapping in a child Linux never revokes (cross-process
  use-after-free).

**Decision: not the default.** It costs O(vm_map entries) of the parent (a
desktop process may have thousands of projection entries; unmeasured), it
re-introduces inherited state the taint rule otherwise excludes, and the
dominant pattern is fork→exec (LoginProfile: 49 execs for 51 forks in
update-motd; h://LoginProfile), where inherited mappings are discarded.
Revisit if F0's probe shows `rfork` of a runner with a realistic entry count
≤ 100 µs **and** F4 measurements show fork-without-exec children taking
> 20 faults each.

### 2.9 End-state budgets

All end-state rows assume the transport targets owned elsewhere: blocking
mediated syscall ≤ 10 µs (≤ 3 µs spin hit), fault ≤ 10 µs, futex handoff
≤ 30 µs (PLAN P4 exit table, `PERFORMANCE_PLAN.md:1043-1052`). LKL syscall
bodies are [estimate]s scaled from native Linux.

**Thread create + join** (native 24 µs):

| Step | µs |
|---|---:|
| `clone` transport + LKL `copy_process` (CLONE_VM) | 5 + 25 |
| bind spare LWP, resume child; parent resumes immediately | 5 |
| child runs (no stops), `exit` transport + LKL exit | 5 + 15 |
| join: futex wake → parent | 30 |
| **total** | **~85 (target ≤ 100)** |

**Fork + exit + wait** (native 103 µs):

| Step | µs |
|---|---:|
| `fork` transport + LKL `copy_process`/`dup_mmap` | 5 + 60 |
| PROTECT ops on parent resume; bind pool worker + seed batch | 5 + 10 |
| child: ≤ 1 fault, `exit_group` transport + LKL exit | 10 + 5 + 30 |
| parent `wait4` wake + resume; retirement off-path | 10 + 5 |
| **total** | **~140 (target ≤ 250)** |

**Dynamic `/bin/true`** (native 374 µs):

| Step | µs |
|---|---:|
| fork as above, to child running | 85 |
| `execve`: transport + LKL `do_execve` + in-place re-image | 5 + 150 + 30 |
| 28 loader/libc syscalls at ~10 µs incl. body (mmap/mprotect ops ride the resume) | 280 |
| ~25 write/COW faults at ~10 µs (reads covered by seeding/fault-around) | 250 |
| translated ld.so work, zero discovery stops [estimate 1.5× native] | 200 |
| `exit_group` + `wait4` | 45 |
| **total** | **~1,050 (target ≤ 1,200)** |

**Static fork+exec** (native 208 µs): fork 85 + `execve` 135 + ~6 syscalls 60
+ ~5 faults 50 + exit/wait 45 ≈ **375 (target ≤ 500)**.

**PID1 `/bin/true`**: the same work plus queueing. With stops gone and
creation/retirement off the event path, the remaining queueing is the
executor's (P4); target ≤ 1.2× direct (PLAN M-exec-pid1).

---

## 3. Phased implementation plan

Each phase lands on its own, is measured on the fixed perf slot with the
100-sample suite (`fork_exit_wait`, `fork_exec_static`, `fork_exec_dynamic`,
`thread_create_join`) plus a 100-iteration `/bin/true` loop inside a booted
PID1 (`perf_exec_loop`, PLAN P0.4), three runs, improvements only beyond the
spread (`PERFORMANCE_PLAN.md:516-519`). Gates per phase: G-parity, G-life,
G-mm, G-xlate as touched, plus G-PS5 once R10 permits.

### Targets

Baselines: thread 2,159 µs; fork+exit+wait 5,767 µs; static 10,869 µs;
dynamic 39,198 µs; PID1 ~110 ms (to be re-measured in F0). All targets after
F0 are **[estimate]s** derived in the phase text; F1–F4 assume today's
transport (getppid 38.5 µs, futex ~300 µs, fault 38–65 µs), F5 assumes the
transport targets.

| Phase | thread create+join | fork+exit+wait | static exec | dynamic exec | `/bin/true` in PID1 |
|---|---:|---:|---:|---:|---:|
| today | 2,159 µs | 5,767 µs | 10,869 µs | 39,198 µs | ~110 ms |
| F0 measure + probes | — | — | — | — | measured |
| F1 pools + async lifecycle | ≤ 800 µs | ≤ 1,500 µs | ≤ 4,000 µs | ≤ 32 ms | ≤ 2.0 × direct |
| F2 domain per vmspace | ≤ 500 µs | ≤ 1,100 µs | ≤ 3,500 µs | ≤ 30 ms | ≤ 2.0 × direct |
| F3 shared images, zero stops | ≤ 500 µs | ≤ 1,000 µs | ≤ 2,500 µs | ≤ 18 ms | ≤ 1.5 × direct |
| F4 in-place exec + seeding | ≤ 450 µs | ≤ 800 µs | ≤ 1,800 µs | ≤ 10 ms | ≤ 1.5 × direct |
| F5 with transport targets | **≤ 100 µs** | **≤ 250 µs** | **≤ 500 µs** | **≤ 1.2 ms** | **≤ 1.2 × direct** |

Secondary metrics per phase: discovery stops per warm dynamic exec
(66 → 66 → ≤ 60 → **≤ 2** → ≤ 2); native processes created per fork on the
critical path (1 → 0); translators created per spawn (2 → 0 at F2);
synchronous native waits on the lifecycle path (> 0 → 0 at F1).

### F0 — Measurement and probes (no gain)

- Re-measure `/bin/true` inside PID1 with `LKL_EXEC_ATTRIBUTION` and the
  lifecycle hops; record its decomposition against §1.5 (there is no primary
  110 ms artifact).
- Per-syscall-number LKL body time for `clone`, `execve`, `exit_group`,
  `wait4` (`LKL_CALL_ATTRIBUTION`, after PLAN R5b removes its routing change).
- Discovery-stop counts for thread start and fork-child-before-exit (T6, F7).
- Probes (FreeBSD; PS5 only with user permission, R10): RX arena mapping
  inherited across zygote `fork`; `PROT_MAX` / read-only `shm_open`; `rfork`
  cost vs vm_map entry count (decides §2.8).

### F1 — Pre-bound pools, decoupled and asynchronous lifecycle

Elements A, B, G; no translator ABI change. Pool workers still carry a fresh
per-worker translator created **off-path** at replenish; thread spares still
get a recycled per-thread translator (PerfSpawn2's recycling) until F2.

- Thread [estimate]: removes T2 (721), T3 (797), T5 (27), T7 (26–100) and the
  CLONE_VM part of T4; remaining = 2 syscalls (~80), futex join (~300),
  fresh-table stops on thread start, bind → **≤ 800 µs**.
- Fork [estimate]: removes F2+F3 (3,098), F4 (867), F8 (973), driver start
  (19), bootstrap faults → **≤ 1.5 ms** (PLAN P3.L's target, reached earlier).
- Static [estimate]: 10,869 − ~4,300 (fork part) − ~2,900 (exec spawn +
  reservation) ≈ **≤ 4.0 ms**. Dynamic: 39,198 − 4,300 − 3,700 ≈ **≤ 32 ms**.
- PID1: `zygote_lock` serialization and 10 s retirement outliers gone.

**Subsumes / conflicts.**
- **PerfSpawn3** (running): its removal of translator destroy/recreate in
  `guest_worker_set_translation_reservation` and of the redundant child native
  reservation in `ext_finish_child`/`ext_bound_image` are prerequisites and
  are kept. Its one-deep idle zygote child and thread-translator recycling
  are subsumed by the pre-bound pool and the LWP pool. Its `process-poweroff`
  bisect must finish first: pool workers interact with the same
  `release_mm` handle accounting.
- **PerfDispatch** (running) owns `start_driver`/`kernel_driver`/the event
  path; the pooled driver thread and the reordered parent/child resume in
  `ext_finish_child` must be agreed with it, function by function.
- **PERFORMANCE_PLAN**: absorbs P1.L, P2.L (with R7a) and the pool/`pdfork`
  half of P3.L.

### F2 — One translation domain per vmspace

Element C: `%gs` context, per-vmspace domain, per-mm exec map replacing the
per-translator 8 MiB table, fork child copies the parent's exec map and shares
its code read-only.

- Thread [estimate]: removes the remaining per-thread translator and its
  stops → **≤ 500 µs** (now dominated by the ~300 µs futex join).
- Fork: child before exit/exec takes no stops on parent-translated code
  (PLAN P3.X exit "≤ 2 discovery stops") → **≤ 1.1 ms**.
- Exec: small (stops in the pre-exec child only).

**Subsumes / conflicts.** Is PLAN P3.X. **PerfMemory2** (running; shrinking
`TABLE_SLOTS` 262,144 → 65,536 and moving runner reservations): compatible,
and its table shrink becomes moot once the exec map replaces the table.
Emitter changes overlap PLAN lane D (P3.D).

### F3 — Content-addressed shared images, zero stops for cached code

Element D: position-independent emitter (`%gs`, fixed-VA dispatcher, +K
shadows, delta exit records, intra-module prelinks); arena mapped RX by the
zygote template; exec-map fill at MAP of executable-source pages; HMAC
persistence; per-uid arenas for non-world-readable content.

- Dynamic [estimate]: removes ~66 × 162 µs = 10.7 ms of stops and most of the
  1.9 ms first-event bracket → **≤ 18 ms**; discovery stops per warm exec
  **≤ 2**.
- Static: static binaries load at fixed addresses; their stops (count from F0)
  go → **≤ 2.5 ms**.
- PID1: the 9,974-stops-per-104 s load vanishes from the event path →
  **≤ 1.5 × direct**.

**Subsumes / conflicts.** **PerfExec3** (running; per-page pre-relocated
install and residual-resolver timers in `translation_worker.c`) is the direct
predecessor: its per-page bulk install is the per-process form of the same
idea and its timers are reused to verify ≤ 2 stops. F3 must start after
PerfExec3 lands (same functions: record cache, publication, resolve). Pulls
PLAN P5.X forward and replaces P2.X's "install every cached record eagerly"
with the per-page exec-map entry (resolving the conflict with the rejected
eager experiments, PR:529-538).

### F4 — Exec in place and seeded projection

Elements E and F: `RUNNER_REQUEST_REIMAGE` for same-credential, unshared
execs; pool worker for vfork-exec and credential changes; initial MAP batches
for exec and fork; PROTECT-on-resume for single-threaded fork parents;
post-fork fault-around over present PTEs.

- Dynamic [estimate]: E2 3,058 → ~50 µs; bootstrap faults gone; most of the
  56 read faults (2.1 ms) and 49 native first touches (3.5 ms) gone →
  **≤ 10 ms**.
- Static → **≤ 1.8 ms**; fork (child stack seeded, no 382 µs COW fault on the
  first push) → **≤ 800 µs**.

**Subsumes / conflicts.** PLAN P3.L re-image and P2.M install capture /
faults-carry-MAPs. **PerfMemory2** owns `0120` fault-around and
`ext_user/mm.c`; seeding hooks must go through its MAP capture, not a second
path.

### F5 — Transport floors (owned by other lanes; listed because the targets depend on them)

Per-syscall ≤ 10 µs, fault ≤ 10 µs, futex handoff ≤ 30 µs:
**PerfSyscallExit** (running; the ~113 µs post-syscall bookkeeping inside
`ext_run_job`), **PerfDispatch** (event detection and wake topology),
**LklSchedDesign** (running; the ~30 semaphore handoffs per blocking round
trip → PLAN D1/P4 fibers), PLAN P2.T and P3.F. With F1–F4 landed, the counts
on the fork/exec path are small and fixed (§2.9: ~4 lifecycle syscalls,
~28 loader syscalls, ~25 faults, 1 futex), so these floors translate directly
into the F5 row: **thread ≤ 100 µs, fork+exit+wait ≤ 250 µs, static
≤ 500 µs, dynamic ≤ 1.2 ms, PID1 ≤ 1.2 × direct.**

**WorkloadBench2** (running) supplies the workload harness that confirms the
login/boot effect (LoginProfile modelled update-motd at 49 execs × 47–110 ms;
at ≤ 1.2 ms per exec that term falls below 60 ms).

---

## 4. Invariants checklist (all phases)

| Invariant | How the design keeps it |
|---|---|
| One authoritative LKL (AGENTS.md:13) | Workers only execute; pools hold no Linux state until bound |
| I1 Linux semantics | Fork/exec/exit/wait remain LKL syscalls; native work happens only at points Linux allows (after `clone` returns, after exec commit, after exit) |
| I2 mm authority, COW | PROTECT before parent resume (or synchronous scoped stop for multi-threaded parents); seeding only from present PTEs; `mmget` pin until revocation is acknowledged |
| Exec atomicity | Fallible work before `begin_new_exec`; native post-commit failure → fatal signal; pool worker reserved at `execve` entry |
| Credentials | In-place exec only without a credential change; otherwise a never-used pool worker |
| close-on-exec | LKL's `do_close_on_exec`; native bridge fds reconciled at re-image |
| Signals | LKL state; recycled LWPs drain pending pause signals; per-slot incarnation word |
| ptrace absence | No native ptrace; guest ptrace stays in LKL |
| I6 code integrity, W^X | Arena RW only in the supervisor; workers inherit RX (`PROT_MAX` / read-only descriptor); images immutable once reachable; no guest-writable translated code |
| I4 trust | Exec maps and entry tables are written by the supervisor only and never read back as trusted |
| Taint rule | A native process that ran guest code serves only that Linux process |
| I9/I10 PS5 | Only the zygote forks; 16 KiB alignment; spares within 510; Kmax 2 |
| I11 | Exit status independent of native death; page reuse waits on the pin |

## 5. Risks and open questions

| Risk | Phase | Mitigation |
|---|---|---|
| Pool workers break shutdown accounting (`release_mm` `-EBUSY`) | F1 | Pool workers have no LKL handle; drain before PID1 mm release; `process-poweroff` in the F1 gate |
| Reordering parent/child resume exposes races the direct-owner experiment hit (PR:131-138) | F1 | Keep lifecycle completion on the owner; only the child's native bind moves; vfork x50 and SIGCHLD-suspend gates |
| `%gs` context and guest GS use | F2 | PLAN P3.X census; slow-path rewrite of GS-prefixed operands |
| Shadow `[lkl-native]` VMAs are guest-visible and consume VA | F3 | Precedent of island reservations; demote a module to islands on collision; 16 KiB variants on PS5 |
| Cross-process code disclosure via the shared arena | F3 | World-readable content only; per-uid arenas otherwise |
| `PROT_MAX` unavailable on PS5 | F3 | Read-only `shm_open` descriptor (probe); never weaker than today's RW fd |
| RX sharing into fork children unprobed on PS5 | F3 | Probe with user permission (R10); fallback per-worker image copies (no stops, no sharing) |
| Leftover native state after re-image | F4 | `kinfo_vmentry` and fd census in debug builds |
| Seeding overshoots like the eager experiments | F4 | Capped seed sets; seeded-but-untouched ratio metric |
| Transport floors not reached | F5 | F1–F4 still deliver ~4× (dynamic ~39 → ≤ 10 ms) on today's transport |
