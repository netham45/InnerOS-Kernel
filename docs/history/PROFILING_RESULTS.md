# Bounded PS5 profiling results

## PS5 umtx cutover — 2026-10-21

The control transport now uses the same cross-process `UMTX_OP_WAIT_UINT` /
`UMTX_OP_WAKE` protocol on Prospero and FreeBSD after the unchanged 256-load
short spin. `wait_state` supplies the structured `_umtx_time` ABI with an
explicit monotonic clock and the existing request deadline. Thread retirement
uses that ABI with its existing coarse 100 ms liveness interval. Every
post-initialization control-state publisher wakes the shared state word,
including supervisor ownership/terminal publications; initial runner
publication also wakes. The Prospero nanosleep path and the profile-only
forced-poll/K16P switch are deleted, not retained as fallbacks.

### Why polling existed

`8fed8e59891f4c71e5c4048c113b41a2359f0e48` (2026-10-19,
“ps5: restore native signal and wait ABI fixes”) introduced the Prospero-only
poll. Its comment attributes the workaround to `EINVAL` from the SDK's legacy
FreeBSD-11 `timespec` timeout layout. The commit has no standalone timeout
measurement or fuller rationale. A new bounded U0 probe exercised both layouts
on this PS5: **both accepted** a 20 ms timeout and returned `ETIMEDOUT` (native
errno 60), after 20.131431 ms for the 16-byte `timespec` and 20.125017 ms for the
24-byte `_umtx_time`. Thus the historical rejection is **not reproducible on
the current console/build**; it must not be described as a current PS5 limit.
The structured form also passes on K4/K16. The probe remains in calibration.

### U1: target met

Ten retained batch samples after three warmups; means are per request. The
matched baseline below was rebuilt from **`1e49e8c`**, using its transport,
trampoline and unit-probe sources with unchanged profile runtime/stage objects.
All compiler/link commands and payload digests are retained. This rerun matters:
the earlier published captures used the older emitter before the final atomic
profile-output change, and are not a logging-identical workload comparison.

| PS5 U1 operation | Matched `1e49e8c` mean | umtx mean | umtx p50 | umtx observed p99 |
| --- | ---: | ---: | ---: | ---: |
| COPY_IN 8 bytes | 204.654 µs | **5.096 µs** | 4.710 µs | 6.490 µs |
| No-op mprotect | 198.184 µs | **8.977 µs** | 8.434 µs | 16.057 µs |
| Projection RESERVE | 209.375 µs | **9.503 µs** | 8.058 µs | 16.192 µs |

COPY8 improves **40.16×** against the matched baseline, or **39.17×** against
the previously reported 199.618 µs. Calibration exits 0 and leaves no added
native PID. This is a measured transport improvement, not a CPU-scaled formal
closure verdict for every profiling hypothesis.

### Bounded BusyBox and generator windows

Both variants use the same 145 s runner / 175 s watchdog / 180 s collector caps.
The new BusyBox `/init` completes with `BUSYBOX_BOOT_PASS`, root exit 0,
`orderly=1`, 8 forks, 10 execs, 8 exits/reaps/reclaims and **545 Linux calls**.
The matched polling baseline times out with `-ETIMEDOUT`, `orderly=0` and
**214 calls**; that failure is retained. Both standalone generator runs
complete the same **33 calls**, without fork or exec.

| Workload | Matched baseline runtime | umtx runtime | Baseline calls / 180 s | umtx calls / 180 s |
| --- | ---: | ---: | ---: | ---: |
| BusyBox `/init` | 143.556 s (timeout) | 74.940 s (complete) | 268.3 | **1309.0** |
| `snapd-env-generator` | 40.006 s (complete) | 5.151 s (complete) | 148.5 | **1153.2** |

Runtime here is the existing guest-driver `CLOCK_MONOTONIC runtime_stop`
receipt, not a new clock or changed guest timer. Calls/180 s are **normalized
rates**, not a claim that completed workloads were repeated for 180 s:
`calls × 180 / runtime`. The progress-rate ratios are 4.88× and 7.77×.
Independent-clock closure remains unavailable. For transparency, host payload
collection durations were 134.160→72.029 s (BusyBox) and 40.451→9.225 s
(generator); their corresponding rates are 287.1→1362.0 and 146.8→643.9
calls/180 s. Forwarding/setup/drain time is not guest runtime.

