# LKL-backed Linux userspace on FreeBSD

Research date: 2026-10-11.
Status: see `README.md` **Status and evidence**.  This document does not carry
a current-status verdict.
Target: FreeBSD/amd64 inside QEMU; later a separately validated PS5 host backend.

> **Supersession (K7 cutover; user decision 2026-11-11, `docs/KERNEL_LKL_PLAN.md` section 9).** The architecture is now the
> kernel-resident core: a native loader module (`kldload lkl_loader.ko`) loads a position-independent core blob that runs LKL inside
> the FreeBSD kernel; Linux creates every process and each thread group's native endpoint is an empty FreeBSD process running the
> core's syscall vector. The milestones are K0-K8 of `docs/KERNEL_LKL_PLAN.md`, qualified by `scripts/core-k0.py` ... `core-k6.py`
> on FreeBSD 14.4 and the 11.4 fidelity tier. The supervisor/runner/translator/worker/zygote/control-page design and the 16 KiB
> quartet projection contract described in sections 3 and 6-11 below were retired and deleted; those sections are kept as the
> historical design record and evidence, not as instructions. Statements here that a kernel build or kernel module is not part of
> the runtime path are superseded (a module is now required); the rule that BSD lifecycle operations only realize actions
> requested by LKL is kept verbatim. Native acceptance is unmodified GENERIC 14.4 plus `kldload lkl_loader.ko`, together with the
> FreeBSD 11.4 tier.

## 1. Objective and boundaries

Build a native FreeBSD supervisor that owns one LKL kernel instance and runs Linux x86-64 ELF programs in separate native FreeBSD execution endpoints. Linux owns each task's `mm`, descriptors, credentials, namespaces, signals and lifecycle. FreeBSD owns the corresponding native process or LWP and projects Linux PTE state into that native address space using the shared LKL physical-memory object. Output goes to the FreeBSD serial console, visible and logged by QEMU.

The immediate target is deliberately smaller than the eventual desktop, but not an architecture limited to one application. The first release must demonstrate two independently spawned workers sharing one LKL filesystem while retaining separate Linux address spaces and descriptor tables. Linux fork/clone, execve, exit and wait execute through stock kernel paths; BSD lifecycle operations only realize actions requested by LKL. Directly handing application syscalls to BSD is forbidden.

Do not implement a substitute Linux VFS, use the FreeBSD Linuxulator, port UML, run QEMU user-mode as the application executor, or boot a second Linux VM to make the tests pass. QEMU virtualizes the FreeBSD development machine only. A Linux build machine may produce fixture binaries, but all runtime acceptance tests execute on FreeBSD.

The user-approved external-user-mode design supersedes the earlier MMU invariant. With `CONFIG_MMU=y`, the Linux `mm` and page tables are authoritative. Every guest page is backed by LKL physical memory; mapping changes and page faults produce ordered map/unmap/protect projections that the worker applies with the physical-memory descriptor. FreeBSD still owns and mutates the native address spaces physically. Translator code islands and runtime control mappings remain worker-private and outside Linux VMAs. Ubuntu/systemd is the active implementation target, not a consequence inferred from fixture results.

### Qualification authority and host invariant

`README.md` **Current status (authoritative)** is the sole qualification
summary: it lists proven artifacts, the exact full-acceptance verdict, and
explicit exclusions.  This plan defines architecture and gates; its dated
records below are chronological evidence and MUST NOT be read as a newer status
claim.

Runtime acceptance requires the official FreeBSD/amd64 14.4 image's unmodified
`GENERIC` kernel at `/boot/kernel/kernel`, SHA256
`886cd09f6bbaae4582f02b4330cc4aa970193721be67e54e624065a8f20ed21c`.
The pinned FreeBSD source revision is optional read-only review material; its
lock has no patches. (Supervisor-era statement: no kernel build was part of the
runtime path; the in-kernel core is built from `core/` and `kernel/`, see the
supersession note above.)

## 2. Findings that constrain the implementation

These are observations from the inspected upstream sources; the design decisions below are proposals.

* LKL documents a FreeBSD build using GNU build tools. Its POSIX host backend contains FreeBSD branches. This establishes an upstream starting point, not proof that the selected commit builds on our VM. [S1, S3]
* The inspected `tools/lkl/Targets` excludes the hijack and zpoline libraries from BSD builds. Building liblkl alone does not give us execution of Linux ELF applications. [S2]
* LKL's initialization path handles its placeholder `/init` specially instead of entering an ordinary Linux init executable. We are not going to remove this mechanism for the first prototype. [S5]
* LKL exposes asm-generic syscall numbering to library callers. External user mode instead needs a generated x86-64 table inside `arch/lkl`, x86-64 `pt_regs`, and explicit ABI layout shims before dispatch to stock kernel syscall implementations. [S6, S7]
* LKL associates incoming library calls with host-thread-local tasks. The external-user entry must bind the exact Linux task and use its `mm`, files, credentials and thread flags; a supervisor thread or BSD PID is never Linux process identity. [S8]
* FreeBSD provides register access and native address-space operations. The historical syscall-entry substitution failed on stock 14.4, and the sealed breakpoint/translator transports subsequently qualified instruction interception. Under external user mode those transports only report architectural traps and apply projections; they no longer implement Linux syscall families or process semantics. [S9, S10, S11, S22]
* kbox is useful design reference, not a drop-in FreeBSD implementation. Its documented passthrough relies on a Linux host for significant process, memory, signal, and threading behavior. That behavior cannot be continued unchanged into a BSD syscall table. [S12]

Do not interpret these findings as a claim that stock LKL boots systemd or that this design already has full Linux process semantics.

## 3. Chosen architecture: LKL external user mode

```text
Development computer
  QEMU virtual machine
    FreeBSD kernel
      lkld: native supervisor
        one LKL instance, CONFIG_MMU=y
        external Linux tasks and authoritative Linux page tables
        x86-64 syscall entry/exit, seccomp, signals and lifecycle
        shared physical-memory backing and projection queues

      (retired) runner: thin native execution endpoint; now an empty FreeBSD process per thread group
        original Linux x86-64 architectural register state
        translated syscall/fault/pause traps
        MAP_SHARED projections of LKL physical pages
        private translator/control mappings outside Linux VMAs

    FreeBSD ttyu0 -> QEMU UART -> terminal and serial.log
```

`lkld` and the retired runner were project names, not upstream executables.
This is a UML/skas-style architecture boundary implemented specifically for
LKL and FreeBSD; it is not a UML port.

### External-user entry and projection

External-user entry is unconditional. Every syscall, page-fault and
asynchronous pause event exports the control-page register image to
`struct lkl_ext_user_regs`. Syscalls call
`lkl_ext_user_syscall(task, &regs)`; faults call
`lkl_ext_user_page_fault(task, address, error, &regs)`. Kernel entry/exit work
performs seccomp, audit/ptrace hooks where supported, scheduling, signal
selection/frame construction, restart and notify-resume before returning a
register image. Mapping installs and permission upgrades are lazy: a native
worker fault enters Linux, resolves the authoritative PTE, installs that page
only in the faulting native vmspace, and resumes. No global projection barrier
exists. Unmap, PTE replacement/COW break, and permission downgrade are
synchronous revocations scoped to the Linux `mm`: every native vmspace
projecting that `mm` is stopped by its worker-side executor, the revocation is
acknowledged in each projection, and only workers stopped for that transaction
are resumed. A worker already stopped in the supervisor is marked stale and
cannot resume until the revocation completes. Guest pages remain backed by LKL
physical memory and ordinary uaccess still walks Linux page tables.

Fault handling can replace both RIP and RSP while selecting a synchronous
signal handler. The supervisor therefore restarts native-projection checks
after every nonterminal page-fault action instead of validating the returned
registers against the pre-fault projection. The thread-signal regression forks
a child, leaves its handler page untouched, faults outside every VMA, and
requires handler delivery and `rt_sigreturn` through the child's lazy native
projection.

Positive entry results are lifecycle actions, not syscall return values.
`NEW_THREAD` creates a native LWP/control channel for the Linux thread;
`FORK_CHILD` creates an empty native runner whose mappings are faulted lazily
from the child's COW `mm`; `EXEC_IMAGE_READY` replaces the old endpoint with
an empty runner after Linux binfmt has built the new `mm` and start registers;
`EXIT` retires the native endpoint while stock Linux exit/zombie/wait state
remains authoritative. Syscall results are always in `regs.rax`.

The translator remains the interception and code-cache transport. It reports
syscall/fault/pause events and resumes the returned architectural state, but it
does not decide Linux memory, syscall, signal or lifecycle semantics. Native
bootstrap must still enter through the identified handoff and translator code
is never a Linux mapping.

### 16 KiB native projection contract

Linux keeps 4 KiB PTEs; a 16 KiB host mapping is only a derived native
container.  Each external `mm` owns an ordered sparse table keyed by 16 KiB
guest address.  Every table entry records four independent slots: presence,
canonical LKL-RAM offset, R/W/X permissions, and source metadata.  Applying an
LKL projection batch is transactional: validate and replay every ordered 4 KiB
delta into a private candidate table, classify every touched block, stop and
invalidate when the native image can change, apply complete aligned native
block records, publish the mirror generation only after all native workers
acknowledge, and fail the `mm` closed on any partial apply or publication
failure.

`DIRECT` requires four present slots, a 16-KiB-aligned first backing offset,
four consecutive 4 KiB offsets, and identical native R/W permissions.
Executable permission remains guest metadata because translated source pages
are never mapped executable.  `EMPTY` and every other valid shape use a
16-KiB `PROT_NONE` reservation; the latter is `MIXED`.  In particular, partial
quartets, noncontiguous backing, and mixed permissions are ordinary supported
states.  They must not be made direct by exposing absent neighbors, taking a
permission union, recognizing an ELF layout, or requiring an order-2
allocation.  Grouped anonymous, page-cache, and private-file allocation and
16-KiB-compatible virtual placement are fast-path optimizations only.

Translated memory guards are the correctness path for `MIXED`.  Before an
instruction can touch a mixed block, the worker reports the complete decoded
read/write footprint, Linux resolves and pins the authoritative PTEs, and the
projection executor parks sibling endpoints for that `mm`.  The executor
copies each permitted span between canonical backing and a temporary
worker-local 16 KiB scratch mapping, permits exactly the decoded operation,
receives an explicit dispatcher `SHARED_POST` event after native retirement,
writes committed bytes back to canonical backing, removes the scratch alias,
drops Linux pins, and resumes the stopped endpoints.  Cross-page operands,
locked operations, repeat instructions, indirect branch target reads, `CALL`
return-address writes, and `RET` stack reads all use that same pre/post
protocol.  The host never interprets or performs guest CALL, JMP, RET, load,
store, or atomic semantics.

Native signals have no role in translated correctness on PS5.  Translation
guards produce explicit memory/fetch/control events before an inaccessible
native reservation is touched.  Dispatcher boundary polling consumes
cooperative pause requests, and dispatcher `SHARED_POST` records retirement
after architectural register and memory effects are committed.  Revocation
uses the existing per-`mm` resume locks and cooperative parked-event protocol:
PTE replacement/COW, partial unmap, and permission downgrade park all native
projectors, retire translations and direct links for the complete affected
16 KiB blocks, replace mappings, publish the new generation, and only then
release endpoints.  A stopped endpoint is marked stale and synchronizes the
new mirror/ranges before its next resume.

The 16 KiB route is accepted only when all of these gates are green:

* the projection state-model test covers all 16 present masks,
  noncontiguous offsets, permission mixtures, repeated deltas, partial
  unmap/protect, replacement/COW, generation rollback, and injected apply and
  publish failures;
* translated load/store/fetch, cross-page, atomic/repeat, indirect
  jump/call/return, fork/COW, `MAP_FIXED`, shared-file coherence, and
  multi-worker unmap/downgrade tests exercise both `DIRECT` and `MIXED`;
* projection traces contain only 16-KiB-aligned native map/protect/reserve
  operations, source mappings are never executable, and no direct block has
  widened R/W permissions;
* the PS5 runtime reaches the dynamic systemd and BusyBox paths that formerly
  failed in mixed projection/control retirement, and the dynamic translated
  and fork/thread console regressions still exit successfully; and
* those PS5 runs contain no native signal-dependent projection fault, pause,
  or retirement event.  Native process termination and Linux guest signal
  semantics remain separate and do not imply general PS5 native-signal
  support.


### Migration, parity and deletion

`scripts/run-ext-user-parity.py` runs the maintained translated-runner fixture
and probe matrix, writes real statuses and timeouts to
`artifacts/ext-user-parity.json`, and rejects an unassigned fixture unless its
exclusion names maintained replacement coverage. Supervisor-only bootstrap,
runtime-memory emulation, CPU-state injection, and hand-composed fork fixtures
were deleted with the old backend. Linux entry, binfmt, mm, signal, and
clone/fork paths own those semantics. Linux-visible shared mapping, coherence,
protection, truncate/SIGBUS, and concurrency probes remain required. Before a
distributed run, `scripts/distribute-ext-user-parity.py` copies the source set,
the six locked syscall-generator inputs, Capstone vendor inputs, and H's exact
library/generated include tree to every qualification slot and verifies
their hashes. A parity PASS requires every required case to execute with
status zero, every in-scope `fixtures/*.S` source to be covered, the source
fingerprint to remain stable, and the runtime trace to prove external-user
entry rather than silently using the old dispatcher.

The clean cutover is complete: the per-family legacy syscall dispatcher,
generated bridge, syscall-substitution backend, and one-instruction machinery
are gone. External-user execution and the authenticated control-page transport
are unconditional. Transport-independent translated fixture oracles remain;
there is no compatibility wrapper or fallback dispatcher.

### Acceptance bar and networking design (user-defined, 2026-10-12/15)

Acceptance is a full Ubuntu userspace under systemd reaching
`multi-user.target` with `ssh.service` running, and an interactive SSH login
from the host with a working pty (job control, termios, SIGWINCH). A single
service lifecycle proof is a milestone only.

Networking uses supervisor-owned host socket passthrough. LKL delegates
AF_INET/AF_INET6 TCP and UDP socket creation to the host callback; the FreeBSD
and PS5 backends preserve Linux descriptor semantics while translating
addresses, errors, socket options, and readiness to native sockets. No TAP,
NAT helper, host firewall change, or kernel module is required. Explicit host
listeners forward configured SSH and VNC ports to guest listeners.

A discard-only LKL netdev remains so `eth0` and its sysfs/udev identity exist.
Direct-exec workloads assign `10.0.2.15/24` and install resolver state, but
their TCP and UDP payloads use host sockets rather than Ethernet frames.

