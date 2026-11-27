# Performance profile report

## Scope and measurement conditions

This report compares the existing translated-process baseline at `artifacts/perf/99c645f/baseline.json` with a FreeBSD-native build of the same benchmark fixture. Both suites used 100 samples. Translated values below are the recorded warm-run values; native values are from `artifacts/perf/99c645f/native.json` on slot H.

Sampling used FreeBSD `pmcstat -S instructions -N` system-wide callchains. The getppid and exec PMC captures were run without DTrace active so DTrace probes did not appear in their sample costs. DTrace separately recorded scheduler off-CPU events, duration by thread, context switches, `_umtx_op`, and kernel wait stacks. Percentages in the PMC tables use the successfully folded samples as their denominator. `pmcstat` reported 54,302 total / 5,586 unknown-function samples for getppid, 170,578 / 9,405 for exec, and 618,505 / 5,396 for the boot attempt.

The boot capture ran on slot C, whose VM has 3 GiB of RAM; LKL used its baseline 256 MiB configuration. The translated PID1 run failed before PID1 executed a syscall. The report therefore labels all boot-attempt results as such rather than treating them as a successful boot profile.

## Native reference and slowdown

Times are microseconds per reported operation. The slowdown is translated warm / FreeBSD native. `compute_loop_native` is the baseline suite's native-control row and uses the native fixture's `compute_loop` reference.

| Case | Translated mean (us) | Native mean (us) | Mean slowdown | Translated p50 (us) | Native p50 (us) | p50 slowdown |
|---|---:|---:|---:|---:|---:|---:|
| `anon_first_touch` | 72.290 | 0.472 | 153.27x | 57.806 | 0.460 | 125.80x |
| `clock_gettime` | 44.420 | 0.025 | 1,746.77x | 29.526 | 0.025 | 1,181.06x |
| `compute_loop` | 0.001 | 0.001 | 1.00x | 0.001 | 0.001 | 1.00x |
| `compute_loop_native` | 0.001 | 0.001 | 1.01x | 0.001 | 0.001 | 1.00x |
| `ext4_open_close_stat` | 140.039 | 0.572 | 244.63x | 112.300 | 0.531 | 211.49x |
| `file_first_touch` | 73.846 | 0.101 | 732.74x | 57.898 | 0.089 | 646.90x |
| `fork_exec_dynamic` | 46,966.192 | 373.511 | 125.74x | 44,741.476 | 360.715 | 124.04x |
| `fork_exec_static` | 12,465.339 | 207.637 | 60.03x | 12,061.100 | 190.196 | 63.41x |
| `fork_exit_wait` | 5,766.888 | 103.244 | 55.86x | 5,505.032 | 99.476 | 55.34x |
| `futex_process_pingpong` | 525.466 | 15.505 | 33.89x | 488.529 | 12.925 | 37.80x |
| `futex_thread_pingpong` | 602.862 | 17.840 | 33.79x | 486.225 | 15.058 | 32.29x |
| `getppid` | 56.605 | 0.048 | 1,176.33x | 36.617 | 0.042 | 871.85x |
| `mmap_munmap_1m` | 122.108 | 0.869 | 140.51x | 100.788 | 0.832 | 121.14x |
| `mmap_munmap_4k` | 120.825 | 0.444 | 271.89x | 97.658 | 0.411 | 237.61x |
| `pipe_read_write` | 147.527 | 0.345 | 427.70x | 118.787 | 0.301 | 394.64x |
| `poll_ready` | 72.471 | 0.373 | 194.19x | 53.460 | 0.310 | 172.45x |
| `sequential_read_100mb` | 207.983 | 114.376 | 1.82x | 207.022 | 110.354 | 1.88x |
| `sequential_write_100mb` | 255.231 | 345.906 | 0.74x | 238.768 | 341.791 | 0.70x |
| `thread_create_join` | 2,721.542 | 24.199 | 112.46x | 2,596.268 | 22.592 | 114.92x |
| `unix_socket_roundtrip` | 200.709 | 0.442 | 454.33x | 177.392 | 0.331 | 535.93x |

The data separate the workloads into three visible groups: the pure compute loop is at native speed; sequential I/O is 0.74-1.82x by mean; control-transfer, syscall, synchronization, memory-map, and metadata cases are 33.79-1,746.77x. No causal claim is made from these ratios alone. In particular, the native metadata and file-touch fixture uses the native FreeBSD filesystem rather than LKL ext4.

## Persistent translation cache

The zero-byte baseline cache was a measurement-environment propagation defect, not a cache-format or translator regression. The supervisor received `LKL_TRANSLATION_RECORD_CACHE`, but the zygote client and ELF-loader emulator created runner environments without that variable. The profiling allowlist now forwards the cache and profiling variables, and the suite resolves the cache path before launching the runtime.

The measured getppid cache is 143,616 bytes and emitted `translation_record_cache_first_hit` on the next run. The dynamic-exec cache grew to 4,421,760 bytes and likewise emitted first-hit records. These sizes directly replace the earlier zero-byte observation.

## Getppid round trip: 10,000 events

The dedicated profile fixture executed exactly 10,000 Linux syscall 110 (`getppid`) operations. The profiled loop took 702.133 ms, or 70.213 us/operation, versus the uninstrumented baseline warm mean/p50 of 56.605/36.617 us. The end-to-end timestamp is taken at worker publication and ends when the worker observes its resume.

| Hop | Mean (us) | p50 (us) | p99 (us) | Histogram counts |
|---|---:|---:|---:|---|
| worker publish -> supervisor claim | 1.662 | 1.383 | 6.172 | `[72,9460,286,129,37,8,3,2,1,2,0,0]` |
| supervisor claim -> dispatch thread wake | 11.170 | 9.087 | 26.630 | `[0,0,0,4487,4314,1139,54,1,0,2,2,1]` |
| dispatch wake -> LKL CPU acquired | 1.471 | 1.022 | 5.219 | `[4326,2923,2501,231,18,1,0,0,0,0,0,0]` |
| LKL acquired -> syscall body entry | 2.768 | 0.801 | 11.041 | `[6819,439,16,1615,1077,33,1,0,0,0,0,0]` |
| syscall body | 2.684 | 0.701 | 10.720 | `[7206,66,2,1578,1121,25,2,0,0,0,0,0]` |
| syscall exit -> completion begins | 12.886 | 5.180 | 42.861 | `[0,0,2731,4325,199,1576,1146,18,1,1,2,1]` |
| completion -> reply publication | 28.502 | 14.076 | 81.843 | `[0,0,0,0,5081,2155,1661,1084,17,0,1,1]` |
| reply publication -> resume wake | 0.034 | 0.030 | 0.060 | `[9999,0,0,0,1,0,0,0,0,0,0,0]` |
| resume wake -> worker unpark | 2.423 | 2.264 | 6.532 | `[0,1,9851,57,88,3,0,0,0,0,0,0]` |
| **publish -> worker unpark** | **63.603** | **37.570** | **167.424** | `[0,0,0,0,0,4003,3175,1210,1583,17,7,5]` |

Histogram bins are `<=1, <=2, <=4, <=8, <=16, <=32, <=64, <=128, <=256, <=512, <=1000, >1000 us`. The mean component sums show the two largest fixed costs are completion-to-reply publication (28.502 us, 44.8% of the measured total) and supervisor-claim-to-dispatch-wake (11.170 us, 17.6%). The syscall body itself is 2.684 us mean (4.2%). The full JSON record and all histogram counts are in [`artifacts/profile/getppid/hops.log`](artifacts/profile/getppid/hops.log).

The same run's transport accounting observed 13,582 voluntary and one involuntary switch in unbind plus 10 voluntary switches in bind over 10,005 calls: 1.359 voluntary and 0.0001 involuntary switches per call in those phases.

### Function-level follow-up and handoff experiment

The follow-up build keeps `-O2 -g`, adds `-fno-omit-frame-pointer` to both the
supervisor and native worker, and leaves both binaries unstripped.  FreeBSD
14's `pmcstat` did not relocate local symbols from the PIE supervisor: it still
reported the broad `_init` range despite the debug information.  The
`build/lkl-ubuntu-runtime-profile` ET_EXEC profiling twin uses the same object
files but links with `-no-pie`.  DTrace's user stacks from that binary were
resolved with `addr2line`, yielding 11,115 supervisor samples with function
names instead of the `_init` alias.  Inclusive counts on the measured path
included `ext_finish_job` 2,342, `ext_instruction_fetch` 1,684,
`translation_resume` 1,307, `freebsd_translation_worker_resume` 1,306,
`ext_prepare_stopped_state` 1,217, `ext_run_job` 1,179,
`control_resume_guest` 1,139, `kernel_driver` 809, `bind_process` 670,
`worker_set_cpu_state` 631, `unbind_process` 494, and `handle_event` 448.
These are sampling counts, not elapsed-time estimates; the timestamp results
below supply the elapsed-time attribution.

The first new timestamp run retained the old two-handoff path and measured
60.491 us/operation in the 10,000-operation fixture and 50.858 us mean from
worker publication to worker unpark.  The two large post-syscall regions split
as follows:

| Detailed interval | Mean (us) before |
|---|---:|
| syscall exit -> reap check | 0.668 |
| reap -> projection check | 0.111 |
| projection check -> projection flush | 0.712 |
| projection flush -> lifecycle check | 0.369 |
| lifecycle check -> xstate capture | 0.951 |
| xstate capture -> signal check | 0.598 |
| signal check -> dispatch end | 0.206 |
| dispatch end -> unbind | 0.956 |
| unbind -> driver completion | 0.250 |
| **driver completion -> event-owner claim** | **3.295** |
| event-owner claim -> completion begins | 0.142 |
| completion begins -> relocation | 0.265 |
| relocation -> instruction fetch | 2.944 |
| instruction fetch -> state conversion | 0.134 |
| state conversion -> xstate publication | 0.995 |
| **xstate publication -> CPU redirect** | **8.376** |
| CPU redirect -> private-memory collection | 0.093 |
| private-memory collection -> translation sync | 0.061 |
| **translation sync -> translation resume** | **6.368** |
| translation resume -> target selection | 0.091 |
| target selection -> CPU publication | 0.316 |
| CPU publication -> reply publication | 0.135 |

The function stacks identify both 8.376 and 6.368 us regions as translation
resume work.  The first is reached through
`ext_prepare_stopped_state -> worker_set_cpu_state -> translation_resume`; the
second through
`guest_worker_resume -> control_resume_guest -> translation_resume`.  They
cannot be merged based only on timing: `freebsd_translation_worker_sync_ranges`
runs between them and the redirect API is independently required to report a
translation fetch failure.  No speculative translation-cache change was made.

The timestamp and wake counts make the handoff topology concrete.  One
getppid crosses the event-owner thread, the per-process driver thread, and the
event-owner thread again.  It issues one condition-variable wake, one
event-pipe wake, and one runner `_umtx` wake.  The final instrumented run
recorded event owner/driver/native-runner LWPs `100317`/`109601`/`100364` and
exactly 10,000 wakes in each category.

An isolated direct-ownership experiment removed the first two wakes and put
claim, dispatch, and completion on one LWP.  It reduced the fixture from
60.491 to 39.137 us/operation and measured publication-to-unpark latency from
50.858 to 32.847 us mean.  That experiment was **rejected and reverted**:
external-user lifecycle, thread-signal, vfork, and memory parity probes
regressed.  Serializing only lifecycle completion and disabling direct mode
at the first clone did not restore all parity gates.  Keeping the attractive
getppid number would therefore trade away required correctness.

| Rejected experiment metric, 10,000 operations | Before | Direct owner |
|---|---:|---:|
| fixture time (us/op) | 60.491 | 39.137 |
| publication -> worker unpark mean (us) | 50.858 | 32.847 |
| claim -> driver mark (us) | 12.703 | 5.385 |
| driver completion -> completion owner (us) | 3.295 | 0.037 |
| owner -> driver wakes | 10,000 | 0 |
| driver -> owner wakes | 10,000 | 0 |
| reply -> native worker wakes | 10,000 | 10,000 |

After reverting the experiment, the final instrumented path passed the
10,000-operation workload at 52.738 us/operation and measured 46.769 us mean
publication-to-unpark.  Its large means remained claim-to-driver wake
(9.671 us), CPU redirect (7.825 us), translation resume (6.757 us),
instruction fetch (3.749 us), and driver-completion-to-owner claim
(2.347 us).  The continuation fast path below addresses the three
translation-return regions without changing event ownership or wake topology.
It preserves the range sync and converts its result into a generation-checked
decision instead of assuming that the recorded continuation remains valid.

The full compact result, including the rejected experiment and final rerun,
is in
[`artifacts/profile/getppid-detail/summary.json`](artifacts/profile/getppid-detail/summary.json).
Raw before/final logs, the PMC stream, and the symbolized folded DTrace profile
remain on slot H under
`/home/builder/lkl-freebsd/artifacts/profile/getppid-detail/`.

### Syscall-return continuation fast path

The accepted implementation records an already-published translated
continuation when a `RUNNER_EVENT_SYSCALL` stop is claimed.  A return uses it
only when the LKL action is `RESUME`, no signal delivery or signal return was
reported, RIP/RCX still name the recorded next guest PC, R11/RFLAGS and RSP
still match the trap, the selectors and stack remain valid, and the cached
block still has the same identity and generation.  Otherwise it takes the
unchanged resolving path.  A successful fast return performs one xstate
publication, one CPU publication, and one control resume; it performs no
instruction fetch, relocation, or `translation_resume`.