The requested pair mean uses the existing ratio estimator:
`(SHARED_PRE/POST Q+K + their exclusive phase ns) / SHARED_POST count`.
It is not a distribution of individually matched pair latencies.

| Pair population | Baseline raw aggregate | umtx raw aggregate | Baseline accepted windows only | umtx accepted windows only |
| --- | ---: | ---: | ---: | ---: |
| BusyBox | 5.168719 ms / 24,419 POSTs | 0.680959 ms / 92,409 POSTs | 5.162295 ms / 24,336 | 0.707518 ms / 86,511 |
| Generator | 3.638639 ms / 10,007 POSTs | 0.408775 ms / 10,007 POSTs | 3.638639 ms / 10,007 | 0.640219 ms / 3,762 |

**Pair accounting caveat:** raw aggregates include rejected lifetime windows
and are diagnostic estimates, not a newly closed timing budget. The new
BusyBox and generator captures each have two rejected lifetime-partition
windows; the matched baseline BusyBox has one incomplete window, generator
none. BusyBox exclusive-phase over-assignment remains (169.357 s baseline,
79.715 s new in accepted active windows). Generator accepted phase overrun is
0.130 ms in the new capture. No rejected window was relabeled as accepted,
and no closed BusyBox per-syscall attribution or formal C1–C7 pass is claimed.
Both raw and accepted-only pair numerators/populations are retained so the
selection effect is visible. The completed generator's full raw population
has identical 166,313 requests and 10,007 POSTs in both variants; its poll
sleeps fall **164,047→0**, umtx waits **0→105,976**, and measured request-wait
time **34.054→1.689 s**.

### Regression and safety evidence

- PS5 profile and normal console builds exit 0.
- Slot H: projection model, external-user lifecycle and short thread ABI pass
  in K4 and K16, with zero leftover handles. Lifecycle records fork 6, exec 2,
  exit 6, reap 1, reclaim 6; thread ABI records 3/0/3/1/3. U1 passes both.
- Optional K16 U0 aggregate exits 1: three ping-pong setups have no sample or
  setup-errno receipt. Sixteen other summaries, including vmmap and timeout
  ABI, pass. This optional failure is retained; its cause is not inferred.
- Normal trace-off PS5 gates all exit 0: file-refault (84 calls), projection
  16k (15 calls; 2 forks/exits/reaps/reclaims), dynamic (2 calls), fork/threads
  (27 calls; 6 forks, 2 execs, 6 exits/reclaims, 1 reap).
- Every console run held `~/.ps5-console.lock`, used a fresh `lklfb-` upload,
  ended through `_exit`, and recorded pre/post process inventories. All final
  added-PID sets are empty. Two normal-gate processes disappeared between the
  post-EXIT inventory and authorized in-place `ps5ctl kill --force`; those
  attempts are recorded as vanished, not successful kills. No restart.
- No kernel, launcher, native-signal, guest-instruction or timer change.
  Slot H stayed exactly `-m 4096 -smp 2`; final host free space was
  12,904,448 KiB (>10 GB), no `rsync --delete`, lease released.
- Canonical root and seed were digest-verified before each generator window;
  no Ubuntu PID1 workload ran and no root-restoration requirement remains.

Evidence is under `artifacts/profile/20261021T195845Z-umtx-cutover/`:
`umtx-cutover-summary.json`, `host-umtx-gates.json`,
`baseline-build-identity.json`, command receipts and full parser outputs.
Console campaigns under `artifacts/ps5/`:

| Capture | Artifact directory |
| --- | --- |
| umtx calibration / ABI probe | `20261021T195954Z-64d5f215-profile-campaign` |
| umtx BusyBox | `20261021T200054Z-c4094b95-profile-campaign` |
| umtx generator + canonical verification | `20261021T200241Z-ef7e63a9-profile-campaign` |
| four normal gates | `20261021T200520Z-dbf8eab1-umtx-normal-gates` |
| matched `1e49e8c` calibration | `20261021T200735Z-c76b3abb-profile-campaign` |
| matched `1e49e8c` BusyBox timeout | `20261021T200800Z-ad3138da-profile-campaign` |
| matched `1e49e8c` generator + canonical verification | `20261021T201047Z-81f7072d-profile-campaign` |