The PID1 network/package gate runs after PID 1 and SSH are ready. The
PID1-independent `probe-ubuntu-network-exec` gate additionally requires direct
UDP DNS, libc lookup, HTTPS curl, `apt-get update`, and a host request through
an inbound guest listener. Any timeout, missing marker, or nonzero required
operation fails the focused run.

Full acceptance is recorded only by
`scripts/run-ubuntu-pid1-acceptance.py`: two consecutive fresh exact-image
runs must each have zero command, interactive, authenticated-stop, runtime, and
outer harness statuses.  The runner additionally requires unchanged source
hashes, disposal of work images, PID1 descriptor release, netdev removal,
nonnegative host-socket accounting, successful-or-already-absent nested/early
mount teardown, clean initial `/dev` and `/sys` release,
and service shutdown zero.  It stops at the first failure and appends run plus
`artifacts/ubuntu-pid1-acceptance/ledger.jsonl`.
`scripts/run-nightly-matrix.py` serializes the required component matrix before
this two-run gate and appends its source fingerprint and real statuses to
`artifacts/nightly/ledger.jsonl`.

The PTY/TTY slice is now qualified independently by
`make probe-tty-pty-abi` through the translated external-user path.  Its static
x86-64 fixture covers Unix98 allocation, controlling-tty/session and foreground
process-group operations, canonical and raw termios, window propagation,
foreground `SIGINT`/`SIGTSTP`, background `SIGTTIN`/`SIGTTOU`, and final
`SIGHUP`; the record has status zero and exact lifecycle/signal counts in
`artifacts/lkl-tty-pty-abi.{json,log}`.  This milestone does not satisfy the
full acceptance bar until the stock system reaches `multi-user.target`, starts
`ssh.service`, and accepts the interactive host login.

The 2026-10-16 diagnostic run qualifies the interactive behavior on an exact
stock-image copy.  Its developer-workstation two-hop command and interactive
phases both return zero and all five required units are
active, and the transcript records the real resize signal and applications.
The run used secondary diagnostic forward 2233 rather than required primary
forward 2223 and is not a full acceptance PASS: authenticated shutdown has
status 255, and the runtime ends with busy mounts.  See
`artifacts/kvmhost/p8-acceptance-pid1-shutdown-failure-*` and the final
`artifacts/BLOCKER.md` section.

AF_UNIX mediation must not expose the supervisor's 4096-byte worker-copy
chunk as a Linux socket-message limit.  Payloads up to Linux `MAX_RW_COUNT`
are staged through bounded copies and submitted to LKL as one message so
datagram atomicity and `SO_SNDBUF` enforcement remain kernel decisions and
stream sockets never synthesize `EMSGSIZE`.  The independent socket gate uses
both execution backends and requires larger-than-1-MiB stream and datagram
requests, `MSG_PEEK`/`MSG_TRUNC`/`MSG_NOSIGNAL`/`MSG_DONTWAIT`/
`MSG_CMSG_CLOEXEC`, real buffer/peek/security options, and Linux's 253-FD
`SCM_RIGHTS` maximum.  Stock PID1 acceptance separately requires
systemctl/busctl/dbus-send plus a PAM-created SSH session visible to loginctl
with `/run/user/<uid>` and `XDG_RUNTIME_DIR`; fixture success alone is not that
acceptance.

The stock-session diagnostic is
`scripts/probe-ubuntu-session-stack-pid1.sh`, with the SSH-side inventory in
`scripts/probe-ubuntu-session-stack-remote.sh` and correlation in
`scripts/probe-ubuntu-session-trace-audit.sh`.  One real `ubuntu` PAM/SSH
session emits exactly 20 independently statused records covering logind seats
and sessions, the user manager and transient service/timer, both D-Bus buses,
the user journal, polkit, accountsservice, display-manager state,
gnome-keyring/Secret Service, sudo credential changes, graphical PAM files and
modules, locale/font caches, update-alternatives, and noninteractive
dpkg-reconfigure.  Each record includes its Linux root PID and a base64 copy of
the exact shell body.  With `LKL_SYSCALL_ERROR_TRACE=1`, the common dispatcher
emits every negative guest result with the Linux PID, syscall number, all six
raw arguments, and result; the audit propagates fork descendants and retains
those records together with exact fault/exit JSON from targeted services.
Individual probe failures remain evidence and do not become a fake transport
failure.  Completeness, poweroff, runtime, trace-audit, and
unchanged-source-image statuses are recorded separately.
This diagnostic does not satisfy the two-run acceptance bar.

The prior SSH privilege-transition record remains historical evidence for
`chroot`, supplementary groups, permanent UID/GID drops, set-user-ID exec and
`PR_SET_NO_NEW_PRIVS`; it explicitly recorded seccomp installation returning
`EOPNOTSUPP` and is not evidence for the current sandbox implementation.
The current cutover enables LKL seccomp/filter and the complete
UTS/IPC/PID/NET/USER namespace set, copies classic BPF programs from external
workers, and evaluates each original x86-64 number/argument vector before
mediated dispatch.  `fixtures/seccomp_abi.S` covers strict-mode enforcement,
feature queries, TSYNC, ERRNO, TRAP, KILL_PROCESS, LOG and ALLOW;
`fixtures/namespaces_abi.S` covers
unshare/setns, namespace clone state, mount propagation, PID namespace
children, and user uid/gid maps.  `scripts/probe-ubuntu-sandbox-units.sh`
audits every pinned-image unit fragment using the named systemd sandbox
directives and checks active stock tasks' `/proc` seccomp/no-new-privileges and
mount-namespace state.  These new fixtures and the stock-unit probe are
implementation targets until their batched FreeBSD records have real zero
exit statuses; no sandbox PASS is inferred from the old credential artifact.

### Approved translated execution backend

Replace repeated control-boundary supervisor traps with a separately qualified
native worker dynamic binary translator. The breakpoint backend remains the
reference and remains available until the translated backend passes actual
Ubuntu PID1 service execution, filesystem effect, exit and reap. This is an
implementation target, not a claim of a working translator or Ubuntu boot.

Guest PC names original Linux bytes; execution PC names private translated
code. Original guest executable backing is readable/non-executable natively.
Guest permission metadata remains distinct from native cache permissions.
Every entry is decoded from its exact guest PC, including overlapping entries.
Publish only validated blocks into RX worker-private storage; no unchecked
original execution or byte-scanning fallback. Direct links and cached indirect/
return dispatch stay in-worker. Every syscall still enters explicit x86-64
number decoding and named LKL mediation in the single supervisor kernel.

Preserve guest return addresses, all supported register/flag state and
RIP-relative semantics. Execution-PC metadata must recover architectural state
at native faults and asynchronous stops, including partially completed internal
sequences. Signal entry and rt_sigreturn resolve guest PCs through dispatch.
Cached tight loops must remain asynchronously pausable for Linux signal
delivery, termination and invalidation without per-branch supervisor traps.
Translator storage/control/spills are not guest mapping targets or guest TLS.

Invalidate by mapping generation and backing aliases before modifying code;
pause affected workers and revoke incoming links before resume. Initially
qualify write-then-execute and reject unqualified self-modifying/W+X/shared
writable executable aliases. Exec discards private dispatch state; LKL-mediated
fork gives the native child valid private state or real rediscovery, never a
forked live LKL instance. Bound code, metadata, discovery and disk-cache growth;
eviction may not free code still executing or referenced by a live link.

Shared writable mappings use the same zero-steady-stop rule. The supervisor
pins bounded windows of LKL's canonical physical backing and installs persistent
`MAP_SHARED` aliases in the native worker. Translated guards consult a
supervisor-published resident table in worker memory; a resident access executes
natively without a supervisor stop. LKL's mapping notifier revokes a complete pin
before truncate, hole punch, reclaim, protection change, unmap, or close can
invalidate its backing. Its callback runs under the LKL CPU lock, so it only
posts to a dedicated revoke thread and waits for acknowledgement. That thread
does not enter LKL or acquire the ordinary native-control lock: it stops affected
workers, changes every alias page to `PROT_NONE`, removes the resident ranges,
and only then acknowledges. Forked address spaces start without pins; explicit
unmap/protect/exec/exit paths unpin obsolete aliases.

Qualification order:

1. A: stock-FreeBSD native NX/enforcement, validated-fragment state, precise
   fault attribution, asynchronous pause and safe publication/invalidation.
   Preserve reproducers and blocker evidence if a capability fails.
2. B: static Linux straight-line/RIP-relative/direct-call/branch/return/syscall
   fixtures, guest return addresses and precise execution/guest-PC mapping.
3. C: exact-target lazy discovery, in-worker indirect/return cache hits and
   direct linking. Qualified cached transfers produce zero control traps;
   hidden-immediate syscalls are mediated or rejected before native execution.
4. D: actual LKL fork/exec/wait, signals/altstack/rt_sigreturn, translated faults,
   invalidation, discovery-time termination and per-worker isolation. Retain
   existing timer, signal-frame, lifecycle and hidden-code regressions.
5. E: persistent versioned content-bound relocatable records only after
   in-memory correctness. Disk input is untrusted: correct hashes alone do not
   authenticate emitted code. Validate/regenerate templates, relocate for
   current ASLR, publish atomically, and rediscover rejected entries.
6. F: same verified Ubuntu image and stock systemd, cold/warm --version,
   actual PID1 generators, and service/filesystem/exit/reap proof under the
   existing360s observer/420s outer bounds. Do not weaken sandboxing or timers.

Record discovery/instruction/block/cache/invalidation counts, categorized
syscall/discovery/fault/internal/control stops, CPU costs, wall time, peak RSS,
disk size, actual statuses/timeouts and source/configuration provenance.
Compare reference/cold/warm executions with instrumentation/workload limits.
Keep FreeBSD machinery under host/freebsd and portable Linux/LKL interfaces;
after full acceptance migrate callers and remove obsolete trap machinery.

Current executable evidence qualifies A and the exercised B/C instruction
subset: native cached transfers preserve guest state/return PCs with zero
branch traps, and a real translated Linux lifecycle completes three forks,
one exec and three exits/reaps. Guarded memory rejects private reads/writes;
one-byte live-link publication failure irreversibly poisons the engine and
revokes native execute. See `artifacts/freebsd-translation-memory.*`,
`artifacts/freebsd-translation-worker-poison.*` and
`artifacts/lkl-translated-process-abi.*`. Native clone/pause/private RW-to-RX
direct/indirect invalidation also passes (`artifacts/translated-cache-lifecycle.*`).
Qualified supervisor PT_IO preserves RX code/RO tables, including actual
cross-page execution from untouched anonymous RX memory without a protection
transition (`artifacts/freebsd-ptrace-publication.*`). Private RX arenas remove
per-block native gates while original text stays NX. Live-link/fresh-code short
writes and errors after a real prefix irreversibly poison the engine and revoke
the full arena, including unused RX tail, while retaining state recovery.
An actual ready cold chain reproduced zero-timeout owner starvation (384 native
resumes); the fixed poll yields after discovery (two resumes), preserving fair
driver/worker progress. See `artifacts/translation-poll-budget-{before,after}.*`.
Image bootstrap now mixes real native CSPRNG bytes through LKL RNDADDENTROPY and
requires actual nonblocking getrandom readiness. Ubuntu --version exits 0 with
537 calls and kernel CRNG ready at 0.896s. No guest entropy syscall is bypassed.
Actual wait4 and waitid fatal-signal regressions now exit 0 with SIGALRM status
14 and complete parent-death SIGKILL adoption/reaping. Owner polling first
consumes a real waitable child, otherwise routes real notifications through
existing EINTR/ERESTARTSYS handling; no guest timer was weakened. See
`artifacts/lkl-translated-wait-signals{,-before}.*`.
Kernel #23 previously qualified the native/translated shared-window and
shared-memory exercised cases; the current stop-free status is recorded below.

The separately validated Prospero backend now has signal-free translated
memory and cooperative control. Generated pre-guards validate every COPY-class
guest-memory footprint, shared accesses execute the original guest instruction
between `SHARED_PRE` and `SHARED_POST`, and durable control-page pause requests
are polled at dispatcher boundaries. Worker-local JIT writable aliases are
translator-private for both native-map coverage and shared-VM native-range
census. Clean console records
`artifacts/ps5/20261021T011130Z-signal-free-dynamic-final/` and
`artifacts/ps5/20261021T011150Z-signal-free-fork-threads-final/` contain real
payload `EXIT 0` lines, successful pre/post process listings, and respectively
`PS5_DYNAMIC_TRANSLATED_OK` and a six-fork/two-exec lifecycle PASS. Guest
instructions still execute natively; no instruction emulation or kernel
pointer mutation was introduced. This focused qualification does not establish
general fork-child native signal delivery, which remains a separate
unqualified boundary.
The supervisor-resident in-memory translation-record cache is also qualified
for the exercised translated workload.  It keys relocatable records by source
content, page offset and decode/guard policy, publishes authenticated page
records in batches, preserves local write/mprotect/munmap retirement and bounds
the LRU at 65,536 records/64 MiB.  A fixed-address regression executes identical
RIP-relative/direct-link text at two bases and proves changed bytes do not
execute a stale record. The latest four-exec warm-chain artifact exits 0,
prints systemd 255 twice, records four forks/four execs, and takes 41.36 seconds
of guest wall time. Bounded stop-free waits treat consumed internal
discovery/FX events as progress instead of falling through to a one-second
supervisor sleep. Detached native process exits retain their real wait-format
status, and the wait/default-signal regression exits 0, including adopted-orphan
`SIGKILL` reaping.

The Stage-E persistent form is now qualified for direct exec by
`artifact://13109`. Version-4 records bind SHA-256 source content, page offset,
decoder policy and complete exit metadata; records read from disk are treated
as untrusted templates, decoded again from the current authenticated bytes,
discarded and replaced in the supervisor-wide trusted cache before any cached
code executes. The independent warm runtime loaded and regenerated 4,920
records with zero rejection, then reused them across native workers: 487,234
hits versus 4,920 misses (99.0%). Its 99 post-first `/bin/true` executions
averaged 40.483 ms, below the 50-ms gate, with 66.02 discovery stops and 50.86
decode/emits per measured exec including the first-process disk validation.
Writes, executable-protection changes and unmaps still retire local
translations; content changes cannot address an old global record.

The shared-window/zero-ptrace blocker is fixed. The reported `-EINVAL` was
not an invalid LKL task handle: the failing stage label was stale and the
actual error was a parent output copy racing a native-child reap on the same
detached control page. Per-channel transactions now serialize copy, memory,
resume and reap requests, while revoke pauses and preserved events retain their
exact claimed sequence. Four consecutive translated shared-window runs exit 0;
the focused ptrace-counter run reports `steady_ptrace_calls:0`,
`ptrace_gate:true`, and `passed:true`.