The generation check is serialized with invalidation.  Each block publication
gets a non-reused 64-bit generation.  The token also binds guest PC, execution
PC, block index, island, context address, and dispatcher restore PC.
`guest_worker_resume_syscall_fast()` holds the worker `resume_lock`, runs
`sync_ranges`, then rechecks the token while still holding that lock through
CPU/reply publication.  Shared-VM projection invalidation takes every member's
`resume_lock` before retiring blocks, so it cannot race between the final
check and publication.  The translation poison probe additionally captures a
token, invalidates its range, and observes that the token no longer matches.

The final slot-A 10,000-operation run used the same syscall-110 latency filter
as the baseline.  The three avoided regions fell to timestamp overhead:
instruction fetch 3.749 -> 0.036 us, CPU redirect 7.825 -> 0.034 us, and the
second translation resume 6.757 -> 0.034 us.  Fixture time fell from
52.738 to 39.124 us/op (-25.8%) and publication-to-unpark fell from
46.769 to 32.652 us (-30.2%).  Completion-to-reply publication, the region
directly changed by this path, fell from 20.509 to 1.657 us (-91.9%).

| Detailed interval | Before (us) | Fast path (us) |
|---|---:|---:|
| syscall exit -> reap check | 0.391 | 0.439 |
| reap -> projection check | 0.074 | 0.074 |
| projection check -> projection flush | 1.019 | 1.475 |
| projection flush -> lifecycle check | 0.220 | 0.246 |
| lifecycle check -> xstate capture | 1.331 | 1.766 |
| xstate capture -> signal check | 1.073 | 1.578 |
| signal check -> dispatch end | 0.130 | 0.140 |
| dispatch end -> unbind | 1.127 | 1.544 |
| unbind -> driver completion | 0.153 | 0.174 |
| driver completion -> event-owner claim | 2.347 | 2.627 |
| event-owner claim -> completion begins | 0.216 | 0.197 |
| completion begins -> relocation | 0.198 | 0.551 |
| relocation -> instruction fetch | 3.749 | 0.036 |
| instruction fetch -> state conversion | 0.120 | 0.034 |
| state conversion -> xstate publication | 1.162 | 0.491 |
| xstate publication -> CPU redirect | 7.825 | 0.034 |
| CPU redirect -> private-memory collection | 0.080 | 0.033 |
| private-memory collection -> translation sync | 0.054 | 0.030 |
| translation sync -> translation resume | 6.757 | 0.034 |
| translation resume -> target selection | 0.077 | 0.032 |
| target selection -> CPU publication | 0.364 | 0.256 |
| CPU publication -> reply publication | 0.118 | 0.121 |

Raw evidence is in
[`artifacts/profile/getppid-fast/after-final.log`](artifacts/profile/getppid-fast/after-final.log).
The 10,000 filtered events retained the existing two supervisor-thread wakes
and one native-worker wake per syscall; this change deliberately alters only
the translated return work after completion.

The 100-sample performance suite confirms the syscall result:

| getppid suite mean | Baseline (us/op) | Fast path (us/op) | Change |
|---|---:|---:|---:|
| cold | 61.490 | 46.290 | -24.7% |
| warm | 56.605 | 38.512 | -32.0% |

The complete comparable suite means are:

| Case | Mode | Baseline (us/op) | Fast path (us/op) | Change |
|---|---|---:|---:|---:|
| anon_first_touch | cold | 72.369 | 71.833 | -0.7% |
| anon_first_touch | warm | 72.290 | 72.753 | +0.6% |
| clock_gettime | cold | 45.904 | 48.470 | +5.6% |
| clock_gettime | warm | 44.420 | 34.790 | -21.7% |
| compute_loop | cold | 0.001 | 0.001 | -1.0% |
| compute_loop | warm | 0.001 | 0.001 | +1.0% |
| compute_loop_native | cold | 0.001 | 0.001 | +3.0% |
| compute_loop_native | warm | 0.001 | 0.001 | +0.0% |
| ext4_open_close_stat | cold | 167.685 | 141.840 | -15.4% |
| ext4_open_close_stat | warm | 140.039 | 133.474 | -4.7% |
| file_first_touch | cold | 71.893 | 61.115 | -15.0% |
| file_first_touch | warm | 73.846 | 85.319 | +15.5% |
| fork_exec_dynamic | cold | 48936.573 | 121579.844 | +148.4%* |
| fork_exec_static | cold | 12287.271 | 12384.973 | +0.8% |
| fork_exec_static | warm | 12465.339 | 11861.748 | -4.8% |
| fork_exit_wait | cold | 7136.476 | 6113.655 | -14.3% |
| fork_exit_wait | warm | 5766.888 | 6601.488 | +14.5% |
| futex_process_pingpong | cold | 552.811 | 292.000 | -47.2% |
| futex_process_pingpong | warm | 525.466 | 299.280 | -43.0% |
| futex_thread_pingpong | cold | 545.524 | 340.630 | -37.6% |
| futex_thread_pingpong | warm | 602.862 | 317.487 | -47.3% |
| getppid | cold | 61.490 | 46.290 | -24.7% |
| getppid | warm | 56.605 | 38.512 | -32.0% |
| mmap_munmap_1m | cold | 124.085 | 111.135 | -10.4% |
| mmap_munmap_1m | warm | 122.108 | 108.158 | -11.4% |
| mmap_munmap_4k | cold | 137.821 | 110.611 | -19.7% |
| mmap_munmap_4k | warm | 120.825 | 122.338 | +1.3% |
| pipe_read_write | cold | 117.263 | 103.645 | -11.6% |
| pipe_read_write | warm | 147.527 | 119.478 | -19.0% |
| poll_ready | cold | 79.120 | 89.239 | +12.8% |
| poll_ready | warm | 72.471 | 62.309 | -14.0% |
| sequential_read_100mb | cold | 198.401 | 182.636 | -7.9% |
| sequential_read_100mb | warm | 207.983 | 198.651 | -4.5% |
| sequential_write_100mb | cold | 370.716 | 342.804 | -7.5% |
| sequential_write_100mb | warm | 255.231 | 235.742 | -7.6% |
| thread_create_join | cold | 2868.608 | 3000.532 | +4.6% |
| thread_create_join | warm | 2721.542 | 2988.914 | +9.8% |
| unix_socket_roundtrip | cold | 183.807 | 160.713 | -12.6% |
| unix_socket_roundtrip | warm | 200.709 | 161.256 | -19.7% |

`fork_exec_dynamic` cold produced samples but exited 1; its row is marked
with `*` and is not a passing performance result.  Its warm prime exited 1,
so there is no comparable warm row.

The complete suite produced comparable summaries for 39 mode/case pairs and
passed 38; `fork_exec_dynamic` cold exited 1 after producing its samples and
the warm prime exited 1.  The result and raw logs are in
[`artifacts/perf/syscall-fast/`](artifacts/perf/syscall-fast/).

Qualification did not reach the requested all-green state on the merged
snapshot.  The complete 48-case run passed 42 cases and 54/62 fixtures.
Signal matrix, 12-round lifecycle stress, thread ABI, tty ABI, and the
200-round SIGCHLD suspend race passed.  Translation vfork failed, as did the
translation-poll, external-thread-signal, shared-window, memory, and ISA cases.
The source fingerprint was stable throughout.  Exact case results are in
[`artifacts/ext-user-parity-syscall-fast-full-final.json`](artifacts/ext-user-parity-syscall-fast-full-final.json);
no green parity claim is made.

## On-CPU system-wide samples

The PMC flame graphs and folded inputs are:

- getppid: [`getppid.pmc.svg`](artifacts/profile/getppid/getppid.pmc.svg), [`getppid.pmc.folded`](artifacts/profile/getppid/getppid.pmc.folded)
- dynamic exec: [`exec.pmc.svg`](artifacts/profile/exec/exec.pmc.svg), [`exec.pmc.folded`](artifacts/profile/exec/exec.pmc.folded)
- PID1 boot attempt: [`boot.pmc.svg`](artifacts/profile/boot/boot.pmc.svg), [`boot.pmc.folded`](artifacts/profile/boot/boot.pmc.folded)

### Getppid

Top self costs among 47,794 folded samples were the runtime's unresolved PIE `_init` range (33.85%), `amd64_syscall` (21.63%), `fork_exit` (17.46%), and libthr `0x10e22` (12.01%). Top inclusive costs were the runtime `_init` range (51.83%), libc startup (35.38%), `amd64_syscall` (21.63%), `fork_exit` (17.46%), and `sys__umtx_op` (12.95%). `pmcstat` maps a broad range of the PIE runtime to `_init`; that name is not evidence that initialization consumed the samples.

### Dynamic exec

Top self costs among 158,026 folded samples were the runtime's unresolved PIE `_init` range (57.35%), `amd64_syscall` (11.67%), libc startup (7.25%), libthr `0x10e22` (6.80%), and `fork_exit` (3.19%). Top inclusive costs were the runtime `_init` range (75.50%), libc startup (62.96%), `amd64_syscall` (11.67%), `sys__umtx_op` (5.25%), and `memcpy` (4.17%). The unresolved `_init` attribution again limits function-level conclusions inside the supervisor.

### PID1 boot attempt

The system-wide attempt's 618,127 folded samples were dominated by the probe's required source-image hashing: `/sbin/sha256` was 91.25% self and libc startup was 91.83% inclusive. The runtime failed after the copy/hash stage and before a sustained PID1 workload, so this flame graph is not a successful boot cost profile.

## Off-CPU behavior

The per-thread duration graphs and kernel wait-stack graphs are:

- getppid: [`getppid.offcpu.svg`](artifacts/profile/getppid/getppid.offcpu.svg), [`getppid.offcpu-reasons.svg`](artifacts/profile/getppid/getppid.offcpu-reasons.svg)
- dynamic exec: [`exec.offcpu.svg`](artifacts/profile/exec/exec.offcpu.svg), [`exec.offcpu-reasons.svg`](artifacts/profile/exec/exec.offcpu-reasons.svg)
- PID1 attempt: [`boot.offcpu.svg`](artifacts/profile/boot/boot.offcpu.svg), [`boot.offcpu-reasons.svg`](artifacts/profile/boot/boot.offcpu-reasons.svg)

Each adjacent `.folded` file is the source for its SVG. Off-CPU durations are summed independently per thread, so their cross-thread total is not wall time.

For getppid, DTrace observed 75,868 off-CPU transitions across the whole profiled runtime, or 7.59 per measured operation including startup and teardown. Wait stacks were `_umtx_op` semaphore waits (34.15%), private uint waits (23.66%), uint waits (27.77%), and `kevent` (13.18%); socket read, poll, send, wait4, and other stacks together were 1.24%. The top supervisor thread had 25,623 transitions; the principal `(fexecv)` worker had 10,230. The instrumented DTrace loop rose to 83.018 us/operation, so these counts describe the instrumented schedule rather than uninstrumented latency.

For dynamic exec, DTrace observed 451,713 off-CPU transitions over 100 iterations. `_umtx_op` semaphore/private-uint/uint waits accounted for 96.93%, and `kevent` for 2.49%. The DTrace run averaged 79.485 ms/iteration versus the uninstrumented 46.966 ms baseline; the system-wide 4,517 transitions/iteration therefore include substantial probe overhead, startup, and teardown. The fixture's own child resource counters averaged 761 voluntary and 1.91 involuntary switches per iteration in that instrumented run.

The failed PID1 attempt had 3,114 recorded transitions. Semaphore waits were 48.30%, socket receive 17.95%, private/regular uint waits 5.88%, poll 4.21%, and send 3.63%; the rest were short startup, filesystem, scheduler, and teardown paths visible in the folded stacks.

## PID1 boot timeline and LKL-internal data

The 3 GiB-slot attempt reached these LKL timestamps:

1. kernel start: 0 ms;
2. `Run /init as init process`: 80.398 ms;
3. root ext4 mounted: 86.948 ms;
4. PID1 process-runtime stop: 17.198 ms after that process runtime began;
5. ext4 unmount: 705.741 ms;
6. LKL restart: 707.345 ms.

PID1 failed at its first translated user-code sequence. Five decode/relocation
attempts failed around guest PC `0x8938124d6`-`0x8938124e8`;
`control_resume_failed` then reported result `-8` at `0x8938124cf`.  Subsequent
diagnostics found the concrete cause in translation-island page rounding:
`~(ISLAND_PAGE_BYTES - 1)` was evaluated as a 32-bit mask, truncating
above-4-GiB addresses.  One reproducer reserved the island at `0x8d2800000`
for guest PC `0x892be3566` but executed at the truncated `0xd2c2c000`.
`island_page_floor` and `island_page_round` now use `uintptr_t` masks, as do
the invalidation callsites.  A diagnostic run after that change had no
`translation_decode_failed` record and reached 107 translation/shared
generations plus syscalls before a separate legacy `-14` failure; it is not
reported as a successful boot.  The original profiled runtime reported
`service_boot_proven=false`, zero forks, zero execs, and zero reclaimed
processes.  A separate capture without PMC, DTrace, cache, or
internal-profile variables failed at the same first translation, so the
profiler did not cause the original result.  Both 256 MiB and 2 GiB
LKL-memory attempts failed in this way.

Because PID1 failed before its first syscall, the requested LKL syscall attribution contains zero calls: `transport_phase_attribution.calls=0`, and the `call_attribution_begin`/`end` block has no syscall-number rows. The run also produced no timer-firing or LKL scheduler-run-queue records and no interval over which an LKL CPU busy percentage can be computed. Reporting zeros for those as if they described a boot would be misleading. The only internal work recorded before failure was translation: 80 cache misses, 75 inserts/stores, 85 decode emits, three discovery stops, 8.795 ms translation wall time, and 10.488 ms discovery wall time. The failure record and abbreviated timeline are in [`boot.runtime.log`](artifacts/profile/boot/boot.runtime.log).

