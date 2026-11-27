# Hot-path review plan: where BusyBox (then Ubuntu) boot time goes on the `fc979ca` runtime

Status: plan only. No fixes are made before the user approves the ranked list in §6 (P4).
Runtime under review: `fc979ca` (HEAD `6e876e7` restores it). All anchors below are `file:line function` from `git show fc979ca:<path>`. LKL anchors refer to the patch files that create them.

Two questions:
- **Q1.** Where do the 5.0–5.4 guest seconds of a BusyBox boot go? Answer by subsystem, by function, and on the critical path.
- **Q2.** Why does the same runtime take ~5.0–5.4 s today when it took 3.60–3.66 s on 10-22?

## 1. What the existing artifacts already show

These are findings from logs that are already committed. No new run went into them.

| # | Fact | Source |
|---|---|---|
| F1 | The 10-22 reference run `20261022T190016Z-xl4x9c-busybox-init` (ELF `9ad8d177…`, 200,046,576 B, reboot 3.6195 s) has the **RLT=1 log signature**: 518 `translation_fetch_fault_classification` lines, no `translation_counts`. Today's RLT=1 run `20261025T191029Z` has the same signature (518 lines). Today's RLT=0 run has none. | the three `04-payload-log.stdout` files |
| F2 | The workload is the same. 10-22 vs today RLT=1: `control_requests` 1590 vs 1593, `page_fetch_callbacks` 973 vs 974, forks/execs 8/10 in both, 0 pins. Same work at a higher cost per operation. | `persistent_shared_alias_counts`, `linux_process_runtime_stop` |
| F3 | The slowdown is not uniform. Segments where a guest process is running (child→exit) are **1.5–2.6× slower**, up to 7× on one short exec. Fixed waits are **unchanged (0.9–1.06×)**: each exit→`native_runner_lifecycle` is ~87–100 ms on both days, the ~1.05 s `sleep`-like segment is 1.16×, and shutdown is 1.05×. | segment diff of the lifecycle events in the two logs (BEGIN-relative ms) |
| F4 | The native and guest clocks agree on both days. BEGIN→EXIT minus guest reboot time is 0.072 s on 10-22 and 0.093 s today. The guest clock is not lying; the slowdown is real wall time. | receipts `1f3d9a1`, `f40ba60`, 10-22 manifest |
| F5 | Payload-log `[ms]` stamps are taken when the forwarder forwards a line, not when the event happens. `external_user_runner_ready.observed_ns` lags its stamp by 0–9 ms, with one 70–94 ms outlier per run. Coarse segments are usable. Per-event timing must be stamped at the source. | same logs |
| F6 | **The 10-22 ELF bytes were not retained.** `artifacts/ps5/20261022T190000Z-xlate4/gates-x9c/` holds only logs. "Identical .text" therefore cannot be byte-checked against the run that measured 3.6 s. The 304-byte size difference from today's RLT=1 ELF (200,046,272 B) is unexplained. **Retained 10-22 bytes do exist:** `build/bench-sweep/stage/busybox-init-1221.elf` (`99e8a611…`, 492c7aa+XlateMove8 diff, built 10-22 18:21Z) and its bench copy `lklfb-bench-busybox-init.elf` (`71083d9b…`), which has 10-22 per-op results in `BENCH_SWEEP.md`. | `find`, `BENCH_SWEEP.md:33-38` |
| F7 | Translation is small at `fc979ca`. The RLT=0 run today sums `translation_wall_ns` = 88 ms (record cache 35,131 hits / 4,918 misses). The later cache-off `20989b7` measured 925 ms. | `translation_counts` lines; `a29cb4c` |
| F8 | Known structural costs, measured on older trees: two dispatcher round trips per guarded memory instruction (~72 ns each, `PURE_USER_SLOWDOWN.md`); forwarder pacing of one line per ≥1 ms with an unbuffered trace pipe (`W0_TRIAGE.md:143`); 100 ms owner/doorbell bounds (`worker_process.c:57,62`). | docs cited |

The working hypothesis for Q2 from F2+F3: the extra time scales with **CPU-bound or handoff-bound work** and not with timers. This points to console-side CPU throughput, contention, or wake latency, or to a build difference that F6 cannot exclude. P2 and the checks in §5 decide between these.

