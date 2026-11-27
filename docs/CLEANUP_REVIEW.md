# CLEANUP_REVIEW (Phase 1: review only, nothing changed)

> Priority (Main, 2026-11-05): speed. §1 (hot-path output) comes first and its toggles land before dead-code removal and file splits.

Branch `cleanup` (worktree `~/lkl-cleanup`), created from `mn-runtime` @ `9204552c` ("zygote returns at once on supervisor EOF").
Author: agent `Cleanup`. Date: 2026-11-05. No PS5 launches were made; everything below was measured offline
(build, link, preprocessor, tests, grep, PS5 logs already on disk).

## 0. Baseline and method

| item | value |
|---|---|
| tracked files | 1336 (`git ls-files`); active source (host/ src/ include/ ps5/stages ps5/probes… ) ≈ 250k lines; kernel overlay 157 files / 159k lines |
| production build | `ps5/build-mn.sh` (podman `lklfb-ps5-build`), ELF `build/ps5/console-stages-perf/lklfb-ubuntu-init.elf`, built here OK |
| production -D set (from `objects/.runtime-flags`) | `-DZYDIS_STATIC_BUILD -DPLATFORM_PS5 -DRUNNER_LOCAL_TRANSLATION=1 -DPS5_UBUNTU_LIVE=1 -DPS5_PERF_LEAN=1` (+ per-TU: `PS5_STAGE_KIND=7`, `RUNNER_ZYGOTE_EMBEDDED`); kernel `-DLKL_PERF_LEAN=1` + `config/mn-kernel.config` |
| **ELF reproducibility** | Three builds of the same tree (two full `build-mn.sh`, one stage-only) give three different sha256 (`eedba4fd…`, `b33c4fdf…`, `3c5b91c5…`). The only difference is the 16-byte `.note.gnu.build-id`. `llvm-objcopy --remove-section .note.gnu.build-id` makes all three **byte-identical** (`069205e5978a2f0e…`). So an ELF-equality gate is available for commits that change no code: compare after stripping the build-id note. `objdump -d` text of the three is identical (2 differing header lines). |
| python test baseline | `tests/*.py` + `ps5/test_*.py` = 91 scripts; **45 pass, 46 fail at mn-runtime HEAD** (see §3.6). Phase 2 gate = "the 45 stay green, no new failures", not "all pass". |
| dead-code method | relink the production objects with `-Wl,--gc-sections,--print-gc-sections` plus `-Wl,-u,<root>` for every runner/zygote root named in `scripts/check-runner-image-closure.py` (the runner image is copied at run time, so its roots are not reachable from `_start`); then reference-classify each dropped function over the whole tree |
| flag method | `clang -dM -E` of every production TU with the exact production flags → macro table; a small `#if/#elif/#else` evaluator over the sources with that table marks which source lines are compiled into the PS5 ELF. Same exercise with `PS5_PERF_LEAN` unset and `__PROSPERO__` undefined ("native non-lean"). |
| hot-path method | 75 PS5 console logs (`artifacts/ps5/2026110[45]*/live-console.log`, 155 MB, 37.6 ks of runtime) histogrammed by `RUNTIME {"event":…}` + code scan of every output call active in the PS5 ELF |

Constraints discovered that shape Phase 2 (details in §5):

* `ps5/live/facts_check.py` counts K1/K2/K3 pattern hits per source file against `ps5/console-safe.json` allowances (ceilings, so deleting hits is fine) and also greps the ELF's strings. *(Retired 2026-11-19: `ps5/live/facts_check.py` and its gate were removed with the legacy supervisor runtime; this item is historical.)*
* `ps5/console_gate.py` requires `-DRUNNER_LOCAL_TRANSLATION=1`.
* `scripts/check-runner-image-closure.py` hard-codes the runner object names and `RUNNER_LIMIT=491520`; `ps5/payload.ld` and `scripts/check-elf-load-margins.py` encode image layout. Any split of a runner-image file touches all of them.
* 35 of the 91 python tests read `host/freebsd/worker.c` by path (16 read `worker_process.c`, 20 `runner_trampoline.c`, 13 `translation_worker.c`, 11 `runner_translator.c`, 9 `control_page.c`) and assert on source text. A split needs a shared test helper (§4.1).


## 1. Hot-path debug / trace / census output (priority 1: speed)