Cache lifecycle and record relocation are also qualified. Detached startup
resolves its translation context before publication, serialized
`CLONE_VM|CLONE_VFORK` mutations are mirrored to the parked parent, and the
injected page-fetch transport error preserves CPU state. Both private and
shared-VM lifecycle verdicts and the different-load-address relocation verdict
report `passed:true`. The translated shared-memory, lifecycle, vfork, memory,
enforcement, FX-state, poison, wait-signal, exec-credential, poll-budget and
four-exec warm-cache regressions all exit 0.

The current translated systemd-version run exits 0 in 7.545 seconds of
harness wall (`artifact://2293`). Per-exec tracing is opt-in through
`LKL_EXEC_ATTRIBUTION=1`; normal execution retains no detailed exec trace
cost. The trace covers image resolution, LKL open/read time, `posix_spawn`,
runner ELF report/transfer, control binding, authenticated bootstrap, visible
LKL commit, old-image retirement, task detach, guest begin, and the first
translated event/syscall. Startup translation timing turns off after that
first syscall unless full call attribution is selected, and clones inherit
the parent's timing state rather than re-enabling profiling.

Detached ordinary syscalls stay on their per-worker driver from event claim
through reply/resume and bypass `native_control`. The global lock remains for
reference ptrace ownership, process topology/lifecycle, shared-alias
revocation, and owner-only attribution. Revoke-capable calls finish on the
driver while holding that lock. A shared mapping no longer permanently moves
a translated worker back to the event owner. Instead, a reader/writer gate
excludes direct event claims only while revoke/resume changes all worker
states, and an explicit suspension flag prevents drivers from treating a
revoke-parked worker as an error. Shared-access events remain with their
claiming driver. Reference owner polling uses a 1 ms bound so it cannot hold
`native_control` across a 100 ms per-worker wait.

This repairs both P5 regressions. Reference shared-window failed
`child-progress` and `async-timeout` under the unchanged command bound in
`artifact://2262`; it now emits `LINUX_SHARED_WINDOW_ABI_OK` and exits 0 in
2.175 seconds (`artifact://2293`). The translated revoke race is preserved as
`-EINVAL` failure evidence in `artifact://2277` and `artifact://2284`; the
corrected diagnostic exits 0 in `artifact://2285`, the broad-matrix stock
probe exits 0 in 4.416 seconds (`artifact://2291`), and the final
post-instrumentation recheck exits 0 in 12.703 seconds (`artifact://2312`,
including a relink).

The final isolated journald attribution run records seven execs. Mean complete
exec preparation is 80.973 ms: image resolution is 2.641 ms, `posix_spawn` is
1.653 ms, spawn return to ELF report is 74.229 ms, ELF transfer is 0.395 ms,
control binding is 0.049 ms, and ptrace bootstrap is 0.314 ms. Image open/read
wall is only a few milliseconds per image. The five helper images still have
3.349-6.159-second old-image retirement intervals, while shell and journald
take 4.091 and 5.208 ms in the same interval.

The repaired journald run execs journald, enables audit collection at LKL
44.557 seconds, creates its epoll set, and successfully adds descriptors
(`artifact://2307`). The pre-regression `artifact://2196` reached audit
collection at 42.4 seconds; the regressed `artifact://2243` and
`artifact://2269` never execed journald in 90 seconds. The current fixed
90-second observer still returns 124, so the milestone is not reported as a
normal-exit PASS.

Per-call attribution remains opt-in through `LKL_CALL_ATTRIBUTION=1`. The
fixed 2,000-`getpid` microbenchmark records exactly 2,001 mediated calls under
`LKL_TRANSPORT_PHASES=1`. Its measured interval fell from 2.441 seconds to
1.101 seconds and outer wall from 3.31 seconds to 1.86 seconds
(`artifact://2212`, `artifact://2239`). The original `lkl_cpu_get` semaphore
wait was only 29.16 ms, or 1.19% of the interval, so no kernel lock patch is
selected.

`LKL_READ_ATTRIBUTION=1` and `LKL_DISK_ATTRIBUTION=1` remain optional. The
scalar baseline (`artifact://2249`) reads 32.86 MB from the image in 1,056 host
calls and 0.538 seconds, only 0.60% of 89.00 seconds of aggregate LKL dispatch
wall. Of 66.29 seconds inside `read`/`pread64`, 65.87 seconds belongs to
blocking non-path descriptors in the concurrent generator tree; named-file
reads total 0.417 seconds. A rejected `preadv` trial did not reduce calls per
exec (`artifact://2257`). No memory, host-readahead, batching, or pinned-ELF
change is retained because none addresses the measurement.

The current translated shared-memory, shared-window, zero-ptrace, lifecycle,
vfork, exec-credential, FX-state, poison, wait-signal, warm-cache,
cache-lifecycle, and record-cache regressions all exit 0
(`artifact://2291`). A final translated shared-window/lifecycle recheck also
exits 0 (`artifact://2312`). Reference shared-window, shared-memory, M3,
native-only M4, and stock M4 all exit 0 (`artifact://2293`).

Full PID1 remains unqualified. The final bounded attribution run prints
systemd 255.4 at LKL 8.795 seconds, detects QEMU at 8.807 seconds, and sets the
hostname at 9.339 seconds. It records 35 forks, 31 successful execs, and 35
exits/reaps. Mean complete exec preparation is 84.751 ms; activation has a
10.902 ms median. Two old-image retirement outliers of 9.977 and 7.334 seconds
account for nearly all of the 17.442 seconds of retirement time; guest begin
totals only 0.208 seconds.

The run reaches the existing generator protocol error at LKL 106.348 seconds
and PID1 freezes at 107.600 seconds. The unchanged internal 360-second workload
deadline stops the runtime with `-110`; the harness exits 1 after 410.851
seconds with no service proof (`artifact://2299`). The earlier
`artifact://2295` run is rejected as observer-perturbed because fork clones
incorrectly re-enabled continuous translation timing. Reference stock systemd
remains excluded for CET `RSTORSSP`; QEMU TCG x87 case 8 remains excluded.
At that checkpoint full D, the Stage-E on-disk persistent cache, Ubuntu service
proof, and cutover remained unqualified.

The worker-CPU profile (`artifact://2316`) measured the old per-memory-access
guard at 29.8% of translated-path samples (36.8% including dispatch lookup),
with 1,582,124 guarded instructions and 4,608,778 linear range iterations.
COPY-class guest memory instructions now run directly and use precise native
page faults for unpinned shared mappings; persistent aliases retry the exact
faulting instruction. Context canary/generation validation, context-specific
control-range tags, and native-stack guard pages preserve fail-closed
translator integrity for this trusted-fixture prototype.

The event-latency profile (`artifact://2356`) accounts for the previously
unexplained worker wait. Cold `systemd --version` spent 5.375 seconds in
discovery dispatch, versus 0.135 seconds from publication to supervisor claim;
wake latency was not the dominant cost. Dispatch publication had copied the
shortest circular span between sparse hash slots, often moving most of the
multi-megabyte table for an eight-block batch. Exact-slot scatter publication
through one bounded control transaction removes that amplification.

The optimized cold run (`artifact://2364`) exits 0 in 5.05 seconds outer wall.
Worker wall/wait fall from 8.197/5.993 seconds in `artifact://2356` to
4.130/3.114 seconds. Discovery dispatch falls from 5.375 to 2.700 seconds;
publication-to-claim totals only 0.076 seconds for 1,447 discoveries. The
requested sub-2-second gate remains unqualified. Warm version execution exits
0 in 25.96 seconds (`artifact://2366`). Isolated journald reaches audit
collection and its epoll loop but the fixed observer exits 124
(`artifact://2368`), so no normal-exit PASS is inferred.
The post-optimization PID1 probe starts stock systemd 255.4, sets the hostname,
and launches generator descendants, but produces no service proof before the
unchanged 420-second observer exits 124 (`artifact://2389`). PID1 boot remains
blocked.
Post-change qualification keeps cases 1--7 separate from excluded x87 case 8:
the former exits 0 (`artifact://2384`) while the unchanged full fault target
exits 1 at case 8 (`artifact://2391`). The reference subset exits 0
(`artifact://2387`). The translated direct-memory and execution probes now
exit 0 under the stop-free guest-PC plus private-context-identity contract
(`artifact://2419`); neither probe pins a legacy dispatcher/INT3 native RIP.
The unsafe-encoding and incomplete-fetch matrices remain exact.

Whole-supervisor-image `profil(2)` sampling then identified host control and
translation maintenance, rather than LKL, as the dominant CPU cost
(`artifact://2402`). The cutover batches invalidation/link restoration in
bounded scatter transactions, applies W^X transitions once per affected native
page, retires blocks that share a native page, and caches exact two-page source
identities. At matched 449-syscall workload counts the final profile
(`artifact://2444`) reduces mean syscall dispatch from 60.740 to 38.076 ms and
mean discovery dispatch from 6.624 to 5.086 ms. Dynamic libc/libthr text is
outside the `profil(2)` range; static LKL and all supervisor executable text are
included. The complete symbol and subsystem tables, and successful LLVM source
symbolization, are recorded in `artifacts/BLOCKER.md`.

The concrete source-identity defect behind stale translated records is removed:
the cache now compares the complete 8,192-byte decoder window before reusing
its digest.  The prior `process_status=-22` stack-PC fetch failure does not
recur in the post-change journald milestones.  The plain run reaches journald's
audit initialization and epoll setup before the unchanged observer exits 124
(`artifact://2470`).  An instrumented attempt still preserves a later,
different `process_status=-8` discovery-state rejection (`artifact://2465`);
normal journald exit is therefore not claimed.

The Stage-E eager path now publishes its dispatch table and translated code
through the supervisor-owned shared code memfd rather than one `PT_IO` write
per relocated record.  The first island covers the table and code in one RX
extent, later islands retain their fixed 8 MiB storage offsets, and publication
copies a complete table batch through the writable alias before one release
fence.  Fork clones preserve those offsets.  File-backed executable `mmap` and
`mprotect` also authenticate from the exact private source buffer that was
just installed, after immutable-page and shared-generation validation.  A
zeroed per-worker translation scratch block clears only its previously active
code, PC-map, and relocation spans, avoiding the 250 KiB whole-block clear for
each cached record without exposing stale capacity.

Signal delivery now brackets a real per-worker signal-frame depth.  Eager
publication is deferred while a handler frame is live and resumes only after a
successful `rt_sigreturn` redirect.  This prevents executable mapping sweeps
from replacing the native return context.  The poison probe still proves ten
eager records, fresh-to-fresh direct linking, zero post-publication
discoveries, and authoritative retirement (`artifact://2558`).

`LKL_TRANSLATION_PUBLICATION_PROFILE=1` emits additive record lookup,
relocation, code-copy, table-write, direct-link, W^X-transition, and source
authentication buckets.  The generator critical-path target enables it for
both cold and warm runs.  In the final matched TCG run (`artifact://2560`), the
stock warm generator worker completes in 1.677 seconds with 24 discovery
events, 6,628 eager records, no cache miss, and no eager fallback.  Its eager
publication totals 0.291 seconds: 0.234 authentication, 0.024 record lookup,
0.010 relocation, 0.003 code copy, 0.006 table write, 0.011 direct linking,
and 0.002 W^X transition.  The former scatter writes are therefore no longer
the dominant cost.  Warm `mmap(2)` remains the largest syscall bucket at
1.037 seconds event wall and 0.823 seconds dispatch wall.

Qualification is partly green.  `make test-freebsd-translation` exits 0,
including the four-helper warm-cache signal case and translated fault cases
1--7 (`artifact://2562`).  The reference subset exits 0
(`artifact://2552`).  Stock `systemd --version` prints 255.4-1ubuntu8.17 and
exits 0 in 5.77 seconds (`artifact://2556`), so the separate stock
sub-two-second version gate remains red.  Journald reaches successful
`epoll_create1` and repeated `epoll_ctl`, remains active to the unchanged
90-second outer timeout, and therefore has no normal-exit PASS
(`artifact://2566`); the earlier stack-PC fetch failure is absent.

The exact process timeline closes the generator hypothesis.  In
`artifacts/ubuntu-translated-systemd-init-timeline-45s.log`, the generator
sandbox starts at 11.359 seconds; dispatcher PID 35 and sandbox PID 34 publish
real zero-status exits at 85.919 and 85.947 seconds and are reaped by their
actual parents.  systemd then queues `graphical.target` at Linux time 114.418
seconds and starts two service workers.  There is no generator `Protocol
error`.  The previous failures were the stock 90-second alarm reached under
synchronous per-syscall trace-output overhead, not a lost child, pipe EOF, or
reap.

`LKL_PROCESS_TIMELINE=1` emits exact monotonic fork/exec/exit/reap timestamps,
committed pathname bytes, native worker identity, active syscall
arguments/result, supervisor/LKL stage, wait classification, and PID1's last
16 syscalls.  `LKL_SYSCALL_TRACE=0` suppresses only the two synchronous JSON
records emitted for every completed syscall; lifecycle, error, terminal, and
guest console records remain.  The stock translated-init target uses that
production setting without changing systemd's alarm, validation, image, or
Linux semantics.  The focused pipe-EOF/fork/exec/exit/wait4 regression keeps
the inherited writer live after exec and reports `passed=true` with one
authoritative fork, exec, exit, and reap through the translated external-user
path in `artifacts/lkl-process-pipe-exec.log`.

The same completed-generator run exposes the next real blocker at 139.644
seconds: PID1 reaches the append-only 65,536-block recovery-history bound and
returns `-ENOMEM`, after 41,138 invalidations and while service workers 67 and
68 are live.  Recovery metadata includes retired blocks, so its bound is now
131,072 independently of the 131,072-slot live dispatch table.  A subsequent
unchanged 420-second TCG run reaches only the generator pass before the outer
timeout (`artifact://2636`) and cannot qualify that correction.  No service
proof is claimed pending KVM qualification.  Reference stock systemd and
translated x87 case 8 remain excluded; no deadline, validation, guest
configuration, image, or LKL patch is relaxed.

The dispatch table no longer has an independent 262,144-slot ceiling.
It still starts at 8,192 slots and grows geometrically at 75% live occupancy,
discarding generation-zero entries and rebuilding incoming-link buckets during
each rehash. The first island's existing 8 MiB prefix serves small tables.
Larger working sets receive a need-sized immutable RX table mapping from the
same code object; the supervisor retains the RW-only alias. A power-of-two
reservation leaves its transport-private first layout page outside the table.
While the runner is parked, publication updates each context's table pointer
and mask together.
Code-storage high-water accounting includes relocated tables, preserving
disjoint inherited/shared-lifetime child storage. Earlier table mappings remain
protected until normal worker teardown; reimage/recycle clears the old active
table and starts again within the first-island prefix. Native mapping/storage,
protected-range, code-byte and recovery-record budgets remain authoritative.
`isa_jit.S` now executes 270,336 distinct generated entrypoints, changes an early
entry after growth, and checks both the new value and an unaffected distant
entry before unmapping the whole JIT region. The native llvmpipe/LLVM20 gears
failure at `translation_resolve_failed stage=dispatch_limit result=-12`
motivates this regression; no guest instruction is emulated or bypassed.