## 2. Subsystem inventory: every hot-path subsystem with its anchors

Each row is one attribution bucket group (`HP_<id>`). The lane says whose time it is: **G** guest/runner, **S** supervisor thread, **K** LKL kernel (holding the LKL CPU), **W** blocked wait, **N** native PS5 kernel call.

### A. Guest syscall entry and transport
| id | subsystem | anchors | lane |
|---|---|---|---|
| A1 | Dispatcher stops (syscall, pause, discovery, fxstate, shared pre/post) | `translation_dispatch.S` `.Lsyscall`:1211, `.Lpause`:1248, `.Ldiscovery`:1202, `.Lshared_pre`:1227, `.Lrestore`:1323 | G |
| A2 | Runner service loop and park/publish | `runner_trampoline.c:3310 service_loop`, `3242 local_enter`, `3225 local_park`, `3941 publish_event`, `3964 runner_trampoline_park`, `1997 runner_wake`, `1963 raw_umtx`, `2208 fill_translation_event`, `2413 execute_memory`, `2291 copy_with_recovery`, `826 runner_trampoline_time_fastcall` | G/N |
| A3 | Control-page protocol | `control_page.c:586 wait_state` (spin `RUNNER_CONTROL_SPIN_LIMIT`=256, `control_page.h:45`, then `UMTX_OP_WAIT_UINT`), `539 control_wake`, `973 freebsd_control_wait_event`, `1040 …await_change`, `1079 …kick`, `1249 enqueue_request`, `1288 publish_requests`, `1458 finish_slot`, `2810 control_resume_unlocked`, `1482 copy_memory_unlocked`, `1782 freebsd_control_memory` | S/W |
| A4 | Doorbell, per-process driver, event owner | `worker_process.c:3163 kernel_driver`, `3149 doorbell_arm`, `3137 doorbell_kick_locked`, `worker.c:5179 guest_worker_event_await`, `process_events.c:42/57 …post/…wait` (kqueue+pipe), owner sweep in `worker_process.c:5330 lkl_worker_process_run` (~5480–5660), `4596 handle_event`, `4614 handle_event_service`, `2495 ext_run_job`, `4441 ext_finish_job`, `4568 finish_job` | S/W |
| A5 | Supervisor worker resume/complete | `worker.c:6027 control_wait_event`, `4931 worker_wait_locked`, `5114 guest_worker_wait`, `7248 worker_resume_locked`, `7380 worker_resume_lkl_handoff_locked`, `7668 worker_complete_syscall_locked`, `7839 guest_worker_resume_syscall_fast` / `worker_process.c:4350 ext_resume_syscall_fast`, `5316 control_resume_target`, `7139 worker_set_cpu_state`, `7032/7057 …get/set_xstate`, `5240/5265 worker_export/import_registers` | S |
| A6 | LKL entry | `lkl_ext_user_syscall`, `lkl_ext_run(_guarded)`, `lkl_ext_invoke`, `lkl_ext_user_resume` (`patches/lkl/0100` → `arch/lkl/kernel/ext_user/entry.c`); `lkl_ext_user_do_signal`/`exit_to_user` (`…/signal.c`); `lkl_ext_user_post_syscall` (`…/process.c`); bind/unbind `worker_process.c:2035 bind_task`, `2062 bind_process`, `2094 unbind_process` (`0002`/`0010` external tasks) | K |

