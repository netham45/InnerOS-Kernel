# 16 KiB launch integration

The runner protocol and its coupled supervisor/translator consumers are restored
to `ae1613b`, before W1. The pre-rollback working tree is preserved by checkpoint
commit `becc424`; the zygote route is the baseline route, not a native-runner fork
replacement. This rollback is a local-build change only, with no console contact.

Step 4 reviews the source executor commits against launch's signal-free transport and its existing resume/LKL handoff. Guest instructions, including control transfers, execute natively; SHARED_PRE/SHARED_POST delimit authoritative pinning and retirement. No retirement breakpoint, native-signal transport, or supervisor instruction emulation is restored.

- `0a37682`: needed in part — serialize scratch claims and projection barriers by Linux TID, stop peers independently, defer translator invalidation, and retry ordered endpoint locking without holding earlier locks; preserve launch's resumable LKL handoff and release the transaction mutex before that handoff.
- `2b29e6e`: superseded in part/already present — SHARED_POST and the existing unpin/release driver provide synchronous completion; do not restore RET emulation or the temporary retain-transaction API, and retain the source's retire-failure diagnostics through the final retirement implementation.
- `59bb892`: needed — retain scratch transaction ownership after write-back until Linux drops its pin; release the owner through launch's ordinary resume handoff rather than calling the locked resume once under the transaction gate.
- `4ca78a2`: partly already present/otherwise obsolete — active shared metadata already survives state capture; preserve pending events on pin release, but do not restore breakpoint supersession APIs or syscall-based retirement inference.
- `fe017e0`: partly needed/already present — make shared/projection generations atomic; launch's resume-generation, stopped-event validation and out-of-lock fetch/reservation/release handoff replace the older direct fetch-unlock retry design, while transaction release already takes only the owner's endpoint lock.
- `1c53ca1`: needed — large-granule reimage unmaps native projection blocks instead of issuing overlapping 4 KiB logical mapping unmaps.
- `52e4dcf`: needed — preserve stage/index/result diagnostics for reimage, logical mapping, native block and private-range unmap failures.
- `f2f80ec`: partly needed/already present — retain translation-open invalidation depth through block projection and use ordered unlocks; scratch ownership is already claimed before pinning and an empty required scratch footprint already fails closed.
- `5b0f4b4`: obsolete in its signal/breakpoint retirement form — exact native guards plus SHARED_POST replace signal-fault supersession and synthetic retirement; do not restore patched retirement bytes or CPU-fault-based completion.
- `c35b891`: needed — grow backing before new islands and resized dispatch tables, refresh all supervisor writable aliases after relocation, and retain the effective initial storage-growth result; keep launch's worker-local JIT aliases and publication transport.

Source decisions are integration decisions, not new acceptance claims. Required gates remain the console-stage build and projection-model test after the complete step, followed by the separately numbered resident-console fixture and runtime gates.

Step 7a repairs the resident projection gate's observed shared-completion
`-EINPROGRESS` escape (artifact `20261021T035017Z-step7-projection-16k-resident`,
payload exit 1). Shared footprint decode and completion/cancellation publication
now consume the existing single-flight fetch/reservation/release handoff while
the endpoint lock is released for authoritative LKL callbacks. Native shared
access resumes use the ordinary transaction-aware resume path: scratch claims
do not retain endpoint locks. Synchronous shared completion reports retirement
to the process driver, which drops Linux pins before releasing/resuming it.
The obsolete deferred-publication wait state and lock-assuming shared-resume
entry point are removed rather than retaining a second completion mechanism.

Step 7b removes the obsolete second scratch claim retained by the `8e403f1`
integration. The pre-pin claim already owns the transaction and stops peers
independently; scratch preparation validates that owner without acquiring a
VM-wide endpoint lock set. This fixes the recursive resume-lock failure seen
in artifact `20261021T035456Z-step7a-projection-16k-resident` (payload exit 1).

Step 7d attempted a terminal context diagnostic through executable code aliases.
The diagnostic run `20261021T040632Z-step7d-projection-16k-context` showed that
the dispatcher context has no such alias (it is private anonymous RW memory).
The ineffective diagnostic code was removed; no native signal handler,
guest-instruction emulation or kernel-state read was introduced.

Step 7e replaces that ineffective snapshot with diagnostic-only native
breadcrumbs in the existing, inactive control-page latency record. The
diagnostic stage enables a mutually exclusive flag; native dispatcher markers
preserve flags and scratch registers on the native stack. Standard console
builds compile the dispatcher markers out and do not enable the mailbox.

Step 7f fixes the signal-free lazy-PTE guard contract. Native breadcrumbs
(`20261021T041143Z-step7e-projection-16k-breadcrumb`) identified the first store
to a fresh anonymous mapping as the native failure: no PTE meant no known MIXED
block, so the old shared-range guard incorrectly allowed a PROT_NONE access.
External-user guards now cover the entire low canonical user domain and
authorize a native fast path only from exact committed DIRECT/resident ranges.
Missing PTEs, holes, permission splits, replacements and downgrades take the
existing SHARED_PRE/Linux pin/projection path. Resident publication is keyed by
the revocation-updated shared generation and never overwrites a pending finite
scratch transaction. High/noncanonical operands raise an explicit memory event.

Step 7g fixes a bootstrap publication race exposed after the 7f diagnostic
reached its first fork (`20261021T041829Z-step7f-projection-16k-residency`).
An asynchronously prewarmed worker reported its authenticated PID/LWP before
publishing its initial PAUSE. Binding now accepts BOOTSTRAP and installs process
liveness tracking; the existing bounded initial-event wait still claims and
validates PAUSE sequence 1. No failed spawn is retried or ignored.

Step 7h makes native residency a bounded, revocation-safe allow-list cache:

- The old/new block stop predicate explicitly covers DIRECT removal, native
  permission loss and backing replacement, in addition to MIXED/executable
  transitions. All stopped endpoints lose their resident authorization before
  native mapping changes and receive the committed list before the barrier
  opens. The 4 KiB path likewise treats an overlapping MAP as a replacement.
- A separate atomic resident generation advances on projection/registry and
  shared-alias publication changes, including the 4 KiB runtime-commit path.
  Internal protocol version 24 carries it independently in each RESUME reply
  and dispatcher context.
- Persistent DIRECT ranges are coalesced in one pass over sorted projection
  blocks. Capacity truncates that cache instead of failing resume. Reserved
  entries always retain the current Linux-pinned operand footprint and finite
  scratch ranges, preventing an omitted DIRECT range from repeatedly trapping
  SHARED_PRE without native retirement.
- The proposed pre-pin ordering defect was withdrawn after tracing
  `src/lkl/worker_process.c:2387-2403`: Linux pinning and projection flushing
  precede `guest_worker_complete_shared_access`, where scratch classification
  and resident ranges are computed. No duplicate fault/pin pass is necessary.

Model coverage includes explicit DIRECT downgrade/removal/replacement,
permission expansion, and atomic resident-generation freshness/overflow.

Step 7i handles the publication boundary for a fresh CLONE_VM translator.
The 7h trace-off projection and dynamic stages passed, but fork/thread reached
`child_bound_image` with no first translation island yet and correctly rejected
publication into a nonexistent resident table (`20261021T043300Z`).
All-member publication now leaves that translator's resident epoch invalid.
No native context exists to authorize an access; first RESUME publishes the
current list after the first island is created. Existing native contexts still
receive the full revoke/republish barrier.

Step 7 acceptance on exact source `52a0fa7`, normal (diagnostic tracing off)
console build and model test both exit 0:

| Console artifact below `artifacts/ps5/` | Payload | Observed lifecycle |
| --- | --- | --- |
| `20261021T043559Z-step7i-projection-16k-traceoff` | EXIT 0 | fork 2, exit 2, reap 2, reclaim 2, calls 15 |
| `20261021T043638Z-step7i-dynamic-traceoff` | EXIT 0 | calls 2, orderly shutdown |
| `20261021T043701Z-step7i-fork-threads-traceoff` | EXIT 0 | fork 6, exec 2, exit 6, reap 1, reclaim 6, calls 27 |

Every upload/launch/log/pre-ps/post-ps command exited 0. Each post-run PID set
contained no additions to its pre-run set. All three logs contain zero optional
control/block/breadcrumb diagnostic events and zero native-signaled records.
No console restart or leftover-process kill was needed.

## perf-next 29d13cd consolidation

The merge retains launch's native, signal-free execution and exact 16 KiB
projection contract while importing ThreadStart, resume ownership, deferred
private-release queues, DNS and socket fixes.

Conflict decisions:

- `runner_trampoline.c` pause ABI assertions: retain launch's signal-slot ABI
  declarations, including the Prospero raw-entry constants used by its existing
  fatal diagnostics; do not add a translation-path signal transport.
- `runner_trampoline.c` trap dispatch: retain SHARED_POST and polling PAUSE reason
  5, rather than replacing them with the older PAUSE reason 1.
- `translation.h`: retain the matching launch signal-slot layout constants.
- `worker.c` VM initialization: retain the projection scratch mutex and add
  perf-next's private-release/collection/drain atomic initialization.
- `worker.c` detached child reap: retain launch's address-ordered parent/child
  reacquisition, using the ownership-tracked resume wrappers.
- `worker.c` resume completion: retain launch's failure diagnostics, then use
  perf-next's tracked unlock and out-of-lock private-release drain.
- `worker.c` clone reset: clear both launch's parked-revoke ownership and
  perf-next's internal/process pause ownership.
- `worker.c` revoke stop: use the already-held-lock internal pause operation,
  not the public recursive locking entry point; preserve launch's parked-event
  ownership and perf-next's distinction between process and internal pauses.
- `worker.c` VM resume barrier: combine launch's immutable address ordering and
  empty-set retry on contention with perf-next's recorded acquired-member chain.
  Unlock only actually acquired endpoints, including on retry, never a newly
  inserted member from a second live-membership scan.
- `worker.c` VM resume unlock: release the recorded chain, not the current VM
  member list.

The large-granule resident authorization, SHARED_PRE/SHARED_POST retirement,
transaction ownership and out-of-lock authoritative LKL handoff remain launch's
implementation. No guest-instruction emulation or ELF-layout/permission-union
heuristic is introduced.

Kernel patch 0153's uaccess helper insertion is rebased below launch's
`lkl_ext_user_access_pin` declaration, rather than assuming the older adjacent
`lkl_ext_user_page`/range-check layout. This is a context-only adjustment; the
ThreadStart and managed-mm io_uring uaccess changes are retained. The source lock
records the adjusted patch digest.

Semantic merge review also removes the incoming duplicate PAUSE trap value 7
(launch reserves 7 for SHARED_POST and 8 for PAUSE), keeps claimed-BUSY pause
deferral as a durable dispatcher-polled request without `thr_kill2`, and migrates
launch-only shared/projection endpoint locks to perf-next's ownership-tracked
resume wrappers. This keeps callback unlock/relock and native-control depth
balanced across the existing out-of-lock LKL handoff.

Merged-source checks: `make ps5-console-stages` and
`make build/projection-model-test && ./build/projection-model-test` exit 0.
Console qualification is **blocked**, not passed. The trace-off projection,
dynamic and fork/thread stages each exit 1 before creating a native worker,
with bootstrap result `-14`, zero handles remaining and no instruction-execution
claim. Evidence under `artifacts/ps5/`:

- `20261021T052643Z-perf-merge-projection-16k-traceoff`
- `20261021T052734Z-perf-merge-dynamic-traceoff`
- `20261021T052756Z-perf-merge-fork-threads-traceoff`

The initial original-name upload was refused because its existing payload was
not in this checkout's ownership receipts; no original payload was overwritten.
The three runs above use byte-identical, uniquely named `lklfb-perfmerge-*`
uploads and hold the console lock, recording pre/post process listings.
No cleanup kill or console restart was required.

Permanent bootstrap stage labels distinguish code storage, control-page,
projection setup, event queue and time-page preparation. The final bounded
projection diagnostic, `20261021T053200Z-perf-merge-bootstrap-timecheck`,
narrows the failure to `worker_time_descriptor()` (`stage=time_page`,
result `-14`), before zygote worker creation. The time-page path refreshes
authoritative Linux clocks and timezone; the merged source must not be called
console-qualified until that bootstrap failure is resolved and all three
trace-off gates succeed.

The time-page bootstrap regression is traced to patch 0153's new uaccess
binding predicate: `args->fn` also selects ordinary LKL host syscall service
stubs, whose syscall buffers are host pointers. These stubs must not inherit
the managed-mm user-pointer interpretation intended for io_uring workers.
Binding now requires Linux's explicit `args->io_thread` marker and a managed
mm. Continuation resets still apply to every clone; actual external-user entry
continues to authorize its own uaccess state. This uses the kernel's clone
contract, not an executable-layout or address heuristic.

