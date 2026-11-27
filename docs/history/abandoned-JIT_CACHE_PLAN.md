# Translated-code cache plan (`RUNNER_LOCAL_TRANSLATION=1`)

## Open conflicts for the user

These conflicts are recorded, not resolved by this plan. Neither `AGENTS.md` nor `IMPLEMENTATION_PLAN.md` is changed.

- **MIXED guards.** `IMPLEMENTATION_PLAN.md` at HEAD says: “Translated memory guards are the correctness path for `MIXED`.” The later user instruction says: “A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE.” Cache work must not keep, extend or optimize those guards as its solution. GAP: the complete compatible guard-free 16 KiB mapping solution remains unresolved; a cache refactor cannot settle that memory contract.
- **Permission union.** The fixed plan says mixed blocks “must not be made direct by exposing absent neighbors, taking a permission union, recognizing an ELF layout, or requiring an order-2 allocation.” The user says: “THE ONLY GODDAMN THINGS YOU ARE ALLOWED TO FUCKING DO BE GODDAMN SYSCALLS AND FUCKING PAGE MAPS.” The guard-free proposals use union permissions, but no user approval of that relaxation was found. The latter quote is not approval of union. This cache plan assumes neither union nor replacement of Linux memory authority.
- **Acceptance host.** The fixed plan says: “A Linux build machine may produce fixture binaries, but all runtime acceptance tests execute on FreeBSD.” The later user says: “please don't waste time testing on freebsd we've learned all we can from it.” No FreeBSD VM campaign is scheduled here; historical FreeBSD cache results remain historical.
- **Runner creation.** The fixed plan says: “Prefer `posix_spawn` for runner creation”. The PS5 user instruction says: “Use a 'zygote' payload that only forks. The runner is loaded into the forked child by mapping its code RX … Never fork the big supervisor”; later: “The zygote route was never up for alteration or debate”. This plan preserves that PS5 route and does not change the fixed document.
- **Persisted-template trust.** The fixed plan says: “Disk input is untrusted: correct hashes alone do not authenticate emitted code. Validate/regenerate templates”. Useful disk hits must avoid full decode/re-emission, but source-byte/build/CPU/checksum agreement alone does not satisfy this native-payload trust contract. The compact-cache review rejected same-directory HMAC/key-file theatre and used an explicit same-UID trust boundary with checksums. GAP: identify the existing admission/template-validation mechanism that permits useful native-payload acceptance under the unchanged specification; any relaxation remains an open conflict, not an assumed approval. Do not present regeneration as a useful disk hit or invent a new security layer.

Branch `ps5-launch`, HEAD `86da869`. The runner protocol, worker, translator and zygote consumers were restored to `ae1613b`; W1 patches 0190–0193 and `ext_objects.c` were removed. This restoration preserves working contracts, not a passing Ubuntu or compliant cache implementation. W0 remained FAIL. No builds, tests, probes, console or VM operations were performed for this cleanup.