### B. LKL kernel work
| id | subsystem | anchors | lane |
|---|---|---|---|
| B1 | LKL CPU lock and handoff | `arch/lkl/kernel/cpu.c lkl_cpu_get/put`, `__cpu_try_get_lock` (`0174`); `service.c:360 service_cpu_acquire`, `372 service_sem_down`, `421/428 lkl_service_cpu_wait_begin/end` | K/W |
| B2 | Host threads, semaphores, timer | `tools/lkl/lib/posix-host.c sem_up/sem_down`, `lkl_thread_wrapper`, `freebsd_timer_thread`, `timer_set_oneshot` (`0005`, `0110`); `arch/lkl/kernel/threads.c`, `time.c` (`0125`) | K/W |
| B3 | VFS/ext4/block I/O | `lkl_image_file.c:306/345/380 freebsd_lkl_image_file_read/write/flush` (existing `image_profile_*` under `LKL_DISK_ATTRIBUTION`), `src/lkl/image.c` | K/N |
| B4 | Futex and thread syscalls | `src/lkl/worker_futex.c:115 lkl_worker_futex_wake`, `33 futex_wait_can_precheck`; `worker_threads.c:50 scheduler_syscall` | K |
| B5 | Time | `src/lkl/time_page.c:206 linux_time_page_refresh`, `131 sample_clock`; PS5 cmdline `vdso=0`, so every clock read is a full syscall (count them) | K |
| B6 | procfs reflection at exec/fork | `src/lkl/procfs.c lkl_procfs_attach` | K |
| B7 | Per-syscall LKL dispatch time | the `lkl_ext_user_syscall` call site in `ext_run_job` (top syscalls by time per process) | K |

### C. Memory
| id | subsystem | anchors | lane |
|---|---|---|---|
| C1 | Page/instruction fetch, fetch faults | `worker.c:9451 translation_fetch`, `9416 translation_fetch_immutable`, `2681 translation_fetch_fault`, `5855 control_fetch_fault_event`; `worker_process.c:832 instruction_fetch_service`, `903 ext_instruction_fetch` | S/K |
| C2 | Projection | `worker.c:15044 guest_worker_vm_project`, `14805 …_4k`, `14771 projection_native_operation_4k`; `control_page.c:2649 …enqueue_unlocked`, `2724 …flush_unlocked`, `2541 freebsd_control_projection_publish`; runner `2547 execute_projection_queue`; `worker.c:3816 projection_service_start` (thread); LKL `lkl_ext_user_pte_update/pte_clear/tlb_flush/flush_projection/project_fault_page/page_fault` (`ext_user/mm.c`, `0100`/`0101`/`0140`–`0147`) | S/K/G |
| C3 | Invalidation | `worker.c:9924 vm_invalidate`, `9902 runner_translation_invalidate`, `10728 defer_projection_invalidation`, `15707 guest_worker_translation_invalidate_end`; `worker_process.c:2122/2158 invalidation_dispatch_pending/complete_invalidation_dispatch`; `translation_worker.c:6607 publish_invalidation_batch` | S |
| C4 | MIXED/shared access, pins, scratch | `worker.c:17336 guest_worker_shared_access`, `12790 shared_pin_access`, `17750–18147 projection_scratch_*`, `11790–12188 native_mixed_*`, `12535 worker_vm_resume_lock` (1 ms `poll` retry at 12567); `worker_process.c:3125 ext_handle_shared_event`, `2893 ext_complete_shared_access` | S/W |
| C5 | mm syscalls | `worker.c:15987 guest_worker_map`, `16240 …unmap`, `16325 …protect`, `16620 …remap`, `16734 …advise`, `13179 runtime_commit`, `8338 guest_worker_set_brk` | S/N |
| C6 | Private ranges | `worker.c:9652/9724 vm_collect_private(_locked)`, `9741 vm_drain_private_releases`, `9843 vm_retire_private`; `control_page.c:1941 control_record_private_range`, `1914 freebsd_control_record_code_map` | S |
| C7 | Guest memory copy in/out | `worker.c:9063 copy_worker_memory`, `9211/9219 guest_worker_copy_from/to`, `8934 shared_copy_page`; `control_page.c:1595/1603 freebsd_control_copy_from/to`; LKL `lkl_ext_user_copy_from_mm/to_mm` (`ext_user/uaccess.c`) | S/N |