KVM qualification on the Ryzen 7 5700G exposed host-ISA paths hidden by the
conservative TCG `qemu64` CPU.  The translator now handles XSAVE-family
instructions, ENDBR/padding forms, the observed Capstone VBROADCASTI128/VPSUBQ
omissions, register-index BTS/BTR, and the finite CET shadow-stack fallback
forms without relaxing control-flow or memory-effect validation.  The
translated-memory probe covers 37 cases.  A read-only census of the stock
Ubuntu boot closure decoded 4,839,963 instructions from 58,940 executable
pages in 77 files with 603 host-unavailable instructions, 72 policy exclusions,
and zero rejected instructions (`artifacts/kvmhost/ubuntu-translated-isa-census.log`).

The KVM timing races in shared-window revoke/pause handling are corrected.
The latest native, translated, and ptrace-zero shared-window runs all exit 0;
the fixture now validates cross-page fault-driven `lock btsq`/`lock btrq`
updates through both aliases and `pread64`.  The dedicated journald criterion
is also corrected: journald is a daemon and is not expected to exit on its own.
The controller requires its real `READY=1` notification, sends SIGTERM to that
child, and requires wait status zero.  The latest KVM gate exits 0 in 0.756
seconds.

The PID1 acceptance bit is deliberately narrower than “Ubuntu booted.”  It
requires a non-PID1 task whose actual Linux parent is PID1 to execute, open the
exclusive `/run/lkl-service-proof` marker with mode 0600, write the exact
PID/PPID record, fsync and close it, then exit zero and be reaped.  The
supervisor derives this from the authoritative mediated syscall and lifecycle
records; it no longer binds PID1 merely to reread the marker.  This proves one
real service lifecycle only.  It does not prove that `multi-user.target` was
reached or that the rest of the stock boot completed.

The previous PID 100 gap was caused by retaining every reaped native worker,
translated image, and executable source until PID1 shutdown.  FreeBSD's OOM
killer terminated the supervisor, and orphaned runners retained the observer
pipe.  Reaped-process reclamation now destroys the stopped driver and all
current/retired images after attribution, releases mappings and final source
handles, and records `linux_process_resources_reclaimed`; finite ABI probes
require one reclamation per reap.  Retired private arenas are marked ownerless
when destruction occurs outside a surviving VM member's driver and are
collected on that member's next resume.  The detached control ABI also carries
128 code-range records and an 8 KiB fixed prefix, enough for reservation, code,
and context ranges across the observed translation islands.

The current `-accel kvm -cpu host` PID1 run proves that PID 93's missing
Linux exit was separate from PID 100's supervisor OOM.  Exec generations share
a native VM member list, and dead retained predecessors made the former
`references != 1` source-release test defer final executable and mapping-source
closure.  Release now defers only for another live member.  An earlier stock
run records `journalctl`'s native status 1 followed by authoritative Linux
wait status 256.  The pipe/exec regression retains and touches a file-backed
shared alias through exec-image exit; its reference and translated KVM runs
both exit 0 with one exit, reap, and resource reclamation.

The final network-enabled stock KVM timeline preserves real status 124 after
the unchanged 420.219876-second deadline.  Systemd queues
`graphical.target`, reaches integritysetup, slices, snap mounts, swap, and
veritysetup, opens its early sockets, starts and finishes the six modprobe
units, fails `lvm2-monitor.service` after `/usr/sbin/lvm` exits native 5/Linux
wait status 1280, and starts journald by kernel time 25.683062.  PID 89
`systemd-sysctl` and PID 94 `systemd-random-seed` now exit, reap, and reclaim
normally.  PID 93 execs `/usr/bin/journalctl` and PID 110 execs
`/usr/bin/tty`, but neither records a terminal or Linux exit before the outer
deadline.  The trace-disabled process loop stops before its configured final
snapshot, so no last syscall is inferred.

The final 60-second KVM supervisor profile also preserves real status 124 and
the unchanged 420-second deadline.  It records 50,780 in-image samples, zero
unknown samples, and zero saturated bins.  SHA-256 is absent from the top 30.
The largest self costs are block resolution 12.798%, authenticated page
publication 12.403%, code-batch publication 11.369%, record-cache load
8.887%, and translation invalidation 8.523%.  Translation
decode/emit/publish/relocate falls from 71.379% to 51.000% inclusively.  The
complete top 30 and every observed unit transition are preserved in
`artifacts/BLOCKER.md` and the KVM profile/timeline logs.

Translation record identity now uses the LKL-provided stable tuple of device,
inode, inode content generation, and source offset instead of recomputing
SHA-256 over every authenticated two-page window in every process.  The
supervisor caches the tuple digest, verifies both 64-byte source edges on
reuse, and leaves writable or non-file-backed executable pages on the lazy
decode path.  Record-cache bucket selection mixes all four digest words; the
initial implementation's first-word-only hash collapsed one filesystem's
records into a single bucket and is preserved as a failed diagnostic rather
than hidden.  Initial executable-map publication carries its source identity
before mapping-source commit and falls back lazily when no stable identity is
available.

The managed LKL source flow now records a hash of the complete pinned patch
set.  A changed or missing hash causes it to remove and prune the cached
worktree and output, create a fresh detached worktree at the pinned source
commit, apply every patch, and record the new hash.  A clean KVM rebuild with
current 0002 SHA-256
`172ec9d86250e1c65f82c8fd28a48d6287f30a8b1b6dbbe6be6635668fbb9e67`
preserves status 0 after 186.188095 seconds and produces Linux 6.12.0+ build
`#1 Thu Oct 15 19:26:22 UTC 2026`.  The earlier cached-worktree build failure
remains preserved, but no longer describes the archive used by the final PID1
runs.

The complete current KVM `test-freebsd-translation`,
`probe-shared-window`, `probe-shared-memory`, `probe-revoke-wait-abi`, `m3`,
and `m4` matrix preserves status 0 after 46.76 seconds.  The formerly hanging
shared-VM relocation case now completes its expected injected `page_fetch`
`-EIO`, retries successfully, and exits through the required child statuses
72 and 71.  A RESUME request may synchronously authenticate and preserve the
next control-page event; discovery and FXSTATE drains now return that event
immediately instead of waiting on its already-claimed sequence for the
caller's full deadline.  No deadline, validation, guest configuration, or
image is relaxed.

The preserved 15-second no-progress watchdog identified a post-journald lock
cycle: an event-owner thread attempted to acquire the LKL CPU while an
`fsync` writeback path held that CPU and waited for the event owner to
acknowledge a synchronous MMU-notifier revoke.  Moving nominally
revoke-capable syscalls to driver ownership closed that reproducer but was
too narrow: writeback can initiate a revoke while an unrelated fallback
direct-control job finishes.  Every such ordinary job now binds and finishes
on its kernel-driver thread under native control, leaving the supervisor free
to service the callback.  `probe-revoke-wait-abi` pins a shared file in the
parent, holds the parent in `wait4`, and truncates it from the child; reference
and translated KVM runs both require the synchronous revoke, child status 31,
one exit/reap/reclamation, and zero status.

The latest primary-KVM trace-disabled PID1 run no longer ends at the
historical journald memory-resume boundary or at udisksd's native `SIGTRAP`.
Guest `INT3` is lowered to a distinguishable synthetic `UD1` and normalized
back to Linux `SIGTRAP`, leaving native control `INT3` under the supervisor.
After the finish-generation, mincore, and orphan-retirement changes, a clean
run executes the bounded service-proof fixture.  The runtime reports result
zero and `service_boot_proven:true` with 150 forks, 148 execs, and 126
reclaims.  The exact boot target nevertheless retains real exit status 1,
`timed_out:false`, and 129.590313 seconds because image unmount returns
`-EBUSY`; its summary therefore says `terminal:"service_verified"` and
`passed:false` (`artifacts/kvmhost/ubuntu-translated-systemd-init.json` lines
2--8 and corresponding log lines 3474, 3527, and 3529).  The bounded fixture
does not prove `multi-user.target`: that target, `ssh.service`, and an SSH
session through the systemd boot remain unobserved.

The full-debug primary-KVM diagnostic did not reach its requested 340-second
timeline.  It retained outer status 124 after 900.369794 seconds because the
supervisor deadlocked while finishing udev worker PID 166's `clock_gettime`.
The main thread held native control and waited in
`lkl_external_task_unbind()` for the LKL CPU; an LKL writeback thread held the
CPU and waited in the synchronous mapping-revoke callback for that same
supervisor.  Live process records establish that `systemd-udevd` PID 120,
`systemd-networkd` PID 151, `systemd-networkd-wait-online` PID 152,
`systemd-resolved` PID 154, `systemd-timesyncd` PID 155, `dbus-daemon` PID
172, `systemd-logind` PID 181, and `rsyslogd` PID 193 had executed and remained
live.  They do not establish unit activation.  `ssh.service`,
`multi-user.target`, and DHCP remain unobserved.  Although the kernel enabled
diagnostic `console=lkl_console0`, it still could not open an initial console
and emitted no `systemd[1]` records, so no queued-job or ordering graph can be
claimed.  Every fallback direct-control ordinary job must finish on its
kernel-driver thread, rather than limiting that deadlock avoidance to
nominally revoke-capable syscalls.

The direct-control cutover is now verified by the same full-debug diagnostic
that exposed the deadlock.  On primary KVM it reached the unchanged
360-second workload deadline, emitted its runtime terminal record, and exited
without tripping the 900-second outer watchdog: status 1,
`timed_out:false`, and 361.070965 seconds.  The runtime retained real
`-ETIMEDOUT`/`passed:false` with `service_boot_proven:true`, 292 forks, 366
execs, 292 exits and reaps, and 282 resource reclaims
(`artifacts/kvmhost/p8boot7-revoke-supervisor-fix.json` lines 2--8 and log
lines 7553--7554, 7576--7578).  This proves removal of that lock-order
deadlock, not the boot acceptance: `multi-user.target` and `ssh.service`
remain unobserved, final network counters remain zero, and image teardown
still returns `-EBUSY`.

The 340-second timeline now gives an exact process-level boundary.  Thirteen
processes are live: PID1; journald; udevd; networkd; resolved; timesyncd;
dbus-daemon; logind; rsyslogd; two service-script children; apport; and its
`dpkg` child.  The daemons are in ordinary bounded eventpoll/poll waits,
resolved is completing `clock_gettime`, and no process is parked on the
supervisor.  `systemd-networkd-wait-online` exited status 1 before systemd
restarted networkd and continued launching services, but both networkd
instances emitted zero packets.  The copied kernel log contains service-child
debug output but no `systemd[1]` job transitions; therefore the exact queued
unit and `Before=`/`After=` dependency graph remains unobserved rather than
inferred.

The next revoke-lifecycle cutover adds one dedicated service thread for all
synchronous mapping revoke/resume callbacks.  The callback only publishes and
waits; the service thread operates the worker registry and revoke gate without
native control or LKL API calls.  Assertion-enabled reference and translated
revoke-wait cases pass with child status 31 and 49 revocations.  A first
four-child translated stress run retained `-EINVAL` and failed despite
printing its marker; after detached hard-kill retirement began using each
runner's pre-registered `EVFILT_PROC` watch, both reference and translated
stress runs passed with four exits, reaps, and resource reclaims.  The
subsequent full regression matrix still failed at
`probe-translation-wait-signals` with inner status 124, so it is not recorded
as green.

Two stock PID1 iterations then established exact run-by-run progression.  The
first retained status 1 without timeout after 19 forks and 14 execs when exec
predecessor retirement rejected a live detached worker.  With `EVFILT_PROC`
retirement, the next run reached 126 forks and 132 execs, queued
`graphical.target`, reached six early targets, and created the journald,
networkd, and udev sockets before PID1's `close` completion returned
`-EINVAL`.  A revoke-resume race allowed an authenticated PAUSE newer than the
initial observed PAUSE to remain stopped.  Resume now accepts a current
authenticated PAUSE regardless of that superseded sequence, while preserving
any newer non-PAUSE event.  The first post-fix assertion matrix rerun still
failed: the translated `wait4` default-signal half passed, while the translated
`waitid` half timed out after PID 30 completed its interrupted read but failed
to publish a terminal event.  The full matrix remains non-green and a
420-second stock boot cannot be treated as qualification until this detached
hard-kill lifecycle race is fixed.

Detached native termination is now explicitly event-owner lifecycle work.
Per-process direct drivers stop polling once a Linux terminal action is
selected; the event owner serializes `EVFILT_PROC` observation and native
parent reaping across sibling exits.  The assertion-enabled translated
`wait4` and `waitid` default-signal regression passes with five exits, reaps,
and resource reclaims in each half.  This is focused evidence only: the latest
LKL direct-I/O hunk must be rebuilt, followed by the full matrix and stock
PID1 run.

The standalone secondary-KVM SSH diagnostic now crosses the syscall-finish
and orphaned native-child retirement boundaries.  `guest_worker_retire()`
uses the child's pre-registered `EVFILT_PROC` exit watch when a destroyed
native parent has reparented the child away from the supervisor and `wait4()`
returns `ECHILD`.  A real FreeBSD-host SSH client authenticated the stock
Ubuntu `ubuntu` account, received `/dev/pts/0`, printed the expected identity,
and emitted `SSH_COMMAND_OK` and `PTY_OK`; all 49 Linux exits were reaped.
Both the reference and translated primary-KVM orphan-retirement regressions
exit zero without timing out (`artifacts/kvmhost/native-worker-clone.json`
and `artifacts/kvmhost/translated-cache-lifecycle.json` lines 2--8).  This
does not yet prove the separate scripted interactive resize/vim session or a
`multi-user.target` boot: the one-shot debug sshd exited 255 after the
successful command session, so the diagnostic correctly retained status 1
and gated the second session.

The separate stock update-motd target now retains real status zero,
`timed_out:false`, and 15.943090 seconds on the secondary 3072 MiB/3-vCPU KVM
VM (`artifacts/ubuntu-stock-update-motd.json` lines 2--8).  It executes every
executable in `/etc/update-motd.d`; all 13 script records and the aggregate
record report status zero (`artifacts/ubuntu-stock-update-motd.log` lines
5--31).  The root filesystem was originally mounted as `/dev/0000fe00`, while
the later devtmpfs mount exposed the same block device only as `/dev/vda`.
With `LKL_PRESERVE_ROOT_DEVICE_NODE=1`, runtime setup now hard-links `/dev/vda`
to the original mount-source pathname after devtmpfs is mounted.  This is
limited to probes that request it and lets the stock fsck-at-reboot helper
resolve the mounted device without changing that helper.