## Process and thread lifecycle lane

`LKL_LIFECYCLE_HOPS=1` now timestamps the native lifecycle transitions in
`guest_worker_clone`, `guest_worker_spawn_external`, `guest_worker_retire`, and
`freebsd_control_thread_exit`.  The same opt-in also timestamps each
`ext_finish_child`/`ext_finish_exec` bootstrap step.  The variable is off by
default; the measurements below used 100 operations per case.

The first phase capture preceded correction of the lane VM from 3 GiB to the
required 4 GiB, so it is diagnostic rather than a before/after performance
comparison:

| Operation | Profiled end-to-end mean (us) | Largest measured phases (mean us) |
|---|---:|---|
| thread create + join | 5,162.380 | child attach 2,645.847; native endpoint creation 774.141; native retirement 1,094.618 |
| fork + exit + wait | 6,787.721 | child attach 3,404.609; native process spawn 1,995.590; retirement 972.615 |
| static exec | 12,642.896 | syscall unbind through resume 3,550.843, including external spawn 2,128.799 and translator reservation 760.628 |
| dynamic exec | 46,966.192 uninstrumented baseline | syscall unbind through resume 4,732.459, including external spawn 2,813.673 and translator reservation 883.493 |

Within native thread creation, creating the first translator cost 644.541 us.
Within external process spawn, the zygote child cost 954.839 us and translator
creation cost 680.258 us.  Static-exec image binding additionally spent
371.228 us redirecting CPU state; the corresponding dynamic-exec phase was
561.031 us.  Thread retirement's request-to-native-exit interval was
1,094.618 us mean, 1,093.772 us p50, and 1,108.164 us p99.  That narrow
distribution identified the fixed 1 ms `thr_kill2`/`nanosleep` polling period,
not the endpoint teardown work itself, as the first target.

The retained exit-word implementation passes the shared control-page word to
`thr_exit(2)` and waits on it with `UMTX_OP_WAIT_UINT`.  The original version
could lose the one directed pause signal: the shared word remained zero, the
runner's private exit state remained unset, and a reused slot timed out before
the next `thr_new`.  The supervisor now uses a bounded 100 us wait and rearms
the directed pause signal while the exit word remains zero.  This preserves
the fast `thr_exit` notification without treating that notification as proof
that final LWP teardown has completed.

The reliable version passed `probe-thread-abi`, including the second-thread
slot reuse, in 20/20 repeated runs.  It also passed
`probe-ext-user-revoke-concurrency-stress`.  Against the polling baseline on
the same 4 GiB slot, the retained 100-operation results are:

| thread create + join | Polling baseline (us) | Reliable exit word (us) | Change |
|---|---:|---:|---:|
| cold mean | 6,257.087 | 4,389.460 | -29.9% |
| cold p50 | 5,863.142 | 4,287.108 | -26.9% |
| cold p99 | 9,955.420 | 6,980.393 | -29.9% |
| warm mean | 5,470.127 | 4,110.208 | -24.9% |
| warm p50 | 5,465.798 | 4,062.622 | -25.7% |
| warm p99 | 7,291.865 | 5,849.376 | -19.8% |

An `LKL_CONTROL_TRACE=1` decomposition then separated the remaining child
attach work.  For threads, native child spawn averaged 721.434 us, translator
reservation 796.884 us, and bound-image translator/projection attach
1,092.192 us.  For processes the corresponding means were 3,098.279 us,
866.604 us, and 619.649 us.  Report/bind averaged 18.267 us for
threads and 11.149 us for processes; identity lookup averaged 69.869 us and
5.548 us, respectively; initial driver start averaged 26.807 us and
19.308 us.  SCM_RIGHTS transfer, control-page mapping, and initial pause remain
inside the measured native-spawn aggregate.  The largest thread sub-hop was
therefore translator/projection attach, while the largest process sub-hop was
native spawn.

After translator recycling and the warm-child cut, a second 100-operation warm
trace reduced the process external-spawn median to 988.681 us and split it as
follows:

| External-spawn interval | Median (us) |
|---|---:|
| backing descriptor duplication | 4.849 |
| control page and code-island creation | 21.671 |
| zygote command, descriptor transfer, and child handoff | 50.154 |
| child descriptor staging, control mapping, and ready report | 189.544 |
| report validation and control bind | 3.757 |
| initial pause | 2.885 |
| translator creation | 605.102 |
| projection service | 107.201 |
| ready publication | 2.605 |

The previously aggregated 3.1 ms native-spawn phase was therefore no longer
the dominant retained path: the warm child removed `fork(2)` from that path,
and its remaining descriptor transfer, control mapping/report, and initial
pause totaled 246.340 us at p50.  Translator creation was then the largest
single interval.

Process translation reservations no longer destroy and recreate that freshly
created translator.  Before any private range exists, the worker now rebinds
the translator's empty reservation hooks in place; native threads retain their
existing recycler lifecycle.  On the same 4 GiB slot, two adjacent
100-operation captures measured:

| Fork + exit + wait | Before rebind (us) | In-place rebind (us) | Change |
|---|---:|---:|---:|
| cold mean | 6,104.550 | 5,052.213 | -17.2% |
| cold p50 | 6,147.299 | 4,558.611 | -25.8% |
| warm mean | 5,707.654 | 4,356.697 | -23.7% |
| warm p50 | 5,625.677 | 4,200.691 | -25.3% |


Native-thread translators now recycle one idle allocation set: the Capstone
handle, decoder cache storage, translation tables, block index, and scratch
block.  Every guest-address cache and table entry is cleared before host
ownership changes; process translators are excluded because recycling their
larger working set regressed fork latency.  Compared with the immediately
preceding retained build, the final full-suite capture reduced thread cold
mean from 2,871.544 us to 2,231.416 us (-22.3%) and warm mean from
2,853.494 us to 2,158.799 us (-24.3%).

The zygote now keeps one fresh child blocked on a private start socket after
the initial runner has spawned.  A SPAWN command receives that child before
the zygote replenishes the pool, moving `fork(2)` off the critical path.  The
idle child has never handled an earlier request, holds no service descriptor,
and exits on start-socket EOF; zygote shutdown also kills and reaps it.  An
eight-child burst that deliberately drains the one-entry pool improved from
17,516.906 us to 9,791.717 us mean per fork (-44.1%), with 100 measured bursts.

The runner's control, service-stack, signal-stack, and runtime-slot
reservations contained no initialized payload, but sentinel initializers put
them in the file-backed data image.  Moving those reservations to a NOBITS
section reduced the runner file from 93 MiB to 6.7 MiB while preserving the
same virtual ranges.  A paired old-runner/new-runner capture on the same slot
measured:

| Fork + exit + wait | File-backed reservations (us) | NOBITS reservations (us) | Change |
|---|---:|---:|---:|
| cold mean | 6,889.433 | 5,353.943 | -22.3% |
| cold p50 | 6,801.879 | 4,433.461 | -34.8% |
| warm mean | 7,492.907 | 5,995.552 | -20.0% |
| warm p50 | 7,545.275 | 5,655.413 | -25.0% |

F1 replaces the per-fork external spawn with a four-entry pool of fully
initialized, taskless workers.  A dedicated replenisher is the only zygote
client, startup waits for the first worker, fork and exec claim the same pool
path, and shutdown stops the replenisher and kills/reaps every never-used
worker before PID 1 mm release.  Claimed workers are never returned to the
pool after guest execution.  Against the preceding NOBITS capture:

| Fork + exit + wait | Before pre-bind (us) | Pre-bound worker (us) | Change |
|---|---:|---:|---:|
| cold mean | 5,353.943 | 3,547.025 | -33.7% |
| cold p50 | 4,433.461 | 1,714.779 | -61.3% |
| warm mean | 5,995.552 | 3,222.247 | -46.3% |
| warm p50 | 5,655.413 | 1,666.704 | -70.5% |

The 1.667 ms warm p50 remains 0.667 ms above the F1 1 ms target; replenishment
contention and synchronous native retirement remain in that gap.  Direct
translated `process-poweroff` and `thread_abi` probes passed with the pool,
including draining four unused workers before shutdown.

### F1 follow-up checkpoint: asynchronous retirement and tail isolation

The final 4 GiB Slot A build completed external-user parity at 48/48 cases and
62/62 fixtures.  The retained parity run includes 12 lifecycle-stress rounds,
both vfork gates at 50/50, and translated `process-poweroff`; a separate
post-parity loop completed `thread_abi` 20/20.  The retained parity manifest is
`artifacts/perf-spawn4-final-parity.json`.

Native thread retirement no longer rearms a signal every 100 us.
`freebsd_control_thread_exit()` first publishes `RUNNER_REQUEST_THREAD_EXIT`
through the owned runner control queue.  A racing fallback leaves a persistent
`thread_exit_pending` request, uses one directed signal only as an interrupt
edge, and waits on `thread_exit_word` with `_umtx_op()`.  The service loop
consumes that persistent request both before and inside its wait.  A concurrent
group-leader retirement can kill the shared native process before a sibling
LWP consumes its direct request; the terminal wait now checks the registered
process/LWP liveness source in bounded intervals and treats proven native death
as completed retirement rather than waiting for an impossible acknowledgement.
Process retirement uses kqueue `NOTE_EXIT`; zygote reap is a single
NOTE_EXIT-backed transaction with no `usleep(1000)` while holding the global
zygote mutex.

PID 1 shutdown must also bind the init task before releasing its final Linux
address space.  `lkl_external_task_prepare_halt()` now calls
`switch_to_host_task(handle->task)` unconditionally before `exit_mm()`.  The
prior executable-dependent switch could leave the LKL host task current; the
observed crash then entered `exit_mm_release()` with `mm == NULL` and revisited
that host task's futex PI state.

PID 1 shutdown must also bind the init task before releasing its final Linux
address space.  `lkl_external_task_prepare_halt()` now calls
`switch_to_host_task(handle->task)` unconditionally before `exit_mm()`.  The
prior executable-dependent switch could leave the LKL host task current; the
observed crash then entered `exit_mm_release()` with `mm == NULL` and revisited
that host task's futex PI state.

Pool telemetry over 100 cold and 100 warm forks ruled out pool depletion as the
source of the long tail: all 100 forks in each mode claimed a pre-bound worker,
with zero empty claims and zero replenish waits; the maximum observed deficit
was one cold and two warm.  A full-prefill experiment made cold means worse and
was reverted.  The warm phase profile instead placed the median time in child
projection and execution:

| Warm fork phase | Median (us) |
|---|---:|
| pool claim | 2.114 |
| bind | 5.259 |
| child bound-image projection | 436.166 |
| start driver | 17.062 |
| first child run through exit | 328.995 |
| exit unbind | 18.023 |
| NOTE_EXIT retirement | 10.981 |
| reply acknowledgement | 41.507 |
| parent wait to next guest clock | 196.748 |
| fork to next guest clock | 1,218.520 |

The retained batch faults the child RIP and stack probe under one LKL entry and
publishes both projections in one callback.  Four clean interleaved
100-operation A/B pairs measured the steady-state improvement below.  One cold
candidate run carried an anomalous tail, so the cold mean is not credited as an
improvement; the warm p50 and p99 both improved.  Ordinary
`lkl_ext_user_page_fault()` deliberately retains its original scalar body.
Sharing the batch helper with scalar faults initially caused protection-fault
loops after `mprotect`; shared-memory, MM, signal, and fxstate gates caught that
regression before the final 48/48 run.

| Fork + exit + wait | Scalar faults (us) | Batched child bind (us) | Change |
|---|---:|---:|---:|
| cold mean | 1,781.389 | 2,093.956 | +17.5% |
| cold p50 | 1,359.694 | 1,514.000 | +11.3% |
| cold p99 | 7,382.485 | 7,211.112 | -2.3% |
| warm mean | 1,583.590 | 1,588.349 | +0.3% |
| warm p50 | 1,319.668 | 1,198.028 | -9.2% |
| warm p99 | 6,008.425 | 5,429.714 | -9.6% |

A parked-native-LWP prototype reset the signal mask, alternate signal stack,
FS/GS bases, pause state, runtime slot, and control context before re-entry.
Its second reuse failed the thread ABI, so the prototype was fully reverted;
no native LWP is reused after guest execution.  A later run reproduced the
same failure without the prototype and traced it to the shared job-control
path, but the optimization remains rejected because it never passed its gate.

The final locked 100-operation capture is
`artifacts/perf-spawn4-final/result.json`:

| Operation | Initial warm mean / p50 (us) | Final warm mean / p50 (us) | Change in p50 | Target (us) | Final p50 gap |
|---|---:|---:|---:|---:|---:|
| thread create + join | 4,110.208 / 4,062.622 | 1,301.864 / 1,243.101 | -69.4% | 300 | +943.101 |
| fork + exit + wait | 3,222.247 / 1,666.704 | 1,104.391 / 1,013.487 | -39.2% | 1,000 | +13.487 |



The warm child also reduces the external-spawn component inside exec's syscall
unbind-to-resume interval.  The retained uninstrumented totals are:

| Exec case | Original mean (us) | Retained cold mean (us) | Change | Retained warm mean (us) | Change |
|---|---:|---:|---:|---:|---:|
| static | 12,642.896 | 11,101.683 | -12.2% | 10,868.661 | -14.0% |
| dynamic | 46,966.192 | 39,788.841 | -15.3% | 39,198.236 | -16.5% |