## Baseline findings before the umtx cutover

The remainder records the earlier, pre-fix campaign; its “no fix” and
qualification statements describe that historical capture, not the cutover above.

### Finding and scope

The measured PS5 control-channel poll costs about **200 µs per request**, not the 2–3 µs measured with FreeBSD umtx waits. A real SHARED_PRE/SHARED_POST pair costs about **3.4–3.5 ms**. In the standalone generator and bounded Ubuntu PID1 windows, approximately **90% and 96%** of active-endpoint runnable time respectively is assigned to MIXED guard work; **91% of pair time** is control transport. Bare LKL `getpid` costs **0.559 µs**, and parked-process pin/unpin costs **2.170 µs**. The expensive path is repeated host control round trips, not intrinsically millisecond-scale Linux syscall or pin service.

This is strong measured unit-level evidence for **H1 (polling transport)** and substantial request multiplicity, not a completed C1–C7/H0 verdict. Phase coverage, sampler agreement, independent clocks, fault-unit normalization and BusyBox accounting remain insufficient for the plan's formal whole-workload decision tree. It would be incorrect to call the remaining MIXED cost inherent, or to predict stock-systemd boot acceptance from these results. No performance fix was applied.

The user stopped further work at wrap-up. All launched console/VM runs remained below **180 seconds**. No longer historical boot/alarm anchor was rerun. Guest instructions executed natively using existing guards and SHARED_PRE/POST; there were no launcher, kernel, native-signal, guest timer or systemd timer changes.

## Evidence locations

All paths below are relative to the repository. Raw logs are retained unchanged; analysis outputs and command receipts are under `artifacts/profile/20261021T192053Z-continued/` (abbreviated **A**).

| Capture | Directory under `artifacts/ps5/` | Outcome |
| --- | --- | --- |
| Successful U0/U1 | `20261021T192505Z-710f44b6-profile-campaign` | Exit 0; clean native process set |
| Units | `20261021T192943Z-b301ffa4-profile-campaign` | Bounded timeout; useful completed unit samples; no added native PID |
| BusyBox `/init` | `20261021T193245Z-199c7a9e-profile-campaign` | Timeout, not boot acceptance or orderly guest shutdown |
| Standalone `/usr/lib/systemd/system-environment-generators/snapd-env-generator` | `20261021T193540Z-a5e0fc32-profile-campaign` | Exit 0, orderly, 33 Linux calls, no fork/exec |
| Ubuntu PID1 | `20261021T193732Z-c52da9b5-profile-campaign` | Bounded partial window, 215 calls, no fork/exec; not boot acceptance |
| Final canonical restoration | `20261021T194208Z-d6e1dbcd-profile-campaign` | COLLECTED; root and seed digest verified; no added native PID |

The generator stage runs the generator alone, not `/usr/bin/true` followed by a shell proxy. Its full payload collection took 38.470 s. BusyBox and PID1 collection took 133.765 s and 134.464 s; these collector durations are not substitutes for independent-clock closure. Their guest runner budgets were 145 s, with bounded watchdog/collection. Units, BusyBox and PID1 report `-ETIMEDOUT`, `root_exit=-1`, `orderly=0`; their timeout/shutdown failures have not been suppressed. PID1 also reports image-unmount `-EBUSY`. Native payload processes exited without an external kill.

## U0 and U1: the transport tax

Ten retained batch samples after warmups; ns unless stated otherwise. The p99 is an observed batch percentile, not a high-confidence tail estimate.