On source `a1dd82a` (including `5797c84`'s partial-file-refault fix), the rebuilt
kernel object is SHA256
`2b1ad84ac553608079ef43c78c0a3aa02a7aa962e08a2da2265a9d4b1b52d8d9`
and `liblkl.a` is
`12b168354e8ad54c55615fc5f8ec85b90455ede211aaf13304427e3ada7e2ea3`.
The console-stage build and projection model exit 0. The corrected trace-off
dynamic and fork/thread stages both exit 0:

- `20261021T054218Z-perf-merge-iofix-dynamic-traceoff`
- `20261021T054237Z-perf-merge-iofix-fork-threads-traceoff`

The time-page failure is resolved: projection now creates authenticated native
workers and executes three syscalls. Its remaining, distinct failure is
`cpu_state_restore_failed`, stage `translation_resolve`, result `-22`,
guest PC `4199902`, after Linux syscall 10 (`mprotect`), with worker event
`GUEST_WORKER_PAUSED`. Evidence:
`20261021T054126Z-perf-merge-iofix-projection-16k-traceoff`.
It exits 1, cleans all handles, and does not establish the required projection
gate. The overall merge therefore remains **not console-qualified** despite
the two passing stages. Every run records pre/post console process listings.

The bounded failure-only diagnostic
`20261021T064346Z-perf-merge-redirect-reject-diagnostic` identifies the exact
remaining reject: `sync_ranges`, result `-22`, `shared_pending=true`,
`shared_stop=1` (TRANSLATED), and `shared_retirement_pending=false`. A process
pause had replaced a captured SHARED_PRE event before operand installation.
Its ordinary PAUSED redirect attempted to synchronize ranges while that
instruction's shared transaction still owned the stopped image.

Process-pause publication now leaves a shared stop/retirement transaction
intact and keeps the process request latched. The native instruction is
allowed to reach SHARED_POST; only after retirement and authoritative Linux
pin release may ordinary resume deliver the queued process pause. No shared
transaction is discarded, no instruction is emulated, and no native signal
or permission widening is used. The temporary substage diagnostic is removed.

Final integration acceptance on source `0e6faf6`: the normal console-stage
build and projection-model test exit 0, and all three trace-off console stages
exit 0 with orderly shutdown and zero leftover handles:

| Artifact under `artifacts/ps5/` | Lifecycle evidence |
| --- | --- |
| `20261021T064617Z-perf-merge-sharedpause-projection-16k-traceoff` | fork 2, exit 2, reap 2, reclaim 2, calls 15 |
| `20261021T064636Z-perf-merge-sharedpause-dynamic-traceoff` | calls 2 |
| `20261021T064658Z-perf-merge-sharedpause-fork-threads-traceoff` | fork 6, exec 2, exit 6, reap 1, reclaim 6, calls 27 |

All upload, launch, log and pre/post process-list commands exit 0. No post-run
PID was added to its pre-run set; no cleanup kill or restart was required.
The clean rebuilt kernel object SHA256 is
`15d6758aee517abd570020e9ac03717a1b752953b227059dba05f9a2ec4c23b6`;
`liblkl.a` is
`9bbf25239f714db3210ba652672fa86a529d81a0d5aba0c950dc21ee13d4bf0d`.
The earlier failed artifacts above are retained as the diagnostic chronology,
not as the final verdict. This completes the three requested integration gates;
it does not claim BusyBox `/init` acceptance.

## BusyBox pin ownership

The BusyBox timer-IRQ failure in
`20261021T074342Z-busybox3-irq-flags-provenance-init` exposed allocator/page
operations outside LKL CPU ownership: access-pin allocation preceded external
entry, error cleanup followed external exit, and unpin never entered LKL.
Patch 0141 now places allocation, page dirty/access accounting, reference
release and deallocation inside balanced external begin/end calls, including
allocation failure and partial-pin cleanup. Unpin retains exited-task cleanup
through the existing begin contract; it does not require a live `mm`.
The other public external-user MM, fetch/copy, fault, register-state and
lifecycle entry points already acquire the LKL CPU before kernel operations;
their kernel-internal callbacks execute under their callers' ownership.
Temporary IRQ provenance diagnostics are removed; the original irq-work
assertion remains unchanged.

## Native REP retirement and paired JIT reservations

REP MOVS/STOS/LODS and REPE/REPNE CMPS/SCAS now retain the original native
opcode. Native dispatcher code chooses a chunk bounded by both operands'
Linux-page edges, authenticates the complete forward/backward spans, and
records the unexecuted remainder in the private context. Native post code
restores full RCX and chooses continuation from the hardware count and flags.
The previous supervisor RCX=1 installation and host decrement/ZF/RIP retirement
are removed. A pause at the native opcode recovers RCX using the explicit
remainder; the register-save and post-decision phases defer pauses until the
next coherent dispatcher boundary.

The repeated native invalidation failures in
`artifacts/ps5/20261021T081448Z-busybox4-guard-count-init/` and
`artifacts/ps5/20261021T082003Z-busybox4-guard-slots-init/` exposed a separate
JIT address-space ownership error. The latter copy request targeted RX address
`0x6002c4c0`, but its writable destination was `0x4c04c0`, inside the Linux
guest image. The old `mmap(NULL)` alias had no Linux/private reservation and
could be replaced by a later guest projection. Code islands now reserve a
paired private RX/RW extent and carry an explicit alias address through the
code-map protocol. Expanded dispatch tables follow the same rule. Fork creates
independent JIT objects at the reserved paired addresses; exec removes the old
aliases and clears their registry. Neither guest permissions nor ELF placement
determine the reservation.

Host checks after this cutover passed: native recovery exercised ten actual
mid-REP faults plus a native single-step pause, and relocated/fresh translation
metadata passed 91 comparisons. The PS5 payload build also completed with exit
zero. Those host-only checks did not establish console acceptance; the real
console qualification below supersedes that source-cutover checkpoint.

## Real-console REP/alias qualification

On source `5aead1e` (including `e61e306`'s LKL CPU ownership fix),
`make ps5-console-stages`, the native REP recovery regression and the projection
model all exit 0. The existing kernel object is newer than the changed vendor
sources; its SHA256 is
`cfa7eeffbaec0b14cfecf4eeed9d31a84ab51c1209df9eced6ed4238d8e4ea7b`,
and `liblkl.a` is
`22226441c5a613c2c6927c894391e1fad1a0720f58e6c75e1a03f53a475c2806`.
Normal trace-off payloads pass these real-PS5 gates in order:

| Artifact under `artifacts/ps5/` | Payload | Observed lifecycle |
| --- | --- | --- |
| `20261021T090513Z-busybox5-file-refault` | EXIT 0 | calls 84, root exit 0, orderly shutdown |
| `20261021T090556Z-busybox5-projection-16k-traceoff` | EXIT 0 | fork 2, exit 2, reap 2, reclaim 2, calls 15 |
| `20261021T090619Z-busybox5-dynamic-traceoff` | EXIT 0 | calls 2, orderly shutdown |
| `20261021T090638Z-busybox5-fork-threads-traceoff` | EXIT 0 | fork 6, exec 2, exit 6, reap 1, reclaim 6, calls 27 |

The file-refault log contains both `EXT_USER_FILE_REFAULT_OK` and
`EXT_USER_REP_NATIVE_OK`: five string forms, two directions, 14 inaccessible
zero-count cases, 28 mixed guards, 14 crossings each of 4 KiB and 16 KiB
boundaries, 16 conditional early stops, and exact native state/memory results.
All upload, launch, log and pre/post process-list commands exit 0. No post-run
PID is added to its pre-run set; no native-signaled exit is recorded. Sessions
hold the console lock and use unique owned payload names.

The first BusyBox attempt on that source,
`20261021T090705Z-busybox5-init`, reached `BUSYBOX_INIT_PID1`,
`BUSYBOX_FORK_EXEC` and `BUSYBOX_CHILD_STATUS_7`, but not the final boot marker.
The 390-second runner deadline returned `-110`; incomplete shutdown then hit
the hard watchdog (`EXIT 124`, collector exit 1). The active shell was still
executing `pgetc` at guest PC `0x57163e`, with 1,130,476 control requests; PID 1
was waiting in Linux `wait4`. All console command statuses were zero and the
post-run PID set had no additions. There was no IRQ BUG, native-signaled exit,
JIT copy failure or reservation `-EEXIST`.

This is progressing but slow MIXED execution, not a passing boot. The subsequent
900/930/960-second BusyBox extension was unauthorized and is revoked. Current
BusyBox and normal/diagnostic Ubuntu bounds are runner 390 seconds, watchdog
420 seconds and collector 450 seconds. Guest/systemd timers are unchanged.
No MIXED round-trip optimization is included. Existing shutdown count records
also report each endpoint's control-request count, with an explicit validity
flag when its control page is unavailable.

The timeout also exposed an independent teardown ordering defect: the supervisor
waited for all task-bound drivers before committing stopped children's Linux
exits, while PID 1's `wait4` driver needed that very commit to return. Teardown
now joins each ready child driver, retires its native endpoint, drops pins and
commits its Linux exit while draining other drivers. Busy parents can then
observe the real child death. The same cleanup helper serves the final sweep;
no Linux exit is committed while its native endpoint can still execute.

All four gates also pass on `9de57c4` in
`20261021T092301Z-busybox5-final-file-refault`,
`20261021T092323Z-busybox5-final-projection-traceoff`,
`20261021T092345Z-busybox5-final-dynamic-traceoff` and
`20261021T092407Z-busybox5-final-fork-traceoff`.
Its longer-bound boot, `20261021T092426Z-busybox5-final-init`, reaches
`BUSYBOX_BOOT_PASS` but loses the payload before any final `EXIT`; the collector
therefore exits 1, correctly rejecting marker-only success. Pre/post process
captures remain clean.

The finish shell is PID 1 after BusyBox's restart exec, so its former `exit 0`
is invalid under Linux's init-death semantics. The test's final command is now
`exec poweroff -f`, using the existing Linux reboot/PID1 shutdown lifecycle. Every
check and the boot marker remain unchanged. No kernel panic/BUG is suppressed
and no exit syscall is reinterpreted as reboot.

The first power-off correction in
`20261021T093548Z-busybox5-poweroff-init` exposed ash's external-command fork:
poweroff ran as child PID 44, whose terminal reboot path exited that child,
then the shell attempted to exit PID 1. The log explicitly records
`Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000000`.
The final command therefore uses shell `exec` so the power-off request itself
runs as PID 1, rather than returning to an invalid PID1 shell exit.

The subsequent `20261021T094614Z-busybox5-exec-poweroff-init` run exposed a
different race before the finish script: child PID 41 exited, then its parent's
next shared access failed the unchanged `active_pin` check (`-5`); abort ended
at the hard watchdog (`EXIT 124`). Native `SHARED_POST` clears
`shared_retirement_pending` before the process driver drops the Linux pin.
A process pause in that interval could overwrite the preserved retirement
event and let a new shared access arrive with the old pin. Pause publication
and native resume now retain an explicit captured-retirement state until Linux
pin release, not merely until native retirement. No pin/error check is removed.

The first version reused the broader scratch-claim flag and was rejected by
`20261021T100445Z-busybox5-pinrelease-init` (payload exit 1): a canceled access's
Linux page-fault redirect also retains that flag, so it incorrectly blocked
fault resumption. Captured native retirement is now tracked separately and
cleared only by the ordinary post-unpin release path. Claim/cancel/fault entry
continues to use its existing state without a false retirement gate.

## BusyBox console acceptance

Real PS5 source `7136900` passes the full bounded BusyBox boot in
`artifacts/ps5/20261021T100713Z-busybox5-captured-init/`. The log contains
`BUSYBOX_BOOT_PASS` followed by `PASS busybox_init` and `EXIT 0 failures=0`:

- Runtime and root status 0, orderly shutdown 1, log-forwarder status 0.
- Fork 8, exec 10, exit 8, reap 8, reclaim 8; 541 Linux syscalls.
- Linux PID 1's observed exit wait status is 0. Its authoritative mm release
  returns 0, and final handle cleanup reports zero leftovers.
- Every upload/launch/log/pre-ps/post-ps command exits 0, and the post-run PID set
  adds no process. No cleanup kill or console restart is needed.
- No native-signaled exit, IRQ BUG, JIT copy death, reservation `-EEXIST`, or
  shared-pin failure occurs. Optional control/block/breadcrumb tracing is off.

Known slowness is recorded rather than optimized: payload log timestamps show
477.805 seconds from `BEGIN` to `BUSYBOX_BOOT_PASS` and 499.047 seconds to
`EXIT 0`. The host collector command's measured wall time is 475.70 seconds.
The main sysinit shell endpoint (native PID 1251) reports 1,295,054 control
requests and 49,963 pin stops; final PID1 endpoint 1247 reports 316,626 requests
and 13,617 pin stops. Other child snapshots are retained in the artifact.
These are endpoint/control-page snapshots, not Linux syscall counts or a sum
across exec generations. No benchmark or MIXED-path optimization is included.

The accepted BusyBox ELF SHA256 is
`3e98b63bcaf5be65a91133f617b19f7fe0c1cbfd5dcf5f8f9862ac87d4668aa5`.
Kernel and `liblkl.a` hashes remain the ones recorded above: no vendor kernel
change was required after the already-rebuilt CPU ownership fix.

All four regression gates are rerun after the passing boot on that exact
runtime source `7136900`, normal trace-off build:

| Artifact under `artifacts/ps5/` | Payload | Observed lifecycle |
| --- | --- | --- |
| `20261021T101602Z-busybox5-qualified-file-refault` | EXIT 0 | both refault/native-REP proofs, calls 84 |
| `20261021T101627Z-busybox5-qualified-projection-traceoff` | EXIT 0 | fork 2, exit 2, reap 2, reclaim 2, calls 15 |
| `20261021T101649Z-busybox5-qualified-dynamic-traceoff` | EXIT 0 | calls 2, orderly shutdown |
| `20261021T101708Z-busybox5-qualified-fork-traceoff` | EXIT 0 | fork 6, exec 2, exit 6, reap 1, reclaim 6, calls 27 |

All command statuses are zero and all post-run PID sets have no additions.
No native-signaled exit is recorded. The final build, native REP recovery
(`native_faults=10 native_pause=1`), projection model, and all four host collector
status-gate unit tests exit 0. This establishes the bounded BusyBox `/init`
acceptance and the four required regression gates, not systemd/desktop or
interactive-getty qualification.

## External-user vDSO on 16 KiB hosts

The bounded Ubuntu diagnostic
`artifacts/ps5/20261021T131350Z-ubuntu-init/` identifies a vDSO seqlock
livelock, not repeated translation invalidation: the late guard count doubles
while translation generations and invalidations remain unchanged. The hottest
PCs resolve to `__vdso_clock_gettime`'s sequence load at `0x1409bf` and retry
branch at `0x140a63`. Their operand is the canonical VVAR clock data at
`0x13c080`. Each guarded load enters LKL, where timekeeping may update the
sequence before the next native load. The run reaches its diagnostic bound
with only 268 Linux syscalls and no fork or exec.

LKL's x86 VVAR mapping reserves four 4 KiB pages, but its fault handler supplies
only the actual data page and, when applicable, the time-namespace data page.
The absent neighbors deliberately fault with SIGBUS. Therefore this mapping
cannot become a 16 KiB DIRECT projection: doing so would expose absent Linux
pages. Filling those holes, caching clock contents, or weakening the guards
would violate the projection and clock contracts. Disabling only the vDSO
clock mode would also leave the coarse-clock seqlock readers in place.

External-user mappings now honor stock Linux's `vdso=0` command-line knob.
When disabled, exec installs neither `[vdso]` nor `[vvar]` and publishes no
`AT_SYSINFO_EHDR` entry. Every PS5 runtime stage supplies `vdso=0`, so unmodified
glibc and systemd use Linux clock syscalls instead. The default remains enabled
for ordinary hosts. No guest instruction, clock read, or timer is emulated or
retimed; the canonical Linux syscall implementation supplies the clock values.
`probe-ext-user-no-vdso` checks the missing auxv entry and VMAs, supported clock
syscalls, and monotonic advancement after a real nanosleep, including under the
16 KiB PS5 host profile.

## Terminal shared-access ownership

Timeout and abort use an explicit two-phase native retirement boundary. A
PARKED control event is not proof that the supervisor owns or has consumed it:
the terminal path claims and authenticates it through the ordinary semantic
event handler. Any SHARED_POST scratch stores are written back while native
memory is still accessible, retaining the VM transaction and stopped peers.

`guest_worker_retire()` then proves native process or thread death without
dropping that transaction. The process driver binds the authoritative Linux
task and releases its shared-access pin before
`guest_worker_finish_retire()` releases transaction ownership and retires
aliases. That second phase never resumes the dead owner. Only after this
boundary may the driver publish Linux task death. Transaction-owning images
cannot enter the independent background reaper, and destruction cannot infer
that Linux has already released a pin.

The focused `probe-process-timeout-cleanup` fixture retains PID1, its waiter,
and a shared-tmpfs refaulting grandchild. Expected timeout is still `-ETIMEDOUT`,
not successful boot: the oracle separately requires successful halt/shutdown,
both children exited/reaped/reclaimed and zero handles. Slot H's final five
diagnostic-off rounds in each profile pass in
`artifacts/ps5/20261021T180344Z-u4-terminal-cleanup/host-qualification.json`.
The same final runtime passes revoke-wait, concurrent revoke, thread ABI,
lifecycle, thread signals, seventy-round thread lifetime and thread exec/fork
in both profiles: 24 required cases total, no leftover handle, protocol
rejection or incomplete decode. Real-console qualification is separate.

Broad qualification exposed and corrected three independent runtime defects:

- A filled fetch-cache window is not an authoritative end-of-page. Reusing an
  overlapping suffix shorter than a new decode request previously invented
  1-, 2- or 9-byte instruction EOFs. Reuse now requires complete requested
  coverage or a genuine authoritative short fetch.
- SHARED_PRE can win a cooperative native-pause race. The authenticated stop
  acknowledges the transport pause while preserving the process-level pause
  request. No new native pause may replace mandatory SHARED_POST. Shared resume
  uses the exact authorized native guard, not a freshly selected observed
  continuation; all protocol checks remain.
- Clock/getcpu output cannot infer writability from native residency or a
  MIXED slot's Linux permission. Inline output requires full writable
  DIRECT-granule resident authorization and excludes MIXED/scratch mappings.
  COW, lazy and uncertain destinations fall back to authoritative Linux
  syscall handling, including real `-EFAULT` for read-only or invalid output.

The lifetime fixture also contained a real futex lost-wakeup bug: it tested
`final_ready`, then loaded a potentially newer value as FUTEX_WAIT's expected
value. The observed timeout left both final children parked after readiness
publication and the leader waiting on that already-satisfied predicate.
Testing and waiting on one snapshot fixes the oracle without reducing its
seventy retirements, robust-futex checks or group-exit work.

The final normal trace-off payloads pass file refault, 16 KiB projection,
dynamic translated execution and fork/thread console gates in artifacts
`20261021T183505Z-u4-file-refault`, `20261021T183557Z-u4-projection-16k`,
`20261021T183616Z-u4-dynamic-translated` and
`20261021T183637Z-u4-fork-threads`. The BusyBox run was canceled immediately
when the hard 420-second user limit was reiterated; it is **not** a passing
fifth gate. The collector was canceled and the owned payload processes were
terminated with the authorized `ps5ctl kill` under the console lock. Recorded
pre/post `ps` ends with no added PID. No Ubuntu run was started or root image
modified, so the previous canonical-root restore remains authoritative.
All later runs must use at most 390/420/450-second runner/watchdog/collector
bounds; diagnostic builds do not extend them. The bound-only revert has not
been rebuilt or run as part of this stopped campaign.

## Bounded PS5 control-transport umtx cutover

The Prospero-only `wait_state` nanosleep poll is removed. Prospero and FreeBSD
now retain the same 256-load short spin, then block on the shared state word
with `UMTX_OP_WAIT_UINT`; writers issue matching cross-process `UMTX_OP_WAKE`.
The structured `_umtx_time` timeout carries an explicit monotonic clock and the
existing control deadline. Thread-exit liveness retains its coarse 100 ms
interval with the same corrected timeout form. The profile-only forced-poll
configuration and K16P runner option are deleted: historical reproduction uses
the baseline commit, not an alternate production path.

History attributes the poll to a legacy SDK timeout-layout `EINVAL`
(`8fed8e5`, 2026-10-19). A new short PS5 probe cannot reproduce that limitation:
both the 16-byte `timespec` and 24-byte `_umtx_time` return `ETIMEDOUT` after
about 20.13 ms for a requested 20 ms. This is not evidence that timed umtx
waits are unavailable on the present PS5.

Against a matched rebuild/rerun of `1e49e8c`, PS5 U1 COPY8 improves
204.654→**5.096 µs** (40.16×), mprotect 198.184→8.977 µs and projection
RESERVE 209.375→9.503 µs. The bounded BusyBox `/init` profile now completes:
545 Linux calls, 8 forks, 10 execs, 8 exits/reaps/reclaims, root exit 0,
orderly shutdown and `BUSYBOX_BOOT_PASS`, at 74.940 s on the existing
driver-runtime clock. The same 145 s budget with baseline transport times out
after 214 calls. The standalone snapd generator completes the same 33 calls
in 5.151 s versus 40.006 s. Normalized progress per 180 s is
268.3→1309.0 calls (BusyBox) and 148.5→1153.2 (generator); these are rates,
not repeated 180-second boots.

The raw aggregate pair estimator falls 5.168719→0.680959 ms (BusyBox) and
3.638639→0.408775 ms (generator). Rejected lifetime windows and existing
BusyBox phase overlap prevent a closed-budget claim; accepted-only estimates,
exact numerator/count populations and both host/driver clock bases are in
`PROFILING_RESULTS.md`. The full generator populations remain 166,313 requests
and 10,007 POSTs, with zero poll sleeps after the cutover.

Qualification:

- Profile and normal PS5 builds exit 0.
- Slot H projection model, external-user lifecycle and short thread ABI pass
  in both K4 and K16, with zero leftover handles; U1 also passes both.
  Optional K16 U0 exits 1 with three unreported ping-pong setups; it is not
  relabeled as passing.
- The four normal, trace-off console gates all exit 0: file-refault 84 calls,
  projection-16k 15, dynamic 2 and fork/threads 27. Exact lifecycle counters
  match the earlier gates, and no added PID remains.
- Every new console/VM run is **at most 180 s**. This supersedes the older
  390/420/450-second guidance above; none of those longer bounds was used.
  Profile runs use 145/175/180 s runner/watchdog/collector caps, normal gates
  45/55/70 s. All console uploads have fresh `lklfb-` names and locked pre/post
  inventories. Cleanup uses only the authorized in-place `ps5ctl`; no restart.
  No launcher, kernel, guest timer, native-signal or native-instruction
  execution policy changes were made.

Evidence: `artifacts/profile/20261021T195845Z-umtx-cutover/`, especially
`umtx-cutover-summary.json` and `host-umtx-gates.json`; console artifacts are
enumerated in `PROFILING_RESULTS.md`. Canonical root/seed digests were verified
before both generator runs. Slot H retained exactly `-m 4096 -smp 2` and more
than 10 GB host free space, with its lease released afterward.


## Fork-private translation reservations

The first rebuilt normal Ubuntu PID1 run after the transport cutover reached
209 seconds, then failed at low guest PC `0x7e40b2` while creating PID 40's
second translation island. Linux translation-reservation VMAs accumulated
through the process-fork lineage: PID 1 owned reservations beginning at
`0x60000000`, `0x62000000`, and `0x66000000`; descendants then allocated
`0x68000000`, `0x6c000000`, `0x6e000000`, `0x70000000`, and `0x72000000`.
These are transport-private mappings, not guest VMAs or fork-visible state.

`lkl_ext_user_reserve_translation()` now marks its special mapping
`VM_DONTCOPY` in addition to `VM_DONTEXPAND | VM_DONTDUMP`. A process fork
therefore starts with no ancestor translation reservations. `CLONE_VM` and
vfork still share the existing `mm`; no `dup_mmap()` copy occurs, so this flag
does not change their live shared-mm reservation contract. A 24-generation
process-fork fixture requires every generation to execute translated code
before it creates and reaps the next child; its exact
24 fork/exit/reap counts prevent a shallow or sibling-only substitute.
Slot H's rebuilt K4 and K16 runs both pass with 24 exits/reaps/reclaims,
root exit 0 and zero leftover handles. Lifecycle, short thread ABI, dedicated
projection-channel U1 and the projection model also pass. Receipts are in
`artifacts/ps5/20261021T203052Z-ubuntu5-repair/host-regressions.json`.
Console qualification remains separate. The historical unpoisoned `-EINVAL`
trace omitted the decisive publication-table/count values; focused
`translation_range_publish_invalid` diagnostics now preserve them rather than
claiming that reservation accumulation alone proves that independent error.

## Stock generator deadline and terminal wait cancellation

The demand-backed ABI26 payloads pass all five normal console gates in
`artifacts/ps5/20261021T211309Z-ubuntu6/console-gates-251e20e`. Their bounded
Ubuntu run (`20261021T211600Z-ubuntu-init`, 390/420/450-second bounds) does
not reproduce the reservation ENOMEM: it reaches 17 forks and 11 execs.
Instead, stock systemd's unit-generator executor, Linux PID39, dies from
SIGALRM after its unchanged 90-second alarm. Its children receive SIGTERM;
the sandbox parent exits 1 and PID1 reports `Protocol error` at Linux uptime
303.003559 s, then freezes. This is not evidence that namespace setup or the
fork syscall itself failed. The run reaches the watchdog without a terminal
handle-cleanup snapshot; native post-inventory alone must not be described
as zero leftover LKL handles. Canonical restoration subsequently succeeded.

Terminal teardown previously depended on a guest SIGUSR1 waking a task-bound
wait. PID1 may block or ignore that signal. The pinned
`0172-ext-user-wait-cancel.patch` now provides an explicit terminal external
wait cancellation: the Linux task wakes, unwinds `do_wait()` and removes its
wait-queue entry, then returns `-ECANCELED` to its host driver instead of
publishing guest registers. The owner must stop the driver and retire the
already-stopped native endpoint; it must never resume that endpoint.
The strengthened Slot H timeout fixture observes exactly two cancellations,
including PID1's waitid, `-ETIMEDOUT`, and successful halt/shutdown. No guest
timer, stock unit, native signal, or guest-visible cancellation ABI changes.

Resident-authority publication now uses the existing stopped-runner vector
transport to install the exact current ranges, their shared-context header
and SHARED_POST notification in one transaction. Every island already aliases
the first island's context; repeated writes to that identical address were
removed. Service-writable metadata can batch on PS5, while RX-code writes
retain their private-code-mirror path. Range validation, mandatory POST
retirement, permission checks, pin release and fail-closed poisoning remain.
Forced-private-copy Slot H projection, file-refault and 24-generation fork
fixtures pass. Console qualification is recorded separately in the stage
status; batching is not a claim that the stock generator deadline is met.

The rebuilt final-source console campaign
`20261021T211309Z-ubuntu6/resident-batch-wait-cancel` passes all five gates
with zero handles and no added PID (BusyBox 39.263 s). The following normal
Ubuntu run, `20261021T215612Z-ubuntu-init`, reaches 17 forks and 12 execs,
then reproduces PID39's stock SIGALRM and PID1's Protocol error at
293.032183 s. The terminal cancellation now works on the real PS5: PID1's
waitid cancellation returns 0, its driver returns `-ECANCELED`, mm release
returns 0 and the final handle count is zero. The payload exits 1 with
`-ETIMEDOUT`, not the hard watchdog. Root unmount still reports `-EBUSY`;
this is not an orderly poweroff or an accepted Ubuntu boot. The initially
interrupted restore was resumed after a fresh locked inventory proved
receiver2069 gone; `20261021T221204Z-67ad5e74-profile-campaign` verifies the
canonical root/seed digests and leaves no added process.


## Lean per-process cost and writable anonymous quartets

`LKL_PROCESS_COST=1` (stage-7 build `ps5/build-console-stages.sh
--ubuntu-profile`, observer `ps5/run-ubuntu.py --profile`) emits
`process_cost`/`process_cost_hot`/`process_cost_runtime` records at exec
commit, reclaim and runtime stop: calls, SHARED_PRE/POST counts, publish→owner
transport, owner/driver handoffs, owner event/guard/finish time, driver LKL
time, resume→publish native time, poll and fetch time, and each guarded 16 KiB
block classified from Linux's four authoritative PTEs (direct-eligible,
absent same/other VMA, hole, permission split, noncontiguous) plus TLS/stack
role and hottest blocks. `exec_path`/`exec_ns`, `fork_ns`, `exit_ns` and the
native worker now update on fork, exec commit and exit. Per-worker
`control_request_ops` counts request slots by operation and publications.

Bounded 390/420/450 s profile runs (`20261021T223407Z`, `20261021T225350Z`)
show the stock generator executor PID39 window is owner-thread saturated:
PID38 (`(sd-gens)`) alone took 57 s and 226k guard pairs, 210k of them
permission-split blocks; pre-exec generator children were ~85% split. Root
cause: the grouped COW rebuild made only the faulting copy writable and
exclusive reuse upgraded one PTE, leaving RW/RO quartets permanently MIXED.
The PS5-unconditional `KERN_PROC_VMMAP` native-map census also cost 29.7 s per
run (3,218 calls, ~9.2 ms each inside the LKL-held projection path).

`patches/lkl/0173-ext-user-anon-quartet-writable.patch` installs every
exclusive rebuilt copy writable in writable VMAs and, on reuse, upgrades
sibling PTEs Linux would itself reuse (exclusive, or proven by
`wp_can_reuse_anon_folio()`), subject to `can_change_pte_writable()`. The
native-map invariant is now opt-in (`LKL_NATIVE_MAP_INVARIANT=1`) on PS5 as on
FreeBSD. With the first 0173 revision (`20261021T231612Z`), PID38 fell to 17k
pairs/4.7 s, the generator window began at 136 s instead of 195 s and all 13
generators exec'd, but PID39 still received SIGALRM at 226.6 s; its remaining
16k split pairs motivated the reuse extension. Remaining generator guards are
VMA-edge blocks (holes ~50%, absent in-VMA slots ~35%). Slot H fork-24,
projection-16k, file-refault, anon-quartets, grouped-mutation and
timeout-cleanup pass on the final patch. Ubuntu acceptance is not claimed.

## 0173 v2 console result and TLS-hole hypothesis

The normal build of `a3a24f6` (0173 v2, opt-in native-map census) passes all
five console gates (`artifacts/ps5/20261021T233900Z-ubuntu8/gates-a3a24f6`):
payload/root exit 0, `orderly=1`, zero handles, no added PID; BusyBox makes
545 Linux calls. The following normal Ubuntu run, `20261021T234342Z-ubuntu-init`
(390/420/450 s), starts the generator executor PID39 at 121.4 s instead of
136.2 s, but PID39 still dies from stock systemd's unchanged 90 s SIGALRM at
211.6 s; PID1 reports `Protocol error` at 212.18 s and freezes. Payload/root
exit are 1/-1, `orderly=0`, with zero handles and no added PID. The canonical
root and seed were restored and verified in
`20261021T235053Z-139acf00-profile-campaign`.

Remaining generator guards are VMA-edge blocks. A leading hypothesis, not yet
measured on the console, is that 0145 aligns the start of every non-fixed
mapping to 16 KiB without padding its length. A local stock-kernel trace of the
image's `systemd-getty-generator`
(`20261021T233900Z-ubuntu8/local-stock-kernel-getty-generator.strace`) shows
ld.so's minimal allocator mapping five 8 KiB anonymous regions. It then places
the static TLS/TCB in a 12 KiB anonymous mapping, with `ARCH_SET_FS` at
mapping+0x940. Under 0145 each of these leaves an unmapped slot in its 16 KiB
block, so every `fs:` access (the stack-protector canary, errno) would need a
guard pair. Confirming this requires `process_cost_hot` roles from an
`--ubuntu-profile` run; no such run has been made with the current binary.

## Event doorbell (serial-owner sweep removed)

The external-user event owner no longer blocks for 1 ms on each running
endpoint in turn. It claims every detached endpoint with a zero-timeout
`guest_worker_wait()`; an endpoint without a claimable event arms its
process driver's doorbell, and the otherwise idle `kernel_driver` thread
sleeps on exactly the runner control-state word that the runner's UMTX wake
targets when it parks (`guest_worker_event_await`). The driver then posts the
single owner, which idles on its event queue (100 ms bound for native deaths
that publish no event). Job requests and driver shutdown kick the sleeper.
The owner remains the only event claimer and the only servicer of control
transactions, so no new concurrent control-channel operation exists. An
earlier variant that let per-process drivers claim and service FAULT and
SHARED events raced cross-endpoint owner operations (child reap through the
native parent's channel during a parent fault finish: `control_set_cpu_state`
-EINVAL in revoke-stress) and was discarded.

`patches/lkl/0174-lkl-cpu-fair-handoff.patch` reserves a released LKL CPU for
a woken sleeper. Without the owner's per-endpoint 1 ms sleeps, a thread issuing
back-to-back syscalls otherwise reacquired the CPU before its sibling's
signal job, and `ext_user_thread_signals` exhausted its 1024-yield budget
(HEAD passed it 6/6 without the doorbell; with the doorbell it failed until
0174). Slot H (`artifacts/ps5/20261022T020000Z-native-mixed2`, d2/d2r*):
all nine host cases pass in K4 and K16, plus five further rounds of
thread-signals, revoke-stress and timeout-cleanup. The five normal console
gates pass (`gates-s1`: orderly, zero handles, no added PID).

One bounded `--ubuntu-profile` run (`20261022T012140Z-ubuntu-init`,
390/420/450 s, canonical restore `20261022T012838Z-76ab1cd2`) shows the
doorbell alone does not reduce generator waiting: owner-wait share is 92.4%
(baseline `20261021T231612Z`: 91.8%) because the owner is saturated servicing
guard pairs (168 pairs and 2788 control requests per Linux call, baseline
195/3248). All 19 generators now start in the window (13 before), but PID39
still reaches the stock 90 s alarm. Guard roles: generators are >95% "other"
(not TLS); the hottest blocks are 8 KiB ld.so anonymous maps and the 12 KiB
TCB, each a hole block. Removing those pairs is the native-MIXED step.

## Native MIXED

Present 4 KiB subpages of a MIXED block run natively through 16 KiB alias
windows of the canonical backing (`c25857e`). A 64 MiB arena in the runner's
private BSS holds the windows, and per-block descriptors live in a 16384-entry
table published to every stopped member. Absent or unpermitted subpages go
straight to the Linux fault path. A SHARED_PRE whose stop raced a descriptor
publication is cancelled and resumed once per instruction address, instead of
entering scratch (`88ff479`); the case applies when every byte now resolves
through the endpoint's current table. Two-operand, REP, implicit-stack and
cross-window operands still take the scratch path.

On Prospero a released window, an objectless `PROT_NONE` entry, is reported as
`KVME_TYPE_NONE`. `guest_worker_native_ranges` skipped it as a guard. A vfork
then reserved a split runner-BSS range and got `EEXIST` against the bootstrap
reservation (BusyBox gate, status -17). Entries inside the arena now stay
native (`9847d41`).

Slot H (`artifacts/ps5/20261022T040000Z-native-mixed3`, `n4s*`/`n4h-*`): the
`ext_user_native_mixed` fixture passes 20/20 on K16, and all 11 host cases pass
on K4 and K16. The five normal console gates pass
(`20261022T022554Z-native-mixed4/gates-a2`: orderly, zero handles, no added
PID; BusyBox makes 545 calls). The bounded `--ubuntu-profile` run
(`20261022T023533Z-ubuntu-init`, 390/420/450 s) cuts guard pairs per Linux
call from 168.4 to 0.2 and control requests per call from 2787.8 to 191.6.
Generator owner-wait share falls from 92.4% to 27.0%, and every generator
starts within about 10 s of runtime. The run then fails after about 18 s of
runtime. After `clone` in PID39 (the generator executor), the fourth
translation island fails: `translation_resolve_failed`, stage `new_island`,
-22, worker poisoned. That is followed by `cpu_state_restore_failed`, then a
runtime error, payload exit 1 and `orderly=0`. Handles are zero and no PID is
added. The canonical root and seed were restored and verified in
`20261022T024532Z-498db07e-profile-campaign`. An earlier restore attempt
timed out partway and resumed from its durable offset.

### Shared mapping budget

The trace above was misread. The worker that failed in `new_island` was the
clone child (PID49, worker 2440), on its first island (code storage high-water
0); none of PID39's islands was involved. A failure-only rerun
(`20261022T025631Z-ubuntu-init`) shows the cause: a fresh child's first
`PROT_NONE` island reservation fails natively with `ENOMEM` while 18 runners
are live. Every runner is a fork of the payload image. Its untouched NOBITS
reservations count against the payload's shared sparse-mapping budget (about
6 GiB; see `ps5/README.md`, reservation-budget probe). The 64 MiB alias arena
had raised each runner's private range from 163 MiB to 227 MiB.