The final 100-operation full-suite capture passed both thread, fork, static
exec, and dynamic exec modes; its only failed mode was the unrelated warm
`clock_gettime` case.

Focused final gates passed `probe-thread-abi` and
`probe-revoke-concurrency-stress`; the latter emitted `REVOKE_STRESS_OK`.
The reported `process-poweroff` timeout was not reproducible from clean build
state.  A clean kernel rebuild at `bca44a0` passed, as did zygote-only,
translator-recycler-only, and combined `a69048a` builds.  The combined build
then passed 100/100 bounded `process-poweroff` runs.  The earlier failing
worktree had a cancelled, partial kernel rebuild, so no shutdown workaround
or optimization rollback was retained.
## Dynamic exec attribution and digest reuse (lane F)

These measurements used the dedicated FreeBSD/KVM slot on port 2272 with
4 GiB of VM memory. The measured workload forks and execs Ubuntu 24.04
`/bin/true`; the first sample populates the translation-record cache and the
following 99 samples are warm. The comparable, uninstrumented warm result is:

| Metric | Same-slot baseline | Physical-page digest reuse | Change |
|---|---:|---:|---:|
| mean | 47.450 ms | 45.675 ms | -3.7% |
| median | 47.540 ms | 44.181 ms | -7.1% |
| minimum | 32.986 ms | 28.204 ms | -14.5% |
| p95 | 58.611 ms | 66.202 ms | +13.0% |

The retained change uses an external mapping's authoritative LKL physical
offset as lookup locality for the 8 KiB source-digest cache instead of the
per-exec mm/projection generation. The physical offset is not trusted as
content identity: every hit fetches and compares all 8 KiB, and a mismatch
recomputes SHA-256 and replaces both cached bytes and digest. A 16-round
integrity fixture alternately copied, execed, unlinked, and rewrote `/bin/true`
and `/bin/false` at the same pathname. All 32 execs returned their own expected
status and emitted `EXEC_CACHE_REUSE_OK`.

### `/bin/true` timeline

The detailed trace deliberately emits one record for every syscall, guest page
fault, control event, and discovery stop. Its warm iteration took 59.278 ms,
so it is not used as the performance result. Counts and per-operation
durations below are from that warm iteration; the last two rows reconcile the
observed work to the 45.675 ms uninstrumented mean rather than pretending that
trace output is free.

| Disjoint critical-path category | Count | Mean per operation | Total |
|---|---:|---:|---:|
| parent clone entry to child `execve` entry | 1 | 4.374 ms | 4.374 ms |
| `execve` entry to replacement worker ready | 1 | 3.058 ms | 3.058 ms |
| worker ready to first translated event (ld.so entry bracket) | 1 | 1.919 ms | 1.919 ms |
| cached discovery resume/resolve path | 66 | 249.328 us | 16.456 ms |
| LKL guest page-fault service | 77 | 57.537 us | 4.430 ms |
| completed loader/application syscalls | 28 | 138.117 us | 3.867 ms |
| `exit_group` entry to parent `wait4` completion/reap | 1 | 1.895 ms | 1.895 ms |
| untraced native first touches (126 child minor faults minus 77 guest faults) | 49 | 72.290 us* | 3.542 ms |
| translated guest execution, `main`, and remaining event-loop gaps | 1 | 6.134 ms | 6.134 ms |
| **reconciled warm total** |  |  | **45.675 ms** |

`*` uses the independently measured warm anonymous-first-touch mean. The 49
events are inferred from the child `rusage` count and are not individually
timestamped; the row is therefore an attribution estimate, not a second set of
faults to add to the 77 guest-fault events.

The worker-ready timestamp precedes the first published translated event by
1.916 ms; owner observation follows publication by 3.216 us. This brackets
the first ld.so instruction because the translated backend does not expose a
hardware retired-instruction timestamp. `/bin/true` is stripped, so `main`
cannot be named by a runtime symbol. Its execution is bounded by the final
loader `munmap` completion and `exit_group` entry, a 3.583 ms interval
containing 12 cached discovery resolutions (1.751 ms) and one write-protection
fault (0.945 ms).

The 66 warm discovery stops installed 4,755 cached blocks and had zero decode
misses. Event publication-to-owner wait totaled 0.179 ms (2.710 us/stop).
Resume/resolve totaled 16.456 ms (249.328 us/stop), split into 2.916 ms of
record lookup, 0.800 ms of relocation, 0.019 ms of translation/decode, and
12.720 ms of authenticated source fetch, publication, resume transport, and
guest execution. This made cache-hit discovery, not decoding, the largest
measured loader category.

### Cached discovery publication breakdown

`LKL_TRANSLATION_PUBLICATION_PROFILE=1` adds a per-resolve
`translation_discovery_profile` record. It separates the 8 KiB source fetch
from authentication, record lookup/copy, relocation, code copy, dispatch-table
write, direct-link patching, and W^X publication. The existing
`discovery_stop_timeline` timestamps provide the worker-trap-to-supervisor,
supervisor-to-resolver, and resolver-to-runner-resume hops. There was no
`mprotect` or instruction-cache flush on this amd64 path (`wx_transition_ns`
was zero in every measured stop).

The before run and retained bulk-page run each covered the same 66 warm stops,
4,755 cache hits, 4,756 installed blocks (72.1 blocks/stop), and zero decode
misses. Times below are totals, with mean per stop in parentheses:

| Timed hop | Before | Bulk trusted-page install |
|---|---:|---:|
| worker trap to supervisor detection | 0.378 ms (5.731 us) | 0.175 ms (2.658 us) |
| supervisor detection to translator lookup | 1.431 ms (21.682 us) | 0.946 ms (14.330 us) |
| 8 KiB source fetch | 0.324 ms (4.902 us) | 0.232 ms (3.510 us) |
| source authentication | 2.445 ms (37.046 us) | 2.258 ms (34.220 us) |
| cached-record lookup and scratch copy | 3.330 ms (50.453 us) | 1.655 ms (25.078 us) |
| relocation | 0.801 ms (12.137 us) | 0.614 ms (9.296 us) |
| copy into code storage | 0.448 ms (6.782 us) | 0.339 ms (5.137 us) |
| dispatch-table inserts | 0.976 ms (14.783 us) | 0.768 ms (11.629 us) |
| direct-link patching | 0.807 ms (12.223 us) | 0.632 ms (9.581 us) |
| publish / W^X / icache | 0 (0) | 0 (0) |
| remaining resolver work | 4.081 ms (61.832 us) | 2.989 ms (45.285 us) |
| **translator resolve** | **13.211 ms (200.159 us)** | **9.487 ms (143.737 us)** |
| resolver return to runner resumed | 1.582 ms (23.968 us) | 1.083 ms (16.404 us) |
| **complete cached-discovery resume** | **14.910 ms (225.902 us)** | **10.693 ms (162.015 us)** |

The scaling terms are the 4,756 installed blocks: lookup/copy, relocation,
code copy, dispatch insertion, direct linking, instruction-map allocation, and
metadata population all execute once per block. Source fetch, page
authentication, cache-chain walk/pin, and final batch publication execute once
per stop/page. The retained change pins all trusted records for a digest under
one cache lock and installs them without one mutex acquisition and digest-chain
walk per block. Instruction maps now use a worker-owned bump arena and the two
exit descriptors are embedded in each cached block, removing two heap
allocations per installed block. Exact-byte source-content hits can reuse a
digest after an 8 KiB `memcmp`; the noncryptographic fingerprint is only an
index and never an authentication decision.

The bulk change cut measured resolve time 28.2% and complete resume time 28.3%.
It did not reach the 30 us/stop target: the retained measured mean is
162.015 us/stop. A later exact-byte digest run reduced authentication from
29.517 to 3.841 us/stop (65 content hits, zero SHA misses), but concurrent host
load made its full-stop wall mean non-comparable; no <=30 us claim is made.
The target requires a pre-relocated page image or equivalent removal of the
remaining per-block metadata/table/link work, not another cache-lock tweak.

The PFN-reuse fixture passed all 32 alternating true/false execs. A focused
lifecycle comparison found the `current_pending=true` CPU-state rejection on
unmodified `02b33ef` (2 failures in 5 runs); this branch passed 5/5 identical
runs, identifying the earlier stress failure as a pre-existing resume race.

#### Fine resolver attribution and pre-relocated page images

Five additional inclusive timers identify the work previously reported only
as `remaining resolver work`: dispatch probing, island selection/setup,
per-block metadata installation, the authenticated-page walk, and the final
batch-publication envelope. A dedicated 67-stop run under elevated host load
measured 306.371 us/stop in the resolver and 118.643 us/stop in the old
residual. The nested fine timers were:

| Fine timer | Mean per stop |
|---|---:|
| dispatch lookup/probe | 13.745 us |
| island lookup or setup | 54.334 us |
| block metadata installation | 36.668 us |
| authenticated-page walk, inclusive | 113.678 us |
| batch publication, inclusive | 50.456 us |

The inclusive page-walk timer minus record lookup/copy, relocation, and block
installation leaves 24.638 us of page-loop orchestration. The inclusive batch
timer minus code copy, table publication, and direct-link publication leaves
6.850 us. Dispatch probing, island selection/setup, block metadata,
page-loop orchestration, and the batch envelope account for 109.535 us of the
118.643 us residual in that run. The categories are nested and therefore must
not be added to the top-level phase table. The earlier 45.285 us residual was
the same work under lower host load; it was not an unidentified syscall or W^X
transition.

The retained page-image cache removes record lookup/copy and relocation from
an image hit. It is a bounded 64 MiB, process-global immutable cache keyed by
the SHA-256 digest of the exact source-page bytes, decode flags, guest page,
code-image start/end, translation context, dispatcher, and fast-clock target.
Each image contains contiguous already-relocated code, instruction maps,
dispatch entries and their resolved slots, and direct-link metadata. Internal
same-image jumps are already encoded. External jumps are restored to their
exact relocated terminal stubs so an image never inherits another worker's
cross-page assumptions.

An image hit still goes through the normal 8 KiB source fetch and exact-byte
authentication before lookup; neither a PFN nor the noncryptographic content
fingerprint is trusted. It reserves the live invalidation/recovery metadata,
copies the complete code image with one transfer, and publishes all cached
dispatch entries with one table batch. The normal write/unmap retirement path
therefore still invalidates the live blocks and their incoming direct links.
A changed page cannot select the stale image because its exact comparison and
digest differ.

The final three-iteration dynamic `/bin/true` profile observed 69 image hits,
860 image misses while constructing placement variants, and 402 immutable
image inserts. Results below use `exec-lane-page-image-final.log`; the
retained-island row excludes only the four stops whose measured island setup
exceeded 10 us:

| Cached discovery result | Count | Resolver mean | Resolver median | Image-install mean | Image-install median |
|---|---:|---:|---:|---:|---:|
| bulk per-block install (previous retained run) | 66 | 143.737 us | n/a | n/a | n/a |
| pre-relocated image, all hits | 69 | 85.770 us | 41.248 us | 37.587 us | 27.171 us |
| pre-relocated image, retained island | 65 | 54.677 us | 36.058 us | 38.422 us | 27.171 us |

For all image hits, exact source fetch averaged 6.445 us, authentication
3.295 us, image lookup 0.583 us, the single code copy 7.948 us, dispatch-table
publication 15.254 us, and island selection/setup 30.734 us (0.070 us median).
The image-install phase reached the 30 us target at the median but the complete
cached resolver did not: 41.248 us median and 85.770 us mean. No <=30 us
complete-stop claim is made. Four new-island outliers account for most of the
mean/median gap, while the retained-island mean is still dominated by table
publication and live invalidation metadata.

The PFN-reuse gate passed all 32 alternating true/false execs with
`EXEC_CACHE_REUSE_OK` (`exec-page-image-pfn-reuse-final.log`). The 12-round
lifecycle gate encountered the documented pre-existing resume race in round
one: `worker_cpu_state_rejected` reported `current_pending=true` and returned
`-22` (`lkl-translated-lifecycle-stress.log`). The failure signature is the
same base race assigned to the event/resume lane, not a translation-cache
integrity failure.

A follow-up attempt to consume page images from the executable-MAP eager
publisher was measured and reverted. It retained roughly the same discovery
profile count (945), raised the three dynamic iterations to 350.575, 103.387,
and 153.997 ms, and therefore did not provide the F3 zero-stop mechanism.
F3 still requires the design's worker-side exec map and shared RX image arena;
supervisor-side eager installation repeats too much per-worker work.

The clean-kernel 48-case parity run completed all cases. Forty-seven cases and
57 of 62 fixtures passed. `ext-user-probe-syscall-families` failed its five
fixture group because `time_resource_abi` exited at stage 30
(`gettimeofday`/`time` consistency, wait status 7680); its path, socket,
command, and I/O-wait subruns passed. This independent wall-clock failure is
preserved in `ext-user-probe-syscall-families.log`; no 48/48 claim is made.

Page faults were:

| x86 page-fault kind | Count | Mean | Total |
|---|---:|---:|---:|
| user read, not present (`error=4`) | 56 | 37.699 us | 2.111 ms |
| user write, not present (`error=6`) | 18 | 65.127 us | 1.172 ms |
| user write protection/COW (`error=7`) | 3 | 382.319 us | 1.147 ms |

Every completed loader/application syscall was:

| Linux syscall | Count | Mean | Total |
|---|---:|---:|---:|
| `read` | 1 | 28.914 us | 0.029 ms |
| `close` | 2 | 26.960 us | 0.054 ms |
| `fstat` | 2 | 29.996 us | 0.060 ms |
| `mmap` | 8 | 63.509 us | 0.508 ms |
| `mprotect` | 3 | 208.540 us | 0.626 ms |
| `munmap` | 1 | 604.030 us | 0.604 ms |
| `brk` | 1 | 651.199 us | 0.651 ms |
| `pread64` | 2 | 29.600 us | 0.059 ms |
| `access` | 1 | 131.937 us | 0.132 ms |
| `arch_prctl` | 1 | 75.231 us | 0.075 ms |
| `set_tid_address` | 1 | 832.148 us | 0.832 ms |
| `openat` | 2 | 44.273 us | 0.089 ms |
| `set_robust_list` | 1 | 39.064 us | 0.039 ms |
| `prlimit64` | 1 | 61.586 us | 0.062 ms |
| `rseq` | 1 | 47.819 us | 0.048 ms |

`execve` and `exit_group` are the two additional entries without ordinary
completion records: successful `execve` replaces its worker and `exit_group`
terminates it.

### MOTD-class helper

The fixture also execed `/bin/uname -a`. Its uninstrumented warm mean was
49.682 ms (median 50.258 ms, p95 64.409 ms). The detailed warm trace observed
40 syscall entries, 95 cached discovery stops, and 89 guest page faults:
66 read-not-present, 20 write-not-present, and three write-protection/COW.
Trace emission raised that iteration to 152.538 ms, so those counts—not its
instrumented duration—describe the normal helper's shape.

### Rejected alternatives and qualification

Two larger speculative changes were measured and reverted:

* publishing every newly projected executable mapping eagerly raised warm
  `/bin/true` from 47.450 ms to 67.575 ms;
* publishing the following executable page on every discovery raised it to
  62.393 ms.

Both did more cached-block relocation/publication than the process executed.
No LKL kernel change was needed, so no `0124-perf-exec.patch` was added.
Detailed evidence remains in the slot-F artifacts
`exec-lane-true-timeline`, `exec-lane-uname-timeline`,
`exec-lane-baseline`, `exec-lane-after-digest-reuse`, and
`exec-cache-pfn-reuse`.
The four focused external-user parity targets for process exec, translation
lifecycle stress, external-user lifecycle, and exec credentials all passed
with exit status zero and their required external-user traces present. The
parity runner's aggregate `passed` field is false only because the other 44
matrix targets were intentionally not selected. The full per-event streams are
the slot-F `exec-lane-true-timeline.log` and
`exec-lane-uname-timeline.log` artifacts.

## Artifacts

Raw PMC streams and multi-megabyte PMC graph text remain on their measurement guests; the repository contains the sub-5 MiB folded data, compact SVGs, DTrace aggregates, workload records, hop log, and boot failure records under `artifacts/profile/`. Disposable 4 GiB boot images were removed after each verdict, and the source rootfs checksum remained unchanged.

## Fast-call lane: external-user time and futex

All measurements in this section used KVM slot D with four vCPUs and 4096 MiB.
The performance-suite rows contain 100 samples per mode.

### Time syscall path

The LKL patch stack already installs `[vdso]` and `[vvar]`, supplies
`AT_SYSINFO_EHDR`, and updates the vvar clock snapshots.  A dynamically linked
glibc PIE built from `fixtures/glibc_time_benchmark.c` confirmed that this path
works under translated execution: one million glibc `clock_gettime` calls took
120.630 ns/call, reported a nonzero `AT_SYSINFO_EHDR` value of `1302528`, and
generated zero supervisor dispatches for Linux syscall 228.  The same
benchmark took 17.754 ns/call natively.  This is distinct from
`perf_benchmarks.c`, whose freestanding implementation deliberately issues a
raw syscall.

The remaining raw-syscall problem was wiring, not a missing time
implementation.  The external runner report omitted
`runner_trampoline_time_fastcall`, so `guest_worker_spawn_external()` always
initialized translation with a zero fast-call PC.  External report protocol
v2 now carries and validates that entry before placing it in the worker.

| Raw `clock_gettime` | Before mean (ns) | After mean (ns) | Change |
|---|---:|---:|---:|
| cold | 38,995.81 | 49.37 | -99.87% |
| warm | 44,593.63 | 53.24 | -99.88% |

The final complete performance suite passed every case/mode pair.  Its result
is `artifacts/perf/fastcalls-time-final/result.json` on slot D.  The focused
external-user `TIME_FASTPATH_REQUIRED` and vDSO ABI commands also exited zero.

### Futex profile and rejected fast paths

The baseline process ping-pong profile covered 306 Linux futex calls.  Its mean
transport phases were:

| Phase | Mean (us) |
|---|---:|
| publish -> claim | 25.046 |
| claim -> driver wake | 39.744 |
| driver wake -> LKL acquired | 8.949 |
| acquired -> syscall body | 18.171 |
| syscall body | 149.828 |
| syscall exit -> completion | 118.432 |
| completion -> reply | 9.518 |
| reply -> wake | 0.041 |
| worker unpark | 5.461 |
| publish -> unpark total | 375.195 |

The `syscall body` interval is not 150 us of futex hash-table work.  A wait
enters `futex_wait_queue()` and `schedule()`, while its peer's wake runs
`wake_up_q()`; both cross LKL's `__switch_to()`, whose host implementation
wakes the next task semaphore and blocks on the previous task semaphore.  A
100-round-trip process-futex switch profile found 2,991/2,990 semaphore
up/down calls and 2,996 voluntary switches on one dominant LKL host thread,
plus 2,943/2,989 semaphore calls and 2,988 voluntary switches on the other.
Thus the timed body contains repeated LKL host-thread semaphore handoffs and
the waiter-to-waker-to-waiter scheduler path, not just the futex bucket lock
and word check.  The timer thread recorded 2,901 waits and 220 callbacks over
the complete runtime, but these benchmark waits pass a null timeout; the timer
is background tick activity, not the futex wake source.

The 118.432 us `syscall exit -> completion` interval is outside the Linux
futex implementation.  Its measured supervisor components were 22.859 us
projection flush, 28.791 us xstate publication, 27.654 us signal check,
21.312 us unbind, and 11.991 us driver-to-owner transfer.  Those steps account
for 112.607 us; the remaining 5.825 us is completion bookkeeping.  Call
attribution assigned 283.168 us/call to the complete LKL dispatch for syscall
202.

The original 45/48 result did not describe a reproducible base-code parity
failure.  Slot D had a stale managed-LKL build, while the time fast call also
treated an as-yet-unprojected Linux output page as a writable native page.
`gettimeofday()` consequently returned success for its read-only fixture
target.  The runner now checks native mapping residency, falls back to LKL
when a valid Linux page is not projected, and checks the published
per-Linux-page permission mirror for mixed native-granule mappings.  After a
clean managed-LKL rebuild, the unmodified time-resource and futex fixtures
passed; the socket fixture, which also passed an isolated pre-rebuild rerun,
passed as well.  The complete result is 48/48 cases and 62/62 fixtures in
`artifacts/ext-user-parity-futex-repaired.json`.

The permission-safe raw `clock_gettime` path remains sub-microsecond:
206.880 ns cold and 148.960 ns warm over 100 samples.  The residency check
adds work relative to the earlier 49.37/53.24 ns result, but preserves Linux
`EFAULT` semantics.

A bounded in-worker precheck was retested after parity was green.  It only
considered aligned, no-timeout `FUTEX_WAIT` and `FUTEX_WAIT_PRIVATE`; a changed
word returned the Linux `-EAGAIN` enqueue-race result, and every unchanged
word, timeout, flag combination, wake, shared-key operation, signal/restart,
clear-tid, and robust-list case stayed under LKL queue ownership.  It passed
the focused gates but was rejected because every 100-sample mean regressed:

| Experiment | Process cold/warm mean (us) | Thread cold/warm mean (us) | Verdict |
|---|---:|---:|---|
| clean rebuilt baseline | 214.844 / 186.290 | 224.055 / 223.763 | retained |
| one `sched_yield`, post-yield check | 314.370 / 308.489 | 528.650 / 389.289 | reject: +46%/+66% process, +136%/+74% thread |

The yield fast call was removed.  No futex optimization survived qualification;
the retained change repairs parity and documents that a future root fix must
remove LKL scheduler/semaphore handoffs or supervisor completion work rather
than adding worker-side spinning or yielding.

## Syscall-exit bookkeeping lane

The retained change in `0130-ext-user-xstate-size.patch` copies the validated
external-user xstate metadata and its active `size` bytes instead of copying
the complete 16 KiB capacity in both directions.  The current x86-64 external
task state is 576 bytes, so each publication now copies 576 data bytes plus
metadata rather than 16,384 data bytes.  Validation remains in
`lkl_ext_user_set_xstate()` and continues to reject sizes above the fixed
capacity.

The one-change qualification used fresh 100-sample cold and warm runs on slot
D.  Means are microseconds per operation:

| Build | getppid cold/warm | Process futex cold/warm | Thread futex cold/warm | Verdict |
|---|---:|---:|---:|---|
| pre-change | 86.048 / 54.498 | 2361.948 / 250.339 | 235.733 / 234.868 | baseline; process-cold mean contains large outliers |
| active-size xstate copy | 52.183 / 45.756 | 196.771 / 190.508 | 233.079 / 195.444 | retain: warm means -16.0%, -23.9%, and -16.8% |

The complete selected-case results are
`artifacts/perf/syscall-exit-before-clean/result.json` and
`artifacts/perf/syscall-exit-xstate-size/result.json`.

A second experiment added completion flags for projection, xstate, and signal
work and fused unbind into the still-held LKL CPU.  It was removed because it
made all selected means worse: getppid was 71.641/87.809 us, process futex was
765.967/1533.644 us, and thread futex was 811.584/2252.725 us.  Although the
flags skipped individually empty helper calls, changing the final CPU handoff
altered scheduling/fairness and produced millisecond tails.  Its result is
`artifacts/perf/syscall-exit-fused/result.json`; no completion-flag API or
supervisor conditional remains.

The pre-change futex breakdown still attributes the 118.432 us
syscall-exit-to-completion interval to 22.859 us projection flush, 28.791 us
xstate publication, 27.654 us signal check, 21.312 us unbind, 11.991 us
driver-to-owner transfer, and 5.825 us other bookkeeping.  The retained patch
targets only the xstate publication's avoidable bulk copy; it does not claim
to eliminate the LKL CPU acquisitions inside those stages.
## Memory projection lane

All measurements in this section used slot C with 4 GiB of VM RAM.  The
retained root filesystem had SHA-256
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.

### Accepted change: file-backed fault-around

Patch `0120-perf-memory.patch` changes
`lkl_ext_user_project_fault_page()` to inspect a 16-page, VMA- and PMD-bounded
window after a file-backed fault.  Present PTEs are converted to projection
operations, physically contiguous operations are coalesced, and the window is
submitted through one projection callback.  Anonymous VMAs retain the
single-page path.  Unprojectable neighbours are skipped; the faulting page
remains mandatory.

The following values pool two 100-sample baseline runs and two interleaved
100-sample candidate runs.  Values are means in microseconds per fixture
operation (for first-touch cases, per page).

| Case | Mode | Baseline | Fault-around | Change |
| --- | --- | ---: | ---: | ---: |
| anon first touch | cold | 80.74 | 82.26 | +1.9% |
| anon first touch | warm | 84.58 | 83.39 | -1.4% |
| file first touch | cold | 97.24 | 4.56 | -95.3% |
| file first touch | warm | 64.40 | 4.78 | -92.6% |
| mmap+munmap 4 KiB | cold | 142.97 | 186.13 | +30.2% |
| mmap+munmap 4 KiB | warm | 123.78 | 135.61 | +9.6% |
| mmap+munmap 1 MiB | cold | 141.98 | 140.92 | -0.7% |
| mmap+munmap 1 MiB | warm | 173.11 | 154.54 | -10.7% |
| fork+exit+wait | cold | 6960.16 | 7286.34 | +4.7% |
| fork+exit+wait | warm | 7883.63 | 7159.28 | -9.2% |

The mmap 4 KiB mean was dominated by outliers: pooled medians changed
104.10 to 112.25 us cold and 102.91 to 102.57 us warm.  No mmap or fork code
changed.  A final build from the exact committed patch passed the focused
suite with 100/100 samples in each mode: anonymous first touch was
93.69 us cold and 53.63 us warm; file first touch was 3.17 us cold and
3.46 us warm.

Temporary opt-in timestamps split each LKL page-fault call around its
projection callback.  They were removed before the final build.

| Warm path | Fault events | LKL before callback | Projection callback | LKL after callback | Total |
| --- | ---: | ---: | ---: | ---: | ---: |
| anonymous | 25,534 | 4.52 us | 10.56 us | 4.85 us | 19.94 us |
| file-backed | 1,698 | 6.15 us | 10.73 us | 5.48 us | 22.36 us |

Each anonymous fault carried one operation.  File-backed callbacks averaged
1.2 coalesced operations, while the number of external faults fell by 15.0x.
The retained speedup therefore comes from eliminating native fault round
trips rather than making the approximately 10-11 us projection callback
itself cheaper.

### Measured rejected changes

Applying the 16-page scan to anonymous mappings was rejected.  Interleaved
measurements changed anonymous first touch from 80.31 to 172.83 us cold
(+115.2%) and from 113.03 to 172.15 us warm (+52.3%), despite reducing file
first touch by 90-95%.  The accepted patch limits fault-around to file VMAs.