| PS5 measurement | Mean | p50 | p99 |
| --- | ---: | ---: | ---: |
| Actual `nanosleep(100 µs)` | 202,396 | 211,209 | 227,245 |
| `nanosleep(1 ms)` | 1,107,606 | 1,110,908 | 1,120,811 |
| Thread umtx ping-pong | 8,706 | 9,617 | 12,629 |
| Cross-process umtx ping-pong | 8,411 | 10,055 | 16,658 |
| `CLOCK_MONOTONIC` | 1,050 | 1,001 | 1,246 |
| U1 COPY_IN 8 bytes | 199,618 | 204,989 | 222,945 |
| U1 no-op mprotect | 208,324 | 204,322 | 221,722 |
| U1 projection RESERVE | 210,629 | 212,561 | 219,833 |

The structured `_umtx_time` timeout probe was **accepted**, not rejected: mean 204,241 ns. The cross-process worker-LWP CPU-clock capability was unsupported and must not be interpreted as zero CPU use. U1 maps at a nonfixed guest-ceiling-compatible midpoint hint; on PS5 the returned address was 515396075520, length 65536 and projection granule 16384. Mapping with an unconstrained zero hint previously failed before timing; those failed attempts are not measurements.

### Slot H comparison, after target calibration

QEMU configuration was checked as exactly `-m 4096 -smp 2`; host free space remained above 10 GB (last check 13,101,056 KiB). Each invocation had a 170 s inner and 180 s outer watchdog. Only `/root/lkl-freebsd-h` and its Slot H guest mirror were used; no local TCG VM or other LKL tree was touched. No `rsync --delete` was used. Disposable probe images were 32 MiB, and all local/host/guest copies were removed after banking results. The Slot H lease was released.

| Configuration | U1 COPY8 mean | mprotect mean | Projection mean |
| --- | ---: | ---: | ---: |
| K4: normal 4 KiB, umtx | 2,872 ns | 2,932 ns | 3,021 ns (PROTECT) |
| K16: 16 KiB profile, umtx | 3,111 ns | 3,177 ns | 3,305 ns (RESERVE) |
| K16P: same, forced 100 µs poll | 111,573 ns | 97,072 ns | 105,449 ns (RESERVE) |
| PS5 | 199,618 ns | 208,324 ns | 210,629 ns (RESERVE) |

K16P/K16 COPY8 is **35.86×**; PS5/K16 is **64.16×**; PS5/K16P is **1.789×**. This reproduces a large transport penalty solely by choosing polling off-console. K16 U0 sleep was approximately 120 µs, versus PS5's 202 µs, consistent with the remaining sleep-quantum difference. K16/K16P aggregate calibration returned nonzero because not every U0 capability succeeded; all quoted U1 rows have their own successful receipts. Do not call those aggregate commands passing.

K16 `compute_loop` (one million iterations per batch) measured **70 ns/iteration**, p50 70 and p99 73. A PS5 U8 run was not performed before wrap-up, so a measured compute-speed scale and the plan's CPU-scaled ±30% H1 criterion are unavailable. The K16 guest exited 0, but the standalone harness still returned nonzero on scratch-image unmount `-EBUSY`.

## Pair, pin, syscall and fault costs

| PS5 cost | Measured mean | Interpretation |
| --- | ---: | --- |
| SHARED_PRE/POST pair, unit capture | 3.505594 ms | Sum matching event Q+K and phase ns / 37,069 POSTs |
| Pair, generator | 3.504015 ms | Same normalization / 10,007 POSTs |
| Pair, PID1 partial window | 3.389169 ms | Same normalization / 41,349 POSTs |
| Real parked-process pin + unpin | 2.170 µs | Host hook; p50 2.084 µs, p99 2.816 µs |
| Bare LKL `getpid` | 0.559 µs | Supervisor call; p50 0.447 µs, p99 1.556 µs |
| Translated guest `getpid` fixture operation | 12.415426 ms | Includes translated/guard/control work; not bare syscall service |
| `anon_first_touch` fixture operation | 16.995599 ms | Composite translated loop, guards and first touch; **not isolated fault latency** |

Pair normalization has a boundary caveat: PRE and POST populations can straddle capture edges. It is much closer to a single-pair service population than the `mixed_load` fixture's **140.822266 ms/loop operation**, which executes multiple guards and loop/code accesses. That fixture number must not be used as one U2 pair. Similarly the fixture's parked-read operation includes a 100 ms child delay and is not the U3 pin cost. The PS5 pin hook labels its platform `host`; its enclosing console capture establishes the target.