- `2dfa5f6` shrinks the arena to 8 MiB (512 windows). A full arena sends
  further subpages to the scratch path. A static assertion keeps the runner's
  NOBITS reservations at or below 96 MiB. Retire traces now report window
  high-water and exhaustion. BusyBox reaches 11 of 512 windows and PID39 24,
  with no exhaustion.
  The runner's code-map reply keeps its native mmap errno. Code-map failures
  and each worker's first poison site are traced on failure.
  Rerun `20261022T031605Z-ubuntu-init`: 25 runners, then a clone child's
  private code-island map fails (`translation_code_map_failed` stage
  `map_code`, -22), which is the same budget.
- `bc8ed7f` heap-allocates the translator's 58.5 MiB process-wide decode
  cache on first use, so runners stop carrying it. The runner private range
  falls to 112 MiB.

Both builds pass all five console gates (`20261022T050000Z-ps5ubuntu9/gates-a1`
and `gates-a2`: orderly, zero handles). On slot H, native-mixed,
fork-generations, thread-exec-fork and lifecycle pass on K4 and K16. One
native-mixed K4 run failed with the known intermittent trap-6
`control_protocol_rejected`, and four reruns passed.

With both fixes, `20261022T033356Z-ubuntu-init` (390/420/450 s) spawns 40
runners and execs the cloud-init generators and `ds-identify`. It then fails
at 86 s on the next blocker: **island address space for low guest PCs**.
The resolver accepts an island only if its cursor is within `0x70000000` of
the guest PC. The Linux reservation, however, searches upward from
anchor+1.5 GiB in 32 MiB steps. For PCs near 0 only `0x60000000`–`0x6fffffff`
qualifies, which is eight reservations less any collisions (the runner image
sits there under ASLR). PID39 (worker 2621) had islands at 0x60, 0x64, 0x6a,
0x6c, 0x70 and 0x72 (in units of 0x1000000) and 96 MiB of code. The islands at 0x70 and 0x72 are too far
from PC `0x117820`, so the resolver asks for another island. The resume
handoff's reserve cache, keyed by guest PC within one event, then returns
0x72000000 a second time. The native `MAP_EXCL` mmap fails with -22 and PID39
dies with a runtime error.
Each Ubuntu run was followed by a canonical root and seed restore
(`20261022T031405Z-2859cc57`, `20261022T032856Z-c377352c`,
`20261022T034822Z-d0845241`, all COLLECTED). Where an attempt timed out, it
resumed from its durable offset. No PID was added.

### Island reach

`patches/lkl/0175-ext-user-translation-reach.patch` replaces the stepped
candidate list in `lkl_ext_user_reserve_translation()` with
`vm_unmapped_area()` searches inside the translator's reach window: every byte
of a reservation lies within `0x70000000` of the requesting address
(`ISLAND_REACH` in `translation_worker.c`, mirrored as
`LKL_EXT_USER_TRANSLATION_REACH`). The nearest free range at least the 1.5 GiB
clearance away wins, above or below. Only when that part of the window is full
does the search enter the clearance, farthest from the code first. Ranges are
aligned to the host page, not to their length. The translator rejects any
out-of-reach reply (`translation_reservation_failed` stage `reach`), and its
native-only fallback probes the same order within reach.

The resume handoff's reserve and release caches now answer exactly one
replayed request. A second reservation for the same guest PC in one stop is a
new range, not the previous reply.

On FreeBSD the zygote child now unmaps its `0x6fff0000` entry stub once it has
entered the runner image. The stub was native-only memory that Linux never
reserved, so an island Linux placed at `0x6e000000` failed natively with
`ENOMEM`. Prospero never maps the stub.

Island leak check: PID39's 96 MiB code-storage high-water is six 16 MiB
islands. Two of them (`0x70000000`, `0x72000000`) were out of reach of the
code that requested them and stayed nearly empty, which accounts for most of
the gap to 47 MiB resident. Islands are released when their worker retires or
relocates (`lifetime_arena_retire`/`collect`). Code space inside an island
remains append-only for the life of an image, and a relocation starts its new
translator at the old storage high-water; neither reuses invalidated code.

Regression `fixtures/ext_user_island_reach.c` (`--ext-user-island-reach`,
`make probe-ext-user-island-reach`): low static code maps a guest page over
its current island eight times, so the translator needs a ninth island. Every
`[lkl-xlate]` reservation must lie within reach, and every island must be new.
The old search failed at the eighth island on slot H. With the fix, K4 and
K16 pass, and the ninth island lands inside the clearance at `0x5e000000`
(`artifacts/ps5/20261022T060000Z-ps5ubuntu10/pu10-reach3-*`).

All five normal console gates pass on `f32ae62`
(`20261022T060000Z-ps5ubuntu10/gates-a1`: orderly, zero handles). Slot H
native-mixed, fork-generations, thread-exec-fork, lifecycle, threads,
revoke-wait and island-map-fixed pass on K4 and K16. thread-signals fails with
`guest_worker_projection_release` (`ETIMEDOUT`) at HEAD sources as well (K16:
three of four runs), so that failure predates this change.