A capacity-backed sorted mapping registry with binary-search insertion was
also rejected.  It did not remove the remaining O(N) overlap/revocation work
and its interleaved results were inconsistent: file first touch cold changed
69.7 to 87.6 us (+25.8%), mmap 4 KiB cold changed 127.1 to 163.8 us (+28.9%),
and mmap 4 KiB warm changed 112.8 to 157.5 us (+39.7%).  The experiment was
fully reverted.

Host-side multi-operation submission was tested and reverted before the
accepted change because the measured first-touch path still delivered one
operation per callback and did not improve the focused suite.  Fork notifier
whole-range revocation was left intact: it is the pre-PTE-change exclusion
boundary for other native threads, whereas the per-PTE hooks flush later.
Resume-carried MAP operations would require a control-page protocol change;
the lane did not retain an unmeasured protocol rewrite.

The exact final patch successfully rebuilt the pinned LKL tree, passed the
LKL test/smoke sequence run by `scripts/build-lkl.sh`, and passed the focused
anonymous/file first-touch suite.  The 48-case parity run, complete perf
suite, getppid hop profile, and exec-performance probe were not rerun after
the final one-line neighbour-error refinement.

### Supervisor RSS attribution

The PID1 baseline after moving runner reservation arrays to NOBITS reached
3,394,772 KiB maximum RSS and 64,972 KiB of swap.  At the snapshot nearest
`ssh.service` activation (430.908 seconds, host monitor elapsed 474 seconds),
`procstat -v` accounted for 3,206.54 MiB of resident mappings:

| Supervisor mapping | Resident MiB | Objects |
| --- | ---: | ---: |
| anonymous jemalloc extents | 1,995.77 | -- |
| translation code-storage memfds | 778.28 | 137 |
| LKL RAM memfd | 348.28 | 1 |
| shared decoder cache/runtime BSS | 56.81 | 1 |
| executable and library vnodes | 13.95 | -- |
| translation control memfds | 9.50 | 137 |
| other anonymous mappings | 1.64 | -- |
| thread stacks | 1.25 | 92 |
| control/time/other shared memory | 1.06 | -- |

The code-storage row combines the sparse dispatch table and emitted islands:
FreeBSD reports residency for the 256 MiB backing object, not for logical
subranges within it.  Likewise, decoder and translation metadata allocated by
jemalloc cannot be separated from anonymous extents by `procstat` alone.

Across the 37 snapshots from monitor elapsed 67 through 474 seconds, with 21
to 137 live code/control objects, least-squares
slopes were 5.393 MiB of code-storage RSS, 0.070 MiB of control RSS, and
7.977 MiB of anonymous-extent RSS per object.  Total accounted RSS scaled by
14.791 MiB per object (intercept 912.34 MiB).  This makes fixed per-worker
translation storage, rather than LKL's 512 MiB RAM object or residual swap,
the primary memory cost.

Source-level allocation sizes identify the anonymous component.  With 137
translators, the fixed 262,144-slot supervisor tables requested 1,096 MiB for
dispatch entries, 137 MiB for entry-to-block indices, and 137 MiB for incoming
link buckets.  Translation scratch blocks requested another 32.76 MiB.  The
demand-grown local decoder cache had a 736.4 MiB aggregate upper bound
(5.375 MiB per translator), and publication buffers had a 137 MiB upper bound.
The dispatch entries were therefore the largest fixed allocation.

Commit `fba9c2f` reserves the same maximum table address in the first island
but allocates only 8,192 slots initially.  At 75% occupancy it flushes staged
publication, doubles the table through 262,144 slots, rehashes active entries
and incoming links, publishes the new prefix at the unchanged address, and
updates every parked island context's mask.  Thus workloads exceeding 65,536
blocks retain the former maximum rather than failing at a lower cap.

At 109 live translators, a table-only PID1 snapshot accounted for 1,250.10 MiB
RSS: anonymous extents were 730.44 MiB and code-storage memfds were 233.24 MiB,
down from the baseline regression's 1,596.0 MiB and 586.6 MiB predictions at
the same object count.  Swap was 7,992 KiB and maximum RSS was 1,316,964 KiB.
The remaining largest per-worker allocation was the local decoder cache.

### Kept memory changes and timing qualification

The final lane is based on canonical stack-0016 tip `de12279`.  It retains
three measured memory changes:

| Change | Retained allocation effect | fork+wait | dynamic exec | translated cold compute |
| --- | --- | ---: | ---: | ---: |
| growable dispatch tables (`6c4bd23`) | initial table storage falls from 10 MiB to 320 KiB per translator | -56.55% | +14.53% | -0.23% |
| 4,096-entry local decoder cache (`f9a4547`) | decoder upper bound falls from 5.375 MiB to about 0.67 MiB per translator | +1.04% | -12.44% | +1.45% |
| immediate dirty-extent decay (`16708c1`) | completed worker extents are purged instead of retained for 1 second | -7.58% | -2.81% | -0.49% |

Percentages are operation means from locked ABBA interleaving on slot C,
four processes and 400 fixture iterations per side.  The first table trial's
dynamic-exec result includes one 87.4 ms candidate process; the other three
candidate process means were 64.2, 50.6, and 51.5 ms against 56.5, 56.8,
55.2, and 53.0 ms before.  The initially noisy decoder and decay results were
repeated independently.  On the repeat, decoder dynamic exec improved 12.44%
and its fork+wait result was +1.04%; decay improved fork+wait 7.58% and
dynamic exec 2.81%, while cold-compute wall time changed +0.25%.  The decay
trial therefore remained in the lane rather than being dropped.

The first complete post-change PID1 attribution, at the snapshot nearest
`ssh.service`, accounted for 1,800.98 MiB:

| Supervisor mapping | Resident MiB | Objects |
| --- | ---: | ---: |
| anonymous jemalloc extents | 936.18 | -- |
| translation code-storage memfds | 411.30 | 113 |
| LKL RAM memfd | 368.76 | 1 |
| shared decoder cache/runtime BSS | 56.81 | 1 |
| executable and library vnodes | 16.43 | -- |
| translation control memfds | 7.67 | 113 |
| other anonymous mappings | 1.64 | -- |
| thread stacks | 1.14 | 82 |
| control/time/other shared memory | 1.05 | -- |

Across 37 snapshots, emitted code-storage RSS scaled by 2.217 MiB per live
translator and anonymous RSS by 2.103 MiB per translator; total accounted RSS
scaled by 5.082 MiB per translator with a 667.93 MiB intercept.  Source sizes
then identified the fixed 1 MiB publication staging buffer as the next
largest avoidable anonymous allocation.

Commit `90954ed` makes that staging allocation start at 128 KiB and grow
geometrically, only when the pending batch requires it, through the former
1 MiB maximum.  Dense authenticated pages therefore remain one publication
batch; the change does not introduce a smaller flush threshold.  Locked
dynamic-exec ABBA measurements covered both an empty record cache and a
pre-populated cache:

| Dynamic exec | 1 MiB fixed buffer | adaptive buffer | Change |
| --- | ---: | ---: | ---: |
| cold, operation mean | 51.221 ms | 44.791 ms | -12.55% |
| cold, process wall mean | 5.464 s | 4.834 s | -11.53% |
| warm, operation mean | 60.722 ms | 57.436 ms | -5.41% |
| warm, process wall mean | 6.532 s | 6.208 s | -4.96% |

All sixteen buffer timing processes passed with 100 samples each.  Thus the
adaptive allocation both preserved dense-page publication behavior and did
not regress the measured cold or warm exec path.
## Lane F: duplicate resume and continuation measurements

The canonical external-thread stack through `c7bd200` was rebuilt after
deleting both managed LKL source and build directories.  Slot F then ran an
interleaved A/B/C comparison under `/root/bench.lock`: the page-image baseline,
`fc0f67d` (removal of the detached CPU-state resolver plus observed mid-block
continuations), and the additional syscall-fallthrough snapshot experiment
`6c37b3a`.  Each row combines two 100-sample runs after discarding the first
five samples of each run:

| Metric | Before mean / p50 (us) | `fc0f67d` mean / p50 (us) | `6c37b3a` mean / p50 (us) |
|---|---:|---:|---:|
| dynamic `/bin/true`, warm | 42,406 / 40,769 | 43,408 / 42,210 | 49,399 / 48,197 |
| `getppid` | 51.647 / 39.110 | 53.858 / 39.107 | 55.263 / 42.156 |
| process futex ping-pong | 397.625 / 380.141 | 429.758 / 383.257 | 405.588 / 392.034 |
| thread futex ping-pong | 437.639 / 413.845 | 422.372 / 383.588 | 534.809 / 356.968 |

Profiled dynamic execs had 67 resolver calls in each of 99 warm exec workers
in all three variants.  The detached-state fix instead removed 31 redundant
calls from the long-lived root worker (327 to 296); total profile records fell
from 7,175 to 7,144.  Pointer identity in the diagnostic trace showed that the
paired root calls used the same translator object, so the cause was the
`worker_set_cpu_state` detached path resolving a state which
`guest_worker_resume` immediately resolved again, not two separately-created
translator objects.  The additional `6c37b3a` table snapshot removed no warm
resolver call and regressed every primary latency median except the noisy
thread-futex median, so it was reverted.

Raw logs for that earlier experiment are retained on slot F at
`/root/lkl-freebsd-f/artifacts/perf-exec5-ab/`.  Its one-domain prototype was
not retained at that stage because the native translation-execution probe
entered the dispatcher without establishing a per-thread GS context.  The
qualified retry and completed gates follow.

### Native-GS context qualification and cutover

The qualified path installs the translation context as the native GS base once
per runner thread/context, including signal-frame restoration.  Translated
explicit and REP-string guest-GS operands are lowered through the emulated
`gs_base`; all islands owned by one translator use one context.

The complete external-user parity run on slot F passed **48/48 cases and 62/62
fixtures**, with every required external-user trace present and a stable source
fingerprint.  This includes the expanded signal matrix, thread ABI, thread
signals, lifecycle stress, ISA/JIT guest-GS coverage, and PFN-reuse coverage.
The result is retained at
`/root/lkl-freebsd-f/artifacts/ext-user-parity-gs-full.json`.

The compile-time A/B was run under `/root/bench.lock` in A/B/B/A order on the
same slot.  A is the old RIP-relative context path and B is native GS.  Every
leg contains 100 samples per row; the table reports warm mean / p50 in
microseconds.

| Metric | A1 | B1 | B2 | A2 | B pooled vs A pooled |
|---|---:|---:|---:|---:|---:|
| dynamic `/bin/true` | 30,475.769 / 29,563.545 | 27,866.003 / 27,180.285 | 29,083.845 / 28,297.325 | 29,537.529 / 28,411.660 | -5.10% / -4.31% |
| `getppid` | 34.455 / 29.691 | 45.203 / 30.586 | 46.321 / 31.174 | 54.627 / 34.313 | +2.74% / -3.51% |
| thread futex ping-pong | 323.101 / 280.585 | 350.588 / 300.342 | 368.497 / 322.919 | 362.544 / 304.660 | +4.88% / +6.50% |
| process futex ping-pong | 414.667 / 332.588 | 448.214 / 299.385 | 322.145 / 300.513 | 371.726 / 307.761 | -2.04% / -6.32% |
| fork + exit + wait | 9,840.949 / 9,567.652 | 4,046.791 / 3,935.945 | 3,751.261 / 3,468.054 | 4,826.355 / 4,830.594 | -46.83% / -48.58% |

The thread-futex increase is smaller than the A-leg run-to-run spread
(39.443 us mean and 24.075 us p50), so it is not a regression beyond measured
noise.  Dynamic exec and fork improve, and the remaining rows straddle the
control spread.  The native-GS path is therefore retained unconditionally.
The build switch, RIP-relative context emitter/dispatcher branches, and
`TRANSLATION_RELOC_RELATIVE_CONTEXT` were removed rather than left as a
fallback.  Raw ABBA artifacts are retained under
`/root/lkl-freebsd-f/artifacts/perf-exec-gs-abba/`.

## Integrated performance stack qualification

The final integration was compared with `0c78ff3` on slot C under
`/root/bench.lock` in A/B/B/A order.  A clean source cutover and managed-LKL
rebuild were used for each revision; both revisions used the same benchmark
fixtures and a disposable copy of the verified root filesystem.  Each leg
contains 100 samples per row.  The table pools both A legs and both B legs
(200 samples per revision); negative changes are improvements.