### D. Process lifecycle
| id | subsystem | anchors | lane |
|---|---|---|---|
| D1 | Fork/clone | `worker.c:10872 guest_worker_clone` (`usleep(100)` slot wait at 11232), `11470 vfork_sync_parent`; `control_page.c:2150 freebsd_control_fork`, `2125 send_fork_descriptors`, `2077 freebsd_control_page_clone`; runner `3068 fork_child_enter`, `2778 receive_fork_descriptors`; LKL `kernel/fork.c`, `lkl_ext_user_copy_thread`/`defer_child_start` (`ext_user/process.c`); `worker_process.c:4084 ext_finish_child` | S/K/N |
| D2 | Zygote and worker pool | `zygote_client.c:541 runner_zygote_spawn`, `475 send_start`, `435 receive_spawn_reply` (existing `LKL_ZYGOTE_LOCK_PROFILE`); `runner_zygote.c:709 runner_zygote_serve`, `638 spawn_idle_child`, `554 map_and_enter`; `worker_process.c:500 worker_pool_replenish`, `565 worker_pool_claim` (capacity 4); `worker.c:3497 spawn_worker`, `3398 receive_boot_report` | S/N |
| D3 | Exec/reimage | `worker_process.c:3933 ext_finish_exec`; `worker.c:13510 guest_worker_reimage`, `4407 guest_worker_finalize_exec_identity`; `control_page.c:2034 freebsd_control_reimage`; `translation_worker.c:2442 freebsd_translation_worker_reimage`; `elf_loader.c`; LKL `lkl_ext_user_exec` (`ext_user/process.c`, `0150` exec-inplace) | S/K |
| D4 | Thread create | `control_page.c:2237 freebsd_control_thread_create`; `worker.c:11385 guest_worker_spawn_external_thread`; runner `2907 create_native_thread`, `2868 runner_trampoline_thread_main` | S/N |
| D5 | Exit, reap, retire, reclaim | `worker.c:8008 guest_worker_exit`, `8168/8291 guest_worker_retire/finish_retire` (`usleep(1000)` reap loop at 8215), exit-wait `usleep(1000)` loops at 6108/6147, `10826 native_reap_children`, `1933 wait_process_exit_deadline`; `worker_process.c:4258 ext_finish_exit`, `317 retirement_reaper` (thread), `300 release_projection_pin` (1 ms `nanosleep`), `3575 reclaim_reaped_images`, `2347 ext_sweep_reaped`, ~6012 reap loop (1 ms `nanosleep`); `zygote_client.c:711 runner_zygote_reap`; `control_page.c:2916 freebsd_control_thread_exit`; 100 ms `OWNER_IDLE_WAIT_MS`/`DOORBELL_AWAIT_MS` (`worker_process.c:57,62`); LKL `lkl_ext_user_post_exit`, `kernel/exit.c` | S/W |

### E. Translation and dispatch
| id | subsystem | anchors | lane |
|---|---|---|---|
| E1 | Decode | `x86_decoder.c:1742 decode_instruction`, `1919/1893/1930 freebsd_x86_decode_one(_bounded)/…_range`, `1621 cache_store` | S or G |
| E2 | Emit/relocate | `translation_emit.c:1898 freebsd_translation_emit`, `1009 emit_guarded_copy`, `816/859 emit_memory_entry/post_stub`, `1635 freebsd_translation_relocate` | S or G |
| E3 | Supervisor translation worker (RLT=0) | `translation_worker.c:5116 freebsd_translation_worker_resolve`, `5021 …resolve_body`, `3383 publish_code_batch`, `3710 install_page_image`, `3587 page_image_cache_lookup`, `1248/1437 record_cache_load/store`, `4204 authenticate_source_page` (SHA-256 `735 sha256_transform`), `6169 flush_code_storage`, `2078 ensure_code_storage`, `3460 grow_dispatch_table`; `worker.c:10204/10358 translation_transfer(_batch)`, `10433 translation_code_map` | S |
| E4 | Runner-local translation (RLT=1) | `runner_translator.c:847 runner_translator_install`, `rt_*` heap and ranges (`rt_shared_ranges` = whole user domain); runner `1718 runner_trampoline_local_code_map`, `1822 …local_code_forget`, `4047 runner_trampoline_island_request`, `1636 map_code_island`, `1435 map_private_code_island`; `control_page.c:2860 freebsd_control_island_reply` | G/N |
| E5 | Translated-code execution (guards, lookups) | `translation_dispatch.S .Lmemory_guard`:225, `.Lcheck_memory`:622 (range loops 660/682), `.Lcheck_resident`:733, `.Llookup/.Lprobe`:1123/1161; counters `TRANSLATION_CONTEXT_GUARDED_INSTRUCTIONS/RANGE_ITERATIONS/HITS/MISSES` (`translation.h:26-63`) | G |
| E6 | Local caches | decoder cache; record cache (`LKL_TRANSLATION_RECORD_CACHE`); page-image cache; source-identity cache; `2275/2306 take_recycled_worker/recycle_worker` | S/G |