The normal bounded Ubuntu run `20261022T042110Z-ubuntu-init` (390/420/450 s)
has no island failure. The generators finish and systemd starts units, reaching
`systemd-sysusers` at 186 s. At 229 s LKL panics with `BUG!`, 0.5 s after PID119
(spawned by PID1 with a shared VM, then exec'd) creates thread 123. The
`BUG: failure at` line is missing: from 166 s on, Ubuntu's
`kernel.printk = 4 4 1 7` hides default-level messages on the console. The
canonical root and seed were restored in `20261022T042531Z-1920ca0d` (COLLECTED,
root sha `4d43fde7…`); no PID was added.

### Anon groups and guard VMAs

`patches/lkl/0176-lkl-host-bug-report.patch` makes BUG and panic reports host
diagnostics. An arch `BUG()` (`arch/lkl/include/asm/bug.h`,
`lkl_arch_bug()` in `console.c`) sends `lkl: BUG: failure at file:line/func()`,
the BUG site and the current task straight to `lkl_ops->print`, then logs the
unchanged generic record and panics. A panic notifier prints every panic
message and task the same way. The guest's console log level no longer hides
them, and the kernel log records are unchanged.

With it, `20261022T050314Z-ubuntu-init` locates the 229 s panic:
`mm/rmap.c:1237/__folio_set_anon()`, site `folio_add_new_anon_rmap`, task
119 (`multipathd`), 0.5 s after it created thread 122.
`lkl_ext_user_rebuild_anon_group()` (0144) rebuilds a whole four-page host
block and may cover neighbouring anonymous VMAs, but only the faulting VMA has
been through `vmf_anon_prepare()`. multipathd calls `mlockall()` before
`pthread_create()`. The thread stack's `PROT_NONE` guard VMA shares a block
with the stack's lowest pages and has never held an anonymous page, so it has
no `anon_vma`. The second stack fault in that block hit the `BUG_ON`.
`patches/lkl/0177-ext-user-anon-group-neighbour-anon-vma.patch` falls back to
the single-page fault when any slot's VMA has no `anon_vma`. Linux would not
populate that VMA either.

Regression: `fixtures/ext_user_anon_grouped_mutation.c` gains a guard stage
(`GROUPED_MUTATION_GUARD_OK`, required by
`scripts/check_ext_user_anon_grouped_mutation.py`). A `PROT_NONE` block has
its upper three pages made writable and written; the guard page must stay
non-resident (`mincore`). On slot H, K16 without 0177 panics at the same
`rmap.c:1237` (`artifacts/ps5/20261022T070000Z-ps5ubuntu11/pu11-guard-old`). With 0177
it passes the checker (`pu11-guard-new-ps5profile`). projection-16k,
fork-generations, thread-exec-fork, lifecycle, threads and native-mixed pass
on K4 and K16, except K4 native-mixed, which fails 2 of 4 runs with the known
trap-6 `control_protocol_rejected`. The slot H tree carries 0177 but not
0176.

All five normal console gates pass on the 0176+0177 payloads
(`20261022T070000Z-ps5ubuntu11/gates-a1`: orderly, zero handles; BusyBox
PASS).

A failed native island reservation that Linux had reserved now traces the
runner's overlapping native entries (`translation_reservation_occupant`) and
the extent of its map (`translation_reservation_native_map`). The bounded run
`20261022T044511Z-ubuntu-init` hit an intermittent failure at about 128 s
of guest time, before this trace existed: PID87, a shared-VM child of PID1,
exec'd and its first island at `0x60000000` failed natively with `ENOMEM`
(`linux_reserved`, 19 live runners). The run ended on the hard watchdog.
Neither the run before it nor the one after hit this failure.

The bounded Ubuntu run with 0176 and 0177 (`20261022T051939Z-ubuntu-init`,
390/420/450 s) does not reach multipathd. All output stops at about 123 s of
guest time, during `systemd-tmpfiles-setup-dev-early`, which is the same phase
as the `ENOMEM` above. The last record is runner 3081 (Linux PID80)
reserving its second island. The hard watchdog fires at 390 s with
`EXIT 124`. Runner 3081 then survives the supervisor and two
`ps5ctl kill --force` attempts (both report `Killed`), so it is stuck in the
PS5 kernel. The canonical root and seed were restored in
`20261022T052859Z-0ab1b8e0` (COLLECTED, root sha `4d43fde7…`). PID 3081 is
still listed afterwards, so the console needs a restart before the next run.
[INFERENCE] Of the last three runs, two failed in this phase with about 20
live runners, one with native `ENOMEM` and one with an unkillable runner.
That points to PS5 kernel memory or mapping exhaustion; it is not measured.

### Hung control peers and running-member range sync

`publish_requests()` treated a live peer that never answered as a reason to
wait again, with no limit. Its `native_control_deadline` records went to
stderr, which the PS5 collector does not capture. One runner blocked in a
native wait therefore held its supervisor caller, and every lock that caller
owned, until the watchdog fired. That is consistent with the silent stall in
`20261022T051939Z`. The kernel wait that made runner 3081 unkillable is not
measured. `3d524ef` limits that wait to three 10 s control deadlines
(`RUNNER_CONTROL_HANG_DEADLINES`). Before poisoning the channel
(`RUNNER_POISON_PEER_TIMEOUT`, SIGKILL) and returning `-ETIMEDOUT`, the
supervisor records a native thread census for the runner (`native_thread_state`:
run state, sleep message, wait channel, lock, signals), taken from
`kern.proc` with mmap-backed buffers. `freebsd_control_set_diagnostics()`
sends control diagnostics to the PS5 stage trace, and the hard watchdog writes
the same census for the supervisor and every descendant before `EXIT 124`.
Regression: `make probe-control-hang` uses a SIGSTOPped peer with a valid
header. The old `control_page.o` was still waiting at deadline 7 when the 70 s
test timeout killed it (`20261022T080000Z-ps5ubuntu12/pu12-hang-old3`). The new
code returns `-110` after 30.0 s with the census showing `stat` 4 and the peer
SIGKILLed (`pu12-hang-new`). All five gates pass (`gates-a1`).

Ubuntu run `20261022T060153Z-ubuntu-init` (390/420/450 s) passes the earlier
stall phase and the multipathd BUG. It starts sysusers at 187 s of guest time
and then fails at about 229 s with a runtime error. After multipathd (PID119)
created thread 124, a non-barrier projection called `sync_mixed_ranges`, which
wrote shared ranges into thread 123. That thread was `GUEST_RUNNING` and parked
with an unclaimed event. `translation_transfer` rejects writes into a member
the supervisor does not own (`translation_transfer_rejected`), the translator
was poisoned (`publish_shared_ranges:1641`), and PID119 was killed. The
loop's own comment says running or unclaimed members take the new ranges in
`worker_resume_locked()`, but its condition did not check this. The loop now
skips members for which `worker_memory_stopped()` is false. For external-user
workers the shared range set is always the whole user domain, so only the
generation is deferred. A fixture stage with a natively spinning thread while
another thread faulted fresh blocks did not reproduce the rejection on slot
H, so no deterministic regression exists for this park-to-claim window.
K16 native-mixed, thread-lifetime and thread-exec-fork pass with the change.
The canonical root was restored and verified afterwards
(`20261022T060646Z-05415a46`, root `4d43fde7…`).

### Fast syscall resumes and the projection barrier

Review of `7a5d943` against native MIXED: a non-barrier projection never
changes descriptors (`native_mixed_update` returns `-EIO` without a barrier),
publishes no residents and invalidates nothing, so skipping a running
member's range sync leaves it only with an older generation of the same
full-user-domain guard range. A barrier projection stops every member before
it changes anything; any member still not stopped afterwards is rejected by
`shared_clear_residents`. Every native resume (`translation_resume`,
`worker_resume_locked`, the fast syscall path) syncs ranges and pending
invalidations before the runner runs. The change stands.

Gates on `7a5d943` pass (`20261022T090000Z-ps5ubuntu13/gates-a1`). Ubuntu run
`20261022T061954Z-ubuntu-init` (390/420/450 s) passes the 229 s failure and
fails at about 236 s of guest time: a barrier projection in multipathd
(PID120, just after it created thread 126) fails at `revoke_residents` with
`-EINVAL`, because a member was running natively. `shared_stop_for_revoke`
leaves an `ENTRY_STOP` member alone since it is already stopped, but
`guest_worker_resume_syscall_fast` only checked the scratch owner (without the
lock), not `projection_barrier_active`. A syscall that completed during the
barrier could therefore resume its runner while PTEs were being replaced, which
breaks the stop-every-projecting-member rule. `6388469` reads both under
`projection_scratch_lock` and returns `EAGAIN`, so the job falls back to
`guest_worker_resume`, which waits for the barrier. On failure,
`shared_clear_residents` now records the member
(`shared_clear_residents_running`). Gates pass (`gates-a2`). There is no
deterministic regression for this race.

Ubuntu run `20261022T063421Z` with `6388469` has no barrier failure. As in
every run so far, journald starts at about 97 s, logs its first message at
163 s and hits the 90 s start timeout at about 188 s. Its restart at 215 s
then panicked LKL with BUG at `arch/lkl/mm/mmu_mem.c:90`
(`mmap_pages_for_ptes`): `shmem_mmap` could not place a hosted kernel alias,
and the host errno was lost. LKL patch 0178 (`86d1e6b`) now prints that
errno, every overlapping native map entry and the size of the native map.
Gates pass (`gates-a3`).

Ubuntu run `20261022T064859Z` with 0178 reaches 348 s of guest time without
the alias BUG, so 0178 has not yet reported anything. multipathd exits on
its own (`Failed to start multipathd.service` at 252 s). PID1's runner
(native worker 592) then fills all `MAX_ISLANDS` (16 × 16 MiB =
`WORKER_CODE_STORAGE_BYTES`, 431136 blocks, 175 MiB resident), and its next
`new_island` returns `-ENOMEM`. That is a runtime error, the payload exits
with `EXIT 1`, there are 0 handles and the process set is clean. Island code
storage only grows within an image: invalidated blocks are never reused. A
long-lived systemd therefore needs a code-cache reset when storage runs out.
That means stopping every member of the vm, dropping all translations and
islands, and retranslating, with no native return address left pointing
into the old code. Each restore was verified (`20261022T062421Z-3746649e`,
`20261022T063845Z-4dc09afe`, `20261022T065513Z-178e5f9e`, root
`4d43fde7…`).

### Translation churn

The 256 MiB PID1 exhaustion in `20261022T064859Z` was churn, not working-set
size. `translation_counts` and the eager-fallback trace now report
`unique_pcs` (distinct guest entry PCs over every block ever translated;
retired records are retained) and `live_blocks`. Three causes, in the order
found:

1. A pure install batch on an executable or MIXED 16 KiB granule needs the
   projection barrier, but it also retired every translation in the whole
   granule, plus every block sharing an island page with one of them. Each
   lazy code fault therefore retranslated already-valid neighbours (exec'd
   children retired 25–75% of their blocks). Linux reports every PTE clear,
   PFN change and downgrade as its own UNMAP (`lkl_ext_user_pte_update`,
   `pte_clear`, the MMU notifier), so `f40b2e0` retires only slots that a MAP
   replaced, removed or downgraded
   (`runner_projection_block_stale_slots`); the barrier is unchanged.
2. A member stopped in a shared access or parked for revocation kept its
   deferred invalidations as one `[min, max)` union, so a stack page and a
   heap page revoked together retired all code between them. `e70d6cb`
   keeps a sorted list of exact ranges (16, nearest pair merged on overflow)
   and retires each at `translation_resume`. It also adds
   `translation_mass_invalidation` for any call that retires 1024 or more
   blocks.
3. Every PID1 `fork()` retired all of PID1's code. In
   `20261022T074358Z`, 24 non-`CLONE_VM` forks by PID1 line up one-to-one
   with 24 retirements of the same whole text VMAs (`0x3ba000`+2.3 MiB,
   `0x718000`+1.6 MiB, `0x188000`+1.1 MiB, `0x101000`+172 KiB). Each
   retirement precedes its `linux_process_ext_user_child` by about 0.5 s.
   `copy_page_range()` opens an `MMU_NOTIFY_PROTECTION_PAGE` range over every
   COW VMA that has an `anon_vma`, and `lkl_ext_user_invalidate_notifier`
   turned that range into one UNMAP (`INVALIDATION_OPEN`) for the whole VMA,
   which the supervisor invalidated as a revocation. A write-protect leaves
   the PFN, contents and exec permission unchanged, and each actual per-PTE
   downgrade still arrives as an exact UNMAP (`ptep_set_wrprotect` →
   `set_pte_at` → `lkl_ext_user_pte_update`; mkclean goes through
   `pte_clear`, dirty tracking through `ptep_modify_prot_commit`).
   `patches/lkl/0179-ext-user-frame-preserving-notifier-ranges.patch` makes
   every frame-preserving range (`MMU_NOTIFY_PROTECTION_PAGE`,
   `MMU_NOTIFY_PROTECTION_VMA`, `MMU_NOTIFY_SOFT_DIRTY`) a no-op apart from
   flushing the pending queue at start and end: no `INVALIDATION_OPEN` op, no
   member stop, no native revoke, no `translation_invalidate_end` bracket and
   no translation retirement. An upgrade needs no revocation, and each PTE
   that loses a permission is still sent as its own exact op. A write after
   fork still COW-faults on the exactly revoked page, and that page's
   translations retire through the per-page UNMAP and the PFN-changing
   install. The same patch replaces the queue-overflow collapse (128 ops into
   one `[min, max)` UNMAP) with a nearest-pair merge that never merges an
   `INVALIDATION_OPEN` op.
4. Island code storage was append-only, so any residual churn ended in
   `new_island` -ENOMEM in a long-lived PID1. When resolve fails with
   -ENOMEM (MAX_ISLANDS reached, no island in reach with room, live byte or
   block budget spent), `freebsd_translation_worker_resume` now flushes the
   member's code once and retries, as QEMU's `tb_flush` does: it clears the
   dispatch table, drops every block, recovery record and metadata arena,
   reopens each island's code pages RX and resets each cursor to the page
   after its dispatcher. Islands, storage offsets and the table stay in
   place. The member is parked with its full guest register state, the
   translator is private to that member, links are never formed and there is
   no return cache, so no native address into old code survives; a pending
   shared-access continuation refuses the flush. The byte limit counts live
   bytes since the last flush. `translation_code_flush` traces each flush;
   `translation_counts` adds `code_flushes`, `live_code_bytes` and
   `storage_used`.

| Run | Build | PID1 blocks / unique PCs / live | Exec'd images: blocks / unique | journald start → first message → started | Result |
|---|---|---|---|---|---|
| `20261022T064859Z` | `86d1e6b` | 431136 / n/a / n/a | 945079 / n/a, 334314 retired | 97 s → 163 s → 90 s timeout | PID1 islands full at 348 s |
| `20261022T071827Z` | `f40b2e0` | n/a | n/a | n/a | supervisor vanished silently at about 60 s; not seen again |
| `20261022T072811Z` | `f40b2e0` | 433318 / 80389 / 4833 | 914327 / 782358 | 86.6 s → 147.6 s → 170.8 s | PID1 islands full at about 313 s |
| `20261022T074358Z` | `e70d6cb` | 433817 / 80285 / 3425 | 913499 / 782960 | 83.0 s → 141.7 s → 165.3 s | PID1 islands full at about 312 s |
| `20261022T083705Z` | `6c947fa` | n/a (PID1 never exited; storage high-water 16 MiB) | n/a | 52.5 s → 81.8 s → 91.7 s | LKL BUG `mmu_mem.c:90` in networkd at about 196 s |

In `20261022T083705Z` "Queued start job" is at 50.8 s (80.2 s before), no
`translation_mass_invalidation` fires (73 before), and the largest code
storage high-water of any worker is 48 MiB. multipathd fails at 109 s and
cloud-init-local at 150 s. The `mmu_mem.c:90` BUG
(`mmap_pages_for_ptes`, `BUG_ON(res != va)`) printed no 0178 report: the
host library printed through the global `lkl_host_ops.print`, which went to
stderr, while the service console uses its own copy. `src/lkl/service.c` now
points the global at the console writer as well.

journald no longer reaches its 90 s start timeout. `systemd-sysusers` and
`multipathd` fail at about 256–261 s in both later runs. Gates pass on both
builds (`20261022T100000Z-ps5ubuntu14/gates-a1`, `gates-a2`). Restores
`20261022T072003Z-2534e7e9` and `20261022T073354Z-6b0725bf` verified root
`4d43fde7…`. The restore after `20261022T074358Z`
(`20261022T074941Z-cb427f40`) lost the console: about 22 s after its receiver
launched, the console returned `No route to host`, and it was still
unreachable minutes later. After the PS5 restart, restore
`20261022T082632Z-92397ee6` verified root `4d43fde7…` again; gates for
`6c947fa` (`gates-u16a1`) pass 5/5.

### Shared mapping budget, part two (PS5Ubuntu17)

The first-island `code_map` -22 in fresh fork children was the same budget,
not alignment. In `20261022T085007Z` the map was address `0x60124000` (not
`0x603e4000`), length `0xedc000`, offset 0, alias `0x61124000`: every value
is 16 KiB aligned, and the only page ranges were that island's context and
alias records. The runner's `map_private_code_island` returned a bare -1,
which the CODE_MAP handler reports as EINVAL. In the same millisecond the
pool spawn failed `projection_control` with ENOMEM (a supervisor mmap). The
diagnostic rerun `20261022T091705Z` failed at the same point (~216 s guest,
22 live runners) through a third path: growing a worker's code storage from
16 to 32 MiB (supervisor `mmap`) returned ENOMEM.

`57d0ba9`:

- A fresh runner releases its 63 idle thread slots (control page, service
  and signal stacks). `create_native_thread` maps a slot with `MAP_EXCL` on
  first use and keeps it mapped afterwards. On a 16 KiB host,
  `guest_worker_native_ranges` keeps the whole runner-private range in the
  Linux reservation, so no guest mapping can take a released slot. An idle
  runner shrinks from 135 MB to 49.7 MB of mappings.
- After the zygote forks, the supervisor releases its own copies of the
  runner-only reservations (about 92 MiB).
- Diagnostics: a failed code map reports the native errno (sceKernel
  `0x8002xxxx` codes are decoded) and the failing runner step.
  `native_memory_census` reports each process in the tree with its mapped,
  PROT_NONE, default, swap, vnode and resident bytes. It runs on mapping
  failures and every 30 s in the Ubuntu watchdog. The stage supervisor now
  prints a report-only `FATAL signal` line before it exits.

Gates `gates-f2` pass 5/5. Ubuntu `20261022T101818Z` (390/420/450 s) shows no
ENOMEM, no `mmu_mem.c:90` BUG and no silent supervisor death. It ran to the
390 s runner bound (`status=-110`, 309 forks, 226 execs, 0 handles); the
tree held up to 31 processes and 7.37 GB. `sceKernelAvailableFlexibleMemorySize`
stayed at 8.56 GB throughout, so it does not measure this budget. At the
peak, the supervisor held 3.4 GB (2.87 GB of swap objects and 538 MB of
default memory), and the median runner held 146 MB.
`systemd-networkd-wait-online` failed at 362 s and `cloud-init.service` at
368 s; `multi-user.target` was not reached.

### Network stage and the silent supervisor death (PS5Ubuntu18)

The Ubuntu stage's kernel command line now forwards journald to the console
without changing any unit: `ignore_loglevel printk.devkmsg=on
systemd.journald.forward_to_kmsg=1 systemd.journald.max_level_kmsg=info`.
It also passes `init_on_free=1`, which turns on the allocator's free-time
`struct page` checks, so a page freed while still cached prints
`BUG: Bad page state` with the freeing stack.

**Network stage.** The network setup matches the FreeBSD init mode: the
same discard-only packet netdev, host-socket passthrough with the port
forward, and NoCloud CIDATA moved to `/var/lib/cloud/seed/nocloud`. The
stock image ships no netplan input, so `eth0` is configured only after
cloud-init-local renders the CIDATA `network-config`. In
`20261022T105107Z`, cloud-init-local's python3 (pid 190), cloud-init.service
(pid 328) and `plymouth update-root-fs` (pid 153; its unit ignores failure)
were all killed by SIGSEGV about 1 s after exec. networkd therefore managed
only `lo`, and wait-online hit its 120 s timeout.

LKL patch 0180 adds the x86 `segfault at … ip … sp … error … in LIB`
report and the code bytes. With it, `20261022T111137Z` showed that all three
processes faulted at the same instruction: `xsavec 0x40(%rsp)` in ld.so's
lazy-binding trampoline (`ld-linux-x86-64.so.2+0x1535c`). The reported
address was 16 KiB aligned, error 6, 0x8c0–0xb80 bytes above `rsp`. The
decoder gave every XSAVE-family instruction a fixed 4096-byte footprint. A
fresh process's first lazy PLT call runs within about 3 KiB of the top of
its stack VMA, so the footprint check probed past the end of the stack and
Linux correctly refused it. The hardware writes only the XCR0 area: 832
bytes on the PS5. Only lazily bound programs are affected, because most
systemd binaries are linked with `-z now`.

The decoder now uses the largest area any RFBM can touch under the host
XCR0: the larger of `CPUID.(0DH,0):EBX` and the compacted size (576 bytes
plus each enabled component, 64-byte aligned where `CPUID.(0DH,i):ECX[1]`
says so). Gates `gates-x1` pass 5/5. In `20261022T113041Z` nothing
segfaults, and cloud-init-local's python3 runs. However, it took 185 s from
exec (157 s guest) to its first subprocess (343 s), and the run hit the
390 s bound before cloud-init-local finished. That worker made 512,949
control requests: 239,110 `COPY_IN`, 211,933 `COPY_OUT`, 20,658
`PROJECTION` and 40,448 resumes. It used 80 MiB of code storage, and
`pin_stops` was 6,883.

multipathd fails independently. The LKL configuration has no `CONFIG_MD` or
`CONFIG_BLK_DEV_DM`, so `/dev/mapper/control` returns ENODEV. The FreeBSD
build shares that configuration, and the failure does not gate
`multi-user.target`.

**Silent supervisor death.** `20261022T103732Z` reproduced it at about 30 s,
right after PID1's third island reservation, and this time printed the
FATAL line: SIGSEGV MAPERR at `0x1e0000`, rip in LKL
`fs/buffer.c:213 __find_get_block_slow()`. `folio_buffers()` returned
`0x1e0000`. `page->private` overlays `slab->counters`, and that value
decodes as `inuse 0, objects 30`. The block-device page-cache xarray
therefore still held a page that had been freed and reallocated as a slab
page, meaning some path dropped a page-cache reference it did not own.
[INFERENCE] The 30 s and 60 s timing matches the first dirty-expire
writeback touching the stale entry. The three later runs, all with
`init_on_free=1`, neither died nor printed `Bad page state`, so the freeing
path is still unidentified. Restores `104106Z-598ab3c4`, `110159Z-cdd34c7b`,
`112134Z-38c23e92` and `113839Z-4154e4f0` verified the canonical root image.

### Stale `->private` on split group pages (PS5Ubuntu19)

The PS5Ubuntu18 reading above was wrong: no reference was stolen. The
external-user group allocators (`lkl_ext_user_filemap_group` in 0147,
`lkl_ext_user_shmem_alloc_group` in 0147 and `lkl_ext_user_alloc_anon_group`
in 0143) allocate a non-compound order-2 block and `split_page()` it into four
base folios. `post_alloc_hook()` clears `page->private` only on the head page;
`split_page()` does not touch the tails, and `__free_slab()` leaves
`slab->counters` (which overlays `page->private`) in place when it frees an
order-0 slab. When such a page merges into a buddy as a non-head and is later
handed out as a tail of a group, the new page-cache folio carries the dead
slab's counters as its "buffer heads". `0x1e0000` is exactly the counters of
an empty slab (`inuse 0, objects 30`), which is the state in which a slab is
freed. `folio_buffers()` reads `->private` without a flag check, so
`__find_get_block_slow()` dereferenced it. Ext4 data folios from the same
allocator could also hand a stale pointer to `block_read_full_folio()`.

LKL 0181 clears `->private` on every page after `split_page()` in all three
allocators. Compound allocations need no change, because
`prep_compound_tail()` already clears it.

The audit of the reference pairs found one real imbalance. 0182 fixes it:
`lkl_ext_user_rebuild_anon_group()` recorded `old_pages[index]` before it
checked `folio_test_anon()` and the folio size, and its exit path put every
recorded page. So a non-anonymous or large folio in a slot was put without
having been referenced. That path should not be reachable in the Ubuntu
boot, since all four slot VMAs are anonymous with an `anon_vma`, but it is
fixed anyway. The remaining pairs balance: uaccess `map_page`/`unmap_page`,
the 0141 access pin, the 0147 file and shmem groups (including the rollback
paths and `finish_shmem_group`'s reference handoff to the PTEs), the 0144
rebuild's success and COW paths, and the 0173 reuse (which takes no
references).

Gates `pu19a1` pass 5/5. Ubuntu `20261022T121902Z` (390/420/450): no FATAL,
no `fs/buffer.c` fault and no `Bad page state`. The run again hit the 390 s
bound while cloud-init-local was running (its banner came at 354 s guest
uptime), with status -110, 0 leftover handles and a clean process list. One
run cannot prove the intermittent death is gone (it struck 3 of about 10
earlier runs). Restore `122618Z-4b6ed328` verified the canonical root image.

### Per-process page view (translator-in-worker step 1)

`TRANSLATOR_IN_WORKER_PLAN.md` step 1, commit `b8b7f91`. Each runner owns one
1 MiB block descriptor table (`descriptor_reservation`, NOBITS in the
runner-private range, reported as `page->descriptor_start/length`; control
ABI 28). Every LWP context points at it from creation, so CLONE_VM members
share it. The supervisor keeps the shadow in `worker_native_mixed` and writes
each changed entry with a `RUNNER_PROJECT_DESCRIPTOR` op on the projection
LWP: `length` is the table index, `protection` holds the R, W and X subpage
masks (`R | W << 4 | X << 8`), and `physical_offset` holds four 16-bit
alias-page codes (0 means delta 0). DIRECT blocks are now entries with delta
0. Every subpage carries an X bit taken from the slot's `GUEST_MEMORY_EXECUTE`
metadata; nothing reads it yet (fetch moves to the runner in step 3). Outside
the barrier only DIRECT additions and permission upgrades are written, and
the runner stores masks and deltas before the key with release ordering.
REIMAGE clears the table.

Deleted: the per-member descriptor publication over COPY_IN
(`publish_descriptors`, `clear_descriptors`, `descriptor_current`) and the
per-LWP 1 MiB descriptor area in island metadata. The resident list now
carries only DIRECT blocks that did not fit the table (fixed capacity 16384,
75% occupancy cap; growth inside the barrier is not done), shared aliases,
the 4 KiB path and the scratch footprint. An empty-to-empty resident
publication is skipped.

Gates `xl1a1` (`artifacts/ps5/20261022T160000Z-xlate1`) pass 5/5 (orderly,
0 handles, no added PID). BusyBox: COPY_IN 154,415 → 142,116, COPY_OUT
12,701 → 6,218, PROJECTION 5,037 → 0, RESUME 6,312 → 3,109.

The table removed most of the SHARED scratch path, because DIRECT blocks
beyond the resident list's range limit had been taking it. Ubuntu
`20261022T124853Z` (normal) and `20261022T130214Z` (profile build), compared
with `20261022T121902Z`:
- Worker `pin_stops`: 222,521 over 353 workers → 1,109 over 211.
- PROJECTION requests: 667,614 → 2,610.
- journald Started: 108.3 s → 91.6 s guest.
- The profile run made 4,823,654 requests over 132,900 Linux calls, which is
  36.3 per call: COPY_IN 28.7, COPY_OUT 5.4, RESUME 1.84, PROJECTION 0.03.
  The plan's 191.6 per call came from a 2,638-call run that ended at 38 s, so
  the two figures are not directly comparable.

Neither Ubuntu run reached the 390 s bound. Both failures predate this step:
- `124853Z` at 159 s: the LKL BUG at `mmu_mem.c:90`. The 0178 report shows
  that the hosted-alias `shmem_mmap(addr=0x70950000, size=0x4000, prot=7)`
  failed with errno 1 (EPERM), with 619 native map entries (2.5 GiB) in the
  supervisor. Hosted aliases are mapped RWX (`mmap_pages_for_ptes`).
- `130214Z` at 155 s: cloud-init-local's exec of python3 failed at
  `bound_native_reservation` with EEXIST. Native range 0 of every runner is
  a 1,097,728-byte PS5 mapping whose address changes per payload launch
  (0x44c50000 in `121902Z`, 0x3f93c000 in `124853Z`, 0x76c000 here). At
  0x76c000 it lies inside the low range that a non-PIE Linux executable
  loads into.

Both are fixed in `2e7219b`:
- Native range 0 is not a stack. It is the anonymous data entry that follows
  the launch loader's RWX image (vmmap type 9), both placed below 4 GiB at a
  new address on each launch and inherited by the zygote. The zygote child
  now unmaps every mapping it inherited below 4 GiB before it serves
  (`runner_zygote_serve_child`). The guards computed before each runner
  fork cover the hole. Every runner-native range now starts at the fixed
  payload image (0x2_0000_0000 and up) or a system mapping above it.
- LKL 0183 maps hosted kernel aliases RW. Nothing executes through them:
  the build has no modules, BPF JIT, kprobes or ftrace, and external-user
  PTEs never reach `mmap_pages_for_ptes`.

Ubuntu `20261022T133123Z` on `2e7219b` showed neither failure. journald
Started at 88.8 s, resolved at 177 s, and cloud-init-local was running at
371 s when the 390 s bound hit. It made 27.8 requests per Linux call
(9,621,454 over 346,283): COPY_IN 20.7, COPY_OUT 5.24, RESUME 1.61.

### Register-indexed BT* and silent runner deaths (XlateMove9)

Runners are PS5 fork children: a native fault is not delivered to any handler,
the runner dies, and `wait4` reports status 0. The supervisor's
`linux_process_runtime_error -5` at stage `poll` (run `20261022T180238Z`, pid
240 udisksd at about 321 s guest) was such a death. Per-LWP resolve breadcrumbs
(`crumb_step`, `crumb_pc`, `crumb_target` in the control page, printed with
`terminal_runner_translation` and `control_thread_exit`) located it in run
`20261022T182222Z`: slot 0 was executing translated guest code entered at
libglib `g_pointer_bit_unlock`, whose `lock btr %rsi,(%rdi)` had no guarded
footprint. The decoder treated register-indexed BTS/BTR as fault-driven first
touch, which needs a native signal.

These operands now carry the `BIT_INDEX` qualifier (`site.reserved` = index
register | operand bytes << 8). The dispatcher guard and the supervisor's
`memory_operand_address` add the sign-extended `index >> log2(bits)` word
displacement before address-size truncation, so the exact accessed word is
validated and pinned like any other operand. BT and BTC register-index forms
are accepted the same way; native-MIXED redirect copies exclude them.
Gather instructions (`fault_driven_memory_instruction`) remain fault-driven.

### W0 integration: merged and measured; exit gate FAIL

The W0 packages from base `b03cb36` are merged in dependency order:
P0.4 → P0.3 → P0.6 → P0.1 → P0.5 → P0.2 (through `992cc15`).
The source lock now includes patches 0184 and 0185; the vendor patch-set
stamp is `295230cf5e70791518f78a2ea20e7ca6867c5b38d508dacc4cdc39dc65f1fedb`.
The probe make fragment is included by the main Makefile. The tracked
`ps5/run-gates.sh w0` stops on failed gates and requires orderly shutdown,
zero handles and no added console PID.

The initial full `RUNNER_LOCAL_TRANSLATION=1 ps5/build-console-stages.sh`
completed, including the translator symbol check and control-page static
assertions. The standalone small F5 early-zygote probe also compiled.
The benchmark builder's fresh-build RPC header dependency was corrected;
stress-ng, all nine lmbench programs and all six acceptance fixtures built.
The non-PS5 FreeBSD compile was not run: no host toolchain is available,
and Main explicitly waived it; no FreeBSD VM was used.

The rebuilt 64 MiB BusyBox image (including the six fixtures) is
`build/ext4-layout/lklfb-busybox-w0.ext4`; the bench image is
`build/bench/lklfb-bench-w0.ext4`. Both passed `e2fsck -fn` with exit 0.
Their ELF censuses report respectively:

| Image | Maps | Failed blocks | Whole-VMA copies | Straddle blocks | Boundary-copy blocks / bytes |
|---|---:|---:|---:|---:|---:|
| BusyBox + fixtures | 32 | 0 | 0 | 46 | 0 / 0 |
| Bench + fixtures | 72 | 0 | 0 | 99 | 2 / 32,768 |

Boundary copies are the layout tool's explicit shared-ELF-page residue
category, not whole-VMA copies. The P0.2 Ubuntu image and its offline
evidence remain in `~/lkl-w0-p02/build/ext4-layout/`; the canonical image
has not been modified.

No console contact was made during this integration: the console is held
offline until Main explicitly authorizes the next launch. Therefore W0 is
**not accepted**: F1–F13, TIW step-3 runtime counters, per-runner budgets,
B1–B3 baseline ratios, run-trace image census and Ubuntu pass point remain
unobserved for this merged tree. The first authorized console action is
only the small F5 probe, followed by isolated facts before any image upload.

Both rebuilt images have newly compiled content-bound receiver ELFs under
`build/ext4-layout/`, with 180-second receiver limits and identities in
`build/ext4-layout/w0-transfers.json`. No image bytes have been uploaded
by the integration owner.

Final normal and `--profile` stage builds both completed successfully with
`RUNNER_LOCAL_TRANSLATION=1`, including their translator symbol checks.
The profile build initially detected the enlarged control ABI overlapping
the ledger at offset 122,880 (control struct size 123,648). The ledger now
starts at 124,928 within the same 128 KiB prefix, with a size assertion
against its actual remaining tail; no mapping or reservation was enlarged.
Every stage enables `LKL_PROCESS_COST=1` for periodic call denominators and
budget sampling. `ps5/bench/make-bench-elf.py` successfully generated
`build/ps5/probes/lklfb-bench-w0.elf` from the final normal BusyBox stage.

#### W0 first console attempt: stopped, restart required

After Main authorized the restored console, the small F5-only payload was
launched once (`20261022T233813Z-w0-f5-small`). Pre-run process listing,
payload upload and launch all returned 0. The log collector was mistakenly
pointed at 9630 instead of the probe's 9631; no fact result was captured.
Post-run process listing returned 1 with `[Errno 113] No route to host`.
All console operations stopped immediately: **PS5 needs restart**.
The port mistake explains missing logs, not the console outage.

No disk image was uploaded and no remaining fact, gate, bench or Ubuntu
stage ran. W0 remains unaccepted. The generated metrics report is
`artifacts/ps5/20261022T233813Z-wave0/report.md`; requests/call and both
bandwidth slowdowns are explicitly absent. Main then prohibited further
standalone-probe launches and directed that the next authorized batch skip
the probe and proceed with the approved uploads and proven runtime stages.

#### W0 facts from existing evidence (no further standalone launches)

These are strict answers to `EXECUTION_PLAN.md` F1–F13, not inferred host
capabilities. A Linux-guest test is not a native PS5 test; a host-PC `flock`
is not a PS5 file-lock test.

| Fact | Existing evidence / answer |
|---|---|
| F1 | **Unknown.** No PS5 `fspacectl` deallocation/zero-readback or charge-release result exists for SHM or image files. |
| F2 | **Unknown** for unmapped gaps and Linux-only reservations. Narrower facts: native untouched reservations are charged (see F13); the later P1 fork of private PROT_NONE mappings encountered `ENOMEM` at 29 × 64 MiB in the parent while trying three concurrent children (P1 below). |
| F3 | **Unknown** for per-object versus per-mapping charge across aliases/processes. `ps5/storage/RESULTS.md`'s worker pairs are independent anonymous mappings, not aliases of one object. Later P1 mapped 80 aliases of one shm object across four processes, and 40 JIT objects each with RX+RW aliases, without failure before its 5 GiB per-case cap (P1 below); neither slope was determined. |
| F4 | **Unknown** for native runner-fork COW/remap/JIT/reap combination. Ordinary supervisor→zygote→runner execution is proven; the non-CLONE_VM Linux path still uses fresh pool workers, so its gates do not establish native runner COW. |
| F5 | **Unknown** for fork-child zero-fill plus exact supervisor-window residency. Narrower fact: native `mincore` succeeds on a 32 MiB supervisor code island (23,756,800 resident bytes, result 0; `20261022T111137Z-ubuntu-init`, line 989). |
| F6 | **Unknown.** Native image-fd shared/private mapping coherence in a child was not exercised. The file-refault gate covers LKL page-cache projection, not native vnode maps. Supervisor `pwrite`/`fsync` is proven separately. |
| F7 | **Partial.** Adjacent 16 KiB commit coalescing and 4,096 JIT objects remain unknown. `PS5_PLAN.md` records 15 live 256 MiB code objects, then ENOMEM, without identifying the failing call. A later bounded G-JIT retry qualified six sizes from 496 KiB to 16 MiB, 160 sequential 16 MiB objects (2.5 GiB cumulative) and 102 simultaneously live 16 MiB objects across three child processes (1.59375 GiB backing); see below. |
| F8 | **Unknown** rate and native fd limit. SCM_RIGHTS works in the production runner transport; the documented 1,024-fd ceiling is a Linux-guest limit, not `RLIMIT_NOFILE` on the PS5. |
| F9 | **Unknown** for fork-child `pread`/`flock` on `/data`. The console lock runs on the development host. |
| F10 | **Partial.** Final W0 image-category census identifies text 9,928,704 B, rodata 6,897,664 B (some dynamic stages 6,914,048 B), data 2,686,976 B and BSS 2,045,841 B. An idle runner is approximately 49,332,224 mapped bytes. Libc is not separately identifiable in anonymous mappings; its zero category is not zero footprint. `charge_bytes` is a conservative mapped-VA model, not a measured kernel charge. Complete census coverage is 509/511 ready runners. |
| F11 | **Unknown** for 10k native mmap/munmap pairs and 1/16/256 MiB window-copy rates. A narrower native observation is 3,218 vmmap queries taking 29.7 s (~9.2 ms/query), recorded above. Linux-guest benchmark timings are not a substitute. |
| F12 | **Answered.** Real PS5 W0 `native_xsave_census`: XCR0=7; CPUID 0xD.0 EAX=519, EBX=832, ECX=1024, EDX=1073741824; 0xD.1 EAX=15, EBX=832, ECX=0, EDX=0 (`20261022T235623Z-w0-file-refault`, lines 74–75). |
| F13 | **Partial.** `ps5/README.md` records twelve untouched 512 MiB PROT_NONE reservations succeeding and attempts 13–16 returning ENOMEM (~6 GiB mapped-size ceiling); `ps5/storage/RESULTS.md` records 185 independent 32 MiB pairs plus 512 MiB LKL. Later P1 compared 5 GiB untouched RW with one fully touched 64 MiB RW step plus 79 untouched steps; both hit its cap without failure (P1 below). The historical reservation artifact directories are not present locally. |

Consequently the §3/§4 sensitivities are **not resolved**: do not assume
gaps free, alias charge halved, native runner COW viable, 4,096 JIT handles
available, or invisible class-A/C/D demand paging proven. Keep the existing
conservative per-mapping budget model; the 16/32 KiB W3 choice and R1/R5
mechanisms remain unqualified. Skipping the unsafe probe does not waive the
W0 exit requirement that F1–F4 be answered.

#### P1 native budget probe (2026-10-27; one authorized run)

The single standalone plain-payload P1 run is recorded at
`artifacts/ps5/20261027T235824Z-budget-p1/` (manifest and raw log). The ELF
SHA-256 was `a3c751df7b71d5f8d280d2642eb7044f6d4de35450275067c6701cb6aedb3264`.
Every console command (preflight `ps`, upload, launch, pull logs, postflight
`ps`) exited 0; neither listing had a `lklfb`/`payload.elf` process. The
payload logged `EXIT 1 failures=1` solely because its first `MAP_GUARD`
attempt returned `EBADF`. Its call omitted `MAP_FIXED`, unlike the existing
runtime's actual `MAP_GUARD` probe (`runner_zygote.c:223-227`), so this result
**does not measure whether MAP_GUARD exists or how it is charged**. The source
was corrected after the run; its later compiled ELF was **not** launched on
the console. No repeat console probe is authorized by this result.

Each case used 64 MiB steps, stopped at `ENOMEM` or a bounded cap, and released
its mappings before the next case. The only deliberate page touches were the
first 64 MiB RW mapping in the touched/untouched comparison. Observed results
(`03-payload-log.stdout:3-15`):

| Case | Successful allocations at stop | Observation |
|---|---:|---|
| Private PROT_NONE held by parent during three own-child fork attempts | 29 parent views × 64 MiB = 1,856 MiB | `fork` returned `ENOMEM`. The original probe logged 7,784,628,224 B assuming all three children were live at failure, but it did **not** log which child failed; that value is not an observed simultaneous tree size. All children were reaped. [INFERENCE] Private reservations are recharged at fork; the exact per-fork amount and failure threshold remain unknown. |
| One 64 MiB SHM_ANON object, N MAP_SHARED aliases in parent and three children | 20 parent + 60 child views = 5,120 MiB mapped | Cap, no `ENOMEM`; one object backing the 80 views. Aliases beyond 5 GiB, including their exact charge, untested. |
| JIT shared-memory objects, each mapped RX + RW alias | 40 objects × 2 × 64 MiB = 5,120 MiB mapped | Cap, no `ENOMEM`; no result on whether the second view is charged. |
| Untouched private RW; untouched private PROT_NONE | 80 × 64 MiB = 5,120 MiB for **each separate case** | Both caps, no `ENOMEM`; absence of failure under 5 GiB cannot distinguish their charges. |
| Private RW with first 64 MiB mapping touched; other 79 untouched | 80 × 64 MiB = 5,120 MiB mapped, 64 MiB deliberately touched | Cap, no `ENOMEM`; no detectable difference at this bound from the untouched RW case. |
| MAP_GUARD; immediate charge return after unmap | 0 guard views; no ladder reached `ENOMEM` except fork | Guard's flags were invalid; the unmap-then-retry threshold test was therefore not triggered. Both remain unknown. |

The P1 run falsifies a **universal** per-process 5 GiB mapped-size ceiling:
the same process mapped 5 GiB of untouched private anonymous RW and PROT_NONE
without `ENOMEM`, while forking with 1,856 MiB of private PROT_NONE did fail.
The two observations alone do not identify the kernel accounting unit or
establish that aliases are free; designs must budget private mappings at fork
and keep the shared/JIT/guard/unmap assumptions explicitly unverified.

#### G-JIT first console attempt (2026-10-28; inconclusive)

The first authorized standalone size/churn/live-tree probe launched the
plain-payload ELF SHA-256
`05b11a03a04711326520d7a8179e7f08a215dc7c075c3067c3e4232ce438ae56`
(`artifacts/ps5/20261028T042145Z-jit-g1/`). The collector saw only `BEGIN`
and the case-bound `VALUE` line, then clean TCP EOF: there is **no** per-case
`STEP`, `RESULT`, child wait status or payload `EXIT` in the log. The initial
postflight process listing succeeded but still contained the probe root PID
3718. A subsequent locked listing succeeded and no longer contained that
payload. The console remained responsive. There is no evidence that even the
first 496 KiB JIT creation was attempted, or that the payload returned 0.
All three failure points (sizes, cumulative churn, live total) are **unknown**;
G-JIT is not qualified.

The source used a 256-line asynchronous `ps5log` ring without per-step flow
control; when a client falls more than 256 lines behind, the logger disconnects
it (`ps5log.c:20,160-162`). [INFERENCE] The probe's unbounded progress burst
may have disconnected the collector; a native child death is also not excluded.
An offline source correction makes each JIT step wait for its parent to log
and acknowledge progress, and paces the parent before acknowledging. This
does not establish any new console result by itself.

#### G-JIT bounded retry (2026-10-28; qualified for tested sizes/counts)

The corrected standalone plain-payload probe (ELF SHA-256
`0cb447563fa0405c56fdd923a2f6b3e7c0905a184e5c4f0a0755d3c2a961801d`)
was launched **once** after the inconclusive attempt. Its receipt is
`artifacts/ps5/20261028T043716Z-jit-g1-ack/` (manifest, pre/post `ps`, raw
2,058-line TCP log and summary). Preflight, upload, launch, collector and
postflight ps all exited 0. The actual payload logged `EXIT 0 failures=0`
(`03-payload-log.stdout:2058`); every case child and all three live holders
exited 0 with signal 0 (`:48,1332,2050-2056`). No payload remained.
BEGIN→EXIT was 21.385 s (50 s parent alarm).

| Isolated child case | Last observation | Failure point |
|---|---|---|
| JIT size ladder | RX/RW alias, `ret 42` execution, unmap/close **PASS** at 496 KiB (507,904 B), 1, 2, 4, 8 and 16 MiB, one object of each size (`:11,18,25,32,39,46-48`) | **None through 16 MiB**, six of the ≤32 permitted size-case objects; larger objects untested |
| Same-process lifetime churn | 160 successful 16 MiB create/alias/map/execute/unmap/close cycles, cumulative 2,684,354,560 B = 2.5 GiB (`:1330-1332`) | **None through 2.5 GiB cumulative**; the suspected universal ~1 GiB lifetime ceiling was not observed, but higher totals untested |
| Live fork tree | Three child holders each retained 34 successful 16 MiB objects: 102 × 16 MiB = 1,711,276,032 B = 1.59375 GiB of JIT backing, two views each = 3,422,552,064 B mapped (`:2048,2050-2058`) | **None through 1.59375 GiB live backing**; higher totals untested |

Before each JIT create/alias syscall, mapping and execution, the case child
sent progress to the parent and waited for its acknowledgement. The parent
emitted the progress to the pull log before acknowledging, with 10 ms
per-event pacing. This bounds a collector backlog that exceeded the
first attempt's 256-line ring. The executed log's holder-exit events at
`:2051,2053` overstate tree bytes due to an exit-report formula; the
`:2048` last `held` event and `:2055` `DONE` event agree on the correct
1,711,276,032 B cap. The standalone source subsequently corrected the
holder-exit byte field and widened stage names; **that source-only
correction was not rerun on the console**. The measured payload SHA above
identifies the executed ELF. The run **does not** establish adjacent 16 KiB
coalescing, 4,096 objects, an absolute JIT capacity, per-view alias charge
or production runner/island-layout safety.




#### W0 approved upload and first merged-stage attempt

The approved transfers are complete, in Ubuntu → BusyBox → bench order:
`artifacts/ps5/20261022T235524Z-w0-approved-transfers/manifest.json` is PASS.
Ubuntu's 4 GiB transfer completed in the preceding host-helper invocation;
that helper lost its log sink because Eval's stdout lacks `.buffer`.
The existing content-bound receiver then confirmed the final image with
`already_complete=true`, sending **zero** additional image bytes. BusyBox
and bench each sent 67,108,864 bytes once, with SHA-256 and receiver EXIT 0
verified. Process listings before/after each transfer succeeded. An
intervening receiver upload was refused by the existing ownership checks;
timestamp-unique `lklfb-run…` prefixes resolved the folder-name collision
without changing the console or launcher.

The first merged-stage batch exposed an actual regression, not a console
outage: all five stages exited 1 with `status=-5`, `calls=0`, `orderly=0`
and zero leftover handles. The console remained responsive. The first
artifact is `20261022T235623Z-w0-file-refault`; the remaining artifacts are
`20261022T235757Z-w0-projection-16k`,
`20261022T235901Z-w0-dynamic-translated`,
`20261023T000006Z-w0-fork-threads` and
`20261023T000111Z-w0-busybox-init`.

The new budget request (op 21) called SIMD-enabled C on the projection LWP
before translation and the LWP died (`native_control_dead_peer`, budget
version 0, refresh -3). `runner_trampoline_thread_start` lacked the stack
alignment already present in both root entry paths. FreeBSD amd64
`cpu_set_upcall` enters with RSP = aligned stack top − 8; directly issuing
another CALL violated SysV C stack alignment. The assembly entry now
aligns RSP to 16 before calling C; it never returns to the kernel sentinel.
No census request was suppressed and no runtime error was hidden.
The upstream ABI reference is
[`cpu_set_upcall` (FreeBSD 14.4)](https://github.com/freebsd/freebsd-src/blob/releng/14.4/sys/amd64/amd64/vm_machdep.c#L650-L654);
the PS5 runner-entry fix was subsequently exercised by the four passing
stages below, rather than by another standalone probe.

Accounting also required two integration repairs. The PS5 SDK's payload
image maps `.text` at virtual address zero with file offset 0x4000, so
`__ehdr_start` points at instructions, not an ELF header. Image categories
now use the SDK's linker-defined section boundaries; the runtime links
provide the missing `.data` start via `--defsym`. The non-PS5 ELF-header
path is unchanged. Both census categories and translation-budget items are
emitted as bounded individual records with snapshot/count metadata, and
the metrics reader reassembles complete snapshots. A missing category or
item is reported as incomplete, never silently counted as zero.

Both repaired normal and profile builds completed successfully with
`RUNNER_LOCAL_TRANSLATION=1 ps5/build-console-stages.sh` and the same
command's `--profile` variant. The normal BusyBox ELF SHA-256 is
`38d1ed061e5e22e74d6cbc3f790f947a0e4838419918d290a3c8dfb6f6777d64`;
the normal Ubuntu ELF is
`c5f3cb2e7da52c702e9964eb0354b327e02eb3e8334544026d2121d46d2968e2`.

The repaired attempt passed file-refault (84 calls), projection-16k
(15 calls), dynamic-translated (2 calls), and fork-threads (28 calls),
all with orderly=1, zero leftover handles and zero added native PIDs.
Artifacts are respectively `20261023T000731Z-w0-file-refault`,
`20261023T000752Z-w0-projection-16k`,
`20261023T000814Z-w0-dynamic-translated` and
`20261023T000833Z-w0-fork-threads`.
BusyBox (`20261023T000855Z-w0-busybox-init`) reached its first
shared-VM clone, then failed `slot_prepare` with ENOMEM: the current
16 MiB translator heap had only 32 bytes free and wanted 1,048,656.
It emitted poison 6 / `linux_process_runtime_error`, then hit its existing
hard watchdog (EXIT 124). Console process listings remained healthy and
clean; bench/Ubuntu were not started after this gate failure.

All 15 F10 category records are now intact. The idle runner reports
image text 9,912,320 B, rodata 6,881,280 B, data 2,686,976 B and BSS
2,045,841 B. Libc is **not separately identified** in the anonymous
native mappings: its zero category is not a zero-footprint measurement;
the remaining `other` category is 13,469,807 B. `charge_bytes` is still
the conservative mapped-VA model, not an independently measured kernel
charge. BusyBox's offline image plus this run's four `file_map` records
passes the layout census: 36 maps, zero failed blocks, zero whole-VMA
copies, 52 straddle blocks and zero boundary-copy blocks
(`layout-census.json` in that artifact directory).

That attempt also exposed a pre-existing logger race: `process_cost` and
timeline events emitted JSON/path bytes through many separate log calls,
so concurrent worker-budget records could splice into their middle.
The first generated ratio (778 requests / 68 parsed calls = 11.4412) in
`20261023T000731Z-wave0-attempt2/report.md` is **invalid**: the intact
file-refault terminal summary alone reports 84 calls. The metrics reader
now uses the complete terminal call count when present instead of an
incomplete per-process collection, and retains the actual
`linux_process_runtime_error` / `control_wait_failed*` fatal records.
`process_cost` and `process_timeline` now emit two bounded core records
plus full, untruncated path chunks, each in one `fprintf`. Snapshot/part
indices let the metrics reader reconstruct the original fields and full
path and flag any missing part. Hot-block records are likewise atomic
singletons with rank and snapshot metadata.

P0.4 repaired the fresh-slot bootstrap path: an existing heap is not
evidence that another translator stack fits. If its stack allocation
fails before the slot can enter normal resolve/reclaim recovery, it now
requests one fixed 16 MiB heap chunk and retries once. A fresh slot has
no translator/code to flush. Native grant failure or retry exhaustion
still reaches the existing ENOMEM/site-2 census; no error is suppressed,
no geometric allocation is reintroduced and there is no unbounded retry.

The combined fresh-slot and atomic-record repair again passed both full
normal/profile builds, and the current bench ELF copy was regenerated.
Normal BusyBox SHA-256:
`3d6c80008c76bf5291222274d2ccee82503ec8d50765d92013a1826e9b7b7461`;
normal Ubuntu:
`0a4cbd226485c4e27342df260b67b02beb7bbad4cdb9d8d883fe29c7ce800c1a`.

#### W0 stage batch at `089636a`

The full repaired batch passes all five gates, each orderly with zero
handles and zero added native PIDs: `20261023T002324Z-w0-file-refault`,
`20261023T002346Z-w0-projection-16k`,
`20261023T002404Z-w0-dynamic-translated`,
`20261023T002426Z-w0-fork-threads`,
`20261023T002444Z-w0-busybox-init`.
BusyBox's trace-inclusive layout census has 76 maps, zero failed blocks,
zero whole-VMA copies, 112 straddle blocks and zero boundary copies.

The first bench launch (`20261023T002524Z-w0-B1`) mistakenly used the
older BenchSweep binary (`71083d9bd812805a32ce6f45088d2b12c0fa2421913b5c5e216ab6133f08edd7`).
Its measurements are **excluded from the W0 baseline**. It finished 14
items with rc 0, then exited 1 because unmount returned EBUSY, despite
root exit 0, orderly shutdown, zero handles and clean before/after `ps`.
This launch advanced the durable queue/cursor state; no image reset or
reupload was performed. The following three bench launches use the current
`089636a` BusyBox ELF with **only** the same-length root-image pathname
changed, exactly as the BenchSweep stage type does. Their actual queue
order is consequently B2 → B3 → resumed B1.

Remaining generic log fragmentation is still visible where raw
guest/kernel output shares the unbuffered diagnostic pipe, and where the
old `control_request_ops` formatter emitted array elements separately.
The metrics reader now reports requests/ratio as **absent**, with a
labelled parsed lower bound and source list, if a request record is
malformed. It does not turn lost counter records into a passing ratio.

The three current-runtime bench boots are:
`20261023T002926Z-w0-B2` (first nine items rc 0; unmount EBUSY),
`20261023T003144Z-w0-B3` (thread-budget 1 PASS; thread-budget 64
aborts the runtime with -8, three guest handles left, orderly=0), and
`20261023T003320Z-w0-B1-current` (resumed `sng-mmap` rc 0; unmount
EBUSY). Native process listings are clean after all three.
B3's -8 follows explicit CODE/METADATA ENOMEM replies, projection
dead-peer, failed scratch retirement and generic protocol-error mapping;
it is not evidence of an unsupported decoder instruction. Remaining
B3 fixtures, B2's final two items and the current-runtime pure-user B1
measurements are absent; old-binary values are not substituted.

Trace census now enforces the plan's uploaded-image file-inode eligibility.
The raw bench trace had 2,321 `past_eof` failures, all on inode 2 (the
image root directory) or reserved/unallocated inode 5, not mapped files
in the uploaded image. Trace-only range/bitmap/regular-file checks now
exclude such records and expose `skipped_trace_maps`; ELF-only scanning
is unchanged. The repaired tool compiled with its existing
`-Wall -Wextra -Werror` flags and the combined current bench trace gives
464 maps, zero failed blocks, zero whole-VMA copies, 691 straddle blocks,
five boundary copies (81,920 bytes), and 155 skipped trace maps out of
547 trace records. Both raw and eligible summaries are retained under
`artifacts/ps5/20261023T002324Z-wave0/`.

#### W0 final exit report

**W0 FAIL; do not dispatch W1 on this result.** The five gates passed on
runtime `089636a`, but the required probe facts, TIW acceptance, complete
accounting, benchmark baseline and Ubuntu layout census did not pass.
The complete measured-batch report, including raw accounting and
provenance, is
`artifacts/ps5/20261023T002324Z-wave0/report.md` and its JSON sidecar.
The batch consists of exactly five passing gates, three current-runtime
bench boots and one Ubuntu launch. The earlier accidental old-runtime
bench B1 is explicitly excluded from the baseline.

The single final Ubuntu launch is
`20261023T003413Z-ubuntu-ssh`, with collector artifact
`20261023T003413Z-ubuntu-init`. It is the first post-upload console boot
of `/data/lklfb-ubuntu-rootfs16k.ext4`; inherited cloud-init filesystem
state was not independently reset or boot-counted. Journald started at
246.741347 s and local-fs was reached at 292.541461 s. SSH never became
ready and dbus was not observed, a regression from the prior 311.4 s
dbus pass point. The unchanged 390 s runtime timeout led to status -110,
root exit -1 and orderly=0; guest cleanup completed at 392.861186 s
inside the existing 420/450 s watchdog/collector bounds. All 156 forked
workers were reclaimed, with 149 reaps, 130 execs, 125,170 calls and
zero final guest handles. `/run` and the root image remained EBUSY.
The wrapper reported `passed=false`, no added native PIDs and clean ps.
There was no second Ubuntu run and no additional image upload.

| Final batch metric | Observed value |
|---|---|
| Gates | 5/5 PASS; orderly=1, handles=0, no added native PID; 674 calls |
| B2 current | 9 completed items rc 0; 121,376 calls; final two items absent; unmount EBUSY / EXIT 1 |
| B3 current | thread-budget 1 PASS; 64 fails; 1,604 calls; orderly=0, guest handles=3 / EXIT 1 |
| B1 current | resumed sng-mmap rc 0 only; 31,738 calls; unmount EBUSY / EXIT 1 |
| Total authoritative Linux calls | 280,562 |
| Exact requests / requests per call / per-kind totals | Absent: corrupted request-counter records |
| Parsed request lower bound | 330,904, not an exact numerator |
| Malformed JSON lines | 724 |
| Maximum observed translation-budget waste | 130,687,104 B |
| Maximum observed per-item waste | control_free 86,592,000; heap_open 66,862,592; nobits 17,301,504; xlate_stack 10,485,760; source_cache 1,046,480; projection_stack 196,608; unmeasured 16,384 B |
| Per-thread control slot | 123,648 B |
| Kernel-stack high-water | 43,800 B |
| Native mapped-memory census peak | 2,591,883,264 B, not measured kernel charge |
| Ready runners / usable complete version-1 budgets / complete category censuses | 511 / 375 / 509 |
| Current pure-user baseline; cache, table/slack and translator-stack high-water metrics | Absent, not substituted or inferred |

`accounting-coverage.json` retains the 136 ready runners without usable
complete version-1 budgets and the two without complete native censuses.
Normal stages enabled `LKL_PROCESS_COST`, not `LKL_PROCESS_TIMELINE`;
cloud-init-local Python exec → first subprocess timing therefore remains
unmeasured. Generic pipe writes can still interleave raw guest/kernel and
native diagnostics. The final bounded single-write counter formatter
reduces one source of fragmentation but is not a transport-level fix,
and cannot repair the already recorded batch or prove per-worker
COPY/pin bounds or the ≤1.5 requests/call requirement.

B3's CODE 32 MiB and METADATA 16 MiB reservation requests explicitly
return ENOMEM before its native peer disappears. Scratch retirement then
fails ESRCH and the supervisor's protocol-error path maps this to
ENOEXEC (-8). The trace does not establish whether the reservation
constraint was reach-window fragmentation, protected-range exhaustion,
or LKL VMA allocation; it also does not identify the cause of peer loss.
It is not proof of a decoder error or native PS5 physical-RAM refusal.

The Ubuntu offline image/trace census is a real **FAIL**:
16,557 maps, 6,526 failing native blocks, 1,204 whole-VMA fallbacks,
19,142 straddle blocks, 600 boundary copies (9,830,400 B),
1,528 incongruent PT_LOADs and 24 skipped trace records. Failure causes
are residue 3,456; past_eof 1,833; non_contiguous 909; hole_unwritten 328.
Confirmed image files include libcrypto, libc, libsystemd-core/shared,
libaudit, libcrypt, libblkid, lvm, libpcre2 and locale-archive.
Most failing loader spans are real accessible initial file mappings,
not PROT_NONE reservations; later segment remaps do not invalidate the
every-mm-syscall contract. Sparse locale-archive holes also fail
independently. Neither category is silently excluded. The trace lacks
filesystem identity, so eligible local inode numbers alone cannot prove
the origin of every remaining record.

The passing BusyBox census has 76 maps and zero failures. The eligible
bench census is recorded immediately above. All three uploaded images
had clean `e2fsck -fn` results before upload. No `ext4_window` /
`unwindowed` counters occur in the complete current bench and Ubuntu
logs, so runtime-created-file coverage is also unproven.

The F1–F13 matrix and unresolved sensitivities above remain binding:
F1–F4 are unknown, not waived; no negative F4/F5/F6 result was observed,
so no fallback decision is fabricated. No launcher or later-wave
implementation was changed.

After the console batch, the bounded counter formatter, honest missing-
request metrics and trace-only census eligibility correction were built
locally. The final full normal and profile
`RUNNER_LOCAL_TRANSLATION=1 ps5/build-console-stages.sh` builds completed,
including translator-symbol and control-layout checks. The final
unrun bench copy is `build/ps5/probes/lklfb-bench-w0-accounting.elf`;
the separately retained measured bench binary has SHA-256
`564b02c323a446db9e6a7a2c0cef0b244b04a88ae63a3cec35f5cd972ac80b40`.
These post-measurement builds are not console acceptance evidence.

### W1 native host-object integration

Integrated W0 FX1/FX2 and W1 LC/LS/LE/LP/SW/SP/R/T on `ae1613b`,
preserving FX1's runtime-stage shutdown changes. Applied 0190 as a delta
over the existing vendor series, then 0191–0193, and pinned their hashes
in `sources.lock.json`. Removed the deleted projection-model build targets.
The procfs bridge now publishes only execution vectors and layout metadata:
Linux's managed mm owns mappings and accounting. Removed the unused legacy
projection-mirror publisher which referenced deleted projection flags.

`ps5/build-console-stages.sh` completed successfully after these integration
repairs. Console acceptance and performance results are recorded separately
below; a successful build alone does not qualify W1.

The first console file-refault run failed before guest execution with
SIGABRT (`20261023T020513Z-w1-file-refault`). Preserving queued kernel
console bytes in the existing fatal reporter exposed the `/init` argument
staging BUG in `mmap_pages_for_ptes`
(`20261023T020912Z-w1-file-refault`). Detached argument pages must also
cover bootstrap `/init`, whose mm is intentionally not managed.

After that fix, the gate reached file mappings and exposed a NULL
interval-tree deletion (`20261023T021357Z-w1-file-refault`). Managed-mm
teardown must retain `free_pgtables`: it also unlinks file/anonymous VMA
intervals even when there are no user PTEs. The early return was removed.
Both fixes are incorporated into 0190 and its pinned digest.

The next file-refault attempt (`20261023T022211Z-w1-file-refault`)
booted Linux and failed cleanly at native control creation with `-EINVAL`,
zero leftover handles. W1's runner-local translator supplies no supervisor
code-storage object; control creation and both runner header validators
must permit zero storage capacity (alignment and committed-size bounds
remain enforced).

The zero-capacity build then failed its runner bootstrap header check
(`20261023T022438Z-w1-file-refault`, runner exit 125): the native granule
was set in supervisor state but never initialized in the shared control
header. External spawn now invokes the existing granule initializer.

With native control initialized, the runner reached ready state
(`20261023T022926Z-w1-file-refault`). CPU transport validation still
consulted the deleted supervisor mapping mirror. External CPU states now
use scalar architectural checks; runner-local EXEC ranges remain the
execution permission authority at dispatch/fetch. External FXSTATE copies
likewise use native access rather than prechecking that retired mirror.
The independent native-map census also rejected valid variable-length
`kinfo_vmentry` records by requiring the unused pathname tail. It now
requires only the fields actually accessed, through `kve_protection`.

The following attempt (`20261023T023359Z-w1-file-refault`) independently
reported reconciliation success, zero violations, and reached external exec
layout publication. Its remaining legacy mapping precheck was removed:
Linux supplied the validated layout, and native copies/runner EXEC ranges
enforce access. The same retired prechecks in operand/auxv copies are now
limited to nonexternal workers.

Final bounded attempt in this integration session:
`artifacts/ps5/20261023T023723Z-w1-file-refault`. Linux boot, runner
bootstrap, and exec reconciliation succeeded (zero violations). First
instruction fetch at guest RIP 1069888 failed through `ext_user_fault`
with result -1, SIGSEGV/trap 14, before any guest syscall. File-refault
therefore remains FAIL (`status=-1`, `orderly=0`, leftover handles zero).
The remaining four stage tests, B1 benchmarks, and Ubuntu were not run:
the batch correctly stopped on its first failed stage. No W1 throughput
or Ubuntu timing comparison is established.

The first-fetch investigation identified a pre-bind PRIVATE-extent defect.
Trimming the initial whole-image mapping rebuilds
a partial native block before any runner is bound. Reading an existing PRIVATE
extent incorrectly required native private access, which cannot exist yet.
Before first bind, PRIVATE extents now read their original file bytes; after
bind, reads still preserve native COW state through private access. The fix is
included in 0190 and its pinned digest. Runner fetch-denial diagnostics record
the exact PC and authorization-table bounds without changing admission.
The rebuilt gate `20261023T024900Z-w1-file-refault` still failed at the same
first fetch, so that repair alone does not resolve the acceptance blocker.
Separately, fetch/native-fatal fault entry points now take the task handle and
register state, acquiring the LKL CPU and selecting the correct task before
signal classification/delivery. The previous direct fetch helper returned
`-EPERM` because its caller was outside external-user entry.

`20261023T025811Z-w1-file-refault` established an empty runner execute table
(`fetch_denied`, ranges 0). Correct task-based fault entry delivered SIGSEGV
instead of failing with `-EPERM`; no managed-mm failure diagnostic occurred.
The investigation then found that bind, expected-map enumeration and retired-
byte queries used global `current` without owning the LKL CPU. CPU release
can schedule another Linux task, so a later bind could select the wrong mm
and reconciliation could compare the wrong empty maps. All three APIs now
take an explicit task handle and acquire CPU/task ownership internally.
Bind and expected-map traversal also take the mmap lock. Rebinding the same
native cookie is idempotent, preserving existing private COW for CLONE_VM.

The task-owned build still failed (`20261023T030748Z-w1-file-refault`):
expected/native ranges were both 2 and execute ranges remained empty.
`20261023T031504Z-w1-file-refault` then showed intact program headers but
only the first read-only file page and stack in the actual Linux VMAs.
The ELF loader's `BAD_ADDR` compared against LKL's `TASK_SIZE=ULONG_MAX`,
silently treating negative mmap errors as valid addresses. Its error check
now explicitly includes `IS_ERR_VALUE`. With that correction,
`20261023T032545Z-w1-file-refault` reports the real failure immediately:
RX PT_LOAD 2 at `0x105340` is rejected with `-EINVAL`, before runner creation.
The previously reported first-fetch failure was downstream of this incomplete
ELF mapping, not evidence that `rt_fetch` searched an authorized range wrongly.

`20261023T033401Z-w1-file-refault` isolated valid RX mmap arguments:
address `0x105000`, size `0x3000`, offset 0, protection 5, flags `0x12`.
The executable is on tmpfs. `shmem_mmap` declared every private VMA as a
direct native COW view, but `lkl_ext_user_backing_set` correctly rejected this
ELF segment's 4 KiB address/file-offset residue mismatch on a 16 KiB host.
Private incongruent tmpfs VMAs now use the existing file-copy backing path;
shared mappings retain their identity and rejection rules. The fallback uses
the actual host-page granule and reports `whole_vma_copy` with
`cause=incongruent_shmem`. Temporary per-program-header, per-VMA and bytewise
runner-trace diagnostics were removed; ELF mapping failures retain explicit
argument/error reporting.

Rebuild after that correction succeeded (`lkl.o`
`095968677a4e1dd168b584e1746f4730d7c10131393a1622d7476a65e18b5bc0`).
`20261023T034629Z-w1-file-refault` now maps both RX and RW PT_LOADs,
reconciles 3 expected/native ranges with zero violations, and executes 382
translated instructions through four syscall stops: the original first-fetch
failure is resolved. The gate still fails later with native operation 7
(`PRIVATE_RESET`) returning `ENOENT`, then runtime status `-5`/root exit 11.
The run cleaned all Linux handles; console `ps` before and after succeeded.
The remaining four gates, bench and Ubuntu were not run because the gate
sequence stops at file-refault.

The subsequent PRIVATE_RESET failure was a host capability lookup bug:
`guest_worker_apply_native_ops` selected fixed IMAGE object 1 instead of the
operation's object. The tmpfs file-refault stage has no root-image object,
so this returned `ENOENT` before the runner received a reset. PRIVATE_RESET
now resolves `op->object`, exactly as MAP does, preserving its COW backing.
The rebuild succeeded and `20261023T035048Z-w1-file-refault` passes:
84 calls, root exit 0, orderly shutdown, zero handles and no added native PIDs.

The next gate (`20261023T035117Z-w1-projection-16k`) exposed an obsolete
fixture expectation: a native cross-slot store expected a SIGSEGV for a 4 KiB
read-only slot inside a writable 16 KiB block. The integration ruling confirms
W1's union R/W semantics; exact native subpage data protection is outside
scope. Both instances of that store now expect success, retaining fork
isolation and replacement checks. A Linux `read` into the read-only slot must
still return `-EFAULT` without changing it. No guard or fault transport was
added. `AGENTS.md` and the projection contract now state the W1 rule.

With that fixture migrated, `20261023T035502Z-w1-projection-16k` passes
the native union-store and Linux `-EFAULT` checks, then reaches native fork.
Child allocation incorrectly retained its initial `-ENOMEM` sentinel after
all copied arrays succeeded: W1 has no legacy source-retain loop to overwrite
it. The clone path now clears the sentinel after validating those allocations.

`20261023T035720Z-w1-projection-16k` then reached control-page cloning.
Its validation compared the runner-owned live code-range count with the
retired supervisor publisher's count. Cloning now copies the authoritative
control-page ranges without requiring that stale mirror to agree.

The next rebuild succeeded. File-refault again passes in
`20261023T035932Z-w1-file-refault` (84 calls, orderly=1, zero handles,
no added native PIDs). The following projection launch is
`20261023T035957Z-w1-projection-16k`, payload
`lklfb-run20261023T035957Z-w1-projection-16k.elf`. Its pre-run process list,
upload and launch receipts were saved. Main reported the console down during
this stage and ordered all console work stopped. The local gate/collector
process group was cancelled; no further console command was issued.

No projection payload log or post-run process list was saved: the probe
buffers its log subprocess output until completion, and cancellation occurred
before that completed. Its last guest action and the console failure's root
cause are therefore unobserved. The last saved payload lines are the preceding
file-refault PASS and EXIT 0. Projection remains unqualified; dynamic,
fork/thread, BusyBox, bench and Ubuntu were not reached. No new benchmark
figures or Ubuntu progress are established. **PS5 needs restart.**

### W1 fork crash-risk correction (local only)

Non-`CLONE_VM` guest fork restores the `ae1613b` call to `worker_pool_claim`.
The unchanged pool replenisher creates fresh runners through
`guest_worker_spawn_external`, the same zygote route used for the root.
The runner-side native fork request and its live-child credential
authorization path are removed. `CLONE_VM` continues to create native threads.
All process children therefore belong to the zygote's existing tracking,
reaping and emergency-shutdown lifecycle.

`lkl_ext_user_mm_dup` retains resident-only copying for anonymous backing.
Private-file inheritance queries native `mincore` for `MINCORE_MODIFIED`
without reading or populating untouched blocks. Only marked blocks are read
through the native private-access callback and copied into child anonymous
backing; untouched blocks receive fresh file-backed `MAP_PRIVATE` mappings.
The child publishes its complete mapping set at first bind rather than
assuming that native mappings were inherited.

This correction is local-only. No console connection, payload launch,
gate fixture, benchmark or Ubuntu run is authorized by the local build.
A crash-risk re-review is required before any console execution.

### Guard-free Ubuntu metadata and reap progress (2026-10-26)

Ubuntu's guard-free gate after disabling the task-bind shortcut
(`artifacts/ps5/20261026T204417Z-ubuntu-init`) reached `basic.target` at
125.9 s and started D-Bus at 152.3 s, then a native runner's 256 MiB
translator metadata reservation failed with `ENOMEM`. The translator
previously doubled each region until it matched the total reserved heap;
metadata allocations now keep 16–64 MiB regions unless one allocation
itself needs more. The host sizing regression is
`make probe-runner-heap-policy-host`. No memory-access guard is involved.

The subsequent gate (`artifacts/ps5/20261026T205301Z-ubuntu-init`)
passed that reservation point, reached `basic.target` at 152.5 s and started
D-Bus at 182.1 s, but stalled at approximately 185 s. Stall snapshots
from 200 through 420 s consistently report `task_bind_owner=reap_sweep`.
`lkl_external_task_release` waits to acquire the LKL CPU; holding
`task_bind` during that wait can stop the CPU holder from completing.
Reap eligibility and single-owner claiming are now serialized under
`task_bind`; releasing a claimed task happens outside the lock, followed
by publication under the lock. The next PS5 gate must establish whether
Ubuntu proceeds past this deadlock. Neither gate proves multi-user boot.

The first out-of-lock release gate
(`artifacts/ps5/20261026T210437Z-ubuntu-init`) passed the previous stall,
reached `basic.target` at 130.5 s and started D-Bus at 152.8 s, but the
payload vanished without an EXIT line around 170 s; console `ps` still
succeeded. The sweep had kept a cursor to a process-list node across its
unlocked CPU wait, while garbage collection could free that node. It now
claims all eligible nodes under `task_bind` into an intrusive work list,
whose ownership prevents collection until each release is published.
No multi-user success is established by this gate.

The claimed-list gate (`artifacts/ps5/20261026T211103Z-ubuntu-init`)
reached `basic.target` at 147.4 s and started D-Bus at 175.5 s, but
stalled after approximately 183 s until the 420-second watchdog. Its
snapshots report no held `task_bind` lock; many workers remain in the
guest-running state without another syscall. The watchdog now records
each native worker's `crumb_step`, `crumb_pc`, and `crumb_target` in
snapshots paired two seconds apart. These fields describe the runner's
**last translation resolve and entry**, not continuously sampled guest
instruction pointers: a constant `RUNNER_CRUMB_GUEST` cannot by itself
distinguish a translated guest spin from a blocked native guest dispatch.

The paired-breadcrumb gate (`artifacts/ps5/20261026T212310Z-ubuntu-init`)
reached `basic.target` at 147.0 s and started D-Bus at 169.6 s, then
stalled. From elapsed 180 through 420 s the watchdog consistently found
`task_bind_owner=driver_bind` (Linux PID 241); PID 1 remained at driver
phase 12 after syscall 56. The root and many child runners reported
`crumb_step=10`, meaning their last translation stop was **PARKED**,
not an observed guest-code spin. Their paired `crumb_pc` values did not
advance, but are last-resolve PCs rather than live guest PCs.

**Audited lock order:** `task_bind` is a leaf lock. Its complete owner
inventory in `worker_process.c` is memory census; reap claim, sweep and
publication; old-exec-leader release claim and publication; process GC;
child publication; exit publication; native-endpoint reconciliation.
The watchdog's `trylock` releases the mutex before inspecting processes.
Process GC and child publication take `process_scan_lock` *before*
`task_bind`; GC logs and destroys unlinked processes after dropping both.
No task-bind holder calls into LKL or waits for a native worker. Process
drivers, the root invalidation lease barrier, the old-leader release,
projection flush, worker reply, worker retirement, and LKL-side mapping
callbacks acquire the LKL CPU and/or wait for a native worker **outside**
`task_bind`. The LKL host operations `cpu_acquire` callback runs before
`lkl_cpu_get` can block on its semaphore, and the `sem_down` callback
covers CPU waits; enabling `LKL_LOCK_ORDER_ASSERT=1` on BusyBox and Ubuntu
reports the owning task-bind critical section and aborts if either CPU
entry is attempted with that lock held. The old per-driver bind shortcut
and Ubuntu-only disable flag have no remaining role.

The first leaf-lock Ubuntu gate
(`artifacts/ps5/20261026T214103Z-ubuntu-init`) exited 1 after about
17 s: event-owner bind of PID 1 returned `EBUSY` while its short
invalidation bind could overlap. BusyBox passed with 545 syscalls and
3.099 guest seconds
(`artifacts/ps5/20261026T213959Z-busybox-init`). Event-owner root
`EBUSY` now uses its existing stopped-event `EAGAIN` deferral, while
the root process driver yields outside all locks for a bounded maximum
of one second if the invalidation binder temporarily owns its handle.
Other process binds and persistent ownership failures remain errors;
the `task_bind` leaf-lock invariant remains intact.

The root-bind-deferral gate (`515a985`) passed BusyBox (545 calls,
3.109 guest seconds; `artifacts/ps5/20261026T214537Z-busybox-init`) and
Python's real `import cloudinit.cmd.main` (16.311 seconds, 12,051 calls;
`artifacts/ps5/20261026T214621Z-python-import`). Its single Ubuntu gate
(`artifacts/ps5/20261026T214724Z-ubuntu-init`) reached `basic.target`
at 128.319 seconds and started D-Bus at 154.239 seconds, but stopped
making boot progress around 170 seconds and hit the hard watchdog at
420 seconds. Every later `task_bind` snapshot said `owner=none`. PID 1
reported `running` with a completed syscall and last translation crumb
`PARKED`, but this crumb records the last translation operation, not
the current control-page state; it does not establish a lost wake.
The runner waits via `_umtx_op(WAIT_UINT, observed_state)`, which
atomically compares the state word before sleeping. Supervisors publish
`REPLY_READY` and wake that same word; a stale wait must return without
blocking. Subsequent watchdog snapshots therefore include the actual
atomic control-page state, wake sequence and request head/tail to tell
apart a parked runner, a pending request and a runner working after the
resume acknowledgement. The host ordering stress test forces publication
before each attempted park on the same control-page state field.

The first control-state run
(`artifacts/ps5/20261026T220129Z-ubuntu-init`) did not retain payload
stdout: the probe collector's outer 390-second subprocess timeout fired
before it wrote captured bytes, although pre/post console process checks
both succeeded. The collector now persists partial stdout/stderr even on
timeout, and allows the console log client's own deadline (and initial
connection retry) to finish before its outer timeout. The host regression
tests both partial streams; no Ubuntu boot milestone is inferred from
this lost-output run.