There were **zero CPU_FAULT events** in the safe guard-mediated unit capture. Historical phase rows lack invocation counts. Consequently an isolated projection-fault latency is unavailable; neither the whole projection bucket nor U5 loop-operation count supplies a valid fault population. The new emitter exports existing phase-entry count deltas for subsequent phase service normalization, but ns/count is exclusive phase service with boundary-spanning-scope limitations, not automatically whole-fault latency.

The raw four-pthread U4c probe is unavailable in external-task mode: unbound host threads receive `-EPERM`. The harness reports `external_task_bindings_required`; it does not borrow PID1 across threads, suppress the error into a timing, or invent zero contention cost.

K4/K16/K16P completed core fixture comparisons are in `A/reference-core-summaries.json`. Mixed-load loop means were 4.862 µs (K4 DIRECT), 2.857089 ms (K16) and 65.184703 ms (K16P); these are composite loop operations, not pair units. All three guest roots exited 0, but aggregate standalone harnesses returned nonzero at scratch-image unmount. These failures are retained.

## Count × transport prediction

| Active workload | Requests (all event kinds) | Poll sleeps/request | Measured wait/request | `count × PS5 U1 COPY8` | Measured request waits |
| --- | ---: | ---: | ---: | ---: | ---: |
| Units | 569,055 | 0.9925 | 206.296 µs | — | — |
| Generator | 166,313 | 0.9894 | 205.579 µs | 33.199 s | 34.190 s |
| PID1 partial | 638,872 | 0.9894 | 205.648 µs | 127.530 s | 131.383 s |

The request-only predictions are **2.90% and 2.93% below** measured waits, within the plan's 20% tolerance for this component. Pair transport shares are 86.94% (units), 90.60% (generator), and 90.85% (PID1). Endpoint request/POST ratios are 15.35, 16.62 and 15.45 respectively. These ratios include discovery and syscall requests, not a guard-only request attribution; a precise batching-savings claim would overstate the available evidence.

This directly identifies the control wait quantum as a large avoidable cost. The measured cross-process umtx exchange is about **24× cheaper** than a PS5 U1 request. A future fix class is a verified blocking host wait/deadline ABI, followed by request batching while retaining native instructions, guards, authoritative pins and SHARED_PRE/POST. Neither fix was implemented here.

## Bounded workload buckets

The following tables select endpoints that actually executed guards or Linux syscalls. Prepared but never-bound worker-pool endpoints are separately retained in raw budgets; blindly treating their parked native lifetime as runnable Linux-task time produces about 10× inflated denominators. This selection is recorded in `A/active-guest-budgets.json`. Linux-blocked time is excluded from the runnable guest-second denominator. Small boundary/rounding residuals remain; this is not full C1–C7 closure.

Generator: **33 calls**, 38.061974 runnable endpoint-seconds. PID1: **215 calls**, 143.733723 runnable endpoint-seconds. `ms/guest-s` is normalized endpoint time, not wall-clock CPU utilization.

| Bucket | Generator s | Generator ms/call | Generator ms/guest-s | PID1 s | PID1 ms/call | PID1 ms/guest-s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Native guest | 0.340726 | 10.325 | 8.952 | 1.330575 | 6.189 | 9.257 |
| Endpoint off-CPU | 0 | 0 | 0 | 0 | 0 | 0 |
| Translator | 2.212830 | 67.055 | 58.138 | 1.575481 | 7.328 | 10.961 |
| MIXED guard | 34.257727 | 1038.113 | 900.051 | 137.680967 | 640.377 | 957.889 |
| Projection/install | 0.682754 | 20.690 | 17.938 | 2.136502 | 9.937 | 14.864 |
| Syscall service | 0.128039 | 3.880 | 3.364 | 0.332296 | 1.546 | 2.312 |
| Linux blocked | 0.001688 | 0.051 | excluded | 0.027325 | 0.127 | excluded |
| Logging | 0.036363 | 1.102 | 0.955 | 0.179147 | 0.833 | 1.246 |
| Fork/exec | 0 | 0 | 0 | 0 | 0 | 0 |
| Storage | 0.018680 | 0.566 | 0.491 | 0.057276 | 0.266 | 0.398 |
| Unattributed | 0.405481 | 12.287 | 10.653 | 0.523292 | 2.434 | 3.641 |