Scope: everything executed per syscall, per fault, per projection operation, per owner-loop iteration, per runner dispatch or per translated block. Two builds matter: the **lean PS5 ELF** (`PS5_PERF_LEAN=1`, what host1 runs) and the **native non-lean FreeBSD build** (what MNRuntime-2/Consolidate-2 use for A/B; KNOWN_FACTS #21: native non-lean profiles are contaminated by diagnostics, e.g. `trace_island_native_occupants` was 22 % of owner samples).

### 1.1 What a log line costs on the console

`fprintf(trace, …)`/`ps5log()` format (`vsnprintf` into a 4 KB buffer), take one global mutex, and copy into a 256-line ring served by one thread (`ps5/probes/ps5log.c`); every ring line also pays `snprintf` of the `[ms] name:` prefix with a `clock_gettime`. Estimated 3–6 µs per 0.2–0.7 KB JSON record [INFERENCE], serialised across all producer threads by that mutex. **Correction (Phase 2):** `ps5log_enable_backpressure()` is called only under `PS5_PROFILE_CAMPAIGN`/`PS5_UBUNTU_DIAGNOSTIC` (`runtime_stage.c`, now deleted), so in the lean console ELF producers never sleep: when the collector is slower than the producers the ring is **overwritten** and the oldest lines are dropped (counted per client as `dropped`). So bursts cost mutex time and, more importantly, evict the first failure lines before the collector reads them; the "owner sleeps on a full ring" scenario applies only to the diagnostic builds. Observed bursts: **1192 `native_exit_abort_origin` lines/s** and **2244 `linux_process_contained_error` lines/s** (M64: 13 938 lines = 4.8 MB in 9 s).

### 1.2 What the lean PS5 ELF actually emits (75 console logs, 37.6 ks, 360 549 RUNTIME lines, 143 MB)

| event | lines (75 PS5 logs) | mean /s | peak /s (1 s window) | MB | emit site |
|---|---|---|---|---|---|
| `ext_other_site` | 86237 | 2.29 | 101 | 15.98 | worker_process.c:1690 (periodic acct dump) |
| `native_exit_abort_origin` | 45867 | 1.22 | 1192 | 29.09 | worker.c:10681 `guest_worker_trace_native_abort` (one line per thread-slot × per member: O(n²) on a death burst) |
| `linux_process_contained_error` | 44308 | 1.18 | 2244 | 15.26 | worker_process.c:15446 (owner loop; unthrottled: 2244 lines/s peak, M64 hot loop) |
| `guest_task_census` | 42986 | 1.14 | 64 | 28.13 | worker_process.c:4478 `trace_guest_task_census` (periodic, 0.6 KB/line) |
| `lkl_acct_longhold` | 38336 | 1.02 | 32 | 12.48 | acct.c:763 (periodic dump) |
| `fiber_stuck_census` | 19459 | 0.52 | 20 | 11.68 | worker_process.c:4608 (periodic) |
| `linux_process_ext_user_bootstrap_step` | 15212 | 0.40 | 119 | 2.02 | worker_process.c:3386 `ext_trace_bootstrap_step` (per exec bootstrap step: 0.4/s avg, 119/s peak) |
| `worker_resume_failed` | 5583 | 0.15 | 28 | 2.56 | worker.c:13707 |
| `linux_process_ext_user_resume_failed` | 4993 | 0.13 | 25 | 0.78 | worker_process.c (failure) |
| `lkl_acct_longagg` | 4790 | 0.13 | 5 | 4.61 | acct.c (periodic) |
| `lease_blocked_site` | 4788 | 0.13 | 4 | 0.82 | worker_process.c:1721 (periodic) |
| `lkl_acct_ph` | 3929 | 0.10 | 4 | 3.54 |  |
| `native_project_profile` | 3591 | 0.10 | 3 | 2.59 | worker_process.c:1654 (periodic) |
| `lkl_acct` | 2720 | 0.07 | 3 | 2.14 |  |

Reading: in the lean ELF the *steady-state* per-event code is already silent; what is left is (i) ~8 periodic dump families (≈ 1 line/s each: `ext_other_site`, `guest_task_census`, `lkl_acct_longhold`, `fiber_stuck_census`, `lease_blocked_site`, `lkl_acct_*`, `native_project_profile`…) which are the AGENTS-sanctioned "periodic acct dump" and cost ≈ 8 lines/s ≈ 3.8 KB/s on average, (ii) one per-exec line family (`linux_process_ext_user_bootstrap_step`, 0.4/s avg, 119/s peak), (iii) failure/exit **bursts** that are unthrottled, (iv) the kernel `ext_user_fork_diff` printk family (§1.3 #3).

Rates of the real work for scale (PS5 M61, 424 s, `kernel_fault_profile`/`native_project_profile`/`lkl_acct_sys`): 370 453 projected faults (≈ 870/s average), 34 731 native projection calls (88 284 native ops), ≥ 478 k Linux syscalls in the top-12 table alone, owner loop 6.1 M iterations (14.4 k/s, the spin fixed later by `owner_event_ready_for_dispatch`). Per fault the kernel measured **project_cycles ≈ 183 k cycles ≈ 115 µs** and lease cycles ≈ 235 k ≈ 147 µs (87.2 G lease cycles / 370 k at 1.596 GHz). Against that, a 0.2 µs getenv or a 2–5 µs line is 0.2–4 % of one fault: the *lean* per-event debris is a small tax, but it sits on the serial owner thread, and the bursts and the fork diagnostic are not small.

### 1.3 Per-event costs still present in the lean PS5 ELF (fix first; all behaviour-neutral)

Cost basis (no PS5 measurements were taken; estimates are **[INFERENCE]**): `getenv` on PS5 is `lkl_config_get` = two `pthread_mutex` lock/unlock pairs + `valid_key` + a linear `strcmp` scan of the config entries ≈ 0.15–0.3 µs; a precise `clock_gettime(CLOCK_MONOTONIC)` ≈ 0.05–0.5 µs (the code itself notes FreeBSD's cached clock "avoids a timecounter read on every stop-free page projection", `worker.c` ~2562); `fprintf` as above.

| # | site | per | what runs in the lean ELF | est. cost | fix |
|---|---|---|---|---|---|
| 1 | `worker.c:11419-11422` `control_wait_event` | **every control event that reaches the tail of the function (syscall, fault, island…)** while `!control_dumped && trace != NULL` | `getenv("LKL_TRANSLATION_TRACE_BLOCKS")` (never set on PS5, so `control_dumped` never becomes true and the lookup repeats every event) | ≈ 0.2 µs × events (≈ 1–10 k/s) on the serial owner path | read once into a global (or per-worker bool at spawn like `trace_control_events`) |
| 2 | `worker.c:22570` `projection_failure_injected` (callers 23674 per operation index, 23866 per call) | every projection call and, at 23674, every operation stage | `getenv("LKL_PROJECTION_FAIL")` (+ `snprintf` only when set) | ≈ 0.2 µs × (1 + ops) per projection; 34.7 k calls / 88 k ops per 424 s in M61 | cache once; delete: fault injection has no setter except one script |
| 3 | kernel `ext_user/mm.c:4082 lkl_ext_user_fork_diff_report` via prod config `LKL_FORK_DIFF_EVERY=8` | every 8th forked child mm release | two `mmap_read_trylock`s, up to 8192 page probes (128 quartets per writable VMA), `printk` | ≈ 1–2.5 ms per report [INFERENCE: 8192 × 0.1–0.3 µs] ≈ 0.1–0.2 % CPU on average but ms-scale holds of the parent's mmap lock and one printk (console line) in a mm path; AGENTS says no kernel printing from mm/fork paths | default `LKL_FORK_DIFF_EVERY` to 0 in the baked config (**Main decision**, behaviour change) |
| 4 | `worker.c:10681 guest_worker_trace_native_abort`, called per thread slot per member | per native death | one 0.7 KB line for each (slot × member): O(n²) burst, up to 1192/s | each line 3–6 µs + the global ps5log mutex; for a 6-slot × 54-task mm ≈ 300 lines ≈ 1–2 ms, and the burst overwrites the 256-line ring | rate-limit failure lines per site (token bucket, suppressed count) |
| 5 | `worker_process.c:15446` `linux_process_contained_error` | per owner iteration while a containment error persists | 1 line/iteration, up to 2244/s (M64 hot loop, fixed by M65 but unthrottled) | owner pays the formatting and mutex per line; ring overwritten | same rate limit |
| 6 | `worker_process.c:3386 ext_trace_bootstrap_step` | per failed bootstrap step | in the lean ELF only `result < 0` lines print (`verbose` is the constant false) | rare | **correction (Phase 2): failure line, keep** |
| 7 | periodic dumps (`trace_guest_task_census`, `trace_fiber_stuck_census`, acct dump) | ≈ every 30 s, up to 64 rows/s | walks all tasks (`lkl_external_guest_census_snapshot`) | tens of µs–ms per walk, once per period | keep (sanctioned); count and cap rows |
| 8 | always-on kernel accounting (`cpu_acct_*`, `native_project_profile` stage TSCs) | per lease hold / per projection stage | ≈ 33 cycles per rdtsc, ≈ 10 per projection ≈ 330 cycles | ≈ 0.2 % of the 183 k-cycle projection | keep |

None of rows 1–2 changes behaviour when removed; row 3 changes cost and diagnostics only; rows 4–5 change failure output only under bursts.

### 1.4 Per-event diagnostics that exist only in the native non-lean build (the contaminators)

These are compiled out of the PS5 ELF by `PS5_PERF_LEAN` but run per event in every native A/B measurement. They are the reason native numbers cannot be compared with PS5 and are the main target of the toggle:

| function (native non-lean only) | lines compiled only in non-lean | per-call cost items inside |
|---|---|---|
| `worker.c` `record_control_latency` | 208 | fprintf×1, mutex×1 |
| `worker.c` `guest_worker_transport_latency_report` | 171 | clock×4, fprintf×13, mutex×1 |
| `worker_process.c` `trace_stall_snapshot` | 158 | clock×1, snprintf×3 |
| `worker.c` `trace_island_native_occupants` | 142 | sysctl×2, fprintf×6 |
| `socket_passthrough.c` `trace_socket_call` | 100 | fprintf×1 |
| `worker.c` `guest_worker_transport_mark` | 96 | clock×1 |
| `worker_process.c` `lkl_worker_process_run` | 91 | clock×6, getenv×7 |
| `worker_process.c` `audit_projection_page` | 86 | fprintf×2 |
| `worker_process.c` `ext_run_job_body` | 81 | clock×3, fprintf×4 |
| `worker.c` `guest_worker_projection_state` | 72 | mutex×1 |
| `worker_process.c` `transport_phase_add` | 62 | mutex×1 |
| `worker.c` `guest_worker_transport_dispatch_end` | 48 | clock×1 |
| `worker.c` `trace_island_request_capacity` | 44 | fprintf×1, mutex×1 |
| `worker.c` `guest_worker_transport_latency_begin` | 42 | clock×1, getenv×2, mutex×1 |
| `worker_process.c` `acct_event_finished` | 42 |  |
| `worker_process.c` `finish_job` | 39 | clock×3, mutex×2 |
| `worker_process.c` `bind_process` | 38 | clock×2 |
| `worker_process.c` `fault_cost_record` | 37 | clock×1 |
| `worker_process.c` `timeline_syscall_enter` | 37 | clock×1, getenv×1, fprintf×1, mutex×1 |
| `worker_process.c` `transport_phase_observe` | 35 | mutex×1 |
| `worker_process.c` `timeline_syscall_complete` | 33 | clock×1, fprintf×1, mutex×1 |
| `worker.c` `guest_worker_transport_dispatch_start` | 32 | clock×1 |

Additional per-iteration items in the non-lean owner loop (`worker_process.c`): `monotonic_seconds()` **every iteration** (lean samples it every 64th iteration, `worker_process.c:14812`), `monotonic_nanoseconds()` every iteration (14904) and again around each idle wait when `cost_enabled`, `OWNER_STALL_HEARTBEAT`/`OWNER_STALL_SITE` stores, `ext_run_job_body` 3 clock reads + 4 `fprintf`s per job, `finish_job` 3 clock reads + 2 mutexes per job, `bind_process` 2 clock reads, `fault_cost_record` clock read per fault, `timeline_syscall_enter/complete` (clock + mutex + `getenv`) **per syscall**, `transport_phase_observe/add` (mutex per event), `guest_worker_transport_mark/dispatch_start/end` (clock per sampled event), `record_control_latency` (208 lines, per event), `trace_island_native_occupants` (`sysctl` vmmap + 6 `fprintf` per island request), `audit_projection_page` per projection page. At the 14 k–130 k owner iterations/s measured natively (KNOWN_FACTS #4, #10) the iteration clocks alone are 28–260 k `clock_gettime`/s.

### 1.5 Inventory of routine (non-failure) output sites active in the lean ELF

Classification rule: a site is *failure-first* (keep unconditional) when its event name contains `fail|error|abort|stuck|invariant|poison|eio|timeout|reject|bad|leak|unmatched|illegal|sigkill|death|exit_|terminal|contain…`. Of 441 output calls active in the lean ELF, 311 carry a parsable event name; **152 are routine** (candidates to gate), 130 have no event name in the first lines (hex-dump continuations and multi-line records; most belong to `decode_and_instrument` 15, `control_wait_event` 12, `lkl_worker_process_run` 9, `lkl_acct_dump` 8, `load_and_report` 6, `print_json_string` 6, `trace_reclaim_gates` 6, `worker_diagnostic_trace` 5, `runner_zygote_preinit` 5, `guest_worker_trace_state` 4, `translation_transfer` 4: top 11 of the unnamed set). The full list per function is Appendix B. Most routine sites are guarded today by a per-worker/per-runtime boolean (`worker->trace_control_events`, `exec_attribution_enabled`, `runtime.timeline_enabled`, `lifetime_trace_enabled()` …) that is false on the PS5: the cost in the lean ELF is a load+branch, not a format. The sites that *do* format in the lean ELF are the periodic ones and #4–#6 above.

By file (output calls active in lean / native-only): `worker.c` 219 / 34, `worker_process.c` 123 / 58, `elf_loader.c` 27 / 0 (dead in prod), `zygote_client.c` 17 / 2, `acct.c` 18 / 0, `supervisor_profile.c` 13 / 0 (dead), `control_page.c` 11 / 1, `service.c` 6 / 6, `socket_passthrough.c` 3 / 3.

Kernel (`kernel/arch/lkl`): 54 `pr_*`/`printk` in `ext_user/mm.c`, 6 in `signal.c`, 5 each in `time.c`, `external_tasks.c`, `entry.c`. `LKL_EXT_USER_DIAG_PRINTK` (success-path phase timing, ghost census, copy_moves) and `LKL_CPU_OWNER_TRACE` are 0 under `LKL_PERF_LEAN=1`; error paths and the first-OOM census are always on. The only success-path kernel print left in the lean kernel is the fork-diff report (#3).

### 1.6 Proposed single toggle (default off in every build)

One header `include/lkl_hot_trace.h`:

```c
#if PS5_PERF_LEAN                       /* PS5 ELF: compiled out, zero code */
#define LKL_HOT_ON()          0
#else                                   /* native: one relaxed load, default false */
extern _Atomic int lkl_hot_trace;       /* set once at startup from LKL_TRACE_HOT */
#define LKL_HOT_ON()          (__builtin_expect(atomic_load_explicit(&lkl_hot_trace, memory_order_relaxed), 0))
#endif
#define LKL_HOT(stmt)         do { if (LKL_HOT_ON()) { stmt; } } while (0)
```

* Per-event routine output, clock stamps for tracing, census walks and latency/timeline/phase bookkeeping move under `LKL_HOT(...)` / `if (LKL_HOT_ON())`; arguments are not evaluated when off. Values: `LKL_TRACE_HOT=1` (everything) or a category list (`latency,timeline,phases,island,census,attribution`) replacing today's ~25 separate keys (`LKL_EVENT_LATENCY`, `LKL_PROCESS_TIMELINE`, `LKL_TRANSPORT_PHASES`, `LKL_CALL_ATTRIBUTION`, …); the old keys are deleted (§2.2).
* **Why compile-out on PS5**: AGENTS requires new diagnostics compiled out by default; `PS5_PERF_LEAN` already is that knob (`mn.mk`). So the *PS5 ELF is unchanged bit-for-bit* by the toggle commits (gate: ELF equality after stripping the build-id note, §0), while native builds become quiet by default and `LKL_TRACE_HOT=1` restores today's non-lean output.
* **Failure-first lines stay unconditional** but go through a small limiter `LKL_FAIL_LINE(site_id, fmt, …)` (per-site token bucket, e.g. 8 lines burst then ≤ 20/s, with a suppressed-count appended to the next line). This is the only place output changes on the PS5 and only under bursts (#4, #5); it removes the ring-full stall risk. Needs Main's OK because it changes failure output volume.
* Per-event `getenv`s (#1, #2) become load-once globals initialised in `guest_worker_*_init`.

Phase 2 order for this section (before dead code and splits): **C1** cache #1/#2 (and delete `projection_failure_injected`); **C2** add `lkl_hot_trace.h`, native-only items of §1.4 behind it (lean ELF bit-identical); **C3** routine sites of §1.5 (lean ELF bit-identical when they were already boolean-guarded; otherwise listed as changed); **C4** failure limiter (#4, #5, optional); **C5** fork-diff default (Main decision).


## 2. Env flags and compile knobs

Policy baseline (AGENTS.md): "the M:N console ELF's only compile-time knobs are the `NAME=value` lines of `build/mn.mk` (at most four `-DPS5_*`); fixes are unconditional code". Reality: `ps5/build-console-stages.sh` still accepts ~25 options and the sources carry ~290 distinct macro tests. How the run-time keys reach the PS5: the payload has no environment; `getenv` is `#define`d to `lkl_config_get` on `__PROSPERO__` (`include/lkl_config.h`), which reads `/data/lkl-supervisor.conf`, and the M:N stage bakes its own config into the ELF (`ps5/stages/runtime_stage.c` `load_stage_config`). **In the lean production ELF the config is exactly**:

```
LKL_TRANSLATE_AHEAD=2  LKL_SPIN_RUNNER_US=20  LKL_FORK_DIFF_EVERY=8  LKL_AFFINITY_WIDEN=0
PS5_DEFER_EXIT_MM_RELEASE=1  LKL_MN_INLINE=1  LKL_RUNNER_NOTIFY=1
```

so every other `getenv`/`lkl_config_get` key reads NULL on the console and its default branch is the production behaviour. (`ps5/launcher/launcher.c` additionally writes the `LKL_CONSOLE_*`/`LKL_ROOT_IMAGE`/`LKL_LAUNCHER_*` keys for the launcher process.) On native FreeBSD the keys come from the real environment (`LKL_CONFIG_FILE` or env), so a key can be live natively while dead on PS5.

### 2.1 Compile-time knobs (`-D`, `#if`)

Legend: *dead lines* = non-blank, non-comment source lines that the preprocessor removes from the PS5 ELF's translation units because of that flag (union over all TUs that include the file).

| flag | kind | set by | prod value | status (live / dead / experimental) | proposal |
|---|---|---|---|---|---|
| `PS5_PERF_LEAN` | compile | build/mn.mk=1 (via PS5_UBUNTU_PERF); Makefile native default unset=0 | 1 | live as a 2-way switch: lean = PS5 ELF, non-lean = native FreeBSD VM diagnostics build | KEEP as the one compile knob (rename not required); non-lean branches stay only as long as native builds use them. Folds into §1 toggle. |
| `PS5_UBUNTU_LIVE` | compile | build/mn.mk=1 | 1 | single-mode (unbounded PID1 session); `!PS5_UBUNTU_LIVE` branches are dead | REMOVE knob; make `=1` unconditional, delete `!PS5_UBUNTU_LIVE` code in runtime_stage.c (10 lines). |
| `RUNNER_LOCAL_TRANSLATION` | compile | build/mn.mk=1; ps5/console_gate.py REFUSES any ELF without =1; Makefile default `?= 0`; tests compile with =1 | 1 | `!RUNNER_LOCAL_TRANSLATION` = supervisor-side translation path ("removed in step 4" per Makefile comment): dead | REMOVE knob and the `#if !RUNNER_LOCAL_TRANSLATION` branches (worker.c, runner_trampoline.c, control_page.c/h, translation_*), then translation_libc.c. |
| `PS5_R57N_FATAL_CONTEXT_CAPTURE` | compile | build/mn.mk=0 | 0 | default-off capture, never enabled in a recorded run | REMOVE (or fold under the §1 trace toggle if MNRuntime-2 still wants it). |
| `PS5_R57Q_FIBER_FIRST_ERROR_CAPTURE` | compile | build/mn.mk=0 | 0 | default-off capture, never enabled | REMOVE (same). |
| `LKL_PERF_LEAN` | kernel compile | build/mn.mk=1 -> KCFLAGS | 1 | effects: LKL_EXT_USER_DIAG_PRINTK=0 and LKL_CPU_OWNER_TRACE=0 only (4 uses/2 files) | KEEP until §1 toggle replaces it; then fold both macros into the same toggle. |
| `PS5_UBUNTU_DIAGNOSTIC` | compile | ps5/build-console-stages.sh env only; not in mn.mk; Makefile never | 0 | non-lean diagnostic Ubuntu stage; dead in every M:N build | REMOVE with its branches (worker.c, translation_worker.c, service.c, worker_process.c…). |
| `PS5_HOTPATH (+_SUPPRESS_FETCH_TRACE)` | compile | build-console-stages.sh, prepare-census.sh; scripts/translation-local-harness/run.sh | 0 | hotpath census stage (stage kinds 5/7/10 under hotpath); dead in M:N | REMOVE (ps5_hotpath.h, hotpath_env.h, tests/hotpath_ledger.c go with it). |
| `PS5_DIAG_LIBC_OPERANDS` | compile | build-console-stages.sh env only | 0 | diagnostic emitter operand path; 620 lines in 6 files | REMOVE. |
| `PS5_DIAG_LOCK_TRACE` | compile | build-console-stages.sh env only | 0 | lock-order trace; 409 lines (376 in service.c) | REMOVE. |
| `PS5_DIAG_NO_WORLD_SOURCE` | compile | build-console-stages.sh; ps5/env/run passthrough | 0 | 1 use | REMOVE. |
| `LKL_PROFILE_LEDGER (+PS5_PROFILE_CAMPAIGN, PS5_UBUNTU_PROFILE)` | compile | Makefile `profile-build`, build-console-stages.sh `--profile` | 0 | profile-ledger build (src/lkl/profile_ledger.c, profile_stdio.c, probes/profile_units_host.c); 106 uses/17 files | REMOVE the whole profile-ledger build family or keep as a separate non-M:N product; decision for Main. |
| `PS5_LKL_OBSERVABILITY (+_TRACEFS)` | compile | build-console-stages.sh; kernel CONFIG_LKL_OBSERVABILITY not set in mn-kernel.config | 0 | kobs_drain.c (647 lines) + stage/kernel hooks | REMOVE; kernel `CONFIG_LKL_OBSERVABILITY` option and config/lkl-observability.config go too. |
| `PS5_ACCT_DETAIL` | derived | `(!PS5_PERF_LEAN)` in include/lkl_acct.h | 0 | follows PERF_LEAN; 25 uses | fold into §1 toggle. |
| `PS5_COLD_PROFILE / PS5_XLATE_PROFILE / PS5_JIT_PROFILE (LKL_ACCT_JIT_ACTIVE, FREEBSD_TRANSLATION_XP)` | compile | build-console-stages.sh only; defaults derive from PERF_LEAN/UBUNTU_DIAGNOSTIC in lkl_acct.h, translation_worker.h | COLD=0, XLATE/JIT=1 (`&& !DIAGNOSTIC`) | `PS5_XLATE_PROFILE`/`PS5_JIT_PROFILE` default **1**: live in production (FREEBSD_TRANSLATION_XP, LKL_ACCT_JIT_ACTIVE evaluate 1 in the lean TU dump) | REVIEW: these are on by default in the PS5 ELF (xp counters + JIT acct); keep as unconditional code, delete the knobs; COLD_PROFILE removable. |
| `PS5_FD_CENSUS / PS5_LIFETIME_TRACE / PS5_RETIRE_TIMEOUT_DIAG` | compile | defaults only (`#define X 0`); -D only in build-console-stages.sh (LIFETIME) | 0 | 113 + ~54 compiled-out lines | REMOVE. |
| `PS5_NATIVE_MAP_INVARIANT` | compile | build-console-stages.sh env `PS5_NATIVE_MAP_INVARIANT=N` | unset | turns on runtime key LKL_NATIVE_MAP_INVARIANT | REMOVE with the key. |
| `PS5_PAGE_POISON / PS5_SYSCALL_XSTATE_ZERO_USED / PS5_INLINE_BORROW_XSTATE / LKL_FORK_FIRST_PROFILE` | compile | validated in build-console-stages.sh, never set by mn.mk | unset | page_poison appends `page_poison=1` to the kernel cmdline; the others: grep finds no `#if` use in tracked sources | REMOVE the build-script plumbing (dead options). |
| `PS5_SUPERVISOR_PRIO` | compile | build-console-stages.sh validated range 600..767; default 672 in host/freebsd/supervisor_spin.h | 672 (default) | tuning value, not a feature flag: the supervisor RT priority (K3 fact class!) | KEEP value as a constant, drop the -D plumbing. Any change is a reviewed PS5 change. |
| `PS5_STAGE_KIND (STAGE_*: 12 stage kinds)` | compile | build-console-stages.sh `build_stage`; mn builds only kind 7 (ubuntu-init) | 7 | 163 uses in runtime_stage.c; kinds 1-6, 8-12 (static/dynamic/fork-threads/projection-16k/busybox/file-refault/profile/python/mapping-16k) are not built by the M:N flow | REMOVE all but STAGE_UBUNTU: ~600 lines of runtime_stage.c, fixtures/ext_user_*.S used only by those stages, probes/profile_units_host.c. |
| `PS5_STAGE_DIAGNOSTIC` | compile | build-console-stages.sh | 0 | 8 lines | REMOVE. |
| `TRANSLATE_AHEAD_BLOCKS` | compile | default `2U` in translation_worker.c (only -D in README); runtime key LKL_TRANSLATE_AHEAD=2 in prod config | 2 | runtime key overrides | KEEP value as constant; drop one of the two mechanisms. |
| `PS5_REGISTRY_GAP_FASTPATH, PS5_STRICT16K_BACKEND, PS5_ACCT_CPUTIME, LKL_FORK_HOT_PREFETCH (+_CONFIGURE_DECLARED_BY_KERNEL), TRANSLATION_WORKER_HOST_TEST_SLOTS, RUNNER_NOTIFY_HOST_TEST` | compile | never defined anywhere (grep over tracked tree, Makefile, scripts) | undefined | dead: guarded code can never compile | REMOVE (zero-risk). |
| `PS5_M18_NATIVE_PROOF, LKL_TEST_REAP_BEFORE_EXIT` | compile | Makefile `ifeq` / one rule | 0 | native-only teardown proof | KEEP-NATIVE or remove with the VM suite (Main). |
| `LKL_EXT_DIAGNOSTIC (kernel)` | kernel compile | ps5/prepare-census.sh only | undef | 18 uses in cpu.c/external_tasks.c/ptrace.c | REMOVE. |
| `PS5_MN_FORK_BATCH_OVERFLOW_DIAG (kernel)` | kernel compile | default 0 in ext_user/mm.c | 0 | 3 uses | REMOVE. |
| `LKL_EXT_USER_DIAG_PRINTK / LKL_CPU_OWNER_TRACE (kernel)` | derived from LKL_PERF_LEAN | ext_user_mm.h, cpu.c | 0 in PS5 kernel | non-lean kernel prints success-path phase timing printk; native only | fold into §1 toggle. |
| `RUNNER_JIT_VALIDATE_BATCH` | derived | control_page.h `#define ... 1` / `0` selected by RLT+PERF | 1 | one of the two definitions is dead | REMOVE the dead arm. |
| `FREEBSD_TRANSLATION_DIRECT_LINK` | compile | default 1 in translation.h; Makefile test rules use =0/=1 | 1 | `=0` arm only exercised by native test build rules (Makefile 798-817) | REMOVE with the `=0` tests (dead in every runtime). |

Lines compiled out of the PS5 ELF by controlling condition (top 14 of 10521 total; the ELF's source files hold 84 310 code lines):

| condition | lines | where |
|---|---|---|
| `!PS5_PERF_LEAN` | 3000 | worker_process.c 1474, worker.c 942, socket_passthrough.c 219 |
| `PS5_HOTPATH && RUNNER_LOCAL_TRANSLATION` | 905 | translation_worker.c 359, worker.c 343, translation_dispatch.S 55 |
| `defined(PS5_DIAG_LIBC_OPERANDS) && PS5_DIAG_LIBC_OPERANDS` | 620 | worker.c 354, translation_emit.c 185, runner_trampoline.c 48 |
| `PS5_HOTPATH` | 615 | hotpath_env.h 206, worker_process.c 170, ps5_hotpath.h 163 |
| `else:PS5_PERF_LEAN` | 589 | worker_process.c 489, worker.c 70, control_page.c 13 |
| `PS5_UBUNTU_DIAGNOSTIC` | 509 | worker.c 281, translation_worker.c 89, service.c 46 |
| `LKL_PROFILE_LEDGER` | 468 | service.c 218, runner_trampoline.c 94, worker.c 41 |
| `defined(PS5_DIAG_LOCK_TRACE) && PS5_DIAG_LOCK_TRACE` | 409 | service.c 376, worker.c 25, lkl_lock_trace.h 8 |
| `else:__PROSPERO__` | 406 | runner_trampoline.c 222, runner.c 76, elf_loader.c 42 |
| `PS5_UBUNTU_DIAGNOSTIC && PS5_HOTPATH && RUNNER_LOCAL_TRANSLATION` | 354 | translation_worker.c 198, x86_decoder.c 104, translation_dispatch.S 20 |
| `LKL_SERVICE_CPU_HOLD_DIAGNOSTIC` | 262 | service.c 229, worker_process.c 29, lkl_service.h 4 |
| `else:RUNNER_LOCAL_TRANSLATION` | 256 | worker.c 199, runner_trampoline.c 57 |
| `PS5_ACCT_DETAIL` | 199 | worker_process.c 171, acct.c 26, lkl_acct.h 2 |
| `!__PROSPERO__` | 187 | runner_trampoline.c 48, worker.c 44, runner.c 34 |

Reading: 12.5 % of the code in the files that make up the PS5 ELF is compiled out of it. ≈ 5.8k of those lines belong to flags that **no** `mn` build/run script can turn on, or that are pinned (`PS5_HOTPATH`, `PS5_UBUNTU_DIAGNOSTIC`, `PS5_DIAG_*`, `LKL_PROFILE_LEDGER`, observability, `R57N/Q`, `FD_CENSUS`, stage kinds, `!RUNNER_LOCAL_TRANSLATION`, `!PS5_UBUNTU_LIVE`, …): they are dead in every launchable build. ≈ 0.75k are the `__PROSPERO__`-vs-native arms (`runner.c`, `runner_trampoline.c`, `elf_loader.c`, `ps5log.c`: legitimate platform code) and kernel-declaration guards. The `!PS5_PERF_LEAN` family (≈ 4.0k lines incl. `PS5_ACCT_DETAIL`) is different: it is the native FreeBSD VM diagnostics build, still live for MNRuntime-2/Consolidate-2's native runs (KNOWN_FACTS #21: "native non-lean profiles"), and is the subject of §1.

Kernel knobs (`config/mn-kernel.config`): `CONFIG_LKL_EXT_USER=y`, `LKL_OBSERVABILITY` and `LKL_FUZZING` not set; `LKL_EXT_USER_QUARTET_SELFTEST`/`UACCESS_KUNIT_TEST` (8 + 1 uses) are off. Other config files: `config/lkl-{kernel-debug,observability,perf,systemd}.config` are consumed only by `ps5/prepare-census.sh`/old patch-chain builds (dead for M:N); `lkl-quartet-host.config` by two native tests; `lkl-service-proof.service` by `probes/lkl_ubuntu_runtime.c`.

### 2.2 Run-time keys (113 keys read via `getenv`/`lkl_config_get`/`config_get`)

Verdicts are heuristic (read-site liveness from the production macro tables, plus who sets the key); Phase 2 re-verifies each key by deleting it and rebuilding. Counts: 7 production-set; 22 launcher/console schema (keep); 4 native-documented; 24 legacy-harness (only read by `probes/`, the VM suite or the host-socket/cloud-init paths); 14 compiled into the ELF but never set (inline their default); 12 dead (not compiled in, never set); 20 diagnostic keys set only by non-lean stage configs; 10 diagnostic keys set only by scripts.

| key | read sites (`*` compiled into PS5 lean ELF, `-` compiled out, none = not in the ELF link) | set by (non-C) | verdict |
|---|---|---|---|
| `LKL_AFFINITY_WIDEN` | h/worker.c:24909* | src:worker.c; stage-conf:runtime_stage.c | KEEP (prod config) |
| `LKL_FORK_DIFF_EVERY` | s/worker_process.c:2468* | stage-conf:runtime_stage.c | KEEP (prod config) |
| `LKL_MN_INLINE` | p/lkl_process_abi.c:188, p/lkl_ubuntu_runtime.c:688, st/runtime_stage.c:1552*, s/worker_process.c:14337* | src:lkl_worker_process.h; stage-conf:runtime_stage.c | KEEP (prod config) |
| `LKL_RUNNER_NOTIFY` | h/control_notify.c:257* | stage-conf:runtime_stage.c | KEEP (prod config) |
| `LKL_SPIN_RUNNER_US` | h/control_page.c:1646* | stage-conf:runtime_stage.c | KEEP (prod config) |
| `LKL_TRANSLATE_AHEAD` | h/worker.c:283* | src:worker.c; stage-conf:runtime_stage.c | KEEP (prod config) |
| `PS5_DEFER_EXIT_MM_RELEASE` | h/worker.c:25176* | stage-conf:runtime_stage.c | KEEP (prod config) |
| `LKL_CONFIG_FILE` | h/config.c:179- | script:probe-console-server.sh | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_BIND` | p/lkl_console_server.c:187, ps5/launcher/launcher.c:402, ps5/launcher/supervisor.c:600 | script:probe-console-server.sh | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_COLS` | p/lkl_console_server.c:211, ps5/launcher/supervisor.c:595 | — | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_MAX_VIEWERS` | p/lkl_console_server.c:202, ps5/launcher/supervisor.c:593 | — | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_PORT` | p/lkl_console_server.c:191, ps5/launcher/launcher.c:435, ps5/launcher/supervisor.c:589 | script:probe-console-server.sh | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_PTY_FIXTURE` | p/lkl_console_server.c:161 | — | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_RING_KIB` | p/lkl_console_server.c:199, ps5/launcher/supervisor.c:591 | — | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_ROWS` | p/lkl_console_server.c:214, ps5/launcher/supervisor.c:597 | — | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_SHELL` | p/lkl_console_server.c:188 | script:probe-console-server.sh | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_SLOW_SECONDS` | p/lkl_console_server.c:208 | — | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_TIMEOUT_SECONDS` | p/lkl_console_server.c:194, ps5/launcher/supervisor.c:571 | script:probe-console-server.sh | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_TOKEN` | p/lkl_console_server.c:186, ps5/launcher/launcher.c:401, ps5/launcher/supervisor.c:599 | script:probe-console-server.sh | KEEP (launcher/console config schema) |
| `LKL_CONSOLE_VIEWER_QUEUE_KIB` | p/lkl_console_server.c:205 | — | KEEP (launcher/console config schema) |
| `LKL_LAUNCHER_AUTOSTART_LINUX` | ps5/launcher/launcher.c:1186 | — | KEEP (launcher/console config schema) |
| `LKL_LAUNCHER_LAN_HOST` | ps5/launcher/launcher.c:872 | — | KEEP (launcher/console config schema) |
| `LKL_LAUNCHER_STUB_SUBMIT_ERROR` | ps5/launcher/platform_stub.c:33 | — | KEEP (launcher/console config schema) |
| `LKL_LAUNCHER_WAYLAND_SOCKET` | ps5/launcher/launcher.c:407 | — | KEEP (launcher/console config schema) |
| `LKL_ROOT_IMAGE` | p/lkl_console_server.c:160, ps5/launcher/launcher.c:403, ps5/launcher/supervisor.c:601 | — | KEEP (launcher/console config schema) |
| `LKL_RUNNER_PATH` | p/lkl_console_server.c:159 | — | KEEP (launcher/console config schema) |
| `LKL_SUPERVISOR_CONTROL_PATH` | ps5/launcher/launcher.c:405, ps5/launcher/supervisor.c:557 | — | KEEP (launcher/console config schema) |
| `LKL_SUPERVISOR_LOCK_PATH` | ps5/launcher/supervisor.c:542 | — | KEEP (launcher/console config schema) |
| `LKL_SUPERVISOR_LOG_PORT` | ps5/launcher/supervisor.c:518 | — | KEEP (launcher/console config schema) |
| `LKL_EXTRA_CMDLINE` | p/lkl_ubuntu_runtime.c:874 | — | KEEP-NATIVE (documented native 16K/VM knob) |
| `LKL_FORCE_GRANULE` | h/worker.c:499-, s/service.c:1531- | src:service.c | KEEP-NATIVE (documented native 16K/VM knob) |
| `LKL_FORCE_PRIVATE_CODE_COPY` | h/runner_trampoline.c:579-, h/worker.c:438- | — | KEEP-NATIVE (documented native 16K/VM knob) |
| `LKL_FOREIGN_ARENA_MIB` | h/worker.c:15241- | — | KEEP-NATIVE (documented native 16K/VM knob) |
| `LKL_CODE_STORAGE_USAGE` | h/worker.c:5704- | — | DEAD in prod (compiled out, never set) |
| `LKL_FORK_HOT_PREFETCH` | s/worker_process.c:2479- | — | DEAD in prod (compiled out, never set) |
| `LKL_LOADER_DYN_PROBE` | s/worker_process.c:3580-, s/worker_process.c:3661- | — | DEAD in prod (compiled out, never set) |
| `LKL_LOADER_ITER_PROBE` | h/worker.c:20479- | — | DEAD in prod (compiled out, never set) |
| `LKL_LOADER_STR_PROBE` | s/worker_process.c:3607- | — | DEAD in prod (compiled out, never set) |
| `LKL_PROCESS_TIMELINE_MS` | s/worker_process.c:14452- | script:Makefile,probe-exec-performance.sh… | DEAD in prod (compiled out, never set) |
| `LKL_PROJECTION_TRACE` | h/worker.c:6285-, h/worker.c:6741- | script:Makefile | DEAD in prod (compiled out, never set) |
| `LKL_UBUNTU_CHILD_AUDIT` | s/worker_process.c:14404- | — | DEAD in prod (compiled out, never set) |
| `LKL_VFORK_CPU_TRACE` | h/worker.c:6280-, h/worker.c:6736-, s/worker_process.c:14440- | script:Makefile | DEAD in prod (compiled out, never set) |
| `LKL_WORKER_CPU_PROFILE` | h/control_page.c:1940- | script:Makefile,probe-exec-performance.sh | DEAD in prod (compiled out, never set) |
| `LKL_ZYGOTE_LOCK_PROFILE` | h/zygote_client.c:1625-, h/zygote_client.c:1851- | — | DEAD in prod (compiled out, never set) |
| `PS5_PROFILE` | h/worker.c:426-, h/worker.c:498-, h/worker.c:5703- | script:Makefile | DEAD in prod (compiled out, never set) |
| `LKL_DISPATCH_BREADCRUMB` | h/control_page.c:1943- | stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_EVENT_LATENCY` | h/control_page.c:1941-, h/worker.c:2666- | script:Makefile; stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_EVENT_LATENCY_SYSCALL` | h/control_page.c:1947-, h/worker.c:2667- | stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_LOCK_ORDER_ASSERT` | s/service.c:1511-, s/service.c:1513- | script:Makefile,probe-ubuntu-pid1-first-boot.sh…; src:lkl_service.h; stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_PROCESS_COST` | s/worker_process.c:14431- | stage-conf:runtime_stage.c; src:worker_process.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_PROCESS_TIMELINE` | s/worker_process.c:14427- | script:Makefile,probe-concurrent-runtimes.py…; src:lkl_worker_process.h,worker_process.c; stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_PROFILE_PIN_UNIT` | s/worker_process.c:14668- | stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_PROJECTION_FIRST_STOP_AUDIT` | s/worker_process.c:14408- | stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_TRANSPORT_PHASES` | s/service.c:1509-, s/worker_process.c:14418- | script:Makefile,probe-exec-performance.sh; stage-conf:runtime_stage.c | DIAG (compiled out of lean prod; set only by non-lean stage configs) |
| `LKL_DISK_ATTRIBUTION` | h/lkl_image_file.c:263* | script:Makefile; stage-conf:runtime_stage.c | DIAG (non-lean stage config + native scripts) |
| `LKL_MIXED_CENSUS` | h/worker.c:6779* | script:Makefile; stage-conf:runtime_stage.c | DIAG (non-lean stage config + native scripts) |
| `LKL_NATIVE_MAP_INVARIANT` | h/worker.c:6288-, h/worker.c:6744-, s/worker_process.c:2486* | stage-conf:runtime_stage.c; script:probe-ubuntu-low-va-xz.sh | DIAG (non-lean stage config + native scripts) |
| `LKL_PROCESS_MEMORY` | s/worker_process.c:14350* | stage-conf:runtime_stage.c; script:probe-exec-memory-churn.py | DIAG (non-lean stage config + native scripts) |
| `LKL_PROCESS_MEMORY_INTERVAL` | s/worker_process.c:14378* | stage-conf:runtime_stage.c; script:probe-exec-memory-churn.py | DIAG (non-lean stage config + native scripts) |
| `LKL_TRANSLATION_PUBLICATION_PROFILE` | h/translation_worker.c:2372* | script:Makefile,probe-exec-performance.sh; stage-conf:runtime_stage.c | DIAG (non-lean stage config + native scripts) |
| `LKL_CONTROL_TRACE` | h/worker.c:6274*, h/worker.c:6730*, s/worker_process.c:14437- | stage-conf:runtime_stage.c | DIAG (set only by non-lean stage configs; default branch off) |
| `LKL_NATIVE_CENSUS_SUMMARY` | h/control_page.c:689*, h/worker.c:4463- | stage-conf:runtime_stage.c | DIAG (set only by non-lean stage configs; default branch off) |
| `LKL_NATIVE_MAP_INVARIANT_EVERY` | h/worker.c:22439*, s/worker_process.c:2489* | stage-conf:runtime_stage.c | DIAG (set only by non-lean stage configs; default branch off) |
| `LKL_TRANSLATION_TRACE_BLOCKS` | h/translation_worker.c:2364*, h/worker.c:11422* | stage-conf:runtime_stage.c | DIAG (set only by non-lean stage configs; default branch off) |
| `LKL_WORKER_POOL_PROFILE` | s/worker_process.c:14349* | stage-conf:runtime_stage.c | DIAG (set only by non-lean stage configs; default branch off) |
| `LKL_CALL_ATTRIBUTION` | h/control_page.c:1937-, h/translation_worker.c:2378*, h/worker.c:11839-, s/worker_process.c:14415- | script:Makefile,probe-exec-performance.sh; src:guest_worker.h | DIAG/native-script-set; default off |
| `LKL_CONTINUE_AFTER_SERVICE_PROOF` | s/worker_process.c:14446* | script:Makefile | DIAG/native-script-set; default off |
| `LKL_EXEC_ATTRIBUTION` | h/translation_worker.c:2379*, h/worker.c:6298*, h/worker.c:6748* | script:Makefile,probe-exec-performance.sh… | DIAG/native-script-set; default off |
| `LKL_FUTEX_PRECHECK` | s/worker_futex.c:25* | script:Makefile | DIAG/native-script-set; default off |
| `LKL_GENERATOR_ATTRIBUTION` | h/worker.c:6295* | script:Makefile | DIAG/native-script-set; default off |
| `LKL_PROJECTION_FAIL` | h/worker.c:22572* | script:Makefile | DIAG/native-script-set; default off |
| `LKL_SUPERVISOR_CPU_PROFILE` | h/supervisor_profile.c:443* | script:Makefile,probe-exec-performance.sh; src:supervisor_profile.h | DIAG/native-script-set; default off |
| `LKL_SYSCALL_TRACE` | h/worker.c:6292* | script:Makefile,probe-console-server.sh… | DIAG/native-script-set; default off |
| `LKL_TRANSLATION_POISON_TRACE` | h/translation_worker.c:2366* | script:probe-ubuntu-pid1-first-boot.sh | DIAG/native-script-set; default off |
| `LKL_TRANSLATION_PROFILE` | h/translation_worker.c:2369*, h/worker.c:16177*, h/worker.c:16213*, h/worker.c:16242* … | script:Makefile,probe-exec-performance.sh… | DIAG/native-script-set; default off |
| `LKL_CLOUD_INIT_META_DATA` | p/lkl_ubuntu_runtime.c:516, p/lkl_ubuntu_runtime.c:861 | script:probe-ubuntu-network.sh,probe-ubuntu-ssh.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_CLOUD_INIT_USER_DATA` | p/lkl_ubuntu_runtime.c:517, p/lkl_ubuntu_runtime.c:862 | script:probe-ubuntu-network.sh,probe-ubuntu-ssh.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_CMDLINE` | p/lkl_systemd_capabilities.c:725, p/lkl_ubuntu_fs.c:517, s/smoke.c:40 | script:Makefile | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_EARLY_MOUNTS` | p/lkl_ubuntu_runtime.c:845, p/lkl_ubuntu_runtime.c:846 | script:probe-ext-user-compaction-writer.sh,probe-ext-user-real-threads.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_EXEC_FIXTURE_SOURCE` | p/lkl_ubuntu_runtime.c:720 | script:Makefile,probe-concurrent-runtimes.py… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_EXEC_FIXTURE_TARGET` | p/lkl_ubuntu_runtime.c:721 | script:Makefile,probe-concurrent-runtimes.py… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_EXEC_STATIC_NETWORK` | p/lkl_ubuntu_runtime.c:848, p/lkl_ubuntu_runtime.c:849 | script:probe-ext-user-real-threads.sh,probe-ubuntu-desktop.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_EXEC_TIMEOUT_SECONDS` | p/lkl_ubuntu_runtime.c:806 | script:Makefile,probe-concurrent-runtimes.py… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_FIBER_PROFILE` | kt/lib/fiber.c:215 | — | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_HOST_SOCKET_BIND_ADDRESS` | p/lkl_ubuntu_runtime.c:752 | script:Makefile,probe-ubuntu-network-exec.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_HOST_SOCKET_SSH_PORT` | p/lkl_ubuntu_runtime.c:762 | script:Makefile,kvmhost-qualify.py… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_HOST_SOCKET_VNC_PORT` | p/lkl_ubuntu_runtime.c:776 | script:Makefile,probe-ubuntu-desktop.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_INIT_TIMEOUT_SECONDS` | p/lkl_ubuntu_runtime.c:820 | script:probe-ubuntu-pid1-first-boot.sh,probe-ubuntu-session-stack-pid1.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_MEMORY_MIB` | p/lkl_console_server.c:196, p/lkl_ubuntu_runtime.c:834 | script:probe-console-server.sh,probe-ext-user-compaction-writer.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_NOCLOUD_SEED_IMAGE` | p/lkl_ubuntu_runtime.c:713 | script:probe-ubuntu-pid1-first-boot.sh,probe-ubuntu-session-stack-pid1.sh | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_PRESERVE_ROOT_DEVICE_NODE` | p/lkl_ubuntu_runtime.c:325, p/lkl_ubuntu_runtime.c:326 | script:probe-ubuntu-update-motd.sh | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_PROFILE_LEDGER` | s/profile_ledger.c:82 | stage-conf:runtime_stage.c | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_QUARTET_EXT4_IMAGE` | p/lkl_quartet_host.c:151 | — | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_RFB_PORT` | p/lkl_ubuntu_runtime.c:791 | script:Makefile,probe-lkl-drm-rfb.sh… | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_SSH_AUTHORIZED_KEY` | p/lkl_ubuntu_runtime.c:587 | script:probe-ubuntu-sshd-diagnostic.sh | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_SWITCH_PROFILE` | h/control_page.c:1942-, kt/lib/posix-host.c:151, kt/lib/posix-host.c:1159 | src:lkl_external_task.h | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_SYSTEMD_CONSOLE` | p/lkl_ubuntu_runtime.c:855, p/lkl_ubuntu_runtime.c:856 | — | LEGACY-HARNESS (probes/ + VM suite) |
| `PROFILE_PLATFORM` | p/profile_units_host.c:592 | — | LEGACY-HARNESS (probes/ + VM suite) |
| `PS5PROFILE_RAW_FD_KERNEL_BUGS` | h/ps5profile/ps5_profile.c:185 | script:Makefile | LEGACY-HARNESS (probes/ + VM suite) |
| `LKL_ACCT_CPUTIME` | s/acct.c:148* | src:acct.c | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_EXTERNAL_TASK_BIND_TRACE` | h/worker.c:16178*, h/worker.c:16214*, h/worker.c:16243*, h/worker.c:16295* … | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_FAULT_STORM_N` | s/worker_process.c:2756* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_FAULT_STORM_S` | s/worker_process.c:2757* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_HOST_SOCKET_TRACE` | h/socket_passthrough.c:1455* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_KILL_ESCALATE_S` | s/worker_process.c:9932* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_NATIVE_FAULT_SNAPSHOT_ADDRESS` | h/worker.c:263*, s/worker_process.c:14388* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_NO_DIRECT_LINK` | h/worker.c:256*, p/lkl_ubuntu_runtime.c:628 | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_READAHEAD_KB` | st/ubuntu_stage.h:91* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_RUNNER_NICE` | h/worker.c:24799* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_SPIN_LEASE_SPINNERS` | s/worker_process.c:2449* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_SPIN_LEASE_US` | s/worker_process.c:2450* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_SPIN_SUPERVISOR_US` | h/control_page.c:1553* | — | TUNABLE-OR-DIAG, never set (inline default / delete) |
| `LKL_UBUNTU_DIAGNOSTIC` | h/translation_worker.c:2384-, h/worker.c:445*, s/worker_process.c:14400- | — | TUNABLE-OR-DIAG, never set (inline default / delete) |

Notes on the ones that matter for performance:

* `LKL_FORK_DIFF_EVERY=8` is **in the production config**: every 8th fork the kernel walks child and parent VMAs, probes up to 8192 pages, and `printk`s a line (`ext_user_fork_diff child_mm`, `kernel/arch/lkl/kernel/ext_user/mm.c:4082 lkl_ext_user_fork_diff_report`, called from the mm release path at 4194). It is a diagnostic with a real cost, printing from kernel mm code (AGENTS: "No kernel diagnostics that print bursts from inside mm/fault/fork paths"). PS5 logs show 603 + 380 such lines in the M57 run alone (260 KB). Setting it to 0 is a behaviour change, so it is Main's call; the cleanup default is to leave it and ask (§5).
* `PS5_DEFER_EXIT_MM_RELEASE=1`, `LKL_AFFINITY_WIDEN=0`, `LKL_SPIN_RUNNER_US=20`, `LKL_TRANSLATE_AHEAD=2`, `LKL_MN_INLINE=1`, `LKL_RUNNER_NOTIFY=1` are tunings that are always set to a constant: candidates to become constants (removing the read) **only if** Main confirms no one overrides them natively; their non-default branches are experimental.
* `LKL_SPIN_LEASE_US/SPINNERS`, `LKL_SPIN_SUPERVISOR_US`, `LKL_RUNNER_NICE`, `LKL_READAHEAD_KB`, `LKL_KILL_ESCALATE_S`: read in the PS5 ELF, never set anywhere. `LKL_KILL_ESCALATE_S` sits in the kill path that KNOWN_FACTS #1 says was removed ("one SIGKILL, never waited on") – verify it is dead code.


## 3. Dead code

### 3.1 Functions unreferenced in the production link (7209 lines)

Link-time result: relinking the production objects with `--gc-sections` (runner/zygote roots kept) drops **7209 function lines** from our objects in 26 files (ELF shrinks only 0.9 %, most of the ELF is `liblkl.a`). Each dropped function was then classified by searching the whole tree (callers inside code that is itself dropped, callers inside `#if`-dead arms, callers in `probes/`/`tests/`):

| class | lines | meaning | action |
|---|---|---|---|
| `dead` (no callers anywhere) | 3731 | only a prototype or nothing | delete |
| `chain` | 440 (+123 with probe refs) | referenced only by other dropped functions | delete with the chain |
| `ifdef` | 560 (+678 with probe refs) | referenced only inside code that is compiled out of the ELF | delete with the flag removal |
| `probe/test` | 921 | referenced only by `probes/`, `tests/`, native-only code | delete with the probe/test, or keep as native-only |
| `check` | 756 | a non-dropped reference exists in my crude scan (inlined/mis-attributed); verify individually | decide per function |

By file (dropped LOC / function LOC): `worker.c` 2325/23681 (10 %), `control_page.c` 1493 (31 %), `elf_loader.c` 1352 (**64 %**), `translation_worker.c` 461, `supervisor_profile.c` 245 (56 %), `signal_frame.c` 233 (66 %), `elf_unwind.c` 197 (45 %), `service.c` 157, `x86_decoder.c` 90, `translation_libc.c` 89 (**95 %**), `console_bridge.c` 72, `worker_futex.c` 68 (70 %), `worker_process.c` 62, `netdev.c` 60, `acct.c` 58, `elf_source.c` 49 (**100 %**), `worker_threads.c` 41, `config.c` 34, `image.c` 28, `procfs.c` 27, `socket_passthrough.c` 22, `translation_emit.c` 22 (`freebsd_translation_emit` and `freebsd_translation_relocate`: no callers, only `_emit_time`/`_relocate_split` are used), `translation_dispatch.c` 8, `task_reactor.c` 6, `zygote_client.c` 5, `time_page.c` 5.

Whole-file candidates (the entire file is native-only, probe-only or unreferenced):

| file | LOC | evidence |
|---|---|---|
| `host/freebsd/fault_context.c` | 64 | not in any build, its 3 functions have no callers |
| `src/lkl/elf_source.c` | 66 | 100 % unreferenced in the ELF; only the old native elf-source path |
| `host/freebsd/translation_libc.c` | 158 | `RUNNER_LOCAL_TRANSLATION=0` supervisor-translation runtime; gate refuses `=0` |
| `host/freebsd/supervisor_profile.c` (+`include/supervisor_profile.h`) | 516 | `supervisor_profile_start/finish` unreferenced in the ELF; callers only in probes |
| `host/freebsd/elf_loader.c`, `elf_unwind.c` (+`.h`) | 2348 + 481 | native (`!__PROSPERO__`) runner "load the Linux ELF in the runner" mode, pre-M:N |
| `src/lkl/signal_frame.c` (+`linux_signal_frame` fixture, `include/lkl_signal_frame.h`) | 481 | `linux_x86_signal_deliver`/`rt_sigreturn` unreferenced (the kernel builds frames: `ext_refresh_signal_frame`) – verify with MNRuntime-2 |
| `src/lkl/worker_futex.c`, `worker_threads.c`, `task_reactor.c` | 126 / 363 / 371 | futex/syscall helpers of the pre-external-task worker path; ≥70 % unreferenced |
| `src/lkl/smoke.c` | 95 | not built anywhere (0 Makefile/script refs) |
| `src/lkl/kobs_drain.c` | 647 | only with `PS5_LKL_OBSERVABILITY` |
| `host/freebsd/console_server.c`, `display_*.c`, `xterm_assets.S`, `src/lkl/display.c` | ≈ 3500 | built only by `ps5/build-console-stages.sh`'s non-perf "console" stage and the native desktop Makefile targets; not in the M:N ELF. Keep iff the PS5 console/launcher product still ships them (Main) |
| `host/freebsd/ps5profile/*`, `Makefile PS5_PROFILE=1` | 760 | LD_PRELOAD profile shim for the old suite |
| `ps5/stages/{static,dynamic}_stage.S`, `dynamic_loader.S`, `blobs.S`, `hotpath_env.h`, `include/ps5_hotpath.h` | small | stage kinds / hotpath not built by `mn` |

Full per-function list is in Appendix A.

### 3.2 Gate status of the old families (AGENTS.md: "must be deleted after the external-user parity gate passes")

* `src/linux/*` hand-built syscall families and the ptrace reference backend: **already gone** (`0c78ff3b "remove deprecated reference backend and legacy linux path"`; `src/linux/` does not exist; no source/script includes it). The gate (`scripts/run-ext-user-parity.py`, `artifacts/ext-user-parity*`) has passed in the sense that the deletion landed. What remains are references: `AGENTS.md` still states the deletion as future work (should read "deleted"), `PTRACE_FAULT_PLAN.md`, `REPO_RULES.md`, `scripts/qualify-syscall-families.sh` + Makefile `probe-syscall-families` (qualification of the deleted families), and `ext-user-parity` (its manifest already fails: `missing=['ext_user_fork_generations','ext_user_fork_readonly_cow','no_vdso_abi','process_timeout_cleanup']`).
* `kernel/arch/lkl/kernel/ext_user/ptrace.c` is **not** the reference backend: it is the guest-visible `ptrace(2)` for external-user tasks (regsets, `arch_ptrace`). Keep.
* `patches/` (231 `lkl/*.patch` + 2 zydis, 62 823 lines, 2.6 MB) is the old patch chain; AGENTS.md says "there is no patch chain". It is still hashed by `ps5/build-mn.sh:105`, `ps5/build-console-stages.sh:186`, `ps5/build-lkl-runtime.sh:36` (`.lkl-patches.sha256` stamp compared at link time), `scripts/build-lkl.sh`, `scripts/distribute-ext-user-parity.py:368` and `sources.lock.json`. Deleting it is mechanical but touches the build stamp logic; the stamp becomes the hash of `kernel/` + `kernel/.upstream`. Needs Main's OK.

### 3.3 Obsolete stage-work / round references

* `build/stage-work` is "read-only history" (AGENTS.md) but is still referenced by `tests/mn_owner_interleavings.py:398` (absolute path in `/home/netham45/lkl-ps5-launch`), `ps5/live/perf_batch.sh:7,17` (`build/stage-work/browser/STOP_BATCH`), `docs/mn-invariants.md`. The first reads a generated file from stage-work: that test only passes where the history directory exists.
* Round/run identifiers baked into code: `R57N`, `R57Q` (flags), `M18_NATIVE_PROOF`, `STAGEJ3`-era comments, 186 `R57` mentions in `worker_process.c`, 8 in `runner_trampoline.c`, 8 in `control_page.h`.
* Root-level stray files: `=25690` (empty file committed in `f08ceb69`, an accidental shell redirect), `.config` (3.7 KB kernel fragment at the repo root, no reference).

### 3.4 The QEMU-VM / process-ABI probe universe (not M:N)

`Makefile` has 217 rule names; 209 non-`build/*` ones were dry-run (`make -n`, the run hit my 300 s cap before the last few): 196 dry-run cleanly, **13 are dangling** (`ps5-cross-census`, `ext-user-parity`, `profile-build`, `perf-suite-local`, `probe-concurrent-runtimes`, `probe-ext-user-{anon-quartets,compaction,file-refault,virtual-16k}-native` → missing `build/process-runtime/*` rules; `probe-runner-decoder-lease-host`, `probe-runner-decoder-role-host` → missing `host/freebsd/runner_decoder_lease.{c,h}`; `probe-runner-object-transport-host` → missing `runner_object_transport.h`). 142 rules run `scripts/test-in-vm.py` against the provisioned QEMU FreeBSD VM and the `build/lkl-translated-runner` + `build/lkl-process-abi` binaries of the pre-M:N design, using `probes/lkl_*_abi.c` (53 files, 19k lines), `fixtures/*_abi.S`/`process_*.S` (119 files, 36.8k lines) and `scripts/probe-*` (44 files, 5.9k lines). Their artifacts under `artifacts/` (93 tracked files, 75k lines) are logs of those runs. None of it is reachable from `ps5/build-mn.sh`, and the AGENTS.md M0–M5 scope is satisfied by the M:N runtime now. This is the single biggest block of dead material by file count (≈ 540 files, ≈ 200k lines: patches 235/62.8k, fixtures 119/36.8k, artifacts 93/74.9k, probes 53/19.3k, `scripts/probe-*` 44/5.9k). Proposal: **archive tag `archive/qemu-vm-probe-suite`, delete from the tree**, keeping only what the live tests/build reference. Needs Main's OK (it is also the only place the guest ABI conformance fixtures live).

Unreferenced-by-name items from a basename search (excluding the above bulk): `ps5/probes/*` standalone PS5 payloads (44 files, 9.5k lines; the old probe ban that once covered this class was dropped by the user (2026-11-19) and `ps5/probe_ban.py` is removed; keep only `ps5log.c` and the SDK-free `compat/` helpers), `ps5/from-ps5_wayland/` (50 files, 3.9k lines of copied sources with `files.sha256`), `ps5/live/evidence/*.txt` (≈ 16 captured log excerpts, ≈ 8k lines; evidence cited by KNOWN_FACTS – keep or move to `artifacts/`), `scripts/{block-array-differential,mapping-registry-differential,mapping-registry-stress}.c`, `scripts/vm-*.py`, `scripts/kvmhost-*`, `scripts/native-perf-suite.py`, `scripts/compare-elf-sections.py`, `scripts/merge-ext-user-parity.py`, `scripts/test-owned-process.py`.

### 3.5 Dead flags and dead options

See §2.1 (≈ 5.8k lines compiled out for flags nothing can set; 6 macros are never defined at all; 4 build options in `build-console-stages.sh` have no `#if` anywhere).

### 3.6 Tests: 46 of 91 python tests fail at HEAD

Run: `python3 <test>` for each `tests/*.py`, `ps5/test_*.py` on mn-runtime `9204552c` (offline, 6 parallel, 300 s cap). **45 pass** (`ps5/test_console.py`, `console_fail_fast_host`, `decoder_*`, `descriptor_capacity`, `link_slot_census`, `lkl_{compaction_native,oom_ghost,quartet_oom,shared_writeback}_host`, all 17 `mn_*.py`, …). The 46 failures, by cause:

| cause | tests |
|---|---|
| target file/feature removed (obsolete, 4) | `fault_tracer_{credentials,native_retry,stop}_host` (`host/freebsd/fault_tracer.c` is gone), `runner_decoder_lease_relocated_host` (`runner_decoder_lease.c` gone) |
| source text/struct drift (the test extracts functions from `worker.c`/`runner_translator.c`/… and compiles them against hand-written stubs, or asserts on a string that no longer exists) | `driver_direct_dispatch`, `fault_tracer_code_registry`, `lkl_cpu_handoff`, `runner_footprint_static`, `runner_guest_claim`, `runner_projection_reserve`, `runner_signal_action`, `runner_sdk_signal_layout`, `runner_slot_reuse`, `runner_zygote_fixed`, `translation_{block_install,code_overlap,data_slot_link,first_island,global_cache_clear,heap_footprint,island_chunks,island_geometry,native_heap_claim,native_island_placement}`, `worker_{birth_census,exec_layout,island_barrier,island_linux_result,island_thread_retire,native_containment,native_grant,patch_lease_retire,poll_origin,revoke_residents,thread_retire,translation_overlap}` |
| environment/artifact missing | `census_overhead_metric_host` (needs `artifacts/ps5/20261028…-payload-log.stdout`, untracked), `lkl_quartet_host` (wants a git `vendor/lkl` at the pinned commit; `vendor/lkl` is now a symlink into `build/mn/kernel-src`), `runner_freestanding_symbols`, `supervisor_image_release` (need `build/ps5/console-stages/objects`; the lean dir is `console-stages-perf`), `zygote_trim_host` (needs `build/runner-zygote-trim-host`), `translation_dispatch_order` (needs an OBJECT argument), `runner_image_closure_host` (fixture map violates its own C2), `ps5_stage_compile_dependencies`, `guest_maskstore_probe`, `ps5/test_run_ubuntu_seed.py` (1/3 fails), `ps5/test_run_probe.py` (1/5 fails) |

Plus C test sources `tests/*.c` (19) that are built only by the dangling/VM Makefile rules; `tests/runner_decoder_lease_host.c`, `runner_decoder_role_host.c`, `runner_decoder_readonly_host.c`, `runner_object_transport_host.c` test headers that no longer exist.

Proposal: delete the 4 obsolete tests; for the ~25 drifted ones: repair only where the code under test is live in M:N (decide per test with MNRuntime-2), delete the rest with the dead code they cover; fix the 3-4 environment ones to take the lean build dir. Report the before/after pass count in the final table.

### 3.7 Docs

`ps5/README.md` (25 490 lines) and 30 root plan files (23k lines) are stale history; `HANDOFF.md`, `BLOCKER.md`, `W0_TRIAGE.md`, `REVIEW_60S.md`, `PLAN_60S.md`, `CACHE_*_PLAN.md`, `abandoned/*`. Proposal: move to `docs/history/` (git keeps them), keep `README.md`, `AGENTS.md`, `IMPLEMENTATION_PLAN.md`, `ps5/KNOWN_FACTS.md`, `docs/mn-invariants.md`, `ps5/live/README.md`. Update `AGENTS.md`'s src/linux sentence. Low risk, no build impact.


## 4. Huge files

### 4.1 Files over ~2000 lines

| file | LOC | functions | largest functions | py tests that read it | conflict risk with MNRuntime-2 |
|---|---|---|---|---|---|
| `host/freebsd/worker.c` | 25951 | 519 | `control_wait_event` 1080, `worker_vm_project_owned` 980 | 35 | **HIGH**: M68 in flight in native_request_exit / terminate_and_reap / async reaper / native_dying_set / vmmap_sysctl / native_ranges / projection_state / JIT_VALIDATE blocks |
| `src/lkl/worker_process.c` | 16234 | 286 | `lkl_worker_process_run` 1911 (single function), `ext_run_job_body` 633 | 16 | **HIGH**: containment, ext_reconcile_dead_endpoint, owner_event_ready_for_dispatch, fiber_native_complete_owner, finish/fetch EAGAIN |
| `host/freebsd/runner_trampoline.c` | 7385 | 183 | `service_loop` 777 | 20 | **HIGH** (park loop ~5700, birth ppid); runner image |
| `host/freebsd/translation_worker.c` | 6665 | 171 | `resolve_block` 533 | 13 | low (not in M68 list); runner image |
| `host/freebsd/control_page.c` | 5064 | 126 | `freebsd_native_memory_census` 623 | 9 | **MEDIUM** (`poison_pid`) |
| `host/freebsd/runner_translator.c` | 2978 | 86 | `rt_resolve_wrapped` 198 | 11 | low; runner image |
| `host/freebsd/x86_decoder.c` | 2710 | 70 | `decode_memory_accesses` 346 | 3 | low; shared decoder group |
| `host/freebsd/translation_emit.c` | 2635 | 60 | `freebsd_translation_emit_time` 287 | 1 | low; runner image |
| `host/freebsd/elf_loader.c` | 2347 | 58 | `decode_and_instrument` 186 | 1 | low; 64% dead in prod (§3) |
| `src/lkl/service.c` | 2167 | 64 | `lkl_service_start_common` 388 | 2 | none (MNRuntime-2 says safe) |
| `ps5/stages/runtime_stage.c` | 2038 | 35 | `main` 906 | 2 | none (ps5/ is safe) |
| `probes/lkl_quartet_host.c` | 2841 | 48 | `prove_first_quartet` 197 | 1 | none |
| `kernel/arch/lkl/kernel/ext_user/mm.c` | 7506 | 212 | `pin_shared_file_block` 281 | 0 | kernel overlay: MNRuntime-2 says safe, but it is also its main kernel file; confirm |
| `kernel/arch/lkl/kernel/external_tasks.c` | 6781 | 199 | `task_exec` 169 | 0 | same |
| `kernel/arch/lkl/kernel/cpu.c` | 2156 | 98 | `__lkl_cpu_put` 139 | 0 | same |

Also over 2000 lines but **not split candidates**:

* Upstream-Linux copies in the `kernel/` overlay: `kernel/sched/core.c` 10654, `mm/memory.c` 8564, `mm/page_alloc.c` 7214, `fs/namespace.c` 5877, `mm/shmem.c` 5496, `mm/vmalloc.c` 5252, `kernel/signal.c` 4983, `mm/filemap.c` 4634, … The overlay is 104 whole modified upstream files (134k lines, 11.7k lines that differ from the pinned upstream `d0f76a77`) plus 52 new files (25k lines). Splitting an upstream file destroys the diff against upstream; leave them. (`arch/lkl/kernel/cpu.c`, 2134 of 2156 lines differ, is effectively our own file and is in the table above.)
* `Makefile` 2178 lines: 142 of its `.PHONY` rules are `scripts/test-in-vm.py` QEMU-VM probes of the pre-M:N process-ABI suite (§3.4). Proposal: split by section into `mk/*.mk` only if those rules survive; otherwise the cut in §3.4 shrinks it to ~600 lines.
* `config/mn-kernel.config` 2522 lines (generated defconfig). `scripts/analyze-boot-budget.py` 1981 lines (borderline; analysis tool).
* Docs: `ps5/README.md` **25490** lines (F-series lab notebook), `INTEGRATION_16K.md` 2559, `README.md` 2199, `SPEED_HISTORY.md` 2045, `IMPLEMENTATION_PLAN.md` 1945. Plus 30+ root-level plan/review markdown files (23.3k lines); `abandoned/` (11 files, 5k lines) is already named as dead. Proposal in §3.7.

### 4.2 Mechanics common to every split (so each commit is "mechanical")

1. **Shared internal header** per split (`worker_internal.h`, `worker_process_internal.h`, …): holds the struct/typedef/macro block that currently sits at the top of the file plus one prototype per file-scope `static` that is used from more than one new file. The numbers below ("statics it defines that others use") are the exact count of symbols that must lose `static` and be declared there: worker.c 204 of 382 file-scope statics, worker_process.c 183 of 284, translation_worker.c 71, runner_trampoline.c 87, control_page.c 30, … (measured by regex over function bodies; Phase 2 re-measures with the compiler).
2. **Function bodies are moved byte-for-byte**, in original order, so `git diff --color-moved` and `git log -L` stay useful.
3. **Inlining is the equivalence risk.** Today a `static` callee in the same TU can be inlined into callers; after the split it cannot unless it is `static inline` in the internal header. The objdump gate therefore compares, per function symbol, the disassembly with branch targets normalised to `<symbol+off>`; any function whose body changed is listed and must be explained (callee no longer inlined → move that callee into the header as `static inline` and re-run; a function that legitimately differs only by `__LINE__` immediates is allowed, as in the recorded M16 fold "35014 functions identical except `__LINE__` immediates"). The ELF build-id note is the only non-deterministic content (§0), so the whole-ELF compare is `llvm-objcopy --remove-section .note.gnu.build-id` + `cmp` for commits that must be bit-identical, and the per-function compare for splits.
4. **Build lists to update in the same commit:** `ps5/build-console-stages.sh` `runtime_sources` (and the `-ffixed-r15 -mno-sse -mno-mmx -msoft-float -fno-jump-tables` special flags for the trampoline, `-fno-stack-protector` for translator-core files), `Makefile` source lists (`NATIVE_WORKER_*`, `PROFILE_*`, `build/process-runtime/...`), `scripts/check-runner-image-closure.py` `RUNNER_OBJECTS`, `scripts/check-translator-symbols.sh` inputs, `tests/ps5_stage_compile_dependencies_host.py`.
5. **Tests:** introduce `tests/_src.py` with `read_source('host/freebsd/worker.c')` returning the concatenation of the split pieces in original order, and switch every test from `(root / 'host/freebsd/worker.c').read_text()` to it *before* the first split (one preparatory commit, zero behaviour change, 35+16+20+… call sites). Text assertions that index by `source.index('static int\nfoo(')` keep working.
6. **facts gate:** moving K1/K2/K3 hits between files changes per-file counts; `ps5/console-safe.json` allowances are per file, so each split commit updates the file names in the allowance records (counts unchanged) and re-runs `ps5/test_facts_check.py`. *(Retired 2026-11-19: `ps5/live/facts_check.py` and its gate were removed with the legacy supervisor runtime; this item is historical.)*
7. **Order inside a file:** do the split of one file at a time, immediately after MNRuntime-2 hands off that file (§5).
8. Functions that are single giants cannot be split without changing bodies and are left whole: `lkl_worker_process_run` (1911 lines), `control_wait_event` (1080), `worker_vm_project_owned` (980), `service_loop` (777), `runtime_stage.c: main` (906), `freebsd_native_memory_census` (623, dead in prod). They land in a file of their own.

### 4.3 `host/freebsd/worker.c` (25951 lines) → 15 files + `worker_internal.h`

Boundaries follow the existing function order (no function moves out of order):

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `worker_core` | 1–2477 | 2477 | 119 | 0 |
| `worker_util` | 2478–4922 | 2445 | 73 | 4 |
| `worker_spawn` | 4923–7469 | 2547 | 41 | 44 |
| `worker_control_events` | 7470–9985 | 2516 | 44 | 38 |
| `worker_control_wait` | 9986–11990 | 2005 | 4 | 47 |
| `worker_resume` | 11991–13750 | 1760 | 13 | 34 |
| `worker_lifecycle` | 13751–15063 | 1313 | 3 | 39 |
| `worker_memory` | 15064–16615 | 1552 | 12 | 14 |
| `worker_translation` | 16616–18082 | 1467 | 32 | 24 |
| `worker_clone_native_direct` | 18083–19979 | 1897 | 25 | 38 |
| `worker_projection` | 19980–21507 | 1528 | 14 | 30 |
| `worker_projection_diag` | 21508–22348 | 841 | 13 | 1 |
| `worker_vm_project` | 22349–24129 | 1781 | 2 | 48 |
| `worker_fault_priority` | 24130–25169 | 1040 | 2 | 13 |
| `worker_memapi` | 25170–25951 | 782 | 0 | 23 |

Notes: `worker_core` has 119 symbols used by the others (types, globals, locks, `worker_vm`/`guest_worker` helpers) and imports nothing; `worker_vm_project` (4k + block projection, includes the 980-line `worker_vm_project_owned`) is the only file that imports 48 statics but defines 2 – it is the natural leaf. `worker_memapi` (advise/lock/snapshot) is a leaf. Unreferenced in the PS5 link and removable first (§3): `spawn_worker` + boot-report validation (~750 lines, `worker_spawn`), the census snapshot helpers (~700 lines, `worker_core`), `guest_worker_{advise,lock,lock_all,sync,memory_usage,begin,exit,finalize_exec_identity,revoke_shared_aliases}` (several are native/probe-only, see the §3.1 classification). After the dead-code pass the 15 segments shrink to ≈ 12 files of ≤ 2300 lines.

### 4.4 `src/lkl/worker_process.c` (16234 lines) → 9 files + internal header

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `wp_core` | 1–2184 | 2184 | 38 | 7 |
| `wp_ext_projection` | 2185–3462 | 1278 | 43 | 5 |
| `wp_trace` | 3463–4699 | 1237 | 52 | 2 |
| `wp_service` | 4700–6240 | 1541 | 85 | 10 |
| `wp_run_job` | 6241–8143 | 1903 | 19 | 38 |
| `wp_exec_exit` | 8144–10419 | 2276 | 35 | 57 |
| `wp_finish` | 10420–12006 | 1587 | 20 | 62 |
| `wp_fiber_owner` | 12007–14301 | 2295 | 23 | 47 |
| `wp_run` | 14302–16234 | 1933 | 0 | 87 |

`wp_run` is `native_control_service` + the 1911-line `lkl_worker_process_run` and imports 87 statics; it stays one file. `wp_service`+`wp_finish` define the owner/finish state machine MNRuntime-2 is editing now – split last. 2596 code lines of this file are compiled out of the PS5 ELF (1474 in `!PS5_PERF_LEAN` blocks, 489 in `#else` arms of `PS5_PERF_LEAN`, 171 `PS5_ACCT_DETAIL`, 93 `R57Q`, 101 `!PS5_HOTPATH_SUPPRESS_FETCH_TRACE`, …); removing dead flags / migrating the lean-vs-non-lean pairs under §1 shrinks it to ≈ 13.6k lines before splitting.

### 4.5 `host/freebsd/control_page.c` (5064) → 5 files

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `control_census` | 1–1279 | 1279 | 7 | 0 |
| `control_core` | 1280–2688 | 1409 | 32 | 3 |
| `control_requests` | 2689–3760 | 1072 | 13 | 14 |
| `control_threads_projection` | 3761–4715 | 955 | 0 | 23 |
| `control_exit_island` | 4716–5064 | 349 | 0 | 12 |

`control_census` is the native memory census (`freebsd_native_memory_census` is 623 lines, unreferenced in the PS5 link; PS5 build never calls it: `#if !PS5_PERF_LEAN` in the stage watchdog). Delete or move out as a native-only file.

### 4.6 `host/freebsd/translation_worker.c` (6665) → 6 files (runner image)

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `tw_core` | 1–2300 | 2300 | 87 | 2 |
| `tw_lifecycle` | 2301–2730 | 430 | 2 | 9 |
| `tw_publish_dispatch` | 2731–3895 | 1165 | 9 | 33 |
| `tw_resolve` | 3896–4800 | 905 | 7 | 17 |
| `tw_state_flush` | 4801–5908 | 1108 | 0 | 32 |
| `tw_invalidate_trace` | 5909–6665 | 757 | 0 | 12 |

### 4.7 `host/freebsd/runner_trampoline.c` (7385) → 6 files (**runner image; defer**)

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `runner_core` | 1–1600 | 1600 | 75 | 0 |
| `runner_prepare_islands` | 1601–3130 | 1530 | 9 | 32 |
| `runner_local_code` | 3131–3960 | 830 | 27 | 9 |
| `runner_projection_exec` | 3961–5160 | 1200 | 21 | 29 |
| `runner_service_loop` | 5161–6600 | 1440 | 4 | 46 |
| `runner_fault_signals` | 6601–7385 | 785 | 0 | 20 |

Every object of the runner image is named in `RUNNER_OBJECTS` of the closure checker, in the linker script groups and in the build flags (`-ffixed-r15 -mno-sse -mno-mmx -msoft-float -fno-jump-tables`). Splitting changes the runner image layout (`runner_only=360448 B`, limit 491520) and the closure/margin gates; MNRuntime-2 also edits the park loop. Recommendation: split last, only after worker.c/worker_process.c, and gate with the closure check **and** an `.runner_*` section-size diff.

### 4.8 `host/freebsd/runner_translator.c` (2978), `x86_decoder.c` (2710), `translation_emit.c` (2635) (runner image / shared decoder)

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `rt_core` | 1–830 | 830 | 34 | 1 |
| `rt_install_fetch` | 831–1480 | 650 | 24 | 10 |
| `rt_slots_apply` | 1481–2272 | 792 | 5 | 27 |
| `rt_resolve` | 2273–2978 | 706 | 0 | 25 |

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `x86_cpuid_xsave` | 1–377 | 377 | 7 | 0 |
| `x86_operands` | 378–1475 | 1098 | 7 | 5 |
| `x86_describe_profile_cache` | 1476–1831 | 356 | 7 | 3 |
| `x86_zydis_fast` | 1832–2450 | 619 | 3 | 11 |
| `x86_decode_api` | 2451–2710 | 260 | 0 | 5 |

`translation_emit.c`: two natural seams – the instruction-copy/relocation helpers (11–1360 + 2030–2160), and the time/syscall emitters (1354–1750, 2339–2627: `emit_time_syscall`, `freebsd_translation_emit_time`). 195 lines (`emit_libc_operands`, `PS5_DIAG_LIBC_OPERANDS`) are compiled out. Low value: leave unless something else forces it.

### 4.9 `host/freebsd/elf_loader.c` (2347) and `elf_unwind.c` (481)

**Delete, don't split** (§3.1): 1352 of its 2126 function lines are unreferenced in the PS5 link (`load_elf`, `decode_and_instrument`, `validate_*`, `freebsd_elf_load_and_report`); only the native (`!__PROSPERO__`) runner mode calls it. Confirm with MNRuntime-2 whether native Ubuntu boots still exec the loader (probably not: the LKL kernel execs).

### 4.10 `src/lkl/service.c` (2167) → 4 files (safe now)

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `service_host_trace` | 1–830 | 830 | 28 | 0 |
| `service_host_ops` | 831–1424 | 594 | 17 | 14 |
| `service_start` | 1425–1841 | 417 | 0 | 27 |
| `service_files_shutdown` | 1842–2167 | 326 | 0 | 4 |

1062 of its lines are compiled out in the PS5 ELF (`PS5_DIAG_LOCK_TRACE` 376, `LKL_PROFILE_LEDGER` 218, `LKL_SERVICE_CPU_HOLD_DIAGNOSTIC` 229, `PS5_UBUNTU_DIAGNOSTIC` 46, observability 11), so deleting dead flags first leaves ≈ 1100 lines and no split is needed.

### 4.11 `ps5/stages/runtime_stage.c` (2038)

633 lines are inactive in the PS5 ELF (stage kinds 1–6, 8–12: busybox/dynamic/lifecycle/profile/python-import…; `PS5_PROFILE_CAMPAIGN`; observability). `main` is 906 lines. Pruning to the one live stage kind leaves ≈ 1400 lines. No split.

### 4.12 `probes/lkl_quartet_host.c` (2841)

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `quartet_core` | 1–1002 | 1002 | 44 | 0 |
| `quartet_proofs_a` | 1003–1700 | 698 | 2 | 14 |
| `quartet_oom_foreign` | 1701–2631 | 931 | 11 | 12 |
| `quartet_main` | 2632–2841 | 210 | 0 | 31 |

Native-only test driven by `tests/lkl_quartet_host.py` (currently failing for an environment reason, §3.6). Split only if kept.

### 4.13 Kernel overlay files we own (safe from MNRuntime-2 per its message; confirm before touching)

`kernel/arch/lkl/kernel/ext_user/mm.c` (7506):

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `mm_lifecycle` | 1–1338 | 1338 | 44 | 0 |
| `mm_blocks` | 1339–2344 | 1006 | 2 | 7 |
| `mm_projection_ops` | 2345–3438 | 1094 | 20 | 20 |
| `mm_pte_notifier` | 3439–4277 | 839 | 2 | 18 |
| `mm_attach_reserve` | 4278–5363 | 1086 | 0 | 11 |
| `mm_reconcile` | 5364–5925 | 562 | 7 | 8 |
| `mm_fault` | 5926–7506 | 1581 | 0 | 11 |

`kernel/arch/lkl/kernel/external_tasks.c` (6781):

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `et_files_console` | 1–1178 | 1178 | 40 | 1 |
| `et_mappings` | 1179–2576 | 1398 | 0 | 9 |
| `et_handles_vfork_bind` | 2577–3252 | 676 | 15 | 10 |
| `et_syscalls_proc_clone_exit_wait` | 3253–4886 | 1634 | 2 | 17 |
| `et_stuck_signals` | 4887–5487 | 601 | 2 | 4 |
| `et_halt_fibers` | 5488–6781 | 1294 | 1 | 19 |

`kernel/arch/lkl/kernel/cpu.c` (2156):

| new file | old lines | LOC | statics it defines that others use | statics it imports |
|---|---|---|---|---|
| `cpu_acct` | 1–1070 | 1070 | 22 | 1 |
| `cpu_lease` | 1071–1544 | 474 | 4 | 9 |
| `cpu_acct_snapshots` | 1545–1860 | 316 | 1 | 14 |
| `cpu_irq_fibers` | 1861–2156 | 296 | 1 | 4 |

The kernel has no per-object build list to maintain beyond `arch/lkl/kernel/Makefile` (`obj-y`); a split is a Makefile + header change. Kernel equivalence gate: `llvm-objdump -d` of the changed `.o` files per symbol (same tool as §4.2). `LKL_PERF_LEAN` kernel archive is rebuilt by `build-mn.sh` (≈10 min).


## 5. Phase 2 plan (after Main says "go")

Priority per Main: speed first. Order: **hot-path output → dead flags/dead code → file splits**, small commits on `cleanup`, merged into `mn-runtime` frequently, each with its verification output in the commit message.

Per-commit gates:

1. `ps5/build-mn.sh` passes (kernel rebuild only when kernel files changed; otherwise the 25 s stage-only rebuild `PS5_UBUNTU_PERF=1 ps5/build-console-stages.sh` in the container, script kept in the commit message).
2. Python tests: the 45 baseline-green tests stay green (`/tmp`-style runner, recorded in the message); failing-baseline tests are not allowed to change status except by an explicit repair/delete commit.
3. *(Historical; the facts check was retired 2026-11-19.)*
4. **Equivalence gate by commit type:** hot-path/flag/dead-code commits that must not change the lean ELF: `llvm-objcopy --remove-section .note.gnu.build-id` then `cmp` against the previous commit's ELF (bit-identical, measured in §0); commits that intentionally change code (C1 getenv caching, limiter): per-function objdump diff must list only the intended functions. Splits: per-function objdump comparison with normalised targets (§4.2), all functions identical except documented `__LINE__` immediates.
5. Tool to add in the first commit: `scripts/elf-func-diff.py` (build-id-stripped compare + per-function disassembly diff). It is the one new script; it stays because the user's split rule requires it.

Sequence (timing against MNRuntime-2's in-flight M68 file list):

| step | commits | files | can start |
|---|---|---|---|
| 0 | `scripts/elf-func-diff.py`; `tests/_src.py` helper; test-runner script | scripts/, tests/ (not `mn_*.py` until hand-off) | now |
| H1 | cache `LKL_TRANSLATION_TRACE_BLOCKS` and `LKL_PROJECTION_FAIL` lookups (§1.3 #1,#2) | `worker.c` (control_wait_event, projection_failure_injected: **not** in MNRuntime-2's list but same file → ask) | after MNRuntime-2 confirms the two functions are free |
| H2 | `include/lkl_hot_trace.h`; native-only items of §1.4 under `LKL_HOT` | `worker.c`, `worker_process.c`, `control_page.c`, `runner_trampoline.c` (native arms) | after M68 hand-off |
| H3 | routine sites of §1.5; kernel `LKL_EXT_USER_DIAG_PRINTK`/`CPU_OWNER_TRACE` into the same switch | same + kernel overlay | after M68 |
| H4 | failure limiter; fork-diff default | needs Main | on approval |
| D0 | safe-zone dead code now: `ps5/` dead probes/scripts, `scripts/` (not the margin check), obsolete tests, stray `=25690`/`.config`, docs move, `AGENTS.md` sentence | ps5/, scripts/, tests/, docs | now (MNRuntime-2 says safe) |
| D1 | dead flags with no `mn` setter (§2.1 REMOVE rows), `build-console-stages.sh` options, kernel `LKL_EXT_DIAGNOSTIC`… | host/, src/, include/, kernel/ | `src/lkl/{service,kobs_drain,time_page,worker_threads}.c` and kernel overlay now; rest after M68 |
| D2 | `RUNNER_LOCAL_TRANSLATION` removal, `translation_libc.c`, `elf_loader.c`/`elf_unwind.c`, `supervisor_profile.c`, `fault_context.c`, `elf_source.c` (§3.1) | host/ | after M68 |
| D3 | unreferenced functions (§3.1 table), stale stage kinds in `runtime_stage.c` | host/, src/, ps5/stages | after M68 |
| D4 | VM-probe-suite/patch-chain removal (needs Main) | Makefile, probes/, fixtures/, patches/, scripts/probe-* | on approval |
| S1 | `service.c` (likely unnecessary after D1), `runtime_stage.c` (unnecessary after D3), kernel `ext_user/mm.c`, `external_tasks.c`, `cpu.c` | src/, ps5/, kernel/ | with MNRuntime-2's OK |
| S2 | `control_page.c`, `worker_process.c`, `worker.c` (one file per merge window, MNRuntime-2 idle on that file) | host/, src/ | after M68, then per window |
| S3 | runner-image files (`runner_trampoline.c`, `translation_worker.c`, `runner_translator.c`, `x86_decoder.c`, `translation_emit.c`) | host/ | last, with closure-check updates; may be dropped |

Each merge into `mn-runtime` is announced to MNRuntime-2 first (`write agent://MNRuntime-2`) and rebased onto its latest HEAD; I never edit a file in the M68 list until it says the ELF is handed off.

### Decisions needed from Main

1. **Hot path:** OK to (a) cache the two per-event `getenv`s, (b) add the `LKL_TRACE_HOT` single toggle (PS5 ELF bit-identical), (c) add the failure-line limiter (changes failure output volume only under bursts), (d) set `LKL_FORK_DIFF_EVERY` default to 0 in the baked PS5 config (changes a production diagnostic; removes a kernel printk + page-probe walk from the fork path)?
2. Does anyone still build **native non-lean** (`!PS5_PERF_LEAN`) and need today's output unchanged? (Proposal: yes, via `LKL_TRACE_HOT=1`.)
3. Delete the QEMU-VM/process-ABI probe suite (Makefile VM rules, `probes/`, `fixtures/*_abi.S`, `scripts/probe-*`, `artifacts/` logs) behind an `archive/qemu-vm-probe-suite` tag (§3.4)? And `patches/` (§3.2)?
4. Console/launcher product (`console_server.c`, `display_*.c`, `xterm_assets.S`, `kobs_drain.c`): keep or drop (§3.1)?
5. Tests: delete the 4 obsolete and ≈ 26 drifted tests with the code they cover, or repair? (§3.6)
6. Runner-image splits (§4.7–4.8) last or never?


## Appendix A: functions unreferenced in the PS5 link (7209 lines)

`[dead]` no callers anywhere · `[chain]` only referenced by other dropped functions · `[ifdef]` only referenced from code compiled out of the ELF · `[probe/test]` referenced only by probes/tests · `[check]` verify individually. Sorted by dropped lines.

**`host/freebsd/worker.c`** — 2325 lines in 58 functions
  `spawn_worker` 362 [dead], `freebsd_worker_census_snapshot` 195 [chain], `freebsd_worker_memory_ranges` 169 [chain], `validate_report` 141 [dead], `receive_boot_report` 97 [dead], `guest_worker_revoke_shared_aliases` 90 [dead], `guest_worker_finalize_exec_identity` 85 [dead], `guest_worker_advise` 78 [dead], `guest_worker_exit` 68 [probe/test], `native_memory_backing` 68 [dead], `census_link_slots` 60 [probe/test], `census_code_source` 56 [dead], `validate_report_header` 50 [dead], `guest_worker_begin` 49 [probe/test], `guest_worker_projection_visit` 46 [ifdef], `guest_worker_lock_all` 44 [dead], `guest_worker_sync` 36 [dead], `census_dispatch_table` 35 [probe/test], `valid_site_shape` 35 [dead], `guest_worker_trace_attribution` 32 [ifdef], `guest_worker_memory_usage` 31 [dead], `send_deadline` 31 [dead], `guest_worker_lock` 30 [dead], `census_island_alias_ranges` 27 [probe/test], `guest_worker_translation_crumb` 25 [ifdef], `valid_memory_operand` 25 [dead], `runtime_coverage` 22 [dead], `boundary_contains` 21 [probe/test], `send_exec_config` 21 [dead], `guest_worker_mincore` 20 [dead], `preserve_worker_event` 19 [dead], `guest_worker_projection_backing` 18 [dead], `guest_worker_copy_attribution` 16 [check], `guest_worker_get_exception_state` 16 [dead], `worker_native_fault_snapshot_address` 16 [dead], `guest_worker_defer_signal_exit` 15 [dead], `guest_worker_spawn_source` 15 [probe/test], `worker_memory_exact` 14 [dead], `wait_pid_timed` 13 [dead], `guest_worker_native_private_range` 12 [dead], `guest_worker_get_exec_attribution` 10 [dead], `bootstrap_stack_word` 9 [dead], `guest_worker_acct_set_kind` 9 [ifdef], `guest_worker_set_brk` 9 [dead], `guest_worker_get_brk` 8 [dead], `guest_worker_reply` 8 [dead], `guest_worker_signal_frame_enter` 8 [chain], `guest_worker_signal_frame_leave` 8 [chain], `guest_worker_spawn` 8 [probe/test], `guest_worker_acct_reply_tsc` 7 [ifdef], `guest_worker_event_published_ns` 7 [ifdef], `guest_worker_native_map_census_totals` 7 [ifdef], `guest_worker_redirect_cpu_state` 6 [check], `guest_worker_set_cpu_state` 6 [probe/test], `guest_worker_set_image_origin` 6 [ifdef], `guest_worker_shares_memory` 6 [dead], `supervisor_vm_alloc` 0 [check], `supervisor_vm_free` 0 [check]

**`host/freebsd/control_page.c`** — 1493 lines in 25 functions
  `freebsd_native_memory_census` 623 [ifdef+probe], `freebsd_control_map_code` 69 [check], `freebsd_control_copy_to_vector` 67 [check], `freebsd_control_projection_publish` 62 [ifdef], `freebsd_control_record_code_map` 58 [check], `freebsd_native_thread_census` 56 [dead], `freebsd_control_remove_translation_range` 54 [ifdef], `control_record_private_range` 48 [dead], `freebsd_control_mincore` 48 [chain], `freebsd_code_island_grow` 45 [check], `freebsd_control_translation_claim` 41 [check], `census_emit_sources` 40 [dead], `freebsd_control_translation_release` 38 [check], `freebsd_code_island_resident_bytes` 37 [ifdef], `census_tree_members` 34 [dead], `freebsd_native_tree_census` 32 [dead], `census_emit_numbered` 29 [dead], `freebsd_control_code_storage_commit` 29 [check], `freebsd_control_alias_revoke` 24 [probe/test], `control_process_code_ranges_lock` 18 [dead], `freebsd_control_copy_from_transport` 12 [dead], `control_process_code_map_lock` 10 [dead], `census_range_compare` 7 [dead], `freebsd_control_record_context_range` 6 [check], `freebsd_control_record_private_range` 6 [check]

**`host/freebsd/elf_loader.c`** — 1352 lines in 27 functions
  `decode_and_instrument` 186 [dead], `validate_sections` 151 [dead], `validate_program_headers` 129 [dead], `load_and_report` 105 [dead], `load_elf` 101 [dead], `freebsd_elf_seal_mapping` 99 [dead], `collect_instruction` 78 [dead], `freebsd_elf_source_load_and_report` 50 [ifdef], `decode_code_span` 44 [dead], `read_exact_at` 43 [dead], `load_one_segment` 37 [dead], `freebsd_elf_load_and_report` 36 [ifdef], `resolve_code_roots` 33 [dead], `exec_section_in_load` 30 [dead], `add_exec_section` 23 [dead], `receive_string` 23 [dead], `add_edge` 22 [dead], `range_in_readable_load` 21 [dead], `analyze_instruction` 20 [dead], `finalize_segment_protections` 20 [dead], `open_remote` 18 [dead], `write_all` 18 [probe/test], `compare_exec_sections` 17 [dead], `compare_sites` 17 [dead], `compare_boundaries` 13 [dead], `analyze_signal_padding` 12 [dead], `compare_roots` 6 [dead]

**`host/freebsd/translation_worker.c`** — 461 lines in 19 functions
  `freebsd_translation_worker_reimage` 86 [check], `freebsd_translation_worker_defer_fetch` 56 [dead], `freebsd_translation_worker_get_footprint` 51 [ifdef], `freebsd_translation_worker_continuation_matches` 36 [check], `freebsd_translation_worker_trace` 35 [ifdef], `freebsd_translation_worker_copy_code` 30 [dead], `freebsd_translation_worker_continuation` 29 [ifdef+probe], `freebsd_translation_worker_get_counts` 26 [ifdef+probe], `freebsd_translation_worker_private_range` 17 [check], `freebsd_translation_worker_set_reservation` 16 [check], `freebsd_translation_worker_guest_pc` 15 [ifdef], `freebsd_translation_worker_observed_continuation` 12 [check], `freebsd_translation_worker_get_bases` 11 [ifdef], `freebsd_translation_worker_cached_count` 8 [ifdef], `freebsd_translation_worker_internal` 8 [dead], `freebsd_translation_worker_set_attribution` 7 [ifdef], `freebsd_translation_worker_code_storage_used` 6 [ifdef], `freebsd_translation_worker_generation` 6 [ifdef], `freebsd_translation_worker_private_range_count` 6 [check]

**`host/freebsd/supervisor_profile.c`** — 245 lines in 7 functions
  `report_snapshot` 95 [dead], `supervisor_profile_start` 55 [probe/test], `collect_image` 27 [dead], `checkpoint_main` 24 [dead], `supervisor_profile_finish` 20 [probe/test], `compare_symbol_value` 14 [dead], `compare_symbol_samples` 10 [dead]

**`src/lkl/signal_frame.c`** — 233 lines in 6 functions
  `linux_x86_signal_deliver` 124 [probe/test], `linux_x86_rt_sigreturn` 56 [probe/test], `restore_altstack` 28 [probe/test], `preflight_range` 9 [dead], `copy_from_worker` 8 [dead], `copy_to_worker` 8 [dead]

**`host/freebsd/elf_unwind.c`** — 197 lines in 4 functions
  `freebsd_elf_unwind_ranges` 115 [chain+probe], `read_scalar` 39 [dead], `read_leb` 30 [dead], `compare_ranges` 13 [dead]

**`src/lkl/service.c`** — 157 lines in 5 functions
  `lkl_service_verify_file` 50 [check], `lkl_service_read_file` 47 [check], `lkl_service_create_token` 46 [check], `lkl_service_start` 7 [check], `lkl_service_start_with_image` 7 [probe/test]

**`host/freebsd/x86_decoder.c`** — 90 lines in 5 functions
  `freebsd_x86_decode_range` 47 [check], `freebsd_x86_cpuid_filter` 20 [probe/test], `freebsd_x86_decode_one` 10 [probe/test], `freebsd_x86_decoder_create_native_image` 8 [chain+probe], `freebsd_x86_decoder_flags` 5 [probe/test]

**`host/freebsd/translation_libc.c`** — 89 lines in 16 functions
  `libc_thread_cpu` 13 [dead], `libc_monotonic` 9 [dead], `libc_sysctl` 7 [dead], `freebsd_translation_runtime_install_libc` 5 [check], `install_libc_runtime` 5 [dead], `libc_config` 5 [dead], `libc_error_number` 5 [dead], `libc_error_stream` 5 [dead], `libc_lock` 5 [dead], `libc_stream_flush` 5 [dead], `libc_stream_lock` 5 [dead], `libc_stream_unlock` 5 [dead], `libc_stream_vprintf` 5 [dead], `libc_thread_id` 5 [dead], `libc_unlock` 5 [dead], `unlikely.libc_abort` 0 [dead]

**`src/lkl/console_bridge.c`** — 72 lines in 3 functions
  `console_native_socket_write` 26 [dead], `lkl_console_bridge_install_stdio` 25 [probe/test], `console_native_socket_read` 21 [dead]

**`src/lkl/worker_futex.c`** — 68 lines in 3 functions
  `lkl_worker_futex_syscall` 48 [dead], `lkl_worker_futex_wake` 12 [chain], `read_word` 8 [probe/test]

**`src/lkl/worker_process.c`** — 62 lines in 2 functions
  `lkl_worker_process_syscall_stalled` 57 [probe/test], `lkl_worker_process_trace_stall` 5 [dead]

**`src/lkl/netdev.c`** — 60 lines in 2 functions
  `lkl_packet_netdev_receive` 36 [dead], `lkl_packet_netdev_get_stats` 24 [probe/test]

**`src/lkl/acct.c`** — 58 lines in 2 functions
  `lkl_acct_note_cold` 43 [ifdef], `lkl_acct_note_runner_exit` 15 [dead]

**`src/lkl/elf_source.c`** — 49 lines in 4 functions
  `source_open` 22 [probe/test], `source_close` 12 [probe/test], `source_read` 8 [probe/test], `source_retain` 7 [probe/test]

**`src/lkl/worker_threads.c`** — 41 lines in 5 functions
  `robust_owner_dead` 21 [dead], `lkl_worker_thread_syscall` 11 [dead], `lkl_worker_thread_exit` 9 [dead], `copy_input` 0 [check], `copy_output` 0 [check]

**`host/freebsd/config.c`** — 34 lines in 3 functions
  `lkl_config_load_argv` 19 [probe/test], `lkl_config_status` 9 [dead], `lkl_config_path` 6 [dead]

**`src/lkl/image.c`** — 28 lines in 1 functions
  `lkl_image_unmount_device` 28 [probe/test]

**`src/lkl/procfs.c`** — 27 lines in 1 functions
  `lkl_procfs_replace` 27 [dead]

**`host/freebsd/socket_passthrough.c`** — 22 lines in 1 functions
  `lkl_socket_passthrough_get_stats` 22 [probe/test]

**`host/freebsd/translation_emit.c`** — 22 lines in 2 functions
  `freebsd_translation_relocate` 13 [probe/test], `freebsd_translation_emit` 9 [probe/test]

**`host/freebsd/translation_dispatch.c`** — 8 lines in 1 functions
  `freebsd_translation_dispatch_build` 8 [dead]

**`src/lkl/task_reactor.c`** — 6 lines in 1 functions
  `lkl_task_reactor_submit` 6 [probe/test]

**`host/freebsd/zygote_client.c`** — 5 lines in 1 functions
  `runner_zygote_pid` 5 [probe/test]

**`src/lkl/time_page.c`** — 5 lines in 1 functions
  `linux_time_page_view` 5 [dead]

**`host/freebsd/runner_printf.c`** — 0 lines in 1 functions
  `runner_shared` 0 [check]

## Appendix B: routine (non-failure) output sites active in the lean ELF, by function

- `acct.c` `acct_emit_hold_profile`: `lkl_acct_hold_max`
- `acct.c` `acct_emit_long_holds`: `lkl_acct_longholds`
- `acct.c` `lkl_acct_dump`: `lkl_acct_mn`, `lkl_acct_mn_kernel`, `lkl_acct_mn_kernel`
- `control_page.c` `freebsd_native_inherited_reservation_diagnostic`: `inherited_reservation_vmmap`
- `lkl_image_file.c` `freebsd_lkl_image_file_close`: `lkl_disk_read_attribution`
- `socket_passthrough.c` `bind_address_locked`: `hostfwd_bind_retried`
- `supervisor_profile.c` `report_snapshot`: `supervisor_profile_summary`, `supervisor_profile_self`, `supervisor_profile_inclusive_bucket`
- `supervisor_profile.c` `supervisor_profile_start`: `supervisor_profile_start`
- `worker.c` `control_island_event`: `runner_native_projection_`, `runner_jit_rx_vmmap`, `runner_jit_validate_batch`, `runner_island_linux_result`
- `worker.c` `control_resume_guest`: `translated_exec_entry_resume`
- `worker.c` `control_resume_target`: `vfork_cpu_parent_reply`, `external_user_resume`
- `worker.c` `control_wait_event`: `zygote_reap_request`, `control_range`, `translated_exec_first_event`, `control_event`, `native_fault_snapshot_code`, `control_fault_code`, `control_context_dump`, `control_fault_decoded`, `discovery_stop_timeline`, `vfork_cpu_entry_publication`, `translated_exec_first_syscall`, `guest_decode_fault`
- `worker.c` `copy_worker_memory`: `memory_copy_invalid_arguments`
- `worker.c` `deliver_preserved_event`: `pending_event_delivered`
- `worker.c` `guest_worker_clone`: `native_thread_slot_create`, `lifetime_table_clone`
- `worker.c` `guest_worker_finish_retire`: `runner_maintenance_owner_died`
- `worker.c` `guest_worker_finish_translation_relocation`: `translation_island_relocated`
- `worker.c` `guest_worker_release_sources`: `lifetime_source_release`
- `worker.c` `guest_worker_resume_syscall_fast`: `syscall_fast_resumed`
- `worker.c` `guest_worker_revoke_shared_aliases`: `lifetime_alias_revoke`
- `worker.c` `guest_worker_snapshot_native_death`: `native_owner_island_preflight_snapshot`
- `worker.c` `guest_worker_trace_attribution`: `attribution_snapshot`
- `worker.c` `guest_worker_vm_project_4k`: `external_user_projection`
- `worker.c` `lifetime_trace_native_action`: `native_runner_lifecycle`
- `worker.c` `native_request_exit`: `native_cooperative_exit`
- `worker.c` `preserve_worker_event`: `pending_event_preserved`
- `worker.c` `projection_census_report`: `external_user_mixed_census`
- `worker.c` `projection_native_map_census`: `native_foreign_arena_occupied`
- `worker.c` `release_worker`: `lifetime_table_retire`
- `worker.c` `shared_stop_for_revoke`: `native_projection_park_blocked`
- `worker.c` `spawn_external`: `external_user_spawn_reaped`
- `worker.c` `trace_control_requests`: `direct_descriptor_capacity`
- `worker.c` `trace_island_linux_result_locked`: `runner_island_range_overlap`, `runner_island_range_overlap`, `runner_island_linux_result`
- `worker.c` `trace_runner_translation_footprint`: `translation_footprint`, `translation_cluster`, `translation_cluster`
- `worker.c` `trace_worker_cpu`: `worker_cpu_profile`, `worker_switch_profile`
- `worker.c` `trace_worker_critical_path`: `generator_critical_path`, `generator_syscall_critical_path`
- `worker.c` `vm_collect_private_locked`: `lifetime_arena_collect`
- `worker.c` `vm_retire_private`: `lifetime_arena_retire`
- `worker.c` `worker_affinity_line`: `cpu_affinity`, `cpu_affinity`
- `worker.c` `worker_complete_syscall_locked`: `vfork_cpu_reply_construction`, `vfork_cpu_control_write`, `syscall_skipped`
- `worker.c` `worker_control_thread_exit`: `control_thread_exit`, `native_thread_slot_exit`, `control_thread_exit`
- `worker.c` `worker_defer_busy_island_release`: `runner_island_release_deferred`
- `worker.c` `worker_diagnostic_trace`: `ubuntu_control_diagnostic`, `ubuntu_control_kind`, `ubuntu_control_kind`, `ubuntu_control_pc`
- `worker.c` `worker_invalidation_depth_watch`: `invalidation_window_forced`
- `worker.c` `worker_log_private_overlap`: `projection_private_overlap`, `projection_private_overlap`
- `worker.c` `worker_pump_jit_validators`: `barrier_jit_validate_served`
- `worker.c` `worker_pump_skip_trace`: `barrier_pump_skip`
- `worker.c` `worker_queue_process_pause`: `synthetic_process_pause`
- `worker.c` `worker_resume_lock_bounded`: `native_projection_park_blocked`
- `worker.c` `worker_set_cpu_state`: `vfork_cpu_control_redirect`
- `worker.c` `worker_stop_slow_snapshot`: `stop_slow`
- `worker.c` `worker_trace_pending_projections`: `resume_pending_projections`
- `worker.c` `worker_vm_project_owned`: `external_user_projection_unavailable`, `journal_projection_issue`, `external_user_projection_delta`, `journal_projection_native`
- `worker.c` `worker_vm_resume_lock_impl`: `native_projection_park_blocked`
- `worker.c` `worker_wait_locked`: `pending_event_delivered`, `pending_event_delivered`
- `worker_process.c` `<file>`: `linux_process_memory`
- `worker_process.c` `bind_task`: `lkl_task_bind_diagnostic`
- `worker_process.c` `ext_bootstrap_root`: `linux_process_ext_user_bootstrap`
- `worker_process.c` `ext_prepare_stopped_state`: `native_redirect_snapshot`
- `worker_process.c` `ext_project_native_fault`: `native_projection_linux_state`
- `worker_process.c` `ext_reconcile_dead_endpoint`: `linux_process_native_endpoint_reconciled`
- `worker_process.c` `ext_release_vfork_parent`: `linux_process_vfork_release_deferred`
- `worker_process.c` `ext_run_job_body`: `linux_process_ext_user_interrupt_retry`, `vfork_cpu_ext_result`, `vfork_cpu_ext_publish`
- `worker_process.c` `ext_trace_bootstrap_step`: `linux_process_ext_user_bootstrap_step`
- `worker_process.c` `fiber_bootstrap_complete_owner`: `linux_process_ext_user_bootstrap`
- `worker_process.c` `fiber_drain_owner`: `fiber_busy_origin`
- `worker_process.c` `fiber_shutdown_retain_references`: `fiber_shutdown_root_native_retire`, `fiber_shutdown_retain_references`, `fiber_shutdown_detach_retry`
- `worker_process.c` `finish_defer_trace_blockers`: `finish_defer_blocker`
- `worker_process.c` `kernel_driver`: `driver_priority`
- `worker_process.c` `kill_escalation_scan`: `kill_escalation`
- `worker_process.c` `lkl_worker_process_run`: `linux_process_ext_user`, `all10_boot`, `m6_inline_wait_busy`, `linux_process_runtime_stop_cause`, `linux_process_runtime_stop_cause`, `linux_process_runtime_stop`, `linux_process_wait_cancel`, `linux_process_pid1_mm_release_begin`, `linux_process_pid1_mm_release`, `linux_process_handle_cleanup`
- `worker_process.c` `reclaim_reaped_images`: `linux_process_resources_reclaimed`
- `worker_process.c` `release_reaped_process`: `lkl_task_release`, `lkl_task_release`
- `worker_process.c` `shutdown_release_vfork_parent`: `linux_process_vfork_shutdown_release`
- `worker_process.c` `trace_boot_acct`: `all10_boot_acct`
- `worker_process.c` `trace_boot_once`: `all10_boot`
- `worker_process.c` `trace_guest_task_census`: `guest_task_census_begin`, `guest_task_census`
- `worker_process.c` `trace_native_fault_snapshot`: `native_fault_snapshot`, `native_fault_snapshot_page`, `native_fault_snapshot_unbind`
- `worker_process.c` `trace_reclaim_gates`: `linux_process_reclaim_gates`, `owner_loop`, `kernel_uaccess_guard`, `kernel_fault_profile`, `kernel_native_ready_profile`, `native_project_profile`, `ext_other_site`, `priority_profile`, `lease_blocked_site`, `spin_profile`, `event_census`, `projection_release_profile`
- `worker_process.c` `trace_sched_profile`: `lkl_sched_profile`
- `worker_process.c` `worker_pool_stop`: `worker_pool_profile`
- `zygote_client.c` `runner_zygote_preinit`: `zygote_sigtramp_diagnostic`
- `zygote_client.c` `runner_zygote_reap`: `zygote_wait4_result`
- `zygote_client.c` `shutdown_zygote`: `zygote_died`
- `zygote_client.c` `sigbase_read_supervisor`: `sigbase_pid_check`

## Phase 2 status

Landed on `cleanup` (base `4114500d`), each verified with `scripts/elf-func-diff.py` (build-id-stripped compare + per-function objdump diff), the non-lean `-fsyntax-only` check and the 44 baseline-green tests:

* `b9515fba` H1: per-event `getenv` lookups cached (`control_wait_event`, `projection_failure_injected`).
* `9b63515b` H2: `include/lkl_hot_trace.h` / `LKL_TRACE_HOT=1`; island-occupants census, island capacity trace, deferred-fetch trace and the native fault-cost stamp are behind it. Console ELF: only `__LINE__` immediates differ.
* H3: no change needed. Re-reading the lean ELF's routine sites showed they are already guarded by per-worker/per-runtime booleans, and `ext_trace_bootstrap_step` is a failure line (table row 6 corrected).
* `9cad96d8` H4: per-site failure-line limiter (`include/lkl_line_limit.h`) on `native_exit_abort_origin` and `linux_process_contained_error`; baked console config no longer sets `LKL_FORK_DIFF_EVERY`.

* `e1e0e21a`/`11d99dde`/`e333edea`: tests deleted (40 py + 6 C), dead mode flags removed from the files outside MNRuntime-2's window (-2.4k lines), `runtime_stage.c` reduced to the ubuntu-init stage (2038 -> 1159 lines). All checked with `scripts/elf-func-diff.py` (function bodies identical except `__LINE__`).

### Phase 2, second round: file splits (method change)

A real multi-translation-unit split was tried first on `control_page.c` (5k lines, 34 file-scope statics used across the parts) and de-inlined ~50 hot-path functions (`elf-func-diff`: 49 bodies changed), so it was dropped. Large files are instead cut into consecutive **pieces that the main `.c` `#include`s in place** (`*.inc`): the compiler sees the same text in the same order, so function bodies are identical (`elf-func-diff`: 0 changed; only `__LINE__` immediates and string-pool label numbers differ), nothing becomes non-static, and the runner-image objects keep their names (closure checker, `payload.ld` untouched). Cuts are at function boundaries outside any `#if`; the expanded text is verified equal to the original (`~/verify_unity.py`: modulo blank lines and generated markers).

Done: `control_page.c`, `translation_emit.c`, `elf_loader.c`, `x86_decoder.c`, `probes/lkl_quartet_host.c`, kernel `ext_user/mm.c`, `external_tasks.c`, `cpu.c`. Plans for the rest are ready and validated on copies (`~/plans/{worker,worker_process,runner_trampoline,translation_worker,runner_translator}.json`); each runs in about a second once its owner hands the file over.

Mechanics for contributors: new code goes into the piece that holds its neighbours; tests that assert on a split file read it through `tests/_src.read_source()`; `ps5/live/facts_check.py` scans `*.inc` and credits the hits to the including `.c`, so per-file allowances are unchanged. *(Retired 2026-11-19: `ps5/live/facts_check.py` and its gate were removed with the legacy supervisor runtime; this item is historical.)*

### Phase 2 final state

Applied: dead-flag/`RUNNER_LOCAL_TRANSLATION=1` pass over every remaining file (-3.0k lines in worker.c/worker_process.c/headers) and the splits of `worker.c` (19 pieces), `worker_process.c` (12), `translation_worker.c` (7), `runner_translator.c` (5), on top of the earlier ones. Native-dead library files removed (`elf_source`, `signal_frame`, `worker_futex`, `worker_threads`), verified by a native-config gc-sections relink and by PerfLane2's native build and boot. Not done: `translation_libc.c` (still referenced from `elf_loader` and probes), `patches/lkl` (kept by decision), runner-image multi-object splits (not needed, the unity pieces keep object names).