| Lane | Mode | `0c78ff3` mean (us) | `bf4829f` mean (us) | Change | `0c78ff3` p50 (us) | `bf4829f` p50 (us) | p50 change |
|---|---|---:|---:|---:|---:|---:|---:|
| `getppid` | cold | 48.363 | 36.985 | -23.5% | 29.922 | 27.151 | -9.3% |
| `getppid` | warm | 51.483 | 38.669 | -24.9% | 32.746 | 27.768 | -15.2% |
| `clock_gettime` | cold | 43.543 | 0.140 | -99.7% | 29.735 | 0.133 | -99.6% |
| `clock_gettime` | warm | 65.051 | 0.139 | -99.8% | 81.755 | 0.135 | -99.8% |
| futex thread | cold | 382.969 | 179.725 | -53.1% | 295.277 | 132.498 | -55.1% |
| futex thread | warm | 368.800 | 190.851 | -48.3% | 299.089 | 146.550 | -51.0% |
| futex process | cold | 326.032 | 223.753 | -31.4% | 298.208 | 157.134 | -47.3% |
| futex process | warm | 325.743 | 172.480 | -47.1% | 304.841 | 145.778 | -52.2% |
| anonymous first touch | cold | 88.072 | 65.013 | -26.2% | 59.617 | 47.215 | -20.8% |
| anonymous first touch | warm | 120.719 | 76.856 | -36.3% | 79.255 | 53.273 | -32.8% |
| file first touch | cold | 113.341 | 3.431 | -97.0% | 73.105 | 3.053 | -95.8% |
| file first touch | warm | 83.196 | 5.272 | -93.7% | 62.358 | 3.249 | -94.8% |
| `mmap` + `munmap`, 4 KiB | cold | 170.316 | 155.407 | -8.8% | 124.107 | 177.928 | +43.4% |
| `mmap` + `munmap`, 4 KiB | warm | 132.697 | 86.599 | -34.7% | 108.668 | 67.115 | -38.2% |
| `mmap` + `munmap`, 1 MiB | cold | 153.285 | 148.297 | -3.3% | 115.406 | 161.833 | +40.2% |
| `mmap` + `munmap`, 1 MiB | warm | 117.080 | 93.496 | -20.1% | 113.538 | 76.518 | -32.6% |
| thread create + join | cold | 5,239.086 | 1,090.519 | -79.2% | 5,228.713 | 972.620 | -81.4% |
| thread create + join | warm | 5,221.751 | 1,040.647 | -80.1% | 5,192.355 | 961.098 | -81.5% |
| fork + exit + wait | cold | 9,981.618 | 960.980 | -90.4% | 9,684.094 | 901.787 | -90.7% |
| fork + exit + wait | warm | 9,811.118 | 988.588 | -89.9% | 9,790.293 | 856.327 | -91.3% |
| static exec | cold | 18,240.727 | 2,838.705 | -84.4% | 18,437.162 | 2,619.546 | -85.8% |
| static exec | warm | 17,648.284 | 2,773.414 | -84.3% | 17,752.055 | 2,637.119 | -85.1% |
| dynamic `/bin/true` | cold | 52,322.808 | 23,996.685 | -54.1% | 49,053.742 | 22,823.683 | -53.5% |
| dynamic `/bin/true` | warm | 49,456.347 | 20,485.749 | -58.6% | 46,473.435 | 18,988.125 | -59.1% |
| `uname -a` | cold | 59,562.895 | 29,128.863 | -51.1% | 55,393.144 | 28,597.662 | -48.4% |
| `uname -a` | warm | 58,206.362 | 27,044.513 | -53.5% | 55,035.539 | 25,322.118 | -54.0% |
| `bash -c true` | cold | 123,724.516 | 65,181.161 | -47.3% | 120,380.008 | 63,447.213 | -47.3% |
| `bash -c true` | warm | 122,182.463 | 58,658.084 | -52.0% | 118,656.999 | 55,422.005 | -53.3% |

No operation mean regressed.  The two cold `mmap` p50 increases were not
mean regressions: their pooled means improved 8.8% and 3.3%, and both warm
means and medians improved substantially.  No integrated lane therefore
required removal.  Raw results are retained in
`artifacts/integration-abba/`.

The parity harness now copies `build/ubuntu-rootfs.ext4` to a disposable image
and checks the canonical SHA-256 before and after every full run.  The
qualification run passed 48/48 cases and 62/62 fixtures; prepare and cleanup
both passed, and the canonical hash remained
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.

### Warm-zygote idle lifetime correction

The integrated PID1 workload exposed an intermittent `-EPIPE` from
`exec_spawn_external`. A deterministic reproducer filled the four-worker
pool, left the replacement zygote child idle for 12 seconds, and then claimed a
worker. The pre-fix run stopped with `exec_spawn_external=-32`. An inherited
FreeBSD syscall trace identified the failing operation as the 32-byte
`sendmsg(MSG_NOSIGNAL)` start-header handoff; the preceding zygote command and
descriptor reply writes succeeded, and no `SIGPIPE` was delivered.

The warm child was using the ordinary 10-second bootstrap receive timeout.
After that timeout it exited, but `serve()` still retained its pid and socket
as the next idle child. The next pool refill therefore received that stale
socket and wrote the start header to a closed peer. `receive_start()` now
waits without a deadline. This does not make child lifetime unbounded: the
serving zygote owns the idle child, kills it when the service channel closes,
and the client kills an assigned child if its bounded start transaction
fails.

On slot A, the exact 12-second reproducer passed 3/3 with zero EPIPE. Two
independent stress runs each completed eight concurrent shells issuing 500
dynamic `/bin/true` executions: each runtime reported 4,008 forks, 4,000
execs, 4,008 resource reclaims, result zero, and no EPIPE. The vfork+exec
fixture then completed 50/50 with 50 result-zero runtime stops and no EPIPE.
The clean external-user matrix passed 48/48 cases and 62/62 fixtures with
stable source and canonical-image hashes in
`artifacts/ext-user-parity-spawn-epipe-final.json`.