Zeros above are ledger values, not proof that supervisor off-CPU time is zero; the cross-process CPU-clock limitation prevents that conclusion.

### BusyBox accounting rejection

The capture has 1,957 reconstructed windows; **1,956 pass record integrity**, and one remains rejected for incomplete lifetime/cross-boundary accounting. Seven endpoints show Linux activity. The accepted data still contains **exclusive phases exceeding S**, with about **177.612 s** aggregate over-assignment. Consequently the parser correctly withholds per-syscall normalization, and no closed BusyBox budget or dominant-bucket percentage is claimed. Its unclosed raw bucket sums are guard 118.210 s, translator 11.237 s, projection 6.497 s, syscall 142.524 s, Linux-blocked 179.856 s, logging 2.629 s, native 1.039 s, fork 0.134 s, storage 0.017 s and unattributed 311.636 s. These are diagnostics of invalid accounting, not additive workload attribution. BusyBox emitted 257 total calls; 255 remain in accepted windows.

## Capture integrity and measurement perturbation

Old SDK `fwrite` split structured lines into multiple writes, even below 900 bytes. Concurrent guest output entered 18 unit records and two BusyBox records. `--repair-interleaved` is opt-in and retains original physical lines plus UTF-8 byte-range provenance. It accepts only unique strict reconstructions with all bytes assigned to complete records, or a uniquely schema-valid interrupted window and preserved printable plain line; ambiguity, partial JSON and unknown corruption remain rejected. Original logs were not rewritten.

After lossless recovery: units **1473/1473**, generator **380/380**, PID1 **1440/1440** windows pass record integrity. BusyBox retains the one genuine lifetime rejection above. Recovery does not repair accounting or make failed closure pass.

New profile-only output formats a full newline-terminated record and issues one raw `write`, bounded by `min(900, PIPE_BUF)`; the SDK declares **PIPE_BUF=512**. Event, sampler, sketch and state payloads use compatible multipart packing. Short/error writes are not silently retried across another writer and propagate failure/lost-line evidence. Ordinary stdio is unchanged. The atomic output compiled for PS5 and ran on K16 (lost_lines=0); **no PS5 payload using the new atomic emitter was launched before wrap-up**.

The old emitter/forwarder materially perturbed measurements:

| Capture | Trace bytes | Writer time | Forwarder flush time | Max pipe backlog |
| --- | ---: | ---: | ---: | ---: |
| Units | 9,424,924 | 18.280 s | 40.965 s | 65,536 B |
| BusyBox | 11,064,930 | 21.026 s | 45.998 s | 65,536 B |
| Generator | 2,407,589 | 2.994 s | 9.960 s | 59,376 B |
| PID1 | 8,655,844 | 10.762 s | 34.730 s | 56,012 B |

Writer, forwarder, guest and phase times overlap and must not be added together. The one-ms-per-line forwarding path was not changed. There is no profile-on/off workload overhead pair, so a low-perturbation whole-workload verdict is not justified. H8 is a demonstrated measurement concern even when endpoint p_log is small.

## Closure status and hypotheses

The generated `closure.json` files preserve individual failing windows and unavailable fields. The aggregate raw-pool budgets intentionally do not receive an automatic full verdict.

| Check | Result |
| --- | --- |
| C1 endpoint identity | Pass on recovered units/generator/PID1 windows; BusyBox has one rejected lifetime window |
| C2 phase coverage | Fail: guard p_other is approximately 4.3–4.6% of S, above 2%; unbound pool endpoints and BusyBox overlap also prevent global closure |
| C3 LKL CPU identity | Unavailable; no valid complete matched resource population/window identity |
| C4 count × units | Request-only model within 3%; full check not established because composite fixture operations are not pair/fault populations |
| C5 sampler agreement | Fail; sampler and exact state/phase fractions disagree |
| C6 independent clocks | Unavailable; no complete validated matched wall/console/LKL-uptime normalization |
| C7 anchors | Full historical alarm/boot anchors unavailable under the 180 s limit; no invented anchor pass |