The recovered control-state run
(`artifacts/ps5/20261026T221248Z-ubuntu-init`) reached
`basic.target` at 127.798 s and started D-Bus at 150.845 s, then stopped
around 158 s. Its snapshots from 160 through 400 s show all sampled
workers in `control_state=3` (`SUPERVISOR_BUSY`), with stationary wake
sequences and equal request heads/tails: workers had stopped and handed
control to their supervisors. PID 1 waited in vfork (Linux syscall 435),
while child PID 257 had completed its exec job (syscall 59) but remained
busy and stopped. Other completed jobs similarly remained unconsumed,
and the `task_bind` owner stayed `none`. This evidence rules out the
proposed runner lost-wakeup explanation for this run; the serial event
owner or a process driver had stopped making progress. The next
snapshots record the event-owner's current loop phase and Linux PID,
and the already existing driver/finish phases for **all** processes
rather than just PID 1, to isolate the actual blocking call.

The all-process run (`artifacts/ps5/20261026T222509Z-ubuntu-init`)
reached a different stop at ~160 s: the event owner remained in process
scan `owner_loop_phase=2`, `owner_loop_pid=240` (`udisksd`) through
380 s while `task_bind` was available. Several process drivers were
mid-dispatch (`driver_phase=2`), and the owner had stopped checking
later completed work. The process-scan marker does not distinguish
the owner's event handler, 0-ms detached control-page poll, and
finished-job handler; specific branch markers now do. Inner syscall,
projection, and XSTATE phase markers also record every driver, so a
genuine LKL CPU lease holder is distinguishable from blocked callers.