The stock `resize2fs /dev/vda` block-device gap is now closed on the secondary
KVM.  The mediated descriptor retains `O_DIRECT`, while a new LKL external-file
entry reads into one page of LKL-owned memory before copying to supervisor
storage; this avoids both the original unaligned `-EINVAL` and attempts to pin
the supervisor bounce buffer in the bound guest task's address space.  Both
4096-byte direct reads return 4096
(`artifacts/ubuntu-resize2fs-vda-fixed.log` lines 262--266), `resize2fs`
reports that the filesystem is already the full 1048576 blocks, and the stock
command, translated worker, and runtime all exit zero (lines 344--345 and
523--529; `artifacts/ubuntu-resize2fs-vda-fixed.json` lines 2--8).

The standalone foreground-sshd milestone has a real strict PASS on a
predecessor source revision, but the later final-source standalone rerun is a
failure and supersedes it for current qualification.  The predecessor target
retained exit status zero and `timed_out:false` after 75.806560 seconds
(`artifacts/ubuntu-sshd-static-diagnostic.json` lines 2--8), with `/dev/pts/0`,
command and PTY markers, top and vim execution, delivered WINCH, resized
`24 100`, and all six client/stop/runtime statuses zero (log lines 14--73 and
5212).  The final-source rerun instead stopped at PID 54's read(3) ENTRY with
same-sequence `control_state:4`, `result:-22`, after 25 forks and 23 execs
(`artifacts/ubuntu-sshd-static-diagnostic-failed-final.log` lines 1454--1462).
The subsequent CPU-state repair retries authenticated same-sequence
REPLY_READY/PARKED transients and preserves the claimed ENTRY; no later exact
standalone rerun is banked here.

For the developer-origin run, the inner host-socket forward listens on the
FreeBSD VM's guest-facing interface while QEMU's outer port remains
loopback-only on kvmhost.  The exact workstation target crossed the `kvmhost`
ProxyJump and retained zero command, interactive, and authenticated shutdown
statuses (`artifacts/ubuntu-sshd-two-hop-status.txt` lines 1--6).  Its
interactive bash session proves initial `24 80`, a developer-side resize with
remote SIGWINCH observed at `24 100`, real top output, vim status zero, and a
clean exit (`artifacts/ubuntu-sshd-two-hop-interactive.log` lines 8--28).  The
server report retained exit status zero and `timed_out:false`
(`artifacts/ubuntu-sshd-two-hop-server.json` lines 2--8), and its final runtime
stopped with result zero after authenticated shutdown
(`artifacts/ubuntu-sshd-two-hop-server-runtime.log` lines 8135--8147).
These milestones use an explicitly started foreground sshd, not systemd PID1,
`multi-user.target`, or `ssh.service`; the full acceptance bar remains open.

The final lifecycle repair marks a resumed fork child running before replying
to its parent and serializes every native event claim against the complete
invalidate-to-resume revoke transaction.  The final single-command
primary-KVM matrix passes reference and translated revoke-wait and revoke
stress, translated wait4/waitid default signals, shared-window,
shared-memory, M3, and M4 (`artifact://4350`).  Earlier same-source
wait-signals timeouts remain recorded in `artifact://4325` and
`artifact://4340`; focused and final target reruns passed.

The repaired stock PID1 diagnostic now explicitly reaches
`multi-user.target`.  Job 2 was held by `plymouth-quit-wait.service` at 138.596
seconds, changed `dead -> active`, and completed `result=done` at 175.629
seconds; systemd reported startup complete at 176.192 seconds
(`artifact://4361` lines 5451 and 5520--5525, 5581).  At the 340-second
timeline, networkd PID 144, udevd PID 122, dbus-daemon PID 174, and logind PID
183 remained live.  However, networkd-wait-online had failed, no carrier or
DHCP exchange was recorded, and shutdown counters remained zero in both
directions.  A separate image inspection confirms that the stock image has
neither netplan input nor a generated `.network` file and that
`ssh.service`, although installed, has no multi-user enablement link
(`artifact://4364`).  No ssh unit transition or sshd process appears in the
PID1 timeline.  Thus `multi-user.target` is proven on final source, while
systemd-managed `ssh.service` and the PID1-backed interactive login remain the
open acceptance boundary.

The stock NoCloud continuation found and repaired the subsequent netplan
bytecode corruption at the syscall boundary.  Scalar LKL-backed regular-file
reads and writes now continue internally through bounded 4096-byte staging
chunks instead of exposing the dispatcher staging limit as a successful short
operation.  This preserves one-operation short-I/O behavior for pipes and
consoles.  The pre-fix trace proves that CPython requested an 18,005-byte
atomic `.pyc` write and received only 4,096 bytes (`artifact://4497` lines
9325--9328); the fixed trace returns all 18,005 bytes (`artifact://4504` line
8553).  Eight exact netplan imports then exit zero with identical Python and
LKL hashes.  A new 393,533-byte regular-file coherence fixture passes scalar
read, `pread64`, and odd-boundary `readv` in both reference and translated
backends (`artifact://4505` lines 536--546 and 993--1009), and the complete
primary KVM translation/shared-memory/revoke/M3/M4 matrix exits zero
(`artifact://4509`).

Fresh native task threads must not inherit a parent's host-thread ownership or
live scheduler/external-entry jump buffers. The reset belongs in `copy_thread`,
before the external-user/native-worker split, including io_uring SQPOLL and
io-wq workers. Those workers still borrow the submitting task's managed `mm`;
an explicit per-thread uaccess binding makes their user copies walk that `mm`
without retaining an external-entry handle. LLDB first caught the inherited
continuation jumping to address zero and, after the reset, caught io-wq's
`raw_copy_to_user` attempting a host `memcpy` to a guest virtual address. The
focused regression is built with
`gmake build/boundary-fixtures/ext_user_io_uring-linux` and run with
`python3 scripts/probe-ext-user-io-uring.py --rounds 20`. Each isolated guest
forces an asynchronous blocking pipe read, confirms that the worker exists
before releasing it, repeats with SQPOLL, and exits through normal runtime
shutdown; no successful cleanup is inferred merely from a guest marker.

That repair removes the preserved `EOFError: marshal data too short`, but does
not yet close first-boot acceptance.  The next stock primary-KVM run retains
outer status 124 and `timed_out:true` at 540.308556 seconds
(`artifact://4517` line 73).  Its retained runtime log has no marshal/EOF
failure, but netplan PID 212 exits 1, cloud-init-local fails at 54.305709
seconds, and the network stage fails at 182.411618 seconds
(`artifacts/ubuntu-pid1-first-boot-final-runtime.log` lines 3653--3768,
3858, and 4098).  PID1 later reports `Too many open files` from 186.348790
seconds onward (lines 7995--8013), exposing the separate prototype
64-descriptor ceiling.  That ceiling is now 1024; the translated filesystem
and socket descriptor-boundary fixtures pass (`artifact://4538`).
A subsequent PID1 lifecycle investigation introduced a concurrent shell-shaped
fork/vfork/exec stress fixture and opt-in ownership traces for translation
tables, arenas, aliases, and executable/mapping sources.  All detached
children now receive fresh translation tables and disjoint post-parent code
storage, and resume replies atomically select the context that owns the
execution target; all 12 focused rounds pass with exact
36-fork/16-exec/36-exit/36-reap counts (`artifact://4583`).  A short traced
PID1 diagnostic also let `ds-identify` complete (`artifact://4587`), but the
full required KVM run still reproduced the intermittent parent failure.
After child 55 exits and is reaped, PID 53's saved RIP is
`0x600000000010`, 16 bytes above `RUNNER_STACK_TOP`; translation fetch fails
with `-EFAULT` before any owning context can be selected
(`artifact://4608` lines 296--313).  This disproves child translation-table
clone retirement as a sufficient cause and narrows the next boundary to
vfork-parent CPU-state restoration between child exit/reap and parent wakeup.
The run reaches `multi-user.target` only after the generator exits 3, then
retains real outer status 124 at the unchanged deadline (`artifact://4606`);
DHCP, active `ssh.service`, and the PID1-backed interactive two-hop PTY remain
unproven.  The exact handoff and source-image integrity evidence are preserved
in `artifacts/BLOCKER.md`.

The local TCG cross-check does not contradict the KVM result.  Its translated
runtime/version gate exits 0.  After the prelink metadata correction, both cold
and warm generator critical-path runs complete and the gate exits 0 in 16.510
seconds.  The journald lifecycle independently exits 0 after `READY=1`,
SIGTERM, and wait status zero.  The subsequent stock PID1 run reaches Linux
time 318.656 seconds and 83 Linux PIDs, but the FreeBSD command is killed with
status 137 after 322.328 seconds, without an outer timeout, runtime success, or
service proof.  These are separate recorded results; no failure is erased or
represented as a PASS.

### Control-page cutover and worker-process split

The syscall-substitution backend and traced bootstrap are retired. The
authenticated runner/control-page handshake publishes native identity and
mapping metadata before the supervisor supplies the initial guest CPU image.
Fork, exec, fault, pause, signal, and lifecycle paths use that transport; no
selectable backend or steady-state native debugger attachment remains.

The retired worker-process source was intentionally split only after the current
shutdown/thread lifecycle work is green, so moving code cannot hide a semantic
change.  The split keeps one private `worker_process_internal.h` contract and
one public entry point:

- `worker_process.c`: construction, event-owner loop, ordered shutdown, and
  `lkl_worker_process_run`;
- `worker_process_driver.c`: task bind/unbind, per-process driver jobs, direct
  control handoff, syscall completion, and signal application;
- `worker_process_lifecycle.c`: fork/vfork/exec/wait/exit/reap plus current,
  predecessor, and retired-image ownership;
- `worker_process_revoke.c`: revoke registry, callback, dedicated revoke thread,
  alias release, and its lock-order contract;
- `worker_process_trace.c`: timeline, transport latency, and call attribution.

The internal header owns `struct process` and `struct process_runtime`; no other
module may inspect them.  The split MUST preserve the single event owner,
must not hold `native_control` or worker-table locks across LKL calls, and must
retain the current teardown order: stop/join drivers, retire native execution,
release shared mappings and source pins, reap and release every non-init
external task, synchronously retire PID1's user `mm` while its native vmspace
projection still exists, destroy every current/predecessor/retired native
image, stop revoke handling, then return PID1 bound as the sole halt owner.
The later service halt hook rehomes PID1 outside the image, releases its final
descriptor/executable references, and verifies the `mm` release idempotently.
Because external PID1 is LKL's `host0` kernel task, final executable and VMA
`fput()` operations use the delayed-fput list rather than ordinary task work;
both queues are drained synchronously before root-image unmount.  A move-only
matrix precedes any behavior change.

### Host socket passthrough network backend

The supervisor supplies host socket callbacks to LKL before `lkl_init()`.
Guest AF_INET/AF_INET6 TCP and UDP descriptors are represented by generation-
checked native handles. The backend translates socket addresses, errors, and
required options, and uses kqueue to provide nonblocking poll/epoll readiness.
Inbound SSH and VNC use explicit host listener mappings. There is no TAP,
packet NAT library, host firewall rule, kernel module, or helper process.

The LKL virtual NIC remains discard-only so Ubuntu can enumerate `eth0` through
sysfs and udev. Direct-exec workloads bring loopback and `eth0` up, assign
`10.0.2.15/24`, and write resolver state while temporarily retaining the
runtime's own AF_INET control sockets in LKL. Application TCP and UDP sockets
resume passthrough before any Linux userspace task starts.

Production defaults bind TCP `127.0.0.1:2223` on FreeBSD and forward it to
guest port 22; `LKL_HOST_SOCKET_SSH_PORT` and
`LKL_HOST_SOCKET_BIND_ADDRESS` select another endpoint. QEMU can independently
forward the developer port to that FreeBSD listener. The ordinary FreeBSD
management forward stays separate, so the runtime does not collide with
FreeBSD sshd.

The focused ABI fixture proves outbound and inbound TCP, listener forwarding,
generation-safe close, and poll/epoll wakeups. The stock Ubuntu direct-exec
gate uses a disposable rootfs and proves direct UDP DNS, `getent`, HTTPS curl,
bounded `apt-get update`, and a native FreeBSD fetch through a forwarded guest
HTTP listener. Rootfs isolation requires the canonical image hash to remain
unchanged and deletes the disposable image after the run.



### LKL service lifetime

Never allow a child to continue using a forked copy of an active LKL instance. A native spawn followed immediately by exec of the runner is different from continuing inside copied LKL state. Prefer `posix_spawn` for runner creation, or a separately created single-threaded spawner if needed. Verify the selected implementation in FreeBSD.

Only the supervisor owns live LKL state. Workers do not link their own independent kernel instances.

## 4. Repository layout and implementation conventions

```text
AGENTS.md
IMPLEMENTATION_PLAN.md
README.md
sources.lock.json
Makefile
vendor/lkl/                    # pinned submodule or separately pinned checkout
patches/lkl/                   # small, explained build fixes only at first
scripts/
  vm-fetch.py
  vm-run.py
  vm-provision.sh
  build-core (make core-blobs)
  build-fixtures.sh
  test-in-vm.py
configs/
  loader.conf.fragment
  ttys.fragment
  lkl-prototype.config
src/
  supervisor/main.c
  supervisor/worker.c
  supervisor/fd_table.c
  supervisor/log.c
  lkl/service.c
  lkl/files.c
  abi/linux_x86_64.h
  abi/dispatch.c
  abi/errno.c
  abi/structures.c
  elf/loader.c
  elf/stack.c
  host/freebsd/trace.c
  host/freebsd/memory.c
  host/freebsd/spawn.c
  host/freebsd/serial.c
  runner/main.c
  runner/handoff.S
include/
  guest_request.h
  guest_memory.h
  guest_fd.h
  host_backend.h
fixtures/
  hello_syscall.S
  cat_lkl_file.S
  errno_probe.S
  memory_probe.S
  two_workers.S
  libc_hello.c
probes/
  freebsd_syscall_replace.c
  freebsd_ptrace_copy.c
  freebsd_fork_cow.c
  freebsd_tls.c
tests/
  test_elf_validation.py
  test_abi.c
  test_integration.py
artifacts/                     # ignored; logs, captures, manifests, exit reports
```

Use C for native runtime code, small assembly for the handoff and raw-syscall fixtures, and Python or carefully written shell for orchestration. Use the project's own warning policy without forcing new warnings-as-errors onto all upstream Linux code.