### F. Supervisor threads (each one gets a lane in the table)
F1 event owner (`lkl_worker_process_run` loop). F2 `kernel_driver` ×N. F3 `retirement_reaper`. F4 worker-pool replenish. F5 projection service. F6 LKL host threads (timer, kernel threads). F7 log forwarder (`runtime_stage.c:230 forward_logs`). F8 `hard_watchdog`/`watchdog_census_line` (`runtime_stage.c:316/302`). F9 ps5log TCP server (`ps5/probes/ps5log.c serve`). F10 zygote process (`runner_zygote_serve`). F11 console/display/socket threads (`console_server.c`, `socket_passthrough.c:1023 event_thread`), if they run in the BusyBox stage at all; P1 confirms by thread census.

### G. Logging, trace, collector
| id | subsystem | anchors |
|---|---|---|
| G1 | Trace writers block on a full pipe (unbuffered `FILE`) | `runtime_stage.c` main: `pipe`, `fdopen`, `setvbuf(trace, NULL, _IONBF, 0)`, `freebsd_control_set_diagnostics(trace)` |
| G2 | Forwarder pacing | `runtime_stage.c:230 forward_logs`: `ps5log` + `ps5log_flush_wait(1)` per line, which is `nanosleep(1 ms)` when backpressure is off (`ps5/probes/ps5log.c` `ps5log_flush_wait`) |
| G3 | Plain-build diagnostics that do real work | `worker_process.c:924 trace_translation_fetch_fault` (×518 in RLT=1; up to 2 extra LKL/projection queries each), `linux_native_range_reserved` ×152, `control_thread_identity` ×28, `translation_island_reserved`, `code_storage_usage`, per-worker counts at retire |
| G4 | Collector | host `ps5/run-probe.py`. It only matters if the ring overflows (256 lines, 1,024 B) |

### H. Everything else found
H1 stage bootstrap before the first runner (176/204 ms on 10-22/today): `service.c:597 lkl_service_start_common`, image open, `zygote_client.c:105 runner_zygote_preinit`, `worker_process.c:546 worker_pool_start`, `5067 ext_bootstrap_root`. H2 shutdown (`runtime_stop`→EXIT ≈ 220 ms). H3 signal frames: `worker_process.c:2369 ext_refresh_signal_frame` (1 ms `nanosleep` retries), `src/lkl/signal_frame.c`. H4 native PS5 kernel cost per call (umtx, mmap/mprotect, thr_new, pipe, kevent): measured by the fingerprint in §4. H5 existing opt-in profilers that **must stay off**: `LKL_PROFILE_LEDGER` (changes dispatcher `.text` and uses `SIGPROF`/`setitimer`, `runner_trampoline.c:3050 start_profile_timer`), `LKL_SUPERVISOR_CPU_PROFILE`, and `LKL_PROCESS_COST` (the W0 overhead source).

## 3. Measurement method (signal-free, cheap, emitted once)

**Clock.** Use `lfence; rdtsc`: `runner_read_tsc` (`runner_trampoline.c:494`) on the runner side, the same inline helper on the supervisor side. Read `machdep.tsc_freq` once. At start and at stop, emit one TSC↔`CLOCK_MONOTONIC` pair to prove the conversion. Translated code gets no clock reads; it uses the existing dispatcher counters only. Nothing in this plan uses signals, `setitimer`, or periodic loops.