At `artifacts/ps5/20261026T223555Z-ubuntu-init`, the owner remained
inside `handle_event` for PID 236 (`snapd`) from 160 through 380 s.
PID 236 was still marked running, so its handler had not reached the
state update after binding its LKL task. `task_bind` was free; almost
every process driver was stopped inside an LKL syscall (phase 6) or
inside its post-syscall XSTATE lookup (phase 13). This isolates the
blockage to LKL binding/dispatch rather than runner wake or owner poll;
it does not identify who owns the CPU lease.

The CPU fair-handoff implementation posted a reservation when waking
a waiter, but consumed it only if that waiter found the CPU unowned.
A late semaphore recipient that found another owner simply requeued,
leaving the reservation outstanding. Surplus reservations can strand
an unowned CPU with no remaining woken waiter; new arrivals are
forbidden from acquiring it. The `0209` LKL patch retires the
reservation on wake, including when the recipient must requeue.
`probe-lkl-cpu-handoff-host` checks the late-wakeup and fair-arrival
orders against the pinned patch.

The corrective build `77869d8` passed BusyBox
(`artifacts/ps5/20261026T225307Z-busybox-init`) but Ubuntu
(`artifacts/ps5/20261026T225356Z-ubuntu-init`) still stopped around
170 s: cloud-init-local completed at 110.802 s and D-Bus started at
168.824 s, then the owner remained in `handle_event` while other
drivers waited in LKL calls. The orphaned reservation is a real bug,
but these snapshots do **not** establish it as this boot's cause.
Patch `0210` exposes a read-only, `READ_ONCE` snapshot of the actual
LKL CPU lease owner, count, sleepers, and fair-handoff reservations to
the independent watchdog. It never acquires the CPU or mutex and
correlates the owner with already-known event-owner/driver pthread IDs.