Keep operating-system-specific structs out of common headers. A guest address is an integer in a different address space, not a C pointer to dereference locally. A normalized request should contain a worker identity, host LWP identity, x86-64 syscall number, six 64-bit argument slots, instruction pointer, and an opaque backend continuation token.

No `struct reg` or FreeBSD `errno` value should become the portable syscall ABI. No blanket fallback may issue the guest's original syscall number to the host.

## 5. M0: reproducible FreeBSD VM and serial logging

### Baseline

Use FreeBSD 14.4-RELEASE amd64 as the initial source-aligned baseline, recording installed patch level. Official UFS QCOW2 images and SHA256/SHA512 manifests are available. 14.4 is still listed as supported on the research date; it is not the newest release. Recheck support when starting, and move to a supported 14.x or 15.x baseline if necessary, rerunning the trace probes. [S13, S14]

Choose approximately 4 virtual CPUs, 8 GiB RAM, and 60 GiB of usable disk space for the development VM. These are proposed development allocations, not measured minimum requirements.

Keep a checksum-verified base image immutable. Create a disposable QCOW2 overlay. The provisioning script must detect the existing image and refuse destructive overwrite without an explicit flag. Growing a QCOW2 file does not by itself prove the guest filesystem has grown: verify usable space with `df` inside the VM.

Detect the development machine's OS and CPU architecture. Select a supported QEMU accelerator; retain TCG as the correctness fallback. Do not assume KVM works on every developer machine or use `-cpu host` with an incompatible accelerator.

A conservative post-provisioning command shape is:

```sh
mkdir -p artifacts
qemu-system-x86_64 \
  -machine pc -accel tcg -cpu max \
  -m 8192 -smp 4 \
  -drive file=vm/freebsd-work.qcow2,format=qcow2,if=virtio \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:2223-:2223 \
  -device virtio-net-pci,netdev=n0 \
  -display none -monitor none \
  -chardev stdio,id=ser0,signal=off,logfile=artifacts/serial.log \
  -serial chardev:ser0
```

This assumes the disk is already provisioned and BIOS-bootable. It is not an unattended installer. The implementation must provide provisioning or document the initial console-assisted installation. Do not enable a second stdio consumer with `-nographic` or `-serial mon:stdio` on top of this configuration. Use a separate Unix socket for QMP when automated shutdown is needed. QEMU documents character-backend logging and the implicit stdio multiplexing of those alternatives. [S15]

Configure FreeBSD's serial console. For the BIOS setup above the fragment is:

```ini
console="comconsole"
comconsole_speed="115200"
boot_serial="YES"
```

Update, rather than duplicate, the `ttyu0` entry in `/etc/ttys` to use the 115200 getty and an appropriate terminal type, for example `vt100`, enabled on the console. Confirm a login works after a reboot. FreeBSD's Handbook documents these console settings. [S16]

Keep SSH bound through the loopback-only QEMU forwarding rule. Use an unprivileged build/test account. Privileged installation steps are VM-only; do not modify the developer's physical disk, host firewall, or global kernel security settings.

### What "serial VT" means here

The first output target is a serial terminal, not Linux's virtual-console subsystem. The normal FreeBSD UART handles the actual virtual serial hardware. There is no need to invent an LKL UART driver just to see output. A Linux PTY with proper terminal semantics is a later step.

Capture three streams separately: LKL boot messages, application stdout/stderr, and structured supervisor traces. Preserve raw application bytes in files even when the human serial transcript labels their source.

### Acceptance

A cold boot reaches a FreeBSD serial login. The test runner prints `FREEBSD_SERIAL_OK`, which appears in the terminal and the saved serial log. SSH can upload artifacts and invoke a test command without a graphical console. Record `freebsd-version -kru`, `uname -a`, `getconf PAGESIZE`, toolchain versions, QEMU version, selected accelerator, image checksum, package versions, and VM command line.

Verify Linuxulator modules are not loaded and its startup service is not enabled. Inspect both the running configuration and boot settings. FreeBSD documents Linuxulator as an optional facility. Do not prove its absence by blindly executing an untraced Linux ELF: some generic ELF files can be accepted with the wrong host personality and execute incorrect syscalls. [S17]

## 6. M1: build and boot real LKL, without guest ELF execution

Read these files at the chosen checkout before coding:

```text
README.md
arch/lkl/Kconfig
arch/lkl/configs/defconfig
arch/lkl/kernel/setup.c
arch/lkl/kernel/syscalls.c
arch/lkl/include/uapi/asm/unistd.h
tools/lkl/Makefile
tools/lkl/Makefile.autoconf
tools/lkl/Targets
tools/lkl/lib/posix-host.c
tools/lkl/include/lkl_host.h
tools/lkl/tests/boot.c
```

Resolve the LKL source ref once and put its full commit SHA into `sources.lock.json`; pin it before development. The plan intentionally does not invent a known-good commit. Record whether it actually builds. Do not track a moving branch on subsequent test runs.

The upstream FreeBSD recipe is the starting point for dependencies: GNU binutils, GCC, GNU bc/make/sed, coreutils, bison, flex, Python, and argp-standalone. Resolve current package names, record the packages installed, and ensure the intended GNU tools take precedence over incompatible base tools. Install git and pkg-config tooling as needed. [S1, S4]

Start with a serial build and a full log:

```sh
# Run in the FreeBSD VM after dependency installation and source pinning.
export PATH=/sbin:/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin
gmake -C vendor/lkl/tools/lkl -j1 V=1
(cd vendor/lkl/tools/lkl && ./tests/boot)
```

Check generated configuration confirms BSD host detection. Do not hide a detection failure by enabling the Linux-only hijack targets. If optional example tools break, isolate the library and boot-test build using actual targets from the pinned Makefiles and document the exclusion. Avoid guessed build flags or silencing all compiler failures.

Create a minimal native `lkl-smoke` program using the exact current API and link flags from the upstream boot test. The inspected API sequence is `lkl_init(&host_ops)`, then `lkl_start_kernel(...)`, followed by LKL calls and `lkl_sys_halt()` at shutdown. Use the checked-out headers as the authority for signatures. [S18]

Set the host print callback before initialization. It must handle the explicit byte length, interrupted writes, and partial writes; it must not assume the buffer is a NUL-terminated string. Do not call back into LKL from that callback.

Within LKL's initial RAM filesystem, create `/proof/message`, write a generated test token, read it back, and verify it byte-for-byte. Use named LKL wrappers and LKL constants. Do not mount or mirror this path into the native FreeBSD filesystem. Keep its token secret from the later guest fixture until the fixture reads the file.

Start with an LKL memory allocation such as `mem=64M loglevel=7`; make it configurable. No ext4 disk or rootfs download is needed for this first proof. Keep MMU at the default for this stage. Save the effective `.config`, not only the requested configuration fragment.

The systemd facility profile is intentionally different: upstream
`CONFIG_SHMEM` depends on `CONFIG_MMU`, and `CONFIG_TMPFS` depends on
`CONFIG_SHMEM`. On FreeBSD/amd64 the pinned LKL source supplies the matching
host operations using a POSIX shared-memory descriptor and fixed
`MAP_SHARED` mappings. This facility remains internal to the one LKL process;
native workers retain FreeBSD-owned address spaces. The upstream host code
currently omits `shm_unlink("/lkl_phys_mem_<pid>")` after opening its backing
object; unlinking that name during initialization is the required source
lifecycle correction and requires no host-wide configuration.

### Acceptance

Upstream boot test results and our test outcomes are captured with real exit status. `lkl-smoke` reads the token through LKL and prints `LKL_VFS_OK` over serial. Stopping the library does not halt FreeBSD. Repeat by launching a new `lkl-smoke` process, rather than assuming in-process reboot/reinitialization is supported.

This milestone is LKL kernel services in a native program. It is NOT yet Linux application execution. Label it accordingly.

## 7. M2: prove stock-kernel syscall interception before a general loader

Write a standalone native FreeBSD parent/child probe without LKL. The child
executes a small known instruction sequence under trace. The parent must prove
that stock `PT_STEP` exposes hardware instruction boundaries and that it can
recognize and skip a syscall instruction before native execution.

Proved mechanism:

1. Stop at an identified handoff and save the complete raw register set.
2. Resume only with `PT_STEP`; classify actual wait/LWP events rather than
   assuming every stop is the expected trace trap.
3. At each hardware-proven boundary, inspect live RIP and read only the bytes
   needed at that address to recognize `syscall`. Do not scan a page or search
   executable mappings.
4. For ordinary instructions, continue single-stepping.
5. At `syscall`, decode the Linux request from the saved registers, dispatch it
   without executing any native placeholder syscall, and use `PT_SETREGS` to
   advance RIP past the instruction.
6. Return Linux architectural state: RCX=next RIP, R11=guest flags, raw signed
   RAX (including negative errno), unrelated registers and carry preserved.
   Remain stopped at the following boundary before deciding whether to step.

Explicitly observe and report whether FreeBSD exposes or consumes TF in the
debugger-visible guest flags. The prototype is expected to be extremely slow;
that is acceptable for this capability gate and must not be presented as a
production-performance transport.

Test repeated synthetic returns, negative Linux errno, write with no native
write side effect, and interception of Linux write without executing the BSD
syscall sharing its number. Test every initial fixture syscall number,
including Linux read 0. Verify instruction-boundary behavior across ordinary
instructions and consecutive requests. Preserve per-LWP state and use actual
wait status, `PT_LWPINFO`, and signal information; no alternating-stop heuristic
or fabricated successful fault record is acceptable.

Prove `PT_IO` copying in both directions, including partial transfers and bad
addresses. The traced address belongs to the child, not the supervisor.
Debugger writes may bypass page protections, so later user-copy validation
must also enforce the worker's known guest mappings and permissions.

### Stop condition

Do not integrate the worker runtime until the stock single-step gate records
real status 0 on `GENERIC`, `/boot/kernel/kernel`, with SHA256
`886cd09f6bbaae4582f02b4330cc4aa970193721be67e54e624065a8f20ed21c`.
On failure, retain the smallest reproducer and actual registers/events. Never
fall back to Linuxulator, a Linux VM, FreeBSD-side Linux syscall implementations, native syscall
execution, instruction rewriting, or executable-page scanning.

## 8. M3: a real Linux ELF writes to the serial terminal

Start with a libc-free Linux x86-64 fixture. It is an ELF executable containing raw Linux syscalls, not a FreeBSD C program that invokes LKL functions. A custom fixture keeps the first syscall set auditable; it does not prove general distro-binary support.

An example fixture build shape, to validate inside the VM:

```sh
clang --target=x86_64-unknown-linux-gnu -c \
  fixtures/hello_syscall.S -o build/hello_syscall.o
ld.lld -m elf_x86_64 -static -e _start \
  -o build/hello-linux build/hello_syscall.o
readelf -h -l build/hello-linux
```

No Linux libc/sysroot is needed for an assembly fixture without headers. Confirm ELF64, little-endian, EM_X86_64, ET_EXEC, and no PT_INTERP. The file must also run as expected on an ordinary Linux reference machine when one is available. That reference test is not a substitute for FreeBSD execution.

Implement the native ELF loader with a narrow explicit contract:

* Validate all offsets, counts, overflows, segment sizes, alignments, and bounds.
* Load PT_LOAD segments, zero the BSS tail, and set final protections without leaving everything writable/executable.
* Handle host-page overlap correctly or explicitly reject unsupported segment overlap. Never overwrite existing runner mappings with unchecked MAP_FIXED.
* Reserve a guest stack with a guard page and proper alignment; construct argc, argv, envp, and a deliberate Linux auxiliary vector. Do not reuse FreeBSD's initial stack as if it were Linux's.
* Reject dynamic executables, unsupported ELF classes, interpreters, relocations outside scope, and executable stacks until deliberately supported.
* Reach a final traced assembly handoff. Only after the supervisor has installed the Linux syscall policy may the worker enter `_start`.

Use Linux's `fs/binfmt_elf.c` as a reference for ELF startup and auxiliary-vector semantics. It is reference material here, not a function we can call to map a separate BSD worker. [S19]

For this stage the required guest operations are write and exit. Logical FDs 1 and 2 map to explicitly declared host-console endpoints. On write, copy the guest buffer safely into the supervisor and emit it. On guest exit, intentionally translate to the native worker's exit path; do not call LKL shutdown and do not expect an exit-stop event for a syscall that never returns.

Store the fixture hash before and after execution. No instruction rewriting is used in this backend. Capture guest stdout and the real worker exit status separately from supervisor diagnostics.

### Acceptance

`hello-linux` prints a known greeting and exits with the expected code under the FreeBSD runner. Linuxulator is not active. Trace records show its raw Linux write was intercepted rather than executed as the BSD syscall with the same number. LKL may be running alongside this test, but the greeting alone is not the proof of LKL-backed filesystem operations.

## 9. M4: the Linux program reads and writes real LKL files

Connect the stock-proven tracer and ELF worker to the persistent LKL service only after M2 passes.

The first dispatch table should remain intentionally small:

| Linux x86-64 request | Action |
| --- | --- |
| read (0) | LKL file read into supervisor buffer, then checked copy to worker; explicit console-input policy for FD 0 |
| write (1) | Checked copy to supervisor, then named LKL write; explicit console bridge files invoke trusted native-output callbacks |
| close (3) | Close the actual descriptor in the bound Linux files table and release its policy metadata |
| lseek (8) | Call LKL lseek for an LKL-backed descriptor |
| exit (60), exit_group (231) | Terminate only that worker; initially one thread per worker |
| openat (257) | Copy path; map dirfd; call the named LKL openat wrapper |
| everything else | Return Linux ENOSYS and log the unsupported operation |

Verify x86-64 numbers from the pinned Linux syscall table; do not confuse them with FreeBSD or asm-generic numbers. Avoid calling `lkl_syscall(raw_linux_x86_number, ...)`. Prefer generated/named LKL wrappers. [S6, S7]

The current bridge generates the native number header and dispatcher cases
with `scripts/generate-syscall-bridge.py`, using pinned x86-64 and asm-generic
tables plus named-wrapper declarations/aliases. Explicit JSON argument/ABI
metadata supplies what tables do not: widths, strings/buffers, bounds,
directions, nullability and structure converters. Dedicated memory, signal,
lifecycle and command-dependent handlers remain semantic authorities.
Metadata absence stays ENOSYS, never an implicit raw-number forwarding path.
Qualify complete syscall families with native ELF fixtures before an actual
systemd integration run; do not use repeated expensive startups as the primary
missing-syscall inventory. Userspace-only changes reuse cached liblkl.a.

### Cross-process memory contract

Never pass a worker's pointer directly to `lkl_sys_read`, `lkl_sys_write`, openat, or any other LKL API. LKL executes in the supervisor's address space.