**Ledger.** One compile-time switch, `PS5_HOTPATH=1`, which is off in normal builds and adds no `.text` when off. It provides a macro pair `HP_BEGIN(id)` / `HP_END(id)`.
- Each thread has a scope stack (depth ≤ 8). On end: `incl += t1 − t0`, `self += incl − children`, `count++`, `max = max(max, incl)`.
- Buckets are leaf-classed as **CPU** or **WAIT**. Every umtx wait, condvar wait, kevent, `poll`/`usleep`/`nanosleep` loop, and trace-pipe write is WAIT. Self time therefore never double-counts nested time, and blocked time is never confused with work.
- Accounts are stored in three places:
  - per guest process, in `struct process`;
  - per runner, in a new tail area of `struct runner_control_page`, guarded by `_Static_assert`s next to the existing offset asserts at `control_page.h:1043`;
  - per supervisor-thread lane, globally.
- Writes are single-writer relaxed atomics. There are no mutexes; the existing `timeline_set_stage` takes `process->lock` and is not reused.

**Reuse, don't duplicate.** These existing timestamps and counters already sit on the right path. P1 accumulates them into ledger buckets instead of their sample buffers:
- the `runner_control_latency_record` / `runner_control_event` stage stamps (`control_page.h:616`: `published_ns`, `claimed_ns`, `dispatch_*`, `lkl_acquired_ns`, `syscall_entered/exited_ns`, `projection_flushed_ns`, …);
- the `runner_control_profile` counters (spin checks, umtx waits/wakes);
- the `runner_control_rusage` record (user/system ns, voluntary/involuntary switches);
- the dispatcher counters.

**Trace-write cost (G1/G2).** Wrap the stage's trace `FILE` with `funopen` so that each `write(2)` into the pipe is timed into a WAIT bucket for the calling lane. This is one change in `runtime_stage.c`. Also stamp the forwarder's per-line `ps5log_flush_wait(1)` actual duration (count, total, max).

**Emission.** Nothing is printed on the hot path.
- At process retire, one `HP1` line per process, split into `part=i/n` only if needed. Each line is ≤ 1,000 bytes, below the 1,024-byte ps5log line. Line shape: `pid, native_worker, exec#, lifecycle stamps, then nonzero buckets as id:count:self_us:incl_us:max_us, top 8 Linux syscalls by LKL time`.
- At `runtime_stop`, one `HP1_LANE` line per supervisor lane and one `HP1_ENV` line (§4).
- One `HP1_LEGEND` (id→`file:function`) at start, split across lines ≤ 1,000 B.
- BusyBox should add ~40 lines to today's ~1,050.

**Overhead.** The table reports its own estimated overhead: `scopes × 2 × measured rdtsc cost`, with rdtsc cost taken from §4. No separate overhead run.