| Hypothesis | Bounded evidence and fix class |
| --- | --- |
| H1 poll quantum | Strong unit-level causal support: U0≈U1, ~0.99 polls/request, 91% pair transport, forced-poll comparison. Blocking host wait/deadline ABI; CPU-scaled formal criterion unavailable. |
| H2 multiplicity | Approximately 15–17 total endpoint requests/POST; batching is plausible, but exact guard-only savings threshold not established. Protocol batching, not MIXED bypass. |
| H3 LKL lock scope | Control-under-LKL is substantial (phase-held control: 17.098 s generator, 61.753 s PID1), but CPU-acquisition wait is only 0.014/0.153 s; not a dominant single-endpoint delay here. Correct out-of-lock handoff is the relevant fix class. |
| H4 sticky MIXED | Partial-presence causes: 9419/10069 generator and 40786/41643 PID1 touched guard blocks; unchanged-block/generation repeats 6269/27578. Candidate quartet/residency issue, but absent-neighbor faultability is not proven. Resident-epoch flags are not proof of an actual allow-list hit. |
| H5 refetch/decode | Combined all-event fetch+decode 0.627 s generator, 1.419 s PID1, far below 20% of pair time even as an upper bound. Not dominant. Reusable authenticated decoded footprint is a possible fix class, not implemented. |
| H6 host scheduling | Not adjudicated; endpoint R_off alone cannot exclude supervisor preemption with unsupported cross-process clocks. Thread/affinity changes require valid measurement. |
| H7 timers/IRQ | U0 1 ms sleep p99 1.121 ms does not show the proposed >2 ms lateness. IRQ/kernel-holder criterion unavailable. No guest timer changes. |
| H8 logging | Strong perturbation/backlog evidence above; nonblocking bounded logging/forwarding is the fix class. No performance-path change here. |
| H9 livelock | Not proven: no validated ≥30 s no-progress/retry-PC epoch satisfying the plan's criterion. Do not infer livelock from a timeout alone. |
| H10 translator churn | Generator discoveries 8602, rediscoveries 1748 (20.3%), invalidated blocks 3004; candidate threshold, but legitimate projection invalidations are not separated. Translator bucket 2.213 s, not dominant. |
| H11 fork/refault | Generator/PID1 windows have no forks; BusyBox fork accounting does not close. No valid refault×isolated-fault attribution; mandated lazy installs remain intact. |
| H12 storage | Generator/PID1 measured buckets 0.019/0.057 s, far below 10%; not dominant in these windows. |
| H13 dispatcher | K16 native unit available, PS5 CPU scale/dispatch unit unavailable; no dispatcher-share verdict. |
| H0 inherent MIXED | **Not established.** Defects and closure are not removed/closed; no 90 s projected-residual or timer-scope decision is justified. |

## Normal flag-off identity and exercised checks

Both final PS5 profile and normal builds completed. The final comparison covers **100 non-installer existing ELF/object files**: every `.text` matches the saved pre-profile baseline; runtime object allocated sections match. Three linked translated/fork stage `.rodata` sections still differ at equal size. Separate inspection demonstrated nondeterministic embedded fixture ELF `.strtab` STT_FILE temporary names; these are a plausible source, but the original fixture bytes were not retained, so exhaustive baseline attribution is **not proven**. Do not describe full linked-image byte identity as passing. Installer packaging and GNU build IDs are explicitly excluded; installer packaging was not changed.

Evidence: `A/final-normal-allocated-comparison.json`, `build/ps5/normal-alloc-before-profile.json`, final build receipts. Normal source-line-sensitive diagnostics retain their pre-ledger coordinates. The larger dispatcher buffer is profile-only (8192 versus unchanged normal 4096); the profile assembly template had outgrown 4096 bytes.

Exercised checks:

- `ps5/build-console-stages.sh --profile`: passed, including final atomic-output/compute selection build.
- `ps5/build-console-stages.sh`: passed after all source changes.
- `python3 scripts/test-profile-budget.py`: **68 tests passed**.
- Matching K4/K16 builds and bounded calibrations/core probes; latest K16 atomic-output compute probe. Aggregate calibration/unmount failures are disclosed above.
- Actual locked PS5 calibration, units, BusyBox, standalone generator, PID1 and canonical restoration captures; no added process remains.