The exported snapshot build `065c2da` passed BusyBox
(`artifacts/ps5/20261026T231337Z-busybox-init`). Its Ubuntu gate
(`artifacts/ps5/20261026T231424Z-ubuntu-init`) finished cloud-init-local
at 101.970 s and network cloud-init at 128.834 s, then stalled. From
180–390 s, the LKL CPU owner remained pthread `36530970848`, count
usually 1, sleepers growing from 5 to 12, and handoffs 0. That thread
was neither the event owner nor any recorded process driver. Patch
`0211` records the owner's Linux task PID and comm when ownership
changes; the watchdog reads the cached values without acquiring CPU.
The native projection callback also publishes its host pthread and
phase per vmspace: 1=prepare, 2=barrier, 3=stop, 4=invalidate,
5=clear residents, 6=apply, 7=registry, 8=publish. This distinguishes
a kernel thread blocked in native projection from a scheduler stall
without introducing guard paths or relying on guest faults.

The `4fc7b66` BusyBox gate passed
(`artifacts/ps5/20261026T233216Z-busybox-init`). Ubuntu
(`artifacts/ps5/20261026T233311Z-ubuntu-init`) instead held its LKL
CPU at PID 8, `kworker/u4:0`, from 182 s through the 390 s deadline:
the count stayed 1, sleepers rose from 8 to 14, and all native
projection callbacks were idle (`projection_thread=0`). The pinned
`0207` patch re-dirtied a writable shared folio inside
`__folio_start_writeback`; a writeback scanner can immediately see that
same page dirty again without ever completing its pass. Patch `0212`
removes the synchronous re-dirty and its now-unused rmap walk. Native
shared file pages instead become dirty at `msync`, `fsync`, `fdatasync`,
`syncfs`, `sync`, `munmap`, `mremap`, or task exit and in a bounded
five-second delayed work pass. The delayed pass scans at most 1024
four-page blocks, resumes at the next block, and never re-dirties a
folio undergoing writeback; writeback itself therefore cannot refill
its own work queue. Patch `0213` records acquisition, release, and
task transfer call sites for the live CPU lease in a host-owned ring,
to distinguish a still-running flusher from a blocked host call.