Sources of authority and current facts: [user rules](local://REPO_RULES.md), [decision history](local://DECISION_HISTORY.md), and [cache history](agent://HistCache-3). Earlier physical source-line references were against `b03cb36` and are removed rather than presented as HEAD coordinates.

**Rule for this plan.** Fix caching and 16 KiB page handling within the restored design. Preserve Linux `mm`/PTE authority, lifecycle fixes, the early zygote/pool route and the working runner protocol. Do not introduce native runner fork, host-owned private COW, guest ELF edits, launcher work, kernel-memory writes, instruction emulation, memory-access translation/guards, ptrace/debugger-based runtime mechanisms or dependence on intercepted BSD faults/signals. This is not a blanket ban on debugging tools; this assignment authorizes no debugger or console action. The translator's permitted work is syscall handling and 16 KiB↔4 KiB page maps. Host-internal demand paging and the user-approved whole-VMA **copy fallback** remain available; neither authorizes eager whole-VMA population generally or a memory-model replacement.

Abbreviations:
- TW = `host/freebsd/translation_worker.c`
- TH = `host/freebsd/translation.h`
- DS = `host/freebsd/translation_dispatch.S`
- TE = `host/freebsd/translation_emit.c`
- XD = `host/freebsd/x86_decoder.c`
- RTR = `host/freebsd/runner_translator.c`
- RT = `host/freebsd/runner_trampoline.c`
- W = `host/freebsd/worker.c`
- WP = `src/lkl/worker_process.c`
- GF = `GUARD_FREE_MIXED_PLAN.md` (proposal, not authority to replace the restored design).

This supersedes the old cache plan's reservation ledger, admission controller and fair-share trimming proposal. Retain the useful existing fixes, including notifier classification, full-storage flush/retry, smaller unused supervisor code storage and lifecycle ownership repairs. They are partial fixes, not completed cache acceptance.

---

## 0. Summary

**What is wrong at HEAD:**
- Separate translator state per LWP duplicates stacks, scratch, tables and installations.
- Historical-block scans and incomplete indexing make lookup/invalidation needlessly expensive.
- The old format-10 record-file path cannot open in the runner, and its untrusted load path re-emits records elsewhere.
- No completed shared cross-worker/disk store is used by PS5 workers.
- Append-only code/storage growth is not useful bounded eviction.
- The combined ≤500,000-byte preallocation-waste requirement is not established at HEAD.

**Required result:** one small process translation domain shared by its threads; hash lookup and indexed invalidation; demand-zero storage; prior-art eviction; one reusable data cache shared across **all workers**, persisted to disk and actually loaded. Worker-owned JIT execution storage is distinct from the shared cache data. Do not drop the cache after a failed acceptance criterion.

**Migration:** §4 describes current-stage-only implementation slices, not a baseline/probe campaign. The combined cap applies to every implementation stage, not a later wave. Protocol-delivery and budget gaps below must not be silently filled with W1 interfaces.

---

## 1. Current code (facts)

### 1.1 Lookup

The restored translator has a hashed dispatcher table but translator-side paths still include historical-block, staged-publication, island and cache scans. Invalidation lacks a complete guest-page→block migration. Guard protected/shared/resident-range scans are known banned memory-access machinery, not cache optimizations to retain or make lean.

### 1.2 Record cache, page-image cache, source caches

Old source/record/page-image caches remain. Records contain emitted bytes, recovery maps and relocation information; trusted in-memory hits can relocate without re-emission. Page-image admission lacks useful full-cache eviction. Separate LWP translators still repeat installation work even when reusable data exists. A cached record is not an installed dispatch entry.

### 1.3 The persistent record file is dead in the PS5 runner

The old format-10 file is gated by configuration; runner `rt_config` and `rt_stream_open` return NULL. Elsewhere disk-loaded records are marked untrusted and decoded/emitted again before reuse. This is not actual useful PS5 persistence.

A **different**, useful compact image/profile backend exists on `cache-impl`; its `translation_cache.c/.h` are absent here. Historical FreeBSD runs had 66 disk hits, zero qualified decode/emits and two first-exec discovery stops. Those results establish prior implementation work to reuse, not PS5 integration or full warm-PID1 speed acceptance.

### 1.4 Per-thread translators and storage

The restored runner retains separate `rt_slots[].worker`, 256 KiB translator stacks, substantial scratch/decoder/table allocations, MiB cache bounds, 16 MiB heap grants and private code islands. W0 stabilization changed the old `b03cb36` growth/recovery behavior; the earlier claim of an uncapped geometric heap at HEAD is not current. The restored structures do not prove combined budget compliance.

Exec reimage, thread retirement, invalidation ownership and partial flush/retry repairs already exist. Preserve their lifecycle ordering while replacing duplicated cache state; do not delete private-range ownership just because an old plan called it obsolete.

### 1.5 PS5 facts that constrain the design

- Executing workers need their own JIT objects/RX-RW aliases. Sharing reusable translation **data** is required; sharing executable JIT descriptors across processes is not the solution. An ordinary shared RX experiment previously took the console offline; never repeat it.
- Untouched native reservations can consume the sparse mapping budget. Demand-zero is not proof that a large reservation is free.
- Production non-CLONE_VM creation uses the existing pool/zygote route. Dormant raw-fork plumbing in the restored baseline must not be activated.
- Control ABI 31, the old pin/projection/descriptor protocol, and gated local/supervisor translator routes remain. W1 object/exec-range interfaces are not current.
- Existing cooperative pause and per-`mm` revocation boundaries remain authoritative. No intercepted BSD fault/signal is available as a correctness mechanism.

---

## 2. Prior art (upstream source read in the original review, 2026-10-22)

The following are sources for mechanisms, not approval to copy their allocation sizes, signal paths or host process models. Original reports: `agent://JitCachePlan2.PriorArtQemuDrValgrind` and `agent://JitCachePlan2.PriorArtFexBoxRosetta`.

### 2.1 QEMU TCG v10.0.0

[QEMU source](https://github.com/qemu/qemu/tree/v10.0.0): QHT hashed lookup, page/block invalidation indexing, safe exclusive full flush and table retirement are applicable patterns. Its large user-mode buffer and per-vCPU jump cache are not this project's budgets. Do not copy instruction emulation or fault mechanisms.

### 2.2 DynamoRIO

[DynamoRIO source](https://github.com/DynamoRIO/dynamorio): shared open-addressed tables, safe growth, incrementally committed cache units, whole-unit flushing, validated persistent identity and temp-then-rename publication. Persistent relocation was not implemented in the inspected path; use existing local relocations rather than claiming otherwise.

### 2.3 Valgrind

[Valgrind source](https://sourceware.org/git/?p=valgrind.git): lazy sectors, coarse FIFO recycling, per-sector metadata and process-wide lookup avoid per-thread duplication. Its fixed table sizes are not approved overhead here.

### 2.4 FEX-Emu

[FEX source](https://github.com/FEX-Emu/FEX): shared CodeBuffer metadata, page→block indexing, content-authenticated disk records, relocation/copy into local execution storage and Fossilize append locking. Do not copy huge thread-local tables or SIGSEGV-driven code finalization.

### 2.5 box64

[box64 source](https://github.com/ptitSeb/box64): process-wide lookup, version/content validation, relocation, atomic disk publication and bounded oldest-first disk pruning. These are evidence for reuse/eviction, not new guest semantics.

### 2.6 Rosetta 2 (public reverse engineering)

[Project Champollion](https://ffri.github.io/ProjectChampollion/part1/): one cache owner, content identity and atomic persistent publication. Its daemon/FD architecture does not authorize changing the PS5 runner protocol.

### 2.7 cdb

[cdb format](https://cr.yp.to/cdb/cdb.txt): immutable hashed data with bounded read-based lookup and rename publication. A candidate on-disk index, not a reason to invent a second cache stack before reviewing the useful `cache-impl` backend.

### 2.8 Lessons

Share translator state within a process; share reusable data across workers; authenticate live guest bytes and effective emission identity; relocate validated hits instead of re-emitting; evict coarse units at safe points. Keep learned roots until capacity pressure, not arbitrary exec-count expiry: successful preinstallation removes rediscovery and therefore rediscovery absence is not absence of demand.

---

## 3. Design

### 3.1 One domain per process; a hash map for every lookup

Keep one decoder, translator lock, scratch, stack, dispatch hash table, metadata and guest-page→block index per process. Threads use existing per-LWP architectural/control state; no per-thread translator cache, stack or island. Translation remains worker-local; no supervisor translation IPC is added as a cache mechanism.

GAP: shared translation-entry/stack ownership is not yet specified. A missing LWP must relinquish all shared stack frames, decoder and scratch ownership before a supervisor wait allows another LWP to translate; merely unlocking leaves live frames vulnerable. Required continuation state must fit tiny existing per-LWP state, or a source-backed alternative must meet the same constraints. Keep per-LWP FS/GS, register/context and resume ownership distinct from shared cache state. This contract blocks S2; neither a dedicated translator thread nor holding a translator lock through IPC is authorized.

Use existing hash-table conventions with prior-art growth/deletion/publication. Index invalidation by authoritative guest 4 KiB page and intersecting block extent; maintain sector-local block lists for recycling. Retired bytes remain unreachable until safe reclamation. Remove historical-block scans, staged-batch scans and redundant source/image/record layers only as their replacement becomes functional.

**Code-content coherence.** Installation-time byte matching and projection invalidation are different obligations. Guest RWX writes, Linux syscall/uaccess writers, dual RW/RX aliases and another mm's MAP_SHARED writer can change source bytes without changing PTE identity or permissions. GAP: no complete compliant continuing-coherence mechanism is established for installed/currently executing translations. Specify authoritative write detection, backing-alias indexing across mms, invalidation and execution/publication ordering before claiming correctness. Preserve the fixed specification's write-then-execute qualification and rejection of unqualified SMC/W+X/shared-writable executable aliases; do not silently reject previously required semantics or claim map-driven retirement alone solves writes. Memory-store guards and intercepted faults are not available solutions.

GAP: exact entry representation, empty-key handling, growth/shrink bounds and simultaneous old/new table slack must fit the **combined** cap. The former unconditional 1024-entry/doubling recipe did not prove that. Do not treat capacity slack proportional to live entries as exempt waste.

### 3.2 Shared cross-worker store

One supervisor-owned reusable translation-data store serves every worker. Workers authenticate source content, install relocatable records into their own JIT storage and publish local dispatch entries. Do not share executable objects or replace Linux memory ownership.

Prefer bounded read-based hash access where it avoids per-worker mapping charges. Review and reuse the compact image/profile implementation before adding cdb/base/delta/journal layers. Key source windows and block/root coverage by authoritative bytes plus decode/emission identity; file identity and profile hints alone never authorize reuse. Preserve exact source coverage, relocation coordinates, checksum/length validation and immutable unions when new demanded roots are learned. Do not assume a 256-instruction block necessarily fits an 8 KiB window: coverage must follow actual decoder bounds and all bytes read.

GAP: the old plan's fixed fds 9–11, new zygote mask bits, larger descriptor packing limit and REIMAGE refresh messages **changed the working protocol**. They are removed. A concrete existing-contract-compatible access path for all workers must be identified from the restored implementation/prior art before implementation; no protocol extension or supervisor per-block translation fallback is authorized to hide this gap.

### 3.3 On-disk persistent store

Persist the same useful reusable data and actually load it on later payload starts. Missing/corrupt/stale records are misses, never fake hits; validated matching records are relocated/installed without decode/emission. Preserve bounded storage, concurrency ownership and atomic publication from the reviewed cache implementation. Do not eagerly read the entire store into each worker.

Namespace identity must derive from built translator/decoder/emitter dependencies and effective CPU features, not a hand-maintained source list. Normalize scheduling-dependent CPUID identity. Match live bytes exactly under the reviewed cache authority; a noncryptographic hash alone is not exact-byte equality. Reject truncated or inconsistent records without discarding unrelated valid entries unnecessarily.

GAP: emitted-payload trust/admission must be reconciled with the fixed untrusted-disk/template contract recorded at the top. Exact source matching authenticates the source, not arbitrary persisted native instructions. Reuse the reviewed compact backend's admission/validation work where compatible; do not declare its trust boundary equivalent to the unchanged spec without establishing that reconciliation.

Bound resident store/index/merge buffers and disk storage using prior-art eviction. Retain demanded profile roots until capacity pressure; do not restore the broken 32-exec expiry. Do not add per-block execution instrumentation to renew them. The former custom three-file fold policy, arbitrary merge thresholds, universal 80%/90% ratios and claims that every exec must hit are removed: those were agent choices, not user requirements or justified acceptance criteria.

Acceptance evidence must distinguish disk reads, validated hits, local installations, bytes read, rejects and decode/emits. A writer-only file or a header-open counter is not persistence. In-boot reuse and cross-payload disk reuse are separate requirements; neither is deferred out of the completed cache deliverable.

### 3.4 Code storage with demand-zero backing

Use small demand-zero backing/commit increments and worker-owned JIT aliases, following DynamoRIO's incremental units and existing Linux-owned reservation rules. Untouched native VA charges, object count, RX/RW aliases and tails all count in resource accounting. No speculative large fixed reservation or eager whole-VMA population.

GAP: the prior 4 MiB Linux-only sector/16 KiB JIT-object-per-step recipe was not established as compatible with the restored reservation/control contract or platform object limits. Preserve the incremental-storage goal without asserting that implementation or proposing a new console probe. No automatic enlargement to 64 KiB: the previous claimed extra 96 KiB would exceed the old plan's own budget margin.

### 3.5 Eviction and reuse

Use coarse sector/unit FIFO recycling from Valgrind/DynamoRIO with the existing safe full-flush fallback from QEMU. A guest-page index and unit-local block lists identify precisely what to retire. Reclamation must never free code referenced by a live architectural continuation.

Use existing cooperative pause/state-recovery and per-`mm` invalidation ownership. Preserve lock ordering: translator locks cannot span supervisor waits, and cache-local reclamation must not become a global Linux projection barrier. Do not replace working pause protocol with an invented quiesce epoch. GAP: the exact safe reclamation transaction for a shared process domain needs reconciliation with restored continuation/pin lifetimes before code is freed. Existing guarded continuations are an outstanding removal dependency, not an approved steady-state guard design.

On exhaustion, recycle/flush and retry where safe; propagate real failure when no safe allocation is possible. Do not promise that arbitrary ENOMEM can never fail, poison or terminate, nor suppress a correctness failure to make a quota pass. Reuse after eviction comes from the shared data store when a matching record exists; an evicted unpublished/missing record may legitimately need translation.

### 3.6 Threads, fork, exec

Threads and CLONE_VM members share process cache state while retaining their existing Linux/native lifecycle semantics. Preserve the exact vfork ownership rules; do not merge domains based on a casual label alone.

Fork keeps the fresh pool runner selected by LKL and the early zygote. Reuse translation **data** through the shared store, not native runner fork or inherited host COW. Exec preserves the established REIMAGE lifecycle, invalidates old image installations and reuses compatible shared records. Do not change descriptor delivery, image memory authority or the runner protocol to refresh cache state.

### 3.7 Per-process and per-thread budget

The user cap is **500,000 bytes combined preallocation waste per process across all systems, at every stage**. Tiny per-thread overhead counts too. Demand-zero does not exempt charged reservations. Roughly 12 KiB page-rounding waste is the ideal, not an extra allowance per subsystem.

The old ≤466 KiB cache-only estimate is withdrawn: it omitted other memory/control overhead, unmeasured decoder allocation, capacity slack and transient buffers. The combined plans previously exceeded the cap. No replacement numeric claim is made without complete accounting.

Charge translator stack/scratch; decoder allocations; tables and page-index slack; old/new growth copies; code tails and aliases; heap fragmentation; store read/journal buffers; control/descriptor/native mapping overhead; per-thread rounding; and overlapping transition state. Count live data separately, without relabelling unused preallocation as live. Supervisor-wide shared storage is separately bounded, not multiplied into private per-worker caches.

GAP: a complete source-derived combined budget and allocation layout within the cap is missing. The first implementation transition must include its necessary footprint reduction; no accounting-only PS5 wave or temporarily over-budget intermediate runtime is authorized. Accounting is implementation evidence, not a substitute for fixing allocations.

GAP: S0/S1 are **blocked**, not dispatchable compliant slices. An index-only S1 cannot run against the known oversized baseline while shared-domain reductions wait for S2. The common initial accepted transition across execution/memory/cache plans needs exact changes and ownership for per-LWP stack/decoder/scratch/domain duplication, fixed control/descriptor allocations and heap grants, plus complete thread/process/shared/transient attribution. Domain reductions belong to cache/translator work; control/descriptor/heap reductions require their existing runner/memory owners and preserved contracts. Exact reductions and ownership are not yet established here; do not quietly bundle S2 into S1, move memory-first stage boundaries, or waive the cap. This is a cleaned scope/dependency document, not a runnable implementation schedule until that common transition is defined.

### 3.8 Deleted

Delete duplicated per-slot translators/caches, obsolete format-10 persistence, scans, sealing, append-only abandoned growth and related dead state **when their functional replacements land**. Keep every needed caller/lifetime rule until migrated; no blind deletion of `rt_ranges.owners`, slot-retirement fixes or pending invalidation queues.

Each replacement step includes its own obsolete caller/state removal and existing-document updates before acceptance. No dead scaffolding or deferred functionality is left for S7.

Delete software memory-access translation/guards as part of the compatible 16 KiB correction, not optimize them or restore them on a cache miss. Do not bundle translator step-4 removal of supervisor/legacy protocol with current cache work: that stage was not accepted. Preserve the restored transport until the separately gated stage is complete.

Final compliant cache acceptance depends on the compatible guard-free mapping/emitter cutover: its effective emission identity must reject old guarded payloads, and shared/disk records must not reinstall guards. Intermediate cache functionality is partial with respect to the combined requested repair. This dependency does not authorize early deletion of guard-dependent transport or translator step 4. Current cache/page repairs may precede that separately gated cleanup; numbered follow-on references in the translator plan must not make them depend on step 4.

---

## 4. Migration

**Rules for every step:**
- Build the fix, not a new baseline or probe wave. Read existing source, prior-art implementations and collected artifacts first.
- Keep the restored runner/zygote/fork/projection protocol and Linux authority intact. Resolve the explicit design gaps without inventing replacement contracts.
- Every intermediate implementation must satisfy the combined cap; no later-wave exemption.
- Current-stage briefs contain only that stage. Stage N+1 starts after N is complete. Parallel slices within a stage need explicit ownership and preserved interfaces; verification is batched after integration.
- Do not rerun already-run probes or the five gate fixtures, use FreeBSD VMs/local TCG, expose the PS5 to crash risk, raise established limits or re-upload disk images repeatedly. Approved one-time uploads remain one-time. No mandatory canonical restore/overlay policy is invented here.
- Any eventual new PS5 validation must first use existing evidence and obey console safety, established termination protocol and current bounds (Ubuntu 390 s; BusyBox 145 s, with unchanged outer bounds). This document does not authorize a run or experimental capability qualification. Historical PASS is not new HEAD evidence.

| Step | Current-stage change | Completion evidence to review |
|---|---|---|
| **S0** Allocation prerequisite — blocked | GAP: define the common initial accepted transition and exact owner-assigned reductions described in §3.7 before implementation dispatch; no measurement-only console wave | Complete source-derived allocation/dependency solution including all transients; accounting alone does not unblock S1 |
| **S1** Page index + unit-local block lists — blocked pending S0 | Replace historical-block invalidation scans only after the common compliant transition is established; preserve invalidation/lifecycle ownership | Exact range/block intersection and backing-alias coherence obligations; no oversized index-only intermediate, collateral sealing or guard extension |
| **S2** One domain per process — ownership contract required | Migrate callers only after shared stack/scratch release and resumable-handoff contract (§3.1) is established, with stage ordering reconciled under S0 | No per-thread cache/translator allocation; distinct per-LWP FS/GS/context; correct fork/vfork/exec/thread retirement and combined cap |
| **S3** Demand-zero storage + eviction | Integrate compatible incremental backing and safe coarse recycle/full flush | Bounded allocation and reachable placement; no dangling recovery/continuation PCs; real failure handling preserved |
| **S4** Hash tables sized to need | Complete lookup/index migration and retire redundant cache layers as replacements become useful | Correct deletion/publication, exact source matching, bounded transient slack; no deliberately cacheless/slower interval awaiting S5 |
| **S5** Shared store within a boot | Implement the identified existing-contract-compatible shared data path for all workers | Actual validated reuse by distinct workers, local JIT installation and avoided decode/emission; no protocol rewrite |
| **S6** Persistence across payload starts | Persist and load useful shared records with bounded eviction, stale/corrupt handling and reconciled template trust | Actual disk-read/hit/install evidence and avoided decode/emits; guard-free identity excludes old guarded payloads; no new crash-prone negative console campaign |
| **S7** Read-only completeness review | Review the caller/state removals and documentation already completed within each replacement step; no deferred implementation or cleanup wave | All required cache functionality, coherence and guard-free dependency criteria met; no unrelated step-4 deletion, launcher/spec change or gate reruns |

These are logical review slices, not permission to ship broken intermediate behavior, exceed the cap, delete required caching before replacement, or begin the next product stage. The complete deliverable includes shared **and** persistent actual loading, continuing code-content coherence and the compatible guard-free emitter/identity. Until the mapping/coherence/trust/store-access and initial-transition GAPs close, this document is not an executable combined repair plan; functioning intermediate caches remain partial.

---

## 5. Unverified items ([INFERENCE])

- Existing-contract-compatible cross-worker store access remains a GAP; no new fixed FDs/zygote protocol may be assumed.
- Regular-file read/locking assumptions and incremental JIT object limits need existing-evidence/source resolution. Do not schedule fresh PS5 probes to answer them or infer safety from checksum counters.
- Exact content coverage, built-object/CPU namespace identity and relocation compatibility must be taken from the reviewed implementation, not the old plan's unproven window/hash shortcuts.
- Reclamation under existing continuation/pause ownership and combined transient allocation accounting remain explicit GAPs.
- GAP: shared stack/scratch translation-entry handoff across supervisor waits is separate from reclamation and must be closed before S2.
- GAP: continuing source-content coherence for guest/kernel writers and writable aliases across mms, including currently executing translations, is not solved by installation byte checks or projection invalidation.
- GAP: useful persisted-native-template admission under the fixed untrusted-disk contract remains unreconciled.
- GAP: the common initial allocation transition and its exact cross-plan ownership remain unresolved; S0/S1 are blocked, not merely waiting for measurement.
- Full guard-free 16 KiB correctness is unresolved alongside the fixed-plan conflicts at the top. A cache success cannot qualify that mapping solution.
- Historical compact-cache first-exec improvements do not establish PS5 warm-PID1 speedup, Ubuntu acceptance or full desktop completion. No such claim is made here.