For writes: copy worker bytes -> supervisor buffer -> LKL. For reads: LKL -> supervisor buffer -> checked worker mapping. Paths must have a bounded NUL search. Check pointer arithmetic overflow, integer-width/sign conversion, buffer limits, requested access permissions, and the transferred length reported by ptrace. Null and invalid buffers must produce Linux EFAULT, not a supervisor crash.

Use Linux errno constants for guest results. Save and translate FreeBSD errno separately for host failures. Do not negate native BSD errno and assume it is the Linux number.

For this fixture-only stage it is acceptable to have documented transfer limits and partial I/O. Do not claim atomic or general Linux I/O semantics for arbitrary requests until those cases are tested.

This is the current qualified validated-copy contract, not a claim that
every payload must inherently be copied in every future transport. A shared
syscall arena still marshals ordinary guest pointers. Shared guest backing
would require an explicit qualified contract change covering address
translation, mapping/lifetime tracking, guest permissions, private/shared
semantics and validation/use races; it is not introduced by this ABI bridge.

### Descriptor and execution context contract

Each worker's guest descriptor number must equal the actual descriptor in its bound LKL task's files table. Tagged LKL_FILE/HOST_CONSOLE metadata records policy and ownership, not a second descriptor allocator. Standard console bridges are real Linux files at 0/1/2; their BSD-native endpoints remain borrowed. Bootstrap root and ELF/mmap sources use private opaque leases and must not reserve hidden guest descriptors. Procfd paths must resolve through this same Linux table without path rewriting.

Do not assume a dedicated LKL host thread gives a worker private Linux files/cwd/credentials. Upstream LKL task creation shares important state. The legacy M3/M4 frontend retains one explicitly documented trusted credential/fs context; external-worker tasks require explicit kernel context binding and real files/fs cloning. Reject unsupported identity-changing operations. Do not advertise legacy bookkeeping as full Linux isolation. [S8]

Avoid a global `lkl_chdir()` per request. Resolve relative paths against the worker's directory context with dirfd-aware operations. For the first fixtures use absolute paths and make unimplemented relative behavior explicit.

### Required end-to-end tests

1. Supervisor creates `/proof/message` with a fresh token only inside LKL.
2. The Linux fixture opens it, reads it, writes it to stdout, and exits.
3. A second fixture creates `/proof/from-guest`, writes data, seeks, reads it back, and closes it.
4. The supervisor independently reads that file through LKL and validates it.
5. Nonexistent files return Linux ENOENT; invalid FDs return EBADF; bad pointers return EFAULT; unsupported syscalls return ENOSYS.
6. A path that exists only in native FreeBSD must not be visible through accidental host-file fallback.

Assert call counters and traces identify `backend=lkl` for file operations. Console output is `backend=host_console` and is not presented as LKL I/O.

### Acceptance

Both Linux ELF programs execute in native BSD workers, access the same real LKL filesystem, and log to QEMU serial with checked exit statuses. Killing a worker does not kill LKL or another worker. Errors are correct for the documented syscall subset.

## 10. M5: two concurrent workers, one persistent kernel

Launch two workers without restarting LKL. Keep both alive simultaneously. They should use identical guest virtual addresses for private data and the same logical FD number for different open files without interference.

One worker writes an LKL file. The other observes the expected data after an explicitly defined synchronization point. Test that closing a descriptor in A does not close an unrelated same-number descriptor in B. Test worker A crashing while B and the service remain functional.

Serialize only where correctness requires it. A single blocking request must not permanently prevent servicing the other worker. For the early fixtures use bounded operations; introduce a service queue and completion handling before adding blocking pipes or interactive stdin. Do not hold a global worker-table or descriptor-table lock across potentially blocking LKL calls.

Record the separation between worker IDs, BSD PIDs/LWPs, and LKL service-task IDs. Do not hardcode getpid to 1 and call it a guest PID namespace.

### Acceptance

A repeatable VM test shows two simultaneously resident workers, isolated private memory and descriptor views, shared LKL files, and correct individual exit statuses. Repeat the suite enough times to expose lifecycle leaks; a proposed initial stress target is 100 worker launches and 100 malformed/failed launches with bounded timeouts and resource counts.

This is multiple processes, not yet guest fork/exec. Make that distinction explicit in the README.

The current matrix qualifies these M5 fixture semantics: native shared-window,
shared-memory, M3 and both M4 records return zero, and the translated lifecycle
stress completes its bounded repeated launches without timeout.  The stock PID1
runtime additionally demonstrates one persistent supervisor/LKL instance
managing hundreds of real fork/exec/exit/reap lifecycles and concurrent system
daemons plus SSH workers.  The fixtures, not process count alone, remain the
authority for private address-space and descriptor separation and shared LKL
file behavior.  This M5 qualification does not erase the separate full-system
shutdown blocker or establish PS5 behavior.

## 11. Next milestones after the first release

### M6: ordinary libc-based commands

Use a pinned ordinary static musl Linux build for the first libc diagnostic, then a small BusyBox configuration. This is a debugging convenience, not a change from the eventual glibc/systemd goal, and must not involve rewriting libc to call LKL directly.

Derive the needed syscall set from actual traces. Typical areas to implement and test include anonymous mmap/brk/mprotect/munmap, x86-64 TLS establishment, writev, stat-family structure conversion, time, randomness, and basic signal-mask/thread-registration behavior. Implement required behavior or honest documented errors; never return success for unimplemented operations merely to make startup continue.

Memory mappings belong in the worker address space. Map host operations deliberately with converted flags and results, not raw Linux passthrough. Use FreeBSD TLS facilities only after a capability test. Keep native runner/libc execution out of the path once Linux FS-base/TLS is active.

Targets are `busybox echo`, `busybox cat /proof/message`, and a single-threaded libc test that exercises allocation and TLS. Capture binary provenance, configuration, hashes, and actual syscall coverage. Dynamic glibc then adds PT_INTERP, auxiliary-vector fidelity, library mappings, and more ABI surfaces. Neither is implied by a passing assembly fixture.

### M7: BSD-backed fork, exec, wait, and pipelines

Make a fork-copy-on-write probe pass in ordinary native FreeBSD before connecting it to Linux requests. A guest fork must create the host child of the guest worker, not fork the LKL supervisor and not spawn a fresh unrelated program as a substitute.

Use FreeBSD fork-follow events and register/state handling from its tests as reference. Parent/child events may arrive in either order. Coordinate worker registration, guest identities, per-descriptor flags, inherited endpoints, shared open-file offsets, and failure rollback before either returns to guest code. [S20]

An exec replaces only the calling worker's program. Start with native exec of the runner plus a supervisor-owned execution request. Preserve guest process identity and validated state while implementing failure behavior, close-on-exec, and successful-exec resets. The executable source eventually comes from LKL, not arbitrary native path resolution.

Test the lifecycle with a libc-free fork/exec/wait fixture first, then `sh -c` and a pipeline. Define one consistent ownership strategy for pipes and polling; an LKL FD is not automatically a BSD pollable FD.

Do not declare Linux clone semantics implemented by mapping every flag combination to `rfork`. Thread creation, shared resources, signal delivery, futex keys, and robust-list behavior need their own contracts. Do not expose LKL procfs task entries as if they already describe the BSD workers.

### M8: interactive terminal

Only after process groups and signals have a real design, add a guest PTY/TTY boundary and support the chosen subset of Linux termios, ioctl, session, foreground-group, window-size, and signal behavior. A serial byte stream alone does not prove an interactive shell has a controlling terminal or job control.

Targets: a usable shell prompt, stdin/stdout, Ctrl-C, EOF, external commands, pipelines, and then job control. Keep diagnostics on a separate stream so they do not corrupt terminal control sequences.

### M9 and beyond: desktop and PS5

A coherent Linux process/service view, IPC, shared memory, mmap coherence, futexes, signal delivery, credentials, and event descriptors must precede systemd and the desktop. Working systemd/cgroups is a substantial design checkpoint, not a configuration-only task. In the inspected LKL defconfig several facilities useful to desktop software are disabled, but enabling them does not by itself connect them to externally executing workers. [S21]

After the hardware-free M-D1 path, add software-rendered Wayland before Venus. Do not develop GPU infrastructure to compensate for broken process or descriptor semantics.

#### M-D1: stock Ubuntu desktop over headless Xvnc

The first usable desktop uses the stock Ubuntu `tigervnc-standalone-server`
package as both X server and software framebuffer.  Upstream Xvnc is a
standard X server whose screen is virtual rather than attached to physical
display hardware, so this path deliberately requires no DRM/KMS node, input
device, framebuffer handoff, or FreeBSD display driver. [S30]  Xfce is kept to
the explicit software-rendered closure
`xfce4-session`, `xfce4-panel`, `xfdesktop4`, `xfwm4`, `xfce4-settings`,
`dbus-x11`, `xterm`, and DejaVu fonts.  Xvnc exports guest TCP 5901.
The host-socket backend has a second, independently configured TCP forward
from FreeBSD loopback to guest port 5901; SSH retains its own forward. It does
not launch a helper process or pause the Linux kernel.

This is preferred over the first proposed headless Wayland route for M-D1.
`wayvnc` is a VNC server for wlroots compositors rather than a compositor; its
official headless recipe still starts sway with
`WLR_BACKENDS=headless` and `WLR_LIBINPUT_NO_DEVICES=1`, and remote input is
implemented with virtual input protocols. [S32]  That adds a compositor,
wlroots renderer/backend, Wayland protocols, virtual-input support, and a
larger ISA/package closure before producing the same remote software desktop.
Wayland remains a later desktop route.  M-D2 below remains the independent
Linux virtual-device path and is not a prerequisite or substitute for M-D1.

X11 MIT-SHM is not declared optional.  The X extension transports a System V
shared-memory segment identifier and requires the X server to attach the same
segment as the client. [S31]  The systemd LKL profile therefore enables
`CONFIG_SYSVIPC`, and the worker bridge implements `shmget`, `shmat`, `shmdt`,
`shmctl`, `semget`, `semctl`, `semop`, `semtimedop`, `msgget`, `msgsnd`,
`msgrcv`, and `msgctl`.  A System V attachment is represented by an
LKL-owned canonical shared-mapping capability; each native worker maps an
authorized alias, never dereferences an LKL virtual address, and detach closes
the capability.  Fork clones both the mapping capability and attachment
metadata.  POSIX `shm_open` remains normal file operations in the stock
`/dev/shm` tmpfs.  `memfd_create` uses an LKL descriptor and `F_ADD_SEALS` /
`F_GET_SEALS` remain LKL `fcntl` operations.  The `shm_abi` fixture requires
cross-process coherence for memfd, `/dev/shm`, and independent System V
attachments, then exercises seals and the semaphore/message families through
the translated external-user path.

The production translator virtualizes CPUID feature leaves from one immutable
sanitized table shared with `/proc/cpuinfo`: admitted SSE4, AVX/AVX2, FMA,
BMI, AES/PCLMUL, SHA, F16C, MOVBE, POPCNT/LZCNT, RDRAND, and RDSEED remain
host-gated, while TSX, AVX-512, CET, AMX, SGX, MPX, and PT advertisements are
removed.  ENDBR remains architectural padding rather than a host-CET
dependency.  `probe-isa-runtime` preserves CPUID flags, checks the denied
leaf-7 surface and executes one representative from every advertised family.
It also exercises translated anonymous RW-to-RX first execution, page
invalidation and re-execution after a patched immediate, and runs a NumPy
matrix workload when NumPy is installed. These mappings are qualified only by
the translated ISA runtime probe; unsafe whole-page breakpoint sealing is not
an acceptance substitute.

The executable/package ISA census is a release gate over the installed Xvnc
and Xfce ELF dependency closure, not only the launcher binaries.  Any
unsupported instruction or decode failure retains its pathname, offset, and
count and blocks desktop qualification.  No zero-unsupported result is
claimed until that installed closure has actually been inventoried.

`scripts/probe-ubuntu-desktop.sh` uses unconditional direct exec mode with
`LKL_EXEC_STATIC_NETWORK=1`; it does not wait for
systemd or SSH.  The runtime configures `eth0` as `10.0.2.15/24`, installs
the `10.0.2.2` default route and writes the `10.0.2.3` resolver before
starting each workload.  Stock `apt-get` updates and installs the explicit
package set in a disposable image copy.  A final bounded workload starts
Xvnc and the minimal Xfce session as the Ubuntu user through `dbus-launch`,
while the FreeBSD-side dependency-free RFB client captures
`artifacts/ubuntu-desktop.png`.  The client requires dimensions, raw
rectangles, and at least four sampled colors before writing the PNG; a
listening port or matching log word alone is not PASS.  The run records
apt-update, apt-install, X session, RFB, runtime cleanup, image disposal,
source-image integrity, and census statuses.

Xvnc's `SecurityTypes=None` is confined to the guest and FreeBSD loopback
listeners; it MUST NOT be exposed on a non-loopback bind.  A developer reaches
VM-D through the management hop with:

```sh
ssh -N -J root@192.168.3.159 -i vm/id_ed25519 -p 2252 \
  -L 5901:127.0.0.1:5901 builder@127.0.0.1
vncviewer 127.0.0.1:5901
```

M-D1 acceptance requires `make probe-shm-abi` to return zero for reference and
translated workers, the desktop package census to report zero unsupported
instructions, and one bounded `make probe-ubuntu-desktop` run with every
recorded status zero and a nonempty validated PNG.  Package, network, X
session, RFB, runtime-cleanup, source-image integrity, image-disposal, and
census failures preserve their real errors in `artifacts/BLOCKER.md`.

#### M-D2: virtual display, input, and audio

The first real display device is upstream VKMS, built into LKL with
`CONFIG_DRM=y` and `CONFIG_DRM_VKMS=y`.  VKMS is a software-only KMS driver
specifically intended for headless X and DRM testing; it supplies a normal
`/dev/dri/card0`, connector/CRTC objects, GEM shmem, and dumb-buffer ioctls
without pretending that LKL owns physical display hardware. [S23]  Linux
`simpledrm` was reviewed but is not the right boundary: it consumes a
firmware-created `simple-framebuffer` platform resource and therefore would
still require invented firmware memory and mode metadata inside LKL. [S24]
The initial format is XRGB8888 and software rendering is mandatory.  GPU
acceleration and Venus remain later work.