## Final console/image state

The first post-PID1 restore upload was refused by the console ownership gate because normalized names shared a campaign prefix. The gate was not weakened. Every payload now receives a fresh random upload ID, and `--restore-only` performs recovery without another guest workload.

The final restoration campaign completed five receiver runs: 142.904 s, 142.904 s, 142.856 s, 109.434 s and 3.028 s. The first three made durable digest-bound progress and exited 1 as specified; root and seed then verified and exited 0. Final digests:

- Root: `4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`
- Seed: `5e012e7561855aa9256691dd22b8d40aa0f19a8f4bd4d0e4ca5e4de3660f7f07`

The driver held `~/.ps5-console.lock` and recorded successful `ps` inventories before/after every receiver. There were no cleanup kills, no added final PID, no restore error, and no restart evidence. The 541.571 s campaign orchestration comprised separate sub-180 s runs; no individual run was extended. Root and authenticated seed are restored to their canonical images.

## Ubuntu follow-up: bounded logging backpressure (2026-10-21)

After the umtx transport cutover, the 145 s PID1 measurement in
`artifacts/ps5/20261021T203205Z-074870db-profile-campaign/003-ubuntu-init`
produced 52,509 forwarded lines (12,251,936 source bytes), but completed only
237 Linux calls and no forks or execs. The emitter reported 54.130 s in writes;
the forwarder reported 58.327 s in flushes and a 65,535-byte maximum pipe
backlog. The fixed one-millisecond delay on every forwarded line accounts for
a measured, avoidable profiling cost. Its 85.905 s of pipe-read time includes
waiting for producers and is **not** additive logging overhead.

The repaired parser produced 1,440 windows, rejecting 103. This bounded
capture therefore does not establish phase closure, a normal-boot budget, or
an inherent MIXED cost. The raw log and the rejection evidence remain intact;
the summary is
`artifacts/ps5/20261021T203052Z-ubuntu5-repair/bounded-profile-baseline.json`.

The profile-only forwarder now omits the fixed delay and enables a bounded,
256-record reliable queue. A full queue waits for connected collector
progress rather than overwriting records. Normal builds retain their existing
forwarding delay and latest-record behavior; emergency output remains
nonblocking. The host regression `probe-ps5log-backpressure-host` passed with
2,048 ordered 800-byte records, including startup before collector connection,
a stalled collector, normal-mode behavior, and emergency output with a
saturated socket. This is a correctness check, not a PS5 performance result
or a claim that collector backpressure has disappeared.

## Repaired-forwarder Ubuntu measurement (2026-10-21)

The first bounded PS5 PID1 capture with the repaired forwarder is
`artifacts/ps5/20261021T213249Z-d0a7b043-profile-campaign/003-ubuntu-init`.
Within the unchanged 145/175/180-second profile runner/watchdog/collector
bounds it completed 365 Linux calls, no forks or execs, and returned
`-ETIMEDOUT` with zero leftover handles. The emitter recorded 53,202 writes,
12,406,827 bytes and 485,264,969 ns of write time. The forwarder recorded
53,250 lines, 706,717,250 ns of flush time and a 63,605-byte maximum backlog.
Its 144.049 s of pipe-read time includes producer waits and is not additive
overhead. These counters demonstrate removal of the fixed per-line delay;
they are not a matched flag-on/off whole-boot overhead measurement.

The lossless parser output is in
`artifacts/ps5/20261021T211309Z-ubuntu6/repaired-logger-profile/`: 1,440 windows,
133 rejected, `no_full_verdict`. No generator epoch was reached, so neither
the stock generator alarm nor inherent MIXED cost is adjudicated here.
The initial automatic restoration timed out with receiver PID 1987
transiently present. A fresh locked inventory proved it had disappeared.
Resumable recovery in `20261021T214451Z-6586fc85-profile-campaign` verified
the full canonical root/seed digests and ended with no added PID; no restart
was needed. The failed restoration evidence remains intact.

