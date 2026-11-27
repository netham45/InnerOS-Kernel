# Dual-path inventory (knob -> sides -> why off -> A/B/C)

Reference = the M132 PS5 build: `build/mn.mk` (PS5_PERF_LEAN=1, PS5_UBUNTU_LIVE=1, RUNNER_LOCAL_TRANSLATION=1, RUNNER_MAP_GATE=1,
R57N/R57Q=0) plus the stage config baked in `ps5/stages/runtime_stage.c`
(`LKL_MN_INLINE=1 LKL_RUNNER_NOTIFY=1 PS5_DEFER_EXIT_MM_RELEASE=1 LKL_TRANSLATE_AHEAD=4 LKL_PINGPONG=1 LKL_PINGPONG_PAIRS=.. LKL_PS5_CLOCKS=1 LKL_SDK_TRACE_ALL=1`).
Scope rule (Main/user): only dual *logic* paths go; diagnostic logging/capture flags and value tunables stay.

A = dead/obsolete: delete the other side.  B = off but nearer to what we want: keep, note blocker/owner.  C = unclear / owned elsewhere: keep, listed.

## A: removed (kept path = the PS5 one)

| knob | other side that goes | why it is dead |
|---|---|---|
| `LKL_MN_INLINE` / `inline_fibers` / `PS5_MN_INLINE` (-D in native-mn-proof.mk, no reader) | thread-per-process runtime (one host thread per guest process, per-process worker threads, no fiber bind) ~ 140 `inline_fibers` branches in `worker_process*.inc` | pre-M:N model; set =1 by the stage config and by every M:N run since M16 import (2a772966) |
| `LKL_NOTIFY_REACTOR` | reactor-thread delivery of runner notifications (`notify_inline=false`) | A/B switch added with owner-drained notify (e4eb578e); stage never sets it |
| `LKL_RUNNER_NOTIFY` | runners without a notify arena (no identity, `freebsd_notify_register` returns 0) | stage sets =1; owner-drained notify is the only delivery |
| `PS5_DEFER_EXIT_MM_RELEASE` | immediate projection release at exit | stage sets =1 |
| `RUNNER_MAP_GATE` / `TC_GATE_ONLY` / native `LKL_MAP_GATE` | JIT_VALIDATE holding the guest-map lock across the round trip | mn.mk sets =1 |
| `RUNNER_JIT_VALIDATE_BATCH` (=1 constant) | per-page validate round trips | constant 1 |
| `SUPERVISOR_TRANSLATION` (=0) and `RUNNER_LOCAL_TRANSLATION` (=1) | supervisor-side translator arms (`worker_projection/resume/lifecycle/translation`); `translation_libc.c` stays (the ELF loader analysis installs it) | constants; supervisor never translates |
| `LKL_RUNNER_ASYNC_COMMAND` (=0) | declarations in `lkl_worker_process.h` with no definition anywhere | dead |
| `PS5_UBUNTU_LIVE` | 432 s hard-guard terminal timeout in `runtime_stage.c` | mn.mk sets =1 |
| `FREEBSD_TRANSLATION_DIRECT_LINK` (-D=0 in two Makefile probe targets), `LKL_NO_DIRECT_LINK` | no direct block links | A/B from the D5 loader bisect (9e074f36); direct links shipped; stage never sets it |
| `RUNNER_NO_TIME_FASTCALL` (native -D) | clock calls routed to the supervisor | one-off native experiment |
| `LKL_TRANSLATE_AHEAD` | env parse (0 = off) | stage sets 4; value becomes a constant |

## B: disabled but worth finishing (NOT removed)

| knob | what each side does | why off | missing | owner |
|---|---|---|---|---|
| `RUNNER_BIRTH_VMMAP_REPORT` (=0) | on: runner reports its own VMMAP at birth, supervisor skips the per-birth kern.proc VMMAP query (`worker_memory.inc` `use_report && birth_vmmap_valid`); off: runner sends an empty overflow report, supervisor runs the logged kern.proc fallback | b08a7619: native forced-16K 17 reported vs 23 enumerated ranges (runner maps translator heap windows after the birth report) | the runner collector was deleted (7cc3c510); needs a snapshot taken after heap-window init and the equality check (c2502c22 harness) | runtime lane (MNRuntime-2); consumer side kept intact |
| `LKL_FORK_HOT_PREFETCH` (kernel patch 0340, default 0) | on: forked child's attach projects up to N hot text quartets the parent committed natively; off: demand faults | parked as a default-off speed experiment (df3157c0/0cf436e4); no PS5 run recorded in README/KNOWN_FACTS | measurement | PerfLane2 |
| `LKL_READAHEAD_KB` | on: sets `/sys/block/vda/queue/read_ahead_kb`; off: kernel default | optional knob, "default unchanged" (f764b826); no measurement recorded | measurement | PerfLane2 |

## C: unclear / owned by another lane (NOT removed)

| knob | note | owner |
|---|---|---|
| `LKL_PINGPONG`, `LKL_PINGPONG_PAIRS` (stage sets) | startup CPU wake measurement, log-only | CpuPlacement2 decides with the placement merge |
| `PS5_SUPERVISOR_PRIO` (-D, default off) | FIFO priority experiment (c1a57553, one PS5 run in README 23215) | CpuPlacement2 (`worker_fault_priority.inc`) |
| `LKL_RUNNER_NICE`, `LKL_KILL_ESCALATE_S`, `LKL_FAULT_STORM_N/S`, `LKL_FOREIGN_ARENA_MIB`, `LKL_FOREIGN_ARENA_NEGATIVE_CONTROL` | numeric tunables / test controls, not alternate logic | left |
| `LKL_FORCE_PRIVATE_CODE_COPY`, `LKL_FORCE_GRANULE`, `PS5_PROFILE`, `PS5_M18_NATIVE_PROOF`, `PS5_STRICT16K_BACKEND` | make a 4 KiB native host behave like the PS5; the native test rig depends on them | left |
| `PS5_PERF_LEAN` (44 `#if/#else` forks) | compiles diagnostics out. Behavioural sites on the non-lean side: kern.proc VMMAP query (`worker_memapi.inc`), kern.proc census on failure (`control_census.inc`), `runner_translator_publish_counts` | left (diagnostic switch); no PS5 consequence |
| kernel `CONFIG_LKL_EXT_USER` (267 `#ifdef`) | Kconfig gate around the overlay in shared kernel files; every shipped config sets it | left |
| `LKL_CONTINUE_AFTER_SERVICE_PROOF`, `LKL_PROCESS_TIMELINE*`, `LKL_ACCT_*`, `LKL_*_ATTRIBUTION`, `LKL_*_PROFILE`, `PS5_HOTPATH`, `PS5_XLATE_*`, `PS5_JIT_PROFILE`, `PS5_R57N/Q`, `PS5_DIAG_*` | diagnostics (stay, not listed further) | n/a |

## Final state (cleanup branch)

All A rows above are removed; see `git log` for per-knob commits. LKL_MN_INLINE=0 (thread-per-process runtime), the console_server BusyBox stage and the probes/scripts/fixtures that
only it drove are deleted (user ruling A). CONFIG_LKL_EXT_USER and the kernel's KUnit/fuzz/non-POSIX host forks are collapsed to the shipped config; kernel/.delete lists upstream
tools/lkl files never built. B/C rows are unchanged. Known leftover: start_driver() still creates one idle pthread per guest process (kernel_driver serves only the contained-fault
snapshot) - a candidate for a one-shot thread.