Build `f3310ce` passed BusyBox
(`artifacts/ps5/20261027T000513Z-busybox-init`, 33.213 s) with deferred
writeback and the passive lock ring. Its Ubuntu console log
(`artifacts/ps5/20261027T000629Z-ubuntu-init`) ended without an `EXIT`
at approximately 24 s while the payload PID remained alive: the
independent watchdog had dumped more than 1000 thread-ring records at
20 s, immediately after systemd queued `graphical.target`. That is
ordinary boot progress, not evidence of a stall. The watchdog now
requires both zero completed guest Linux syscalls and the same nonzero
CPU lease owner/PID over a sampled 30-second window. It emits the
CPU-owner and event-owner rings, the most recent eight records for each
host waiter, and one summary line for every other thread; full
64-record per-thread histories remain in memory for the relevant
owner. Repeated dumps require another 30 s. This avoids flooding the
boot-time console connection with diagnostics unrelated to a stall.

The bounded-watchdog gate (`cba3c70`) passed BusyBox
(`artifacts/ps5/20261027T002722Z-busybox-init`) but its Ubuntu gate
(`artifacts/ps5/20261027T002817Z-ubuntu-init`) exited after 40 s:
PID 1's fork-finish `prepare_instruction` returned `EBUSY`, followed by
`linux_process_ext_user_finish_failed` for action 4. This is a second
site where the root's temporary instruction-fetch bind can overlap
the invalidation binder. The event-owner's earlier bind deferral does
not cover child fork finishing. When this specific root child
preparation sees `EBUSY`, the parent keeps its stopped fork action
pending via the existing `EAGAIN` finish-job retry; no child worker has
been claimed or published, so the failed attempt frees its temporary
child and retries after the conflicting binder releases PID 1.

The fork-bind correction (`bf7607b`) passed BusyBox
(`artifacts/ps5/20261027T003316Z-busybox-init`). Ubuntu
(`artifacts/ps5/20261027T003404Z-ubuntu-init`) advanced through
`local-fs.target` at 55.58 s, cloud-init-local at 132.01 s,
`network.target` at 162.01 s, `basic.target` at 190.93 s, and D-Bus
at 226.78 s. The payload disappeared near 240 s with no `EXIT`,
although console process listing before and after remained healthy.
At 49.62 s, `ext4_dirty_folio()` warned at `fs/ext4/inode.c:3555`
because a shared native quartet's clean file-cache folio had no
buffer heads; `__folio_mark_dirty()` warned on the same call.
A second warning at 229.22 s is `__alloc_pages_slowpath()` rejecting
`__GFP_NOFAIL` with order greater than one, not evidence of OOM. The
cause of the payload's silent disappearance remains unknown.
Patch `0214` prepares every in-file shared quartet page through the
real Linux VMA's `page_mkwrite` operation before publishing native R/W:
ext4 attaches its buffer heads and prepares its journal there rather
than the deferred scanner inventing a missing write fault later.
Pages beyond EOF remain accessible native placement holes but are
excluded from both page-mkwrite preparation and deferred file dirtying.
Existing published quartets skip redundant filesystem page-mkwrite
transactions.

Patch `0214` passed the PS5 SDK build and BusyBox gate
(`artifacts/ps5/20261027T005221Z-busybox-init`, wall 35.48 s).
The one Ubuntu gate (`artifacts/ps5/20261027T005303Z-ubuntu-init`)
no longer showed the ext4 dirty-folio warning, reached
`local-fs.target` at 55.32 s, cloud-init-local at 131.13 s,
`network.target` at 159.56 s, `basic.target` at 188.50 s, and D-Bus
at 216.72 s. At 221.97 s the kernel warned about a `__GFP_NOFAIL`
order-greater-than-one allocation by snapd; the payload disappeared
near 230 s without an `EXIT` record. The console itself remained
responsive. This warning does not establish OOM or the direct cause
of the disappearance.

The earlier compaction-off bisect excluded compaction as the cause of
that earlier native mapping fault, but leaves order-2 allocations
vulnerable to guest physical-memory fragmentation. Patch `0215`
restores `CONFIG_COMPACTION` and `CONFIG_MIGRATION`. Its hidden
`CONFIG_COMPACT_UNEVICTABLE_DEFAULT` is set to zero in Kconfig, not
only the config fragment. Ordinary `isolate_migratepages_block()`
skips `folio_test_unevictable()` pages unless called with
`ISOLATE_UNEVICTABLE`, so projected mlocked folios keep stable PFNs
while reclaimable folios can be compacted.

The committed compaction build (`4706d79`) compiled
`CONFIG_COMPACTION=y`, `CONFIG_MIGRATION=y`, and
`CONFIG_COMPACT_UNEVICTABLE_DEFAULT=0` in PS5's generated
`autoconf.h`; BusyBox passed
(`artifacts/ps5/20261027T010409Z-busybox-init`, wall 51.36 s).
Ubuntu (`artifacts/ps5/20261027T010514Z-ubuntu-init`) reached
`local-fs.target` at 55.43 s, `network.target` at 159.95 s and
`basic.target` at 189.06 s. At about 219 s, the native worker for
systemd-timesyncd PID 161/TID 210 died while resuming a `close`
syscall; the supervisor reported `native_control_dead_peer` then
stopped the runtime with `-EIO`. The ext4 dirty-folio warning at
222.57 s came from journald's `exit_mmap` during the later forced
cleanup, not before the worker failure. PID 1 had not reached
`multi-user.target`.

The previous order-2 `__GFP_NOFAIL` stack was not a mapped native
quartet: `__filemap_get_folio()` had grouped the block-device buffer
cache read by `bdev_getblk()` and `ext4_getblk()` merely because the
current thread belonged to a managed mm. Patch `0216` restricts
regular-file cache quartets to `S_ISREG` (matching readahead); block
device lookups retain ordinary order-0 folios. Failed file-cache
quartets now return `ERR_PTR(-ENOMEM)` rather than silently falling
back to discontiguous order-0 pages, and failed anonymous quartets
return `VM_FAULT_OOM` rather than the same fallback. Optional
readahead stops its batch on a failed quartet allocation, letting
the later demand fault report `ENOMEM` instead of publishing a
discontiguous readahead group. Shmem and block owner quartet allocators
already return `-ENOMEM` on allocation failure. The translated
operand ring is opt-in and armed for
timesyncd's first dying TID 210; its final `close` syscall return
queries native maps for its PC, stack and operand registers. PS5
release timing builds compile the host lock-ring/passive stack-frame
recorder out; `PS5_DIAG_LOCK_TRACE=1` retains it for diagnostic builds.

With the diagnostic operand ring on and lock recorder compiled out,
`7944dda` passed BusyBox (`artifacts/ps5/20261027T012103Z-busybox-init`,
wall 40.49 s). Its single Ubuntu gate
(`artifacts/ps5/20261027T012153Z-ubuntu-init`) reached local-fs at
45.22 s, cloud-init-local at 117.20 s, network at 120.78 s, and
basic.target at 151.70 s. The first failure was native worker 11381
for guest PID 235/TID 243 on resuming futex syscall 202 near 185.5 s:
`native_control_dead_peer` led to runtime `-EIO`, without reaching
multi-user. The opt-in ring on the previous timesyncd TID 210 does not
record this new worker. Its terminal operand ring and native map lookup
are now armed for PID 235/TID 243 before the next changed gate.

Compaction warnings begin at 248.4 s, more than a minute after that
fatal worker death and forced cleanup. The notifier callback failed with
`-ETIMEDOUT` **in blockable context** while trying to park another
worker (`shared_revoke_stop_wait_failed`), not `-EAGAIN` from a
nonblockable invalidation. The existing notifier already returns
`-EAGAIN` before sleeping for nonblockable ranges. The warnings reveal
that kcompactd still finds mapped file folios after forced runtime
cleanup, but do not explain the earlier native worker death. Patch
`0217` clears `__GFP_MOVABLE` from each native order-2 allocation:
retained anon blocks, anon faults/COW, regular file cache, readahead,
and shmem. The first build of this patch also walked the regular-file
reverse map under the locked folio in `migrate_folio_unmap`; its BusyBox
gate passed (`artifacts/ps5/20261027T013841Z-busybox-init`, wall
43.84 s), but its one Ubuntu gate
(`artifacts/ps5/20261027T013930Z-ubuntu-init`) lost the payload after
about four guest seconds, with no EXIT or kernel warning and a healthy
PS5 console. The extra nested reverse-map walk is removed for the next
isolation gate, leaving the order-2 allocation policy unchanged.
Background kcompactd can scan UNMOVABLE pageblocks: the existing
internal VMA mlock and extra page references held by writable shared
file block owners still protect their native-projected frames, but
read-only file folios need a lifecycle-correct page pin if the
nonmovable allocation alone proves insufficient. No access guard or
fault handler is introduced.

The isolation build `2981a8b` removed that extra locked reverse-map walk
while leaving all five unmovable order-2 allocations in place. Its SDK
`-Werror` build and BusyBox gate passed (`artifacts/ps5/20261027T014826Z-busybox-init`,
wall 45.14 s), but Ubuntu
(`artifacts/ps5/20261027T014917Z-ubuntu-init`) again silently lost the
payload during the early udev fork workload, around guest PID 52 after
roughly three seconds. Neither gate recorded a kernel warning or payload
`EXIT`, and the PS5 console remained responsive. Thus the nested rmap
walk is not necessary for this early regression; the allocation policy
is the only shared 0217 change. Patch 0217 is removed to restore movable
order-2 allocations before further lifecycle and fault investigation.

With movable quartets restored in `dfcec5c`, the SDK `-Werror` build
and BusyBox gate passed (`artifacts/ps5/20261027T015433Z-busybox-init`,
wall 32.53 s). The one Ubuntu gate
(`artifacts/ps5/20261027T015510Z-ubuntu-init`) reached guest 44.68 s
before a concrete `external_user_projection_failed` at
`stage=revoke_residents`, `result=-22`, `mm_id=161`, while multipathd's
guest thread called `madvise`; the notifier WARN and runtime stop
followed this failed native revocation. The native stop barrier already
skips live workers in `WORKER_NATIVE_EXITING` or `WORKER_TERMINAL` because
they cannot execute guest memory, but both fastcall resident publisher
and clearer iterated those workers and rejected their non-stopped
control state with `EINVAL`. Matching the stop barrier and existing
shared-alias revoke loop, those two resident loops now skip terminal
members before checking control state. Active workers still require
successful native stopping and invalidation.

Commit `722b8ae` passed the targeted host regression, SDK build and
BusyBox (`artifacts/ps5/20261027T020016Z-busybox-init`, wall 61.41 s).
Its one Ubuntu gate (`artifacts/ps5/20261027T020123Z-ubuntu-init`)
passed the prior guest 44 s revocation point without `revoke_residents`
failure, reached cloud-init-local at 120.61 s, network at 124.38 s,
and basic.target at 156.05 s. The first new fatal event, near guest
179 s, is `linux_process_runtime_error result=-5 stage=poll` for
guest PID 242/native worker 11838 after Linux syscall 5 (`fstat`);
the trace contains neither a native terminal event nor a
`control_wait_failed` record. The subsequent shutdown reports four
leftover handles. Current evidence does not distinguish an exit-queue
failure from an internal worker wait/handoff error. The next
diagnostic records the failed native exit queue and errno (if any)
and names the precise wait stage and worker control state when a
non-timeout poll returns `-EIO`; it changes no access policy.

The diagnostic gate on `f83f2dc` passed BusyBox
(`artifacts/ps5/20261027T021304Z-busybox-init`, wall 76.58 s).
Its one Ubuntu gate (`artifacts/ps5/20261027T021426Z-ubuntu-init`)
reached `basic.target` at 150.93 s and first reported `-EIO`
for guest PID 236/native worker 12066 after mmap at about 172.5 s.
The worker remained RUNNING with unpoisoned control state RUNNING,
no native exit observed and no control-wait or exit-queue failure
record. Thus native death was not established; error-origin logging
now distinguishes pre-control resume and native wait/clock errors.
The batch also waits for native retirement of exiting thread-group
siblings before exec reimages their shared mm, locks resident
publisher/clearer endpoint state before checking it, and excludes
exiting workers from projection invalidation.

The Ubuntu gate now records process costs and stops after 15 seconds
without a completed Linux syscall system-wide, dumping a full stall
snapshot; a fatal guest runtime error ends log collection immediately
and kills only its launched payload through `ps5ctl kill`. The PS5
stage build reuses unchanged LKL archives and host objects, and hashes
only ELF outputs produced during that invocation.
Detached worker retirement also consumed its one-shot `NOTE_EXIT`
twice, turning an already-proven native death into a later timeout.
The first successful read is now the sole native-exit proof; only
zygote-owned children then require a separate parent reap.

### Runner footprint stages S1 / S7 / S10 / S11a (off-console)

The runner alias arena is removed as a wire-versioned cutover (control ABI
31), rather than resized or retained as a guard. The zygote releases the
control, service, signal and descriptor NOBITS arrays before serving forks;
children activate slot 0 with `MAP_EXCL`, map descriptors on first projection,
and drop their isolated zygote-only scratch section. The projection LWP has
only the fixed-size control channel; bulk-copy APIs reject attempts with
`projection_bulk_rejected`. Before Linux initialization the supervisor logs
the inherited 8 MiB `PROT_NONE` mapping's vmmap fields, without releasing it.

The prior census gate attributed 8 MiB mapped to the retired alias arena per
runner; it did not record the arena's resident page count. No new console
footprint or boot-time saving is claimed here. Each reversible stage requires
its own scheduled console census, and the S8 linker-layout change remains
outside this series.

### S0 translator census wire layout (off-console)

Control ABI 32 reserves translator census fields after committed `heap_bytes`:
heap total/small/large live bytes, ten small-class live-byte counters, stack
high-water, island count/JIT/live/retired bytes, and sixteen guest-anchored
clusters with live/retired/JIT bytes. The producer must populate these fields
before their values support a memory-budget claim. The control-page layout
test verifies cluster offsets and the fixed-only channel still fits.

Control ABI 33 appends `jit_objects_created` and `jit_bytes_created` to the
translator record after all existing fields. These count successful native
JIT object creations monotonically per process, unlike live island totals;
the producer publishes the same totals into every slot page, so slot
snapshots must not be summed. Appending preserves the offsets of the older
translation counters and still fits the fixed-only channel.

The native producer increments the cumulative counters immediately after a
successful PS5 JIT create (FreeBSD: after successful `shm_open2`/`ftruncate`),
including objects whose later alias or map fails. Exec reimage preserves the
totals; a native fork child starts fresh after resetting inherited locks.

### S4 native fork child code reset (off-console)

The native fork child discards inherited JIT execution/writable views after
resetting locks that might have been owned by other parent threads, reimages
the translator, and clears inherited control-page code ranges before the
parent's fork handshake completes. Per-island snapshot/cloning is removed;
the child retranslates from its saved guest PC on resume. Production uses
pool runners rather than this native fork branch. FreeBSD native-clone probe
and child census remain acceptance gates, not established by syntax checks.

Shared islands require native-PC authentication to use process-wide RX ranges:
a slot may execute JIT code mapped by another slot. Signal and reply paths
read 16 KiB-aligned range/length pairs packed into atomic registry words;
the mutable JIT writable-alias index is not read by a signal handler. The
service-only bulk-copy writable-alias fallback takes the JIT lock before
reading that mutable index, which can change during another LWP's preflight.
The existing per-slot private-range check still authenticates translation
contexts. Removing a losing, never-published preflight JIT candidate leaves
only its own atomic tombstone; a fixed free-index stack reuses that hole
without moving any other live RX entry under a signal reader. Retiring
published islands still requires S5 maintenance while peer LWPs are stopped;
this code change alone does not establish that barrier.

### S5 maintenance lease wire reservation (off-console)

`RUNNER_ISLAND_MAINTAIN` (kind 3) and `RUNNER_ISLAND_MAINTAIN_DONE`
(kind 4) reserve zero-length island round trips for the D2.3 shared-code
barrier. The existing `RUNNER_REQUEST_ISLAND_REPLY` carries grant and
completion, with address zero; no new event payload is needed. The
supervisor stop/release lease and translator caller must land together before
this interface enables maintenance.

If a shared-code flush, rehash, or map fails after acquiring a maintenance
lease, `runner_trampoline_translation_abort` enters the existing native
failure/poison/kill path and never publishes DONE or resumes paused peers.

### S6 geometric JIT island and table mappings (off-console)

The runner-local translator requests one 2 MiB island for the process's first
reach cluster, 1 MiB for another cluster's first island, and doubles that
cluster's reservation up to 32 MiB. The 16 KiB guard precedes an RX object of
`R/2 − 16 KiB`; its RW alias begins at `R/2 + 16 KiB`. The first RX object
contains a 256 KiB initial table. For relocated dispatch tables, Linux retains
the complete `4 × table_bytes` CODE reservation while native address space
releases the unused `table_bytes − 16 KiB` gap and `table_bytes` tail.

Every thread context is repointed under `MAINTAIN`. A previous relocated
table's RX/RW views and Linux CODE reservation are released **after**
`MAINTAIN_DONE` and before guest continuation: supervisor release under an
active maintenance lease can deadlock. The original table remains in the
first island's JIT object. Host geometry/context/first-publication tests do
not exercise the real supervisor stop protocol or PS5 JIT mapping; S6's
Ubuntu census and native-signal checks await an authorized console run.

### Quartet projection content-preservation flag (off-console)

Guest projection flag bit 7 (`GUEST_PROJECTION_CONTENT_PRESERVED`) marks a
re-MAP whose native physical backing already contains the right guest bytes.
The fixed control-page mirror accepts this flag in a 4 KiB slot snapshot;
native MAP still changes only the mapping, not the bytes or guest permissions.
The quartet migration producer and supervisor consumption must land before
this flag has runtime effect.