The supervisor opens the VKMS card through LKL, uses the raw Linux
`DRM_IOCTL_MODE_GETRESOURCES`, `GETCONNECTOR`, `CREATE_DUMB`, `ADDFB`,
`MAP_DUMB`, and `SETCRTC` ABIs, and registers the returned GEM map offset
through the DRM-specific canonical mapping entry point.  That entry point
admits only Linux character-device major 226 and only a `VM_PFNMAP` whose PFNs
resolve to ordinary pages inside LKL's private physical heap.  It faults and
revalidates each page under Linux's `follow_pfnmap` locking, holds a page
reference and folio lock for the complete lease, and rejects device PFNs.
The generic API remains regular-file-only and still rejects `VM_PFNMAP`; both
paths reject executable, I/O, mixed, and hugepage VMAs. [S33]  A live page lease
authorizes each native alias of LKL's private
physical backing; the alias is unmapped before the lease ends.  No LKL virtual
address is dereferenced as a supervisor pointer.  The proof
fixture draws a deterministic color/checker pattern through those aliases,
reads the scanout back through fresh read leases, and writes
`artifacts/lkl-display-vkms.png`.  This PNG is the authoritative headless
presenter artifact and is also the transport shape for a native VNC/SDL
presenter.

On FreeBSD the presenter probes `/dev/fb0`, then `/dev/ttyv0`, requests
`FBIOGTYPE`, line width and RGB offsets, and only maps a writable 32-bit
framebuffer.  `vt(4)` documents the FreeBSD virtual-terminal/KMS boundary;
the 14.4 framebuffer header and `vt_fb_mmap()` show that mapping is device
specific and may be disabled with `FB_FLAG_NOMMAP`. [S27] [S28] [S29]
Failure with `ENOENT`, `EACCES`, `ENODEV`, or `ENOTSUP` is recorded, not
converted to success.  The current QEMU development VM is normally launched
with `-display none`, so PNG remains the required proof; a writable native
framebuffer is an optional presentation result, not a test bypass.

Input uses upstream uinput, which exists specifically to create kernel input
devices from userspace writes. [S25]  The trusted supervisor configures a
keyboard on `/dev/uinput`, while the fixture independently identifies the
named `/dev/input/eventN` node and requires a real `EV_KEY/KEY_A` press
followed by `SYN_REPORT`.  This same injection boundary will later translate
FreeBSD `evdev(4)`, SDL, VNC, or PS5 controller events; no Linux input event is
fabricated in the guest reader.

The interactive M-D2 presenter is a supervisor-side RFB 3.8 server, not a
FreeBSD framebuffer device.  It binds only `127.0.0.1:${LKL_RFB_PORT:-5902}`,
serves XRGB8888 scanout leases as 32-bpp Raw or low-CPU Hextile rectangles,
tracks changed pixels and a monotonically increasing frame counter, and swaps
its mapping when the active KMS framebuffer changes on a modeset/page flip.
RFB keysyms are translated to Linux `KEY_*` events.  Pointer messages emit
absolute and relative motion plus `BTN_LEFT`, `BTN_MIDDLE`, and `BTN_RIGHT`
through the presenter's named uinput device.  `None` authentication is safe
only because both the presenter and QEMU's corresponding host forward are
loopback-only.

`make probe-desktop-rfb` uses the dependency-free RFB validator to require two
different successive captures.  The fixture discovers the initial active
framebuffer through `GETCRTC`/`GETFB`, switches the CRTC to a second dumb
framebuffer, refreshes the canonical scanout lease, and records both distinct
framebuffer IDs before serving the changed frame.  The client exercises Raw
and Hextile decoding and injects `KEY_A` plus pointer events.  The fixture
independently reads the key press from the presenter's named
`/dev/input/eventN`; protocol output or a successful uinput write alone does
not satisfy the input proof.

The Ubuntu runtime enables the same presenter when `LKL_RFB_PORT` is set.  A
dedicated supervisor-owned Linux task polls `GETCRTC`/`GETFB`, acquires a fresh
GEM mapping when the framebuffer ID changes, samples the current mapping at a
bounded 30 Hz, and releases the LKL CPU binding between samples.  RFB socket
work never calls LKL: the task owner captures scanout damage and drains queued
input events.  This preserves external-task ownership while the compositor's
translated workers continue to run.

`make probe-ubuntu-drm-desktop` copies the stock image, installs the bounded
`weston seatd libinput-tools fonts-dejavu-core` package set with real apt
statuses, and starts Weston with its DRM backend, Pixman renderer, and
`/dev/dri/card0`.  The two-frame RFB proof waits for the Wayland session,
captures one Raw and one Hextile update, and injects a pointer click and
`KEY_A`; distinct capture checksums are required.  Package or DRM-seat
failures remain blockers rather than falling back to a headless compositor.

With the FreeBSD VM SSH forward on kvmhost port 2222, a developer connects
without exposing the unauthenticated RFB listener:

```
ssh -N -J kvmhost -i vm/id_ed25519 -p 2222 \
  -L 5902:127.0.0.1:5902 builder@127.0.0.1
vncviewer 127.0.0.1:5902
```

QEMU binds its SSH host-forward only on kvmhost loopback; the SSH `-L` above
bridges that authenticated path to the RFB server's FreeBSD loopback socket.
There is deliberately no unauthenticated direct RFB host-forward.

Audio uses upstream `snd-aloop`: its ALSA PCM topology routes playback device
0 to capture device 1 and returns the actual played samples. [S26]  The
fixture configures both PCMs with raw ALSA ioctls for mono S16_LE at 48 kHz,
writes a deterministic 1 kHz sine to `/dev/snd/pcmC0D0p`, captures the exact
frames from `/dev/snd/pcmC0D1c`, compares their checksum, and emits
`artifacts/lkl-audio-loopback.wav`.  The presenter also offers that captured
buffer to FreeBSD OSS `/dev/dsp`, requiring the exact sample format, channel
count, sample rate, and complete write.  Its real native errno is recorded
when the device is absent or refuses the format.  The WAV is the required
headless proof and avoids claiming host audio hardware in a VM that does not
expose it.

M-D2 acceptance requires one bounded run with real status zero that validates
all three independent paths: a modeset dumb buffer whose readback PNG has the
expected nonzero dimensions and checksum, a named evdev device delivering the
injected key press, and bit-exact ALSA loopback capture with a valid WAV
artifact.  Kernel configuration refusal, absent device nodes, ioctl errors,
partial audio frames, and presenter failures retain their actual errors.
The capability probe does not by itself prove a compositor, display manager,
PipeWire, host OSS playback, or a PS5 presenter.

In parallel, once M2 exists, build a separate small PS5 capability probe for process creation, syscall interception, memory protection/granularity, TLS, shared memory, and process cleanup. Do not defer all console testing until graphics. This plan does not establish any of those console capabilities, any particular firmware exploit, or the availability of a graphics stack.

## 12. Logging, acceptance records, and failure policy

Every integration test must record its real exit status and a timeout. Do not infer success by matching only the word PASS in a console log. Do not lose the exit status through a `tee` pipeline. Use a subprocess harness or explicitly collect both statuses.

Produce:

```text
artifacts/environment.json
artifacts/build-lkl.log
artifacts/upstream-boot.log
artifacts/effective-lkl.config
artifacts/serial.log
artifacts/trace.jsonl
artifacts/guest-stdout.bin
artifacts/guest-stderr.bin
artifacts/results.json
artifacts/BLOCKER.md            # retained stock-kernel substitution failure; patched experiment excluded
```

A trace event should contain: run ID, monotonic timestamp, worker ID, host PID/LWP, execution phase, original Linux syscall number/name, chosen backend, logical FD where relevant, requested/transferred size, Linux-style result, and the captured native error when one exists. Preserve native errors only as diagnostics, never as the guest ABI.

Example expected transcript, not observed output:

```text
[host] FREEBSD_SERIAL_OK
[lkl] LKL_VFS_OK
[probe] SYSCALL_REPLACE_OK
[guest:A] hello from a Linux ELF
[dispatch:A] openat /proof/message -> lkl
[guest:A] <fresh token actually read from LKL>
[test] LINUX_ELF_LKL_IO_OK
[test] TWO_WORKERS_ONE_LKL_OK
```

Run only trusted fixtures at this stage. Ptrace interception plus an ELF loader is not an established security sandbox. Keep testing in a disposable VM and do not expose the runtime as a network service.

## 13. First implementation assignment

Implement M0 through M4 in small, separately testable changes. Complete M5 before declaring the first release. Do not implement M6 onward in the initial change set.

Order the first changes as follows: environment/serial, upstream LKL build and VFS smoke, independent syscall-substitution and memory-copy probes, narrow ELF loader and hello fixture, then LKL-backed file I/O. These components must have independent tests so a failed layer does not get masked by a different one.

The agent must inspect the available machine first. If it cannot actually start the VM or execute tests, it must say which steps are untested and leave executable scripts and exact blockers. It must never fabricate a passing serial log, a successful build, a source SHA, a downloaded checksum, or a verified PS5 capability.

A first release means: genuine raw-syscall Linux ELF execution in BSD workers, demonstrable LKL file operations, serial output, documented syscall coverage, two concurrent workers, and reproducible evidence. It does not mean a full Linux desktop is already supported.

## 14. Primary sources and reading map

The following URLs were inspected for this proposal. Where a URL uses a moving branch, resolve and record the exact revision at implementation time. Do not assume today's remote content remains byte-identical.

[S1] LKL README; FreeBSD build starting point.
https://github.com/lkl/linux

[S2] BSD exclusion of syscall-hijack targets.
https://raw.githubusercontent.com/lkl/linux/master/tools/lkl/Targets

[S3] POSIX/FreeBSD host operations and print callback.
https://raw.githubusercontent.com/lkl/linux/master/tools/lkl/lib/posix-host.c

[S4] Build rules and host/toolchain detection.
https://raw.githubusercontent.com/lkl/linux/master/tools/lkl/Makefile
https://raw.githubusercontent.com/lkl/linux/master/tools/lkl/Makefile.autoconf

[S5] LKL startup and placeholder init behavior.
https://raw.githubusercontent.com/lkl/linux/master/arch/lkl/kernel/setup.c

[S6] LKL syscall numbering.
https://raw.githubusercontent.com/lkl/linux/master/arch/lkl/include/uapi/asm/unistd.h

[S7] Linux x86-64 syscall table.
https://raw.githubusercontent.com/lkl/linux/master/arch/x86/entry/syscalls/syscall_64.tbl

[S8] LKL host-task association and default sharing flags.
https://raw.githubusercontent.com/lkl/linux/master/arch/lkl/kernel/syscalls.c


[S10] FreeBSD 14.4 syscall entry and argument re-fetch.
https://raw.githubusercontent.com/freebsd/freebsd-src/releng/14.4/sys/kern/subr_syscall.c

[S11] FreeBSD 14.4 ptrace implementation and TDB_USERWR.
https://raw.githubusercontent.com/freebsd/freebsd-src/releng/14.4/sys/kern/sys_process.c

[S12] kbox's split between LKL and Linux-host operations; reference only.
https://github.com/sysprog21/kbox
https://raw.githubusercontent.com/sysprog21/kbox/main/docs/architecture.md

[S13] Official FreeBSD 14.4 VM images and checksum manifests.
https://download.freebsd.org/releases/VM-IMAGES/14.4-RELEASE/amd64/Latest/

[S14] Release/support status; recheck when implementing.
https://www.freebsd.org/releases/
https://www.freebsd.org/security/

[S15] QEMU invocation and character-backend logging.
https://www.qemu.org/docs/master/system/invocation.html

[S16] FreeBSD serial-console setup.
https://docs.freebsd.org/en/books/handbook/serialcomms/

[S17] FreeBSD Linuxulator enablement and scope.
https://docs.freebsd.org/en/books/handbook/linuxemu/

[S18] LKL boot test and host library header.
https://raw.githubusercontent.com/lkl/linux/master/tools/lkl/tests/boot.c
https://raw.githubusercontent.com/lkl/linux/master/tools/lkl/include/lkl_host.h

[S19] Linux ELF startup reference.
https://raw.githubusercontent.com/lkl/linux/master/fs/binfmt_elf.c

[S20] FreeBSD tracing/fork regression-test reference; audit against chosen release.
https://raw.githubusercontent.com/freebsd/freebsd-src/releng/14.3/tests/sys/kern/ptrace_test.c

[S21] LKL default configuration and optional MMU configuration.
https://raw.githubusercontent.com/lkl/linux/master/arch/lkl/configs/defconfig
https://raw.githubusercontent.com/lkl/linux/master/arch/lkl/Kconfig

[S22] Historical reviewed FreeBSD change used by the excluded modified-kernel
experiment. It is background for the recorded failure only, not a runtime
dependency or stock-FreeBSD resolution.
https://github.com/freebsd/freebsd-src/commit/cb31a266167c8bde3488fbdd6bf24c38b6f59977
https://reviews.freebsd.org/D56928

[S23] Linux 6.12 VKMS design and implementation.
https://www.kernel.org/doc/html/v6.12/gpu/vkms.html
https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/gpu/drm/vkms/vkms_drv.c

[S24] Linux 6.12 simpledrm firmware-framebuffer driver.
https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/gpu/drm/tiny/simpledrm.c

[S25] Linux 6.12 uinput userspace API and implementation.
https://www.kernel.org/doc/html/v6.12/input/uinput.html
https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/input/misc/uinput.c

[S26] Linux 6.12 ALSA loopback driver.
https://raw.githubusercontent.com/torvalds/linux/v6.12/sound/drivers/aloop.c

[S27] FreeBSD 14.4 `vt(4)`.
https://man.freebsd.org/cgi/man.cgi?query=vt&sektion=4&manpath=FreeBSD+14.4-RELEASE&format=html

[S28] FreeBSD 14.4 framebuffer ABI (`FBIOGTYPE`, RGB offsets, mmap flags).
https://raw.githubusercontent.com/freebsd/freebsd-src/releng/14.4/sys/sys/fbio.h

[S29] FreeBSD 14.4 vt framebuffer ioctl and mmap implementation.
https://raw.githubusercontent.com/freebsd/freebsd-src/releng/14.4/sys/dev/vt/hw/fb/vt_fb.c

[S30] TigerVNC Xvnc and session documentation.
https://tigervnc.org/doc/Xvnc.html
https://tigervnc.org/doc/vncsession.html

[S31] X.Org MIT-SHM protocol and client API.
https://x.org/releases/X11R7.7/doc/xextproto/shm.html
https://www.x.org/releases/current/doc/man/man3/XShm.3.xhtml

[S32] wayvnc upstream README, manual, and headless FAQ.
https://github.com/any1/wayvnc/blob/master/README.md
https://github.com/any1/wayvnc/blob/master/wayvnc.scd
https://github.com/any1/wayvnc/blob/master/FAQ.md

[S33] Linux 6.12 GEM shmem mmap and PFN-map walk contracts.
https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/gpu/drm/drm_gem_shmem_helper.c
https://raw.githubusercontent.com/torvalds/linux/v6.12/include/linux/mm.h