**Whole-boot critical path (no double counting of nested or parallel waits).**
- Per process, the ledger stores source-stamped lifecycle times in fixed fields: `fork_req`, `fork_done` (parent clone return), `first_resume`, `exec_req`, `exec_done` (one per exec), `exit_req`, `exit_published`, `parent_wait_return` (when the parent's wait4/waitid returns this pid), `retire_queued`, `retire_done`, `reclaimed`. These cover the existing `linux_process_ext_user_child/exit`, `native_runner_lifecycle` and `resources_reclaimed` events, now stamped at the source.
- Each process's own time is split into `active` (not blocked waiting for a child) and `child_wait` (blocked in wait4/waitid/vfork wait).
- An offline script, written in P1 under `scripts/`, walks back from EXIT:
  - root wall = root.active + root.child_wait;
  - each `child_wait` interval is replaced by the waited child's interval, recursively. With overlapping children, the last to finish is critical and the rest are reported off-critical;
  - residues become explicit lifecycle buckets: fork→child first resume = *spawn latency*; exit_req→parent_wait_return = *exit-notify latency*.
- Every critical-path millisecond is assigned to exactly one (process, bucket). Supervisor lanes (reaper, pool replenish, retire) appear on the path only through the WAIT bucket of the process that was blocked on them.
- **Coverage gate:** the critical-path attribution must cover ≥ 95% of BEGIN→EXIT. If it does not, "unattributed" is reported as its own top row. One more scope round is allowed only with approval.

## 4. Explaining 3.6 s (10-22) vs 5.0–5.4 s (today)

**Already known.** The work is identical (F2). The clocks agree (F4). CPU-bound and handoff-bound segments slow down while timer waits do not (F3). Nothing in `fc979ca` sets CPU affinity or priority (no `cpuset_*`/`rtprio` calls), so the payload inherits whatever share of cores elfldr gives it.

**`HP1_ENV` fingerprint, measured from inside the payload.**
- **When:** at stage start before LKL boot, and again after `runtime_stop`. Budget ≤ 200 ms each. One line each.
- **Machine and timer setup:** `hw.ncpu`, `cpuset_getaffinity` mask, `machdep.tsc_freq`, `kern.hz`, `kern.timecounter.hardware`, `kern.eventtimer.timer`. Each is reported as an errno if PS5 denies it.
- **Load:** `kern.cp_times` deltas over the run, if readable.
- **Throughput:** a fixed dependent-ALU loop timed in TSC cycles per iteration, reflecting effective core clock vs TSC. Run 3× on the main thread and 3× on a fresh thread.
- **Handoff:** two-thread `UMTX_OP_WAIT_UINT`/`WAKE` ping-pong, 2,000 round trips, p50/p99/max, run both with and without a 256-iteration spin first, matching `wait_state`.
- **Sleeps and syscalls:** `nanosleep(1 ms)` actual duration (20 samples, p50/max); a pipe ping-pong; `getpid` raw-syscall cost; `clock_gettime` cost; rdtsc cost.
- **Process-level:** supervisor `getrusage` nvcsw/nivcsw and maxrss.
- **Clock check:** native `CLOCK_MONOTONIC` vs TSC vs guest ktime deltas over the whole run, as a three-way clock check.
- **Ledger cross-check:** the per-runner `runner_control_rusage` user/system ns and involuntary switches (already present).

**Controlled checks.** Each is one console run, needs approval, and has no retries.

| check | who | what | decides |
|---|---|---|---|
| C0 | agents, no console | Re-run §1's analysis as a committed script over every 10-22/10-23 BusyBox log vs today's. Per segment: ratio and work counts. | Formalises F2/F3; shows whether ratio correlates with CPU or with handoff count |
| C1 | agents run it; user approves | Run the **retained 10-22 bytes** `build/bench-sweep/stage/busybox-init-1221.elf` (`99e8a611…`) unchanged on today's console. No build. | ≈5 s → console state; ≈3.6 s → build/inputs differ (F6). Caveat: this ELF's own 10-22 BusyBox time was not recorded. The nearest same-day 492c7aa runs were 3.588–3.600 s |
| C2 | user decides; agents run | Re-run the exact 10-22 bench ELF (`71083d9b…`) for one boot and compare `bw_mem rd` (pure translated CPU, 223.5 MB/s on 10-22), `lat_syscall null` (80.4 µs), and `lat_proc fork`/`exec` (59.9/106 ms). The bench image's on-console queue state has advanced. Restaging it means a same-length path string patch plus an upload to a **new** `/data` path. Nothing is deleted. | Splits CPU throughput (bw_mem) from handoff/syscall latency (lat_syscall) with 10-22 per-op baselines |

**User:** nothing is required. The user ruled out console restarts and browser theories, so they're **dropped**. Agents run C1 and C2 (C2 approved by Main; re-stage to a new path, delete nothing).
**Agents can:** C0; P1 instrumentation and the fingerprint; every locked console run (§7); the clock/fingerprint comparisons; and the attribution of per-event growth (umtx p99, cycles/iteration, cp_times share) to the 1.45× per-event factor.

## 5. Hypotheses each bucket must confirm or kill (ranked by current evidence)

1. **Console CPU throughput/contention.** Guest-running and translated-execution buckets (E5, A2) grow while dispatcher counts stay equal. Measured by: fingerprint cycles/iteration and `cp_times`.
2. **Wake/handoff latency.** Spin-then-umtx (A3/A4), driver doorbell (A4), and LKL CPU handoff (B1) cost more per event. Measured by: umtx ping-pong p99 and per-request WAIT buckets.
3. **Trace/forwarder coupling (G1/G2/G3).** Writers block on the 1-line-per-ms forwarder, and some trace sites do LKL work. Today's RLT=1 run carries ~490 more lines than RLT=0 and is 0.44 s slower [INFERENCE: partly translation-mode difference].
4. **Fixed sleeps on the critical path.** 100 ms owner/doorbell bounds, plus 1 ms `usleep`/`nanosleep`/`poll` loops (D5, C4, H3). These are constant across days, so they matter for Q1, not Q2.
5. **Translation (E1–E4).** Expected small at `fc979ca` (F7). This ranking keeps it honest.

## 6. Phases

**P0: Evidence consolidation.** Agents only, no build, no console. C0 script and a short note; this file's §1 is the seed. Exit: segment and work-count tables committed.

**P1: Instrument.** One integration owner.
- Implements the §3 ledger, `HP1_ENV`, the funopen trace timer, lifecycle stamps, the runner-page tail, and the critical-path script.
- Placement follows §2. Each bucket ID maps to exactly one `file:function`.
- Checks, each ≤ 2 min and targeted:
  - host compile of the touched runtime objects with `-Werror`;
  - a host unit test for the ledger (nesting/self math, WAIT classification, line split ≤ 1,000 B, legend);
  - the existing control-page/runner host probe that covers the page layout, so the `_Static_assert`s hold;
  - one PS5 SDK `-Werror` build of the BusyBox stage from committed HEAD (RLT=1, to match the 10-22 signature; Main may also choose RLT=0).
- Exit: a committed source, the frozen ELF hash, and a dry parse of a host-produced sample log by the script.

**P2: One plain PS5 BusyBox run.** Plain stage config (empty), ledger compiled in, no profiler, no diagnostic knobs. Produces:
- **Table T1:** top 25 buckets by **self** time, with columns `rank | bucket | file:function | lane | count | self ms | incl ms | max µs | on-critical-path ms | % of BEGIN→EXIT`;
- **Table T2:** the critical path by process and by bucket;
- **Table T3:** supervisor lanes, showing busy vs wait;
- **Table T4:** fingerprint and clock check;
- the overhead estimate and the coverage gate.

The receipt goes to `SPEED_HISTORY.md` as usual.

**P3: Review.** Independent read-only reviewers, one per top item (top 5–8 of T1/T2), given only the table row, the anchors and the source.
- Each answers: why this costs what it does, whether the work is necessary, fix options, and the savings bound (≤ that item's measured critical-path ms).
- Answers must cite `file:line`; anything else is marked [INFERENCE].
- A second reviewer cross-checks any item that claims > 10% of BEGIN→EXIT.

**P4: Ranked fix list.** Each entry gives expected critical-path savings, risk, the size of the change, and the check that proves it. The user approves; nothing is fixed before that. Q2 findings (console vs build) appear as their own entries, with user actions where they apply.

**P5: Ubuntu attribution, the same way.**
- Same instrumented runtime, Ubuntu stage, one run with the stage's compiled bounds.
- Attribution window: BEGIN → journald (73.3 s at `fc979ca`), plus a single snapshot at the window end. The snapshot is one-shot, never periodic.
- Hundreds of processes would exceed the line budget, so per-process lines become per-executable aggregates, plus per-process lines for the top 20 by wall time.
- Then the same P3/P4 cycle.

## 7. Process rules

- **One integration owner** edits and commits. Other agents are read-only reviewers or analysts, and coordinate through the owner.
- **Commits:** new commits only, with explicit pathspec. No amend, reset, rebase, cherry-pick or stash. Do not touch `~/lkl-freebsd`.
- **Builds come from committed HEAD only.** Freeze the ELF and record its hash. Pin it to a unique `lklfb-` name before upload. No VMs, no Linux LKL build.
- **Checks** are targeted and take ≤ 2 min each; no full suites.
- **Console procedure:**
  - run under `flock ~/.ps5-console.lock`;
  - take `ps` before and after;
  - use unique `lklfb-` names;
  - clean up only via `~/ps5_wayland/tools/ps5ctl kill`;
  - BusyBox bounds are 145/175/180 s;
  - no retries;
  - no image deletion; new images go to new `/data` paths;
  - if the console drops, report exactly "PS5 needs restart".
- **No benchmarking campaigns** (warm/cold pairs, repeats, sweeps) before T1/T2 exist. The only console runs before approval are P2, C1 and C2.
- No fixes before P4 approval. Existing opt-in profilers stay off (H5).