The final integrated stack also passed two consecutive stock Ubuntu PID1 boots
with `LKL_EXT_USER=1` on slot A (acceptance run
`20261019T114019821720Z`).  Both runs reached active `ssh.service`; DHCP, SSH
command, interactive-PTY, and stop probes returned zero.  Both runtime drivers
and `lkl_service_shutdown` returned zero, the canonical image retained SHA-256
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`,
and disposable images, mounts, and networking were cleaned.

### Native-thread control-slot retirement

The process runtime previously reused control slot 2 immediately after joining
each native thread.  FreeBSD had already published the thread's clear-tid word
and the supervisor had unmapped its control page, but the old LWP could still
be completing final kernel teardown.  Remapping the next control page at the
same address during that interval produced an intermittent lost wake:
`UMTX_OP_WAKE` returned zero while the new runner remained blocked in
`UMTX_OP_WAIT_UINT`, and `exit_retire` eventually returned `-ETIMEDOUT`.

Thread slots now rotate instead of immediately reusing slot 2.  A wrapped slot
is remapped only after one nonblocking `thr_kill2(..., 0)` check reports
`ESRCH`; a still-live slot returns `EAGAIN` so the supervisor can try another
unoccupied slot.  Exhausting all finite candidates takes the existing bounded
clone deadline, emits one `native_thread_slot_wait` event, and retries rather
than spin-waiting in the runner.

The exact pre-fix revision `6cf4fff` failed the thread ABI in round 10 and
again in round 30 during independent reproductions.  With rotating slots, the
same ABI passed 100/100 with zero all-slot waits.  The wraparound lifetime
fixture completed 73 creates, exits, and resource reclaims; lifecycle stress
passed 12/12, revoke concurrency passed, and translated parity passed 48/48
cases and 62/62 fixtures with the canonical root filesystem unchanged.

Slot B measured `thread_create_join` in A/B/B/A order under
`/root/bench.lock`, with 100 samples per mode in each leg.  The table pools
both legs (200 samples per revision); negative changes are improvements.

| Mode | `6cf4fff` mean (us) | rotating slots mean (us) | Change | `6cf4fff` p50 (us) | rotating slots p50 (us) | p50 change |
|---|---:|---:|---:|---:|---:|---:|
| cold | 823.741 | 844.700 | +2.5% | 733.212 | 787.904 | +7.5% |
| warm | 873.872 | 778.660 | -10.9% | 816.295 | 719.178 | -11.9% |

All four benchmark legs passed and retained canonical root filesystem SHA-256
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.
## Scheduler handoff lane (C0)

The opt-in C0 counters were measured on slot B with
`LKL_SWITCH_PROFILE=1` and `LKL_CALL_ATTRIBUTION=1`. Each row below is the
warm total attributed to one benchmark operation; `proxy handoffs` is the sum
of non-jump switches, remote-jump switches, and CPU semaphore waits.
Snapshots are process-global monotonic deltas, so concurrent mediated-call
windows can overlap and the rows are suitable for like-for-like comparisons,
not exclusive event ownership.

| warm workload | mean latency | non-jump | remote jump | CPU-sem wait | proxy handoffs | exit resched | timer reprogram / wake / callback |
|---|---:|---:|---:|---:|---:|---:|---:|
| getppid | 61.957 us | 0.58 | 0.50 | 0.58 | 1.66 | 0.00 | 1.86 / 0.75 / 0.003 |
| thread futex round trip | 495.375 us | 52.43 | 49.58 | 55.65 | 157.66 | 0.00 | 162.19 / 62.48 / 0.07 |
| process futex round trip | 520.330 us | 52.04 | 49.30 | 55.23 | 156.57 | 0.02 | 167.30 / 65.76 / 0.06 |
| fork+wait | 16.151 ms | 6.90 | 5.89 | 9.61 | 22.40 | 0.00 | 24.74 / 9.62 / 0.04 |

This refutes the design estimate of zero handoffs for mediated getppid and
8 plus 0--10 for one futex round trip on the current stack. The revised C5
order and gates are recorded in `SCHED_DESIGN.md`: remove idle transitions
first, classify and remove runnable-kthread handoffs second, and do not budget
a two-handoff saving for exit rescheduling, which was absent or negligible.

Raw C0 data and the derived count summary are under
`artifacts/perf-sched/c0/`. After the KVM host recovered, every timing verdict
was rerun as an ABBA comparison on slot B while holding the host-wide
`/root/bench.lock`; each cell below averages the two warm 100-sample runs.

| step | getppid | thread futex | process futex | fork+wait | verdict |
|---|---:|---:|---:|---:|---|
| C0 before C1 | 46.24 us | 367.28 us | 379.86 us | 8.403 ms | baseline |
| C1 `sigsetjmp(env, 0)` | 44.55 us (-3.66%) | 363.47 us (-1.04%) | 339.23 us (-10.69%) | 8.413 ms (+0.11%) | rejected after exec |
| C1 before C2 | 51.75 us | 402.17 us | 376.23 us | 9.719 ms | baseline |
| C1+C2 kqueue timer | 47.86 us (-7.52%) | 392.69 us (-2.36%) | 374.89 us (-0.36%) | 9.667 ms (-0.53%) | rejected after exec |
| C2-only before/after | 56.21 / 48.57 us | 430.28 / 545.46 us | 596.68 / 482.26 us | 9.019 / 8.827 ms | rejected: thread futex +26.77% |
| C2 before C3 | 52.10 us | 624.38 us | 984.61 us | 15.394 ms | baseline |
| C3 defer exit resched | 50.69 us (-2.70%) | 647.63 us (+3.72%) | 617.18 us (-37.32%) | 14.806 ms (-3.82%) | rejected |

The same locked ABBA sequence measured static, dynamic-cold, and dynamic-warm
exec warm-after-first means. C0 was 18.894/53.426/54.244 ms; C1 was
21.632/61.286/56.322 ms (+14.49%/+14.71%/+3.83%). Adding C2 recovered some
cost but the cumulative C1+C2 result was 18.689/57.805/56.199 ms
(-1.09%/+8.20%/+3.60% against C0). Thus C1 and both C2 forms violate the
keep-only-faster rule despite their focused microbenchmark wins.

The C3 process-futex pair crossed a large host-load swing and is not a causal
37% result; C0 counted only 0--0.02 exit reschedules per operation, and C3
also regressed thread futex. C1 and C1+C2 nevertheless passed all 48 parity
cases (62 fixtures), including the parity manifest's vfork x50 cases and
12-round lifecycle stress. C2 additionally passed the native host-timer
replacement probe, including its 1,024-callback rearm chain. None of C1--C3
is present in the final patch. Machine-readable data are under
`artifacts/perf-sched/{c1-clean-ab,c2-ab,c2only-ab,c3-ab,exec-ab,parity}/`.

### C5 idle fiber result

The first C5 substep moves only the idle task onto a guarded 64 KiB fiber;
kernel threads remain pthread-backed. The slot-B ABBA sequence used the same
host-wide `/root/bench.lock` and warm 100-sample method as C1--C3. The raw
records are under `artifacts/perf-sched/c5-idle-abba/{c0a,c5a,c0b,c5b}/`.

| warm workload | C0 | idle fiber | change | C0 / idle-fiber proxy handoffs per operation |
|---|---:|---:|---:|---:|
| getppid | 36.498 us | 36.065 us | -1.19% | 1.659 / 0.00044 |
| thread futex round trip | 211.156 us | 183.055 us | -13.31% | 157.66 / 12.00 |
| process futex round trip | 197.160 us | 167.138 us | -15.23% | 156.57 / 12.13 |
| fork+wait | 10.568 ms | 9.903 ms | -6.29% | 29.75 / 3.97 |
| static exec | 23.255 ms | 21.682 ms | -6.76% | — |
| dynamic exec, cold cache | 64.843 ms | 64.926 ms | +0.13% | — |
| dynamic exec, warm cache | 73.887 ms | 60.896 ms | -17.58% | — |

The cold dynamic-exec delta is neutral at this sample size; every other
workload improved. Most importantly, the targeted proxy fell by roughly 146
handoffs per futex round trip without converting kernel threads. Fiber stack
painting reached 5,168 of 65,536 bytes (7.9%), below the 50% gate.

The idle-fiber branch was then rebased onto integration base `perf-next`
`0954530`, which includes the native thread-slot retirement fix. A new locked
A/B/B/A sequence compared that exact base with the idle-fiber build. All four
complete performance-suite legs passed, each with 100 samples per mode and an
unchanged canonical rootfs hash. Pooled operation means were:

| workload | `perf-next` | idle fiber | change |
|---|---:|---:|---:|
| getppid, warm | 49.991 us | 22.300 us | -55.39% |
| thread futex round trip, warm | 165.498 us | 58.826 us | -64.46% |
| process futex round trip, warm | 163.396 us | 63.322 us | -61.25% |
| fork+wait, warm | 778.054 us | 461.638 us | -40.67% |
| thread create+join, warm | 824.782 us | 605.822 us | -26.55% |
| static exec, warm | 2.273 ms | 1.404 ms | -38.26% |
| dynamic exec, cold cache | 19.387 ms | 14.086 ms | -27.35% |
| dynamic exec, warm cache | 19.035 ms | 13.118 ms | -31.09% |

Every primary row improved after re-baselining. Raw records are under
`artifacts/perf-sched/perf-next-idle-abba/{base-a,idle-a,idle-b,base-b}.json`.

## Exec-in-place and independent-endpoint retirement (R1/R2)

R1 re-images only the same Linux process with unchanged credentials and an
unshared old mm. A shared mm, credential transition, retained mapping-source
capability, or native-thread endpoint takes the fresh pool-worker path.
Workers that have executed Linux code never return to the pool.

R2 moves native retirement off the exec/exit acknowledgement path only for
parked, independent pool process endpoints. Native threads, shared-VM workers,
vfork endpoints and workers with native-child links retain synchronous teardown.
This boundary deliberately avoids changing the existing shared-thread retirement
path while its `THREAD_EXIT` timeout is under investigation in the base lane.
The native retirement queue and Linux mm-release workqueue each admit at most
32 pending entries; overflow applies backpressure rather than accumulating pins.
The final real mm user synchronously proves native unmapping and drops the
projection pin before stock Linux `exit_mmap`, preserving exec and wait/seal
semantics without waiting for native death. Explicit host pin releases use
the bounded Linux workqueue; shutdown flushes it before root-mm release/halt.

### Reproducible exec/exit memory observations

`make probe-exec-memory-churn` runs the `exec_memory_churn` fixture through
`scripts/rootfs_isolation.py`'s disposable-image API. One supervisor executes
10,000 fork/exec/exit/wait cycles, with Linux `sysinfo` and native supervisor RSS
observations at iteration 0 and every 1,000 cycles. Raw observations, process
counts, actual runtime status, shutdown status, and canonical-image hashes are
preserved under `artifacts/exec-memory-churn/`. The command checks all 10,000
lifecycle completions and shutdown result 0; its exit status alone is **not**
a no-growth verdict. Compare the complete warm series (iterations 1,000–10,000)
in `summary.json`, including both Linux free memory and supervisor RSS, before
making that claim.

`make probe-exec-seal-churn` checks 1,000 exec/exit cycles holding writable
memfd mappings. Every parent wait is followed immediately by `F_SEAL_WRITE`;
no native retirement drain may hide delayed Linux VMA/file teardown. The
regression reproduced exit status 17 (seal rejected) against the deferred-pin
implementation before the last-real-user teardown hook.

The PID1 first-boot probe also uses the common isolation helper for preparing
and removing its disposable rootfs, while retaining its existing canonical
hash checks, status records, and explicit preserve-image option.

### Qualification checkpoint

The last-real-user kernel build and native frontend rebuild completed on slot C.
Both the original `2c54e37` and execution-table-reset `7795b1a` passed full
external-user parity: 48/48 cases, 62/62 fixtures, stable canonical image and
source fingerprints. Both also passed 1,000 wait-then-seal exec cycles.

PID1 exposed an R1 defect: reimage cleared the supervisor translation entries
but retained the shared native execution table. Two runs jumped to
`0x62834c20` in the old `0x62000000` island after exec allocated its new island
at `0x60000000`. Commit `7795b1a` clears the parked execution table before
discarding its alias. The subsequent first PID1 run reached 329 execs and
approximately 824 seconds, rather than the old deterministic loader crash.
It nevertheless failed: a kswapd MMU-notifier callback returned `-22`, the root
worker became non-live, the event loop returned `-22`, and shutdown returned
`-16`. The second run reached 339 execs and 295 seconds before the same
`external_user_projection_failed` (`stage=invalidate`, result `-22`) retired
the root worker; shutdown again returned `-16`. Main classified both as the
known base reclaim bug. Neither run satisfies a literal shutdown-0 PID1 gate.

On `7795b1a`, thread ABI was 19/20; the failure was the known second-thread
exit-group finish `-110`. Lifecycle was 11/12: round 12 printed fixture success,
process status 0 and zero leftover handles, but timed out during final shutdown
(actual exit 124), so it is not a pass. Vfork was 50/50 and poweroff 100/100;
shm, signal matrix and translated faults passed. Raw evidence is under
`artifacts/exec-inplace/{parity-table-fixed.json,parity-table-fixed-logs/,
gates-table-fixed/}`.

An additional interleaved ABBA lifecycle comparison ran 12 rounds per build:
the fixed candidate passed 12/12; `c156827` passed 11/12 and crashed with
SIGSEGV after fixture success, zero handles and process status 0, in the same
final-shutdown phase. Its core resolves to `exit_pi_state_list` →
`futex_exit_release` → `lkl_external_exit_mm` →
`lkl_external_task_prepare_halt` → `main`. Main accepted the shutdown issue
as baseline failure and released the candidate for sealing/timing.
Evidence: `artifacts/exec-inplace/lifecycle-interleaved/{summary.json,
1-4-base.log,base-crash-backtraces.txt}`.

The 10,000-cycle memory run completed with shutdown 0. Warm Linux free memory
was constant at 246,140,928 bytes; supervisor RSS grew from 83,056 to 335,800 KiB
(+252,744 KiB). The exact sealed `c156827` baseline also completed with shutdown
0 and grew from 84,016 to 336,004 KiB (+251,988 KiB). **Absolute no-growth fails
on both builds.** Main explicitly replaced this lane's memory criterion with
growth no worse than baseline within 5%; the fixed candidate differs by +0.30%
and passes that baseline-relative criterion. The existing retention is assigned
to a separate lane, not hidden by allocator purging. Complete observations are
in `artifacts/exec-inplace/{memory-baseline-valid,memory-table-fixed}/summary.json`.

The A baseline is `c156827200a3346b96916e40e9d0b056d6ee97c5` (3aa0187 plus
the ReapRace 7b4211c cherry-pick). Its preserved kernel provenance matches
the locked patch set and configuration; Measure's forced frontend build and
immutable seal succeeded. Measure's exact-baseline A/A is calibrated in
`/root/lkl-freebsd-f/artifacts/bench/aa-exec-c156827-20261023.json`. The old
`2c54e37` seal was never timed. The fixed candidate's functional exceptions
are explicitly accepted as baseline failures. A fresh immutable `7795b1a`
seal passed source/provenance checks and forced frontend rebuild at
`/home/builder/lkl-exec-inplace/artifacts/bench/sealed-7795b1a-r1r2-candidate/`.
Its `build.json` is banked as
`artifacts/exec-inplace/candidate-table-fixed-seal.json`; Measure owns the
released candidate A/B.



### Retained timing decision

The already-completed strict sessions compared sealed `7795b1a` against
sealed `c156827` on slot F with cache off, lock-scoped pinning, 25 samples
per leg and paired-bootstrap 95% confidence intervals. Fork+exit+wait
improved in both sessions: B/A `0.802069` (CI `[0.699308, 0.848903]`, 16
pairs) and `0.801764` (CI `[0.768910, 0.869919]`, 32 pairs), approximately
**19.8%** each. Both exceeded the retained 11.845% A/A detection half-width.
Static exec, dynamic exec and thread create+join remained undecided; this
is not a claim that their costs improved or were equivalent. Both overall
harness verdicts were inconclusive, with driver status 0 and no rejected
environment or noisy controls. R1/R2 is retained for the repeated fork win,
not for an unproven exec-latency benefit.

Timing evidence: `artifacts/bench/exec-inplace-7795b1a-20261102.json` and
`artifacts/bench/exec-inplace-7795b1a-20261103.json` in the `perf-measure`
worktree and `/root/lkl-freebsd-f/` on kvmhost. The following integration
qualification uses a new base; it does not relabel or repeat those timings.


### Integration qualification on `6a38083`

The R1/R2-only replay was rebased onto `perf-next` `6a38083` as source tip
`0037440`. It excludes `7b4211c` and `bed18be`, retains the PID1 isolation
script change (original `9b1a73d`, replayed as `3474f77`), and keeps the
shutdown projection-release flush and leftover-handle diagnostic. No reap
semantics change was needed for these gates.

Both the exact `6a38083` baseline and candidate rebuilt LKL and native
frontends on slot C (SSH 2242, FreeBSD 14.4-RELEASE GENERIC). All runtime
gates used `LKL_EXT_USER=1`; parity used `--make gmake`. Image-backed
runs used `scripts/rootfs_isolation.py`, directly or through its
`DisposableRootfs` API. No failing attempt was retried.

| Gate | Actual result |
|---|---|
| External-user parity | 48/48 cases, 62/62 fixtures; status 0 |
| Wait-then-seal exec churn | 1,000 forks/execs/exits/reaps; status 0, shutdown 0, zero leftover handles |
| Memory churn | Both builds completed 10,000 cycles; status 0 and shutdown 0 |
| Lifecycle | 10/10 status-0 rounds |
| Vfork | 50/50 status-0 rounds |
| Thread ABI | 20/20 status-0 rounds; no `-110` exception needed |
| PID1 | 2 attempts, both status 1, neither timed out; both match the allowed reclaim-invalidate `-22` signature |

Warm Linux free memory was constant at 246,140,928 bytes on both builds.
Baseline supervisor RSS grew from 90,752 to 339,496 KiB (+248,744 KiB);
candidate RSS grew from 85,724 to 336,652 KiB (+250,928 KiB).
Candidate warm growth is **0.878%** above this exact baseline, inside the
accepted 5% bound. Absolute no-growth still fails on both.

PID1 signatures (paths relative to `artifacts/exec-merge2/gates/`):

* Run 1: `pid1-1-runtime.log:1103800-1103803` records
  `external_user_projection_failed`, `stage=invalidate`, result `-22`,
  mm IDs 1/590/559/562. The reclaim/compaction callback reports `-22`
  in blockable context (`kcompactd0`). Runtime stop is `-22` at line
  1104306, after 472 forks and 335 execs, at approximately 292.495 seconds.
  The cleanup diagnostic reports 4 leftover handles (line 1104368);
  service shutdown returns `-16` (line 1104713).
* Run 2: `pid1-2-runtime.log:1154337-1154339` records the same
  invalidate `-22` failure, mm IDs 1/596/590. The callback reports `-22`
  in blockable context from `kswapd0` (lines 1155132-1155135).
  Runtime stop is `-22` at line 1154827, after 462 forks and 331 execs,
  at approximately 628.341 seconds. Cleanup reports 10 leftover handles
  (line 1154887); service shutdown returns `-16` (line 1155223).

These are accepted baseline-failure exceptions, **not** two successful
PID1 boots or shutdowns. The native-gates and outer driver statuses remain
1 because these failures were preserved.

All image-backed runs kept canonical SHA-256
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.
Parity's before/after source fingerprint was
`2fef5d7db29c04b60664722da4328ffdd051e6f1b3fd2907eafa0866b9153287`.
Both PID1 status files confirm source-image unchanged and disposable images
removed. Slot C had no remaining gate/build processes or disposable ext4
images after qualification; the pre-existing elfldr emulator was left alone.

Evidence is mirrored locally in `artifacts/exec-merge2/` and on kvmhost
under `/root/lkl-freebsd-c/artifacts/exec-merge2/`: `driver-status.json`,
`parity.json`, `parity-logs/`, both `memory-*/summary.json` files,
`gates/summary.json`, per-round logs, PID1 runtime/status records, and
`{base,candidate}-kernel/` build/configuration/provenance logs.
The locked final patch hashes are unchanged:
`0150-exec-inplace.patch` =
`2cd14e8b962030053dcfba8e5a2c9837bcb7b426c2028d0b3dac2b8eb4d0c9ad`;
`0151-async-projection-release.patch` =
`e2675658a8e25a8f6979d76462f4b8bb6a23144f04b108492af223d435513cc3`.

## Page-image fast-time RCX relocation correctness

With `LKL_TRANSLATION_IMAGE_VERIFY=1`, the `6a38083` dynamic-exec baseline
aborted at guest PC `0x1249c0` on its second exec. The block contains
`ENDBR64; mov $12,%eax; syscall`. Both fresh and cached images were 696 bytes
with the same guest end and two exits. The only differing bytes were offsets
310--312: fresh emission contained `00 00 00`, while the rebased image
contained `cb 49 12`. The eight-byte immediate at 310 was respectively zero
and `0x1249cb`, the architecturally required post-SYSCALL RCX value.

`emit_time_restore` recorded an absolute guest relocation for the fast-clock
success arm but emitted a zero placeholder rather than the immediate.
Rebasing therefore repaired an incorrect fresh image and triggered the
verification abort. Fresh emission now writes `next` directly, without
changing image verification, cache admission, or relocation policy.

`build/freebsd_translation_rebase` checks initialized absolute guest fields
and byte-identical relocated versus fresh code at three placements, with
the time fastcall both disabled and enabled. Run it natively with
`gmake build/freebsd_translation_rebase && build/freebsd_translation_rebase`.

The focused native FreeBSD slot-D regression failed before the fix after
three checks with `offset=310 actual=0 expected=0x1249cb`; after the fix all
six placements passed. The same isolated build completed 100 dynamic execs
and all 32 alternating true/false file-reuse execs with image verification
enabled. Both workload supervisors exited zero. Disposable-rootfs cleanup
preserved canonical SHA-256
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.
Logs are under `artifacts/cache-rebase/{debug,fixed-profile-separated,fixed-reuse}.*`.
