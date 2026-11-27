# Translator in the worker: plan

Plan cleanup against HEAD `86da869`. The runner/worker/translator and matching projection consumers were restored to `ae1613b`; W1 patches 0190–0193 and `ext_objects.c` were removed. This is not a W1 continuation or a claim that W0 passed. No code, build, test, console or VM work is authorized by this document cleanup.

## Open conflicts for the user

These conflicts are recorded, not resolved by changing `AGENTS.md`, `IMPLEMENTATION_PLAN.md`, fixtures or the working runner protocol.

- **MIXED guards.** `IMPLEMENTATION_PLAN.md` §3 says: “Translated memory guards are the correctness path for `MIXED`” and “Translated guards consult a supervisor-published resident table in worker memory”. The later user instruction is: “A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE”. The restored code still has guards; this plan does not authorize retaining, extending or making them leaner.
- **Permission union.** The same specification says: “They must not be made direct by exposing absent neighbors, taking a permission union, recognizing an ELF layout, or requiring an order-2 allocation.” The user's later scope is: “THE ONLY GODDAMN THINGS YOU ARE ALLOWED TO FUCKING DO BE GODDAMN SYSCALLS AND FUCKING PAGE MAPS”. No actual user approval for permission union was found. Prior-art proposals and Main's union-fixture ruling are not that approval; this plan adopts no union or accessible-hole exception.
- **Fault-driven first touch.** The specification says: “Mapping installs and permission upgrades are lazy: a native worker fault enters Linux, resolves the authoritative PTE, installs that page only in the faulting native vmspace, and resumes.” The user says: “Faults from BSD are not acceptable to rely on. Signals from BSD are not acceptable to rely on”. Host-internal demand paging was approved separately; it is not intercepted-fault delivery and does not resolve Linux/native coherence by itself.
- **Testing platform.** The specification says: “A Linux build machine may produce fixture binaries, but all runtime acceptance tests execute on FreeBSD.” `AGENTS.md` says: “Run only trusted fixtures in the disposable VM”. The later user says: “please don't waste time testing on freebsd we've learned all we can from it”. No FreeBSD VM campaign is planned here.
- **Runner creation.** The specification says: “Prefer `posix_spawn` for runner creation, or a separately created single-threaded spawner if needed.” The PS5 user decision is: “The zygote route was never up for alteration or debate”. The PS5 route remains the established pre-LKL zygote/pool, not spawn/exec or native runner fork.

The immediate task is to fix caching and 16 KiB page handling within the restored design. The translator's scope is syscall interception and 16 KiB↔4 KiB page handling, not memory-access translation or ordinary-instruction emulation. Linux remains authoritative for syscalls, memory, lifecycle and guest signals. Translation must run in workers, without supervisor↔worker IPC for translation itself.

This is a Linux execution system, not a sandbox. No per-memory-operand integrity checks or new security layer are part of the plan.

**Abbreviations.** W = `host/freebsd/worker.c`; TW = `translation_worker.c`; TE = `translation_emit.c`; DS = `translation_dispatch.S`; XD = `x86_decoder.c`; RT = `runner_trampoline.c`; CP = `control_page.c`; PM = `projection_model.h`; WP = `src/lkl/worker_process.c`. Historical source line numbers below the old plan's base have been removed rather than presented as HEAD locations.

**Evidence basis.** `local://REPO_RULES.md`, `local://DECISION_HISTORY.md`, the seven decision-history reports, `AGENTS.md`, and `IMPLEMENTATION_PLAN.md` at HEAD. All run results below are historical; this cleanup exercises no verification.

---

## 0. Summary

- **Today at HEAD.** Steps 1–3 exist, with runner-local translation behind `RUNNER_LOCAL_TRANSLATION` (Makefile default 0). Supervisor translation, DISCOVERY, CODE_MAP and COPY_IN/COPY_OUT machinery remain. Control ABI 31 and the pre-W1 projection/pin/descriptor contracts are restored. Step 4 never passed acceptance.
- **Working contracts to preserve.** Early zygote/pool child creation, Linux `mm` and COW authority, the working runner protocol, umtx control waiting, native relocation/decoder fixes, freestanding translator callbacks and accumulated lifecycle fixes.
- **Outstanding violations are not approved by rollback.** Software guards, per-LWP translator/cache duplication, large fixed allocations and missing useful PS5 shared/disk loading remain.
- **Target.** Worker-local translation using native guest instructions; one small process-wide translation domain rather than a cache per thread; one reusable hashed data cache shared across all workers, persisted and actually loaded, with demand-zero backing, bounded footprint and prior-art eviction/invalidation. Executable JIT installations remain worker-owned.
- **No redesign of fork, runner transport or Linux memory ownership.** No ptrace/debugger runtime, intercepted BSD faults/signals, kernel-memory writes, guest ELF edits, launcher work or eager whole-VMA population. The explicitly approved whole-VMA **copy fallback** remains available; it is not a native-object ownership cutover.
- **Budget applies immediately.** Combined preallocation waste across every subsystem is at most 500 KB per process at every implementation stage, including thread state and instruction cache. No later-wave exemption.
- **Migration is staged.** Existing steps are recorded as existing, not rebuilt or re-probed. Step N+1 is not dispatched with step N. Remaining gaps below are not permission to replace working contracts.

---

## 1. Where the requests came from (historical evidence)

### 1.1 Counts

These are older measurements motivating the move, not HEAD baselines to rerun.

| Historical run | Observation | Boundary |
|---|---|---|
| `20261022T113041Z`, python3 worker 2208 | 512,949 requests: 239,110 COPY_IN, 211,933 COPY_OUT; 443,895 publications | Supervisor-translation-era workload, not current local-mode cost |
| Same whole run | 12,798,076 requests; 7,899,792 COPY_IN and 3,219,675 COPY_OUT | Across 363 request records |
| `20261022T023533Z` | 505,366 requests / 2,638 Linux calls = 191.6 requests/call | Earlier profile configuration |
| Actual flag-on `4560c23` lineage | Five short console gates passed | Does not establish Ubuntu acceptance or step 4 |
| Later step-3 fixes | Roughly 1.02–1.03 requests/call in reported bounded Ubuntu runs | Not a matched comparison with the first profile |

The old per-worker 80 MiB code storage and MiB-scale metadata explain allocation pressure; they are not approved budgets. Earlier apparent flag-on runs whose container wrapper dropped the environment flag do not qualify runner-local translation.

### 1.2 Mechanism (historical, with HEAD distinction)

Supervisor translation used remote fetch, context/record reads, code/table installation and invalidation writes. COPY_IN batching degraded to individual writes for code. Repeated discovery/resume cycles serialized translation through the supervisor event owner.

Runner-local mode moves decode/emission, stop recovery, fetch checks and dispatch resolution into the runner. The flag-off supervisor machinery remains in HEAD; it must not be falsely described as deleted. Existing partial notifier and full-flush fixes do not amount to a complete cache lifecycle.

### 1.3 What already exists in the runner

- Translator text is inherited through the pre-initialization zygote; moving work is not permission to fork an active LKL instance.
- Worker-owned JIT RX/RW aliases and projection execution already exist.
- Freestanding host callbacks, full xstate handling and runner-local translation exist behind the flag.
- The restored descriptor/native-MIXED aliases and guards explain current behavior, not the permitted final memory design. Removing guards must not discard Linux authority, exact invalidation or safe retirement.
- **GAP:** steps 1–3 are implemented but still carry oversized reservations/per-slot state. Existing code has no complete accounting proving the immediate aggregate 500 KB waste cap.
- **GAP:** VSIB gather/scatter decoder admission still uses a fault-driven memory category. `dd19c3f` established native decoding/encoding and historical AVX2 execution, not signal-free PS5 fork-child recovery; unsupported AVX512 execution was skipped. Preserve the native decoder progress without claiming this integration is qualified.

---

## 2. Target architecture

### 2.1 Shape

The missing LWP translates locally and installs into its runner's JIT storage. LKL continues to own syscall execution, Linux VM decisions and lifecycle. Existing control/projection contracts realize those decisions; no W1 object/exec-range protocol is assumed.

A shared cache supplies reusable immutable translation **data**, not a shared executable mapping. Hits must avoid decode/emission after validating the proper source/build/CPU identity. Local relocation and JIT installation are distinct from a cache miss.

### 2.2 Where translation runs: inline on the missing LWP

Reuse the implemented runner-local park path and freestanding runtime. Raw `thr_new` LWPs have no libc TLS and guest FS may be active. Preserve callback allocation/locking, stack-protector restrictions, architectural xstate recovery and safe lock ordering. Never hold a translator lock across a supervisor round trip or park in a way that deadlocks per-mm revocation.

No dedicated translator thread is needed. The inherited 256 KiB stack and large scratch structures are existing costs, not a new allocation prescription.

**GAP:** a compliant fixed-overhead stack/scratch/table allocation within the combined cap has not been established. Merely calling large reservations demand-zero does not prove PS5 sparse-mapping or waste compliance.

### 2.3 Fetch from the native projection

Preserve the implemented local fetch permission/coherence checks while removing ordinary guest memory-access translation. Checking source bytes before translation is not a software guard inserted around guest loads/stores. Linux execute metadata and mapping generations remain authoritative; original guest source pages are not executed unchecked.

No native read may be attempted on an inaccessible range in expectation of catching a BSD fault or signal. An explicit translator fetch-denial event is different from delivered BSD faults; the existing protocol remains unchanged.

**GAP:** complete guard-free 16 KiB↔4 KiB mapping behavior for arbitrary holes, differing permissions, backing aliases and COW remains unresolved under the specification conflicts above. Do not replace this gap with permission union, alias rewriting of every memory operand, native-object authority or eager population. The approved host-internal demand-paging and whole-VMA copy fallback decisions must be reconciled with Linux authority, not treated as a ready implementation.

**GAP: VSIB partial completion.** The restored `x86_decoder.c` classifies gather/scatter families as `fault_driven_memory_instruction`, assumes native first-touch faults can resume completed lanes, and omits ordinary memory-footprint collection for them. The mapping solution must cover supported enabled instructions and preserve their architectural partial-completion/recovery semantics without delivered BSD faults/signals, vector emulation or memory guards. Historical host tests do not settle PS5 admission. Do not repeat decoder enumeration or schedule a capability probe to rediscover this known gap.

### 2.4 Emission into the runner's own islands

Use the existing worker-owned RX/RW JIT alias mechanism and Linux-owned reservation service through the existing ISLAND contract. Preserve native far-RIP relocation and guest-PC recovery. Do not introduce a new event, ABI bump or spawn-fd change for mechanisms already implemented.

Island/storage bounds are not preallocation targets. Growth, reclamation and reservation size must satisfy the combined waste and PS5 mapping constraints from the first changed stage. No shared executable-object experiment is authorized.

### 2.5 RESUME and local resolution

Reuse implemented flag-on guest-state recovery and local continuation/table resolution. Keep Linux signal selection and `rt_sigreturn` semantics; these do not imply reliance on native BSD signal delivery. Preserve flag-off behavior until an accepted cutover exists.

No new RESUME kind or removal of control fields is planned. Guarded shared continuations describe an existing banned memory-access path to remove with the mapping fix, not a final feature to optimize.

### 2.6 Stops: architectural state

Keep precise guest registers/PCs at syscall, pause and existing explicit stop boundaries, including partially completed native relocation sequences. Ordinary guest instructions execute natively; the supervisor must not compute their results or emulate CALL/RET, MOV, REP or atomics.

Remove memory-access guards and their PRE/POST/scratch-access dependencies as part of the compliant mapping replacement, not by silently ignoring an event or deleting recovery needed by a still-live path. Do not extend the BT* guard fix or make the existing per-access machinery leaner.

### 2.7 Invalidation driven by Linux projection decisions

Preserve per-mm synchronous revocation, precise backing/mapping changes, publication ordering and existing stop ownership. Use the cache plan's hashed dispatch and guest-page index rather than scanning historical blocks or invalidating unrelated island-page neighbors. No live continuation/link may reference reclaimed storage.

Do not introduce W1 interfaces or change the established projection protocol. Do not assert that leaving retired bytes RX alone makes all continuations safe. Exec/reset, flush and storage reuse require the existing lifecycle ownership to remain coherent.

### 2.8 What the supervisor still does

One LKL instance owns Linux syscalls, memory, fork/exec/wait, signals and lifecycle. The supervisor retains the established runner/pool and mapping services. It does not perform decode/emission for the completed worker-local route. At HEAD the flag-off translator remains; removing it is gated separately (§7).

---

## 3. Where each piece lives

| Piece | HEAD | Required direction within fixed contracts |
|---|---|---|
| Decoder/emitter/recovery | Freestanding core, runner-local flag plus supervisor path | Worker-local, native semantics, no duplicate re-emission on validated cache hits |
| Dispatch/domain/metadata | Separate per-LWP translator state | One bounded domain per process, tiny per-LWP context; indexed lookup/invalidation |
| Reusable records/images | Old local/global layers, partial hashing/LRU; no useful PS5 disk load | One shared cross-worker data cache, hash lookup, prior-art matching/eviction, disk persistence and actual loading |
| Executable islands | Worker-owned JIT RX/RW views | Keep ownership and safe local installation; no cross-worker executable sharing |
| Projection/fetch view | Restored ABI-31 descriptors/pins and local fetch | Preserve protocol/Linux authority; guard-free mapping requirement remains a gap |
| Invalidation | Partial fixes/full-flush path; incomplete universal indexing | Precise guest-page/backing indexed retirement and safe bounded reuse |
| Reservations/control/spawn | Restored runner protocol and pre-LKL zygote pool | Unchanged; no new fds, raw-runner-fork activation or W1 interface assumptions |
| Diagnostics | Existing shared counters/failure reporting | Reuse; no new measurement/probe subsystem |

Do not delete persistence as part of moving translation. The old format-10 runner hooks return NULL for configuration/file opening, and elsewhere loaded untrusted records are decoded/emitted again. That fails the requirement. The separate `cache-impl` compact store demonstrated real disk hits historically, but its source/backend is not integrated into this PS5 HEAD. Reuse its established lessons rather than inventing another unqualified store.

---

## 4. Integrity of translator state (not a security boundary)

Keep normal Linux uaccess authority and existing JIT RX/RW separation. A Linux guest pointer is not a supervisor pointer. No per-memory-operand protected-range guard, guest-access emulation, ptrace or debugger runtime is retained as an integrity measure. No extra checksum/hash scheme is invented here; use the cache plan's prior-art source/build/CPU matching and corruption handling.

The platform's worker-private JIT constraint does not prevent sharing translation data or loading it from disk. It does not justify dropping either requirement.

---

## 5. PS5 constraints

| Constraint | Required treatment |
|---|---|
| Combined preallocation waste ≤500 KB/process | Applies now and at every stage, across memory/cache/control/stacks/thread overhead; no MiB chunk allowance or deferred enforcement |
| Small instruction cache/thread overhead | Share process domain; hash lookup; demand-zero and bounded eviction from prior art; no cache per thread |
| Sparse/shared mapping pressure | Distinguish VA reservation, committed bytes, physical reuse, per-mapping charge and actual waste using existing evidence; no invented final budget |
| Static image/address constraints | No new large BSS arena; preserve existing image/loader correctness fixes |
| Thread limits | Inline translation adds no translator LWP; existing slot geometry is not proof of scalable process capacity |
| Zygote/fork | Preserve pre-LKL zygote and production pool claim; dormant raw-fork plumbing is not permission to activate it |
| Native JIT | Keep process-owned RX/RW aliases, bounded local installation and safe retirement |
| No intercepted BSD faults/signals | Use neither as runtime transport; approved host-internal demand paging is distinct |

**GAP:** no complete HEAD accounting proves combined compliance. A theoretical cache-only budget, lazy allocation claim, or lower supervisor RSS cannot close this gap.

---

## 6. Interaction with existing pieces

- **16 KiB/native MIXED.** Current descriptors, aliases, resident checks and scratch protocol are historical implementation facts. No proposed guard-free fix may retain per-access address checks/redirection under a different name. Keep the strict/no-union conflict explicit rather than weakening permissions or fixtures.
- **Linux memory.** The Linux `mm`, canonical backing, COW and uaccess remain authoritative. Do not substitute runner-private host COW or host objects as Linux memory ownership. Approved copy fallback is not eager whole-VMA population and does not imply either substitution.
- **Pause/revocation.** Preserve per-mm barriers, fast-resume exclusion, precise recovered registers and lifetime/lock ordering. No global stop protocol or new runner-local protocol is invented here.
- **Fork.** Non-CLONE_VM children use the established zygote/pool route. Reuse cache data through the shared store, not inherited live-runner state. CLONE_VM/thread reuse must preserve Linux identity and existing image ownership.
- **Exec/retirement.** Preserve exec-in-place, VM_DONTCOPY reservations, last-mm release, pin ownership, dual reap/EXIT reclamation, private-range heirs and native-death cleanup. Cache/domain reset must not undo these fixes.
- **Flush/eviction.** Follow the prior-art cache lifecycle; no reclaim while referenced by a live LWP, link or recovery continuation. Existing full flush is a partial recovery mechanism, not evidence that sector eviction is implemented.
- **Self-modifying code.** Delete the proposed translated-bit/write-mask/software-store-miss design: it is another memory guard. **GAP:** complete alias-aware SMC invalidation within allowed mechanisms is not established. Preserve the specification's existing admission limits; do not silently claim arbitrary W+X/JIT/shared writable alias support or invent fault-driven detection.

---

## 7. Migration plan

**Rules for every remaining step.** This is not a new baseline/probe campaign. Review existing artifacts; do not rerun probes or already-run gate fixtures, use FreeBSD VMs, raise time bounds or expose the PS5 to experimental/crash risk. No image overlay policy or recurring full-image upload; the approved one-time uploads are not repeat permission. Existing Ubuntu 390-second and BusyBox 145-second runtime limits and established outer bounds are ceilings, not user-authored exceptions to short runs. Any later qualification is Main's bounded, reviewed, batched responsibility, not an instruction to execute it during this cleanup. Use established process termination/console ownership protocol.

**Ordering and dispatch boundary.** Steps 1–4 below describe the historical translator migration and its deferred cleanup, not an enclosing sequence for the current cache/page repair. Required cache/domain/mapping repairs proceed within the stage order in `EXECUTION_PLAN.md` and `JIT_CACHE_PLAN.md`; they do not depend on translator step 4. No competing translator steps 5–7 are defined.

**GAP: first legal transition.** No complete allocation/dependency solution establishes a first accepted change that meets the immediate combined cap while preserving stage boundaries and restored contracts. The process-domain reduction cannot silently be folded into an earlier cache/index or memory step, nor can its later placement waive the cap. Exact process/thread/transient/shared allocation changes and their dependencies must be reconciled in the common execution order before dispatch. Until then this is a constrained cleanup/status plan, not a runnable combined implementation sequence.

### Step 1: per-process page view (DIRECT + X in the descriptor table)

**Existing at HEAD.** Shared DIRECT/X page-view work landed; the fixed 1 MiB descriptor reservation and capacity/resident overflow behavior mean the original planned growth/list deletion was not fully achieved. Do not rebuild or re-probe it as a new step. Retaining memory-operand descriptor guards is not the target.

**GAP:** budget-compliant metadata and the guard-free mapping conflict are unresolved (§§2.3, 5).

### Step 2: translator core is freestanding behind the host vtable (behavior-neutral)

**Existing at HEAD.** `2478645` introduced runtime callbacks, Capstone allocator routing, removal of the large shared decoder cache and the translator-symbol check. Preserve it; no new freestanding rewrite or gate reruns. Historical results did not qualify every dependency as libc-free.

### Step 3: core cutover — translator runs in the runner

**Existing behind `RUNNER_LOCAL_TRANSLATION`.** Actual flag-on success begins in the `4560c23` lineage, followed by lifetime, unmap batching, invalidation concurrency, cache-size and fresh-slot fixes. Keep the flag and working supervisor path until an accepted replacement exists. Earlier flag-off runs are not acceptance.

**Not accepted end to end.** Ubuntu never reached the required multi-user.target, actual SSH/PTY and orderly shutdown within bounds. W0 was FAIL, not a green baseline. Current guards, oversized allocations and missing shared/disk cache are still requirements to fix in place, not permission to dispatch step 4.

**Required completion behavior and evidence.** The completed cache/page repair must actually use worker-local decode/emission, with the effective build/runtime mode established rather than inferred from a requested environment setting. No supervisor translation fallback or supervisor↔worker translation IPC may remain on that completed route. Retaining the flag-off implementation temporarily is not satisfaction of this exit criterion. This behavior requirement is separate from step-4 source/transport cleanup: it neither requires protocol deletion nor authorizes a gate rerun or new console work.

### Step 4: clean cutover — deferred, not accepted

The original blanket deletion of supervisor translation, DISCOVERY/CODE_MAP/COPY transport, spawn fds and ABI fields is withdrawn. It would alter the just-restored working protocol and conflate cache/page repair with another transport rewrite. Do not delete generic COPY operations needed by other live users, remove persistence, edit the fixed specification or enable W1 interfaces.

**GAP:** exclusive worker translation with removal of only genuinely obsolete supervisor translation callers has not been qualified. Any eventual clean cutover must first satisfy current-stage acceptance and preserve the runner wire/spawn/projection contracts; this document supplies no authority for a protocol deletion. Step 4 cannot be bundled into a step-3 brief.

### Current cache/page repair workstreams (not subsequent translator steps)

These required repairs are independent of the deferred translator step-4 cleanup and may be completed before it. Use the shared execution/cache stage order, one accepted stage at a time; the list below is a scope cross-reference, not a new sequence or permission to bundle stages.

- **Process-wide domain.** Replace per-LWP cache duplication with one bounded process domain and tiny LWP contexts, using the existing lifecycle/quiescence contracts and immediate combined budget. Follow the cache plan's domain stage, subject to the unresolved first-transition prerequisite above.
- **Required shared/disk cache.** One cross-worker reusable hashed data store; persisted on disk and actually loaded into useful validated hits. Demand-zero backing, small fixed footprint, correct prior-art eviction/invalidation and local JIT installation are mandatory, not conditional on a newly measured miss rate. Do not leave disk loading for an unspecified later product or delete the cache when qualification fails. Detailed cache work belongs in `JIT_CACHE_PLAN.md`, under these same fixed contracts.
- **Coherent mapping/SMC integration.** Resolve the mapping/invalidation and VSIB integration gaps without memory guards, ordinary-instruction emulation or fault interception, following the execution and guard-free mapping plans. No native runner fork step remains.

---

## 8. Historical request estimates, not acceptance targets

### 8.1 Profile run `20261022T023533Z`

The original 191.6→approximately 2.2 requests/call estimate assumed retained scratch/PRE/POST traffic after supervisor translation removal. It was an inference for the old design, not measured step-4 performance and not a compliant guard-free target. That target calculation is withdrawn.

### 8.2 python3 worker 2208

The original 513k→55–65k estimate likewise retained software memory-access machinery. Keep the observed 512,949 count only as historical motivation; no future scratch-pair budget or “remaining Native-MIXED optimization” is authorized.

### 8.3 Whole run `113041Z`

The 12.8M observed requests are historical. The predicted 1.8M after cutover is withdrawn: it depended on an unaccepted design and cannot be projected onto HEAD or the final mapping fix.

### 8.4 Time

Local translation removed a measured source of supervisor IPC, but the expected wall-time gain was not proven by the request estimates. Existing pure-user evidence identified approximately 90–580× slowdowns from inserted memory guard/dispatch work even without translation IPC. Fewer requests therefore do not close the task. No new baseline/measurement wave substitutes for implementing the fix.

---

## 9. Main risks

1. **Mistaking rollback for completion.** `86da869` restores working contracts, not guard-free compliance, 500 KB accounting, real disk cache use or Ubuntu acceptance.
2. **Repeating W1.** Native-object authority, host-private COW, native runner fork, protocol/fixture/spec rewrites and activating dormant fork code are out of scope.
3. **Deadlocks/lifetime regressions.** Keep existing lock/CPU ownership, per-mm barriers, continuation recovery and dual native/Linux retirement semantics while changing cache/domain ownership.
4. **First-touch/protection gap.** Host demand-zero does not by itself solve exact Linux 4 KiB semantics on a 16 KiB host. No guard, permission widening or caught-fault workaround is approved here.
5. **Memory accounting.** Per-thread duplication, stacks, descriptors, control mappings, shared-data mappings and sparse reservations all matter; lower RSS alone is not compliance.
6. **Fake cache hits.** Disk files, inherited bytes or records decoded/emitted again do not establish useful shared/disk reuse. Reuse prior-art provenance/matching and the existing useful cache-branch evidence.
7. **Unsafe qualification.** Passing old short gates cannot erase Ubuntu failure; rerunning them or risky probes cannot replace resolving known code/spec gaps. No FreeBSD VM work or longer timeout.

---

## 10. Unverified items and gaps

- **GAP (§2.3):** complete guard-free 16 KiB mapping under fixed Linux authority, exact protection/alias semantics and no intercepted BSD faults remains unresolved; permission union has no user approval.
- **GAP: VSIB (§§1.3, 2.3):** native gather/scatter admission still assumes recoverable native faults; signal-free PS5 integration and architectural partial-completion/recovery remain unresolved.
- **GAP (§§1.3, 2.2, 5):** immediate combined ≤500 KB preallocation-waste accounting and compliant stack/scratch/domain/table allocation are not established. No new measurement campaign is prescribed to defer the fix.
- **GAP: first transition (§7):** no common first accepted allocation/dependency transition reconciles the immediate cap with staged domain/cache/page repairs. Dispatch remains blocked; current repairs do not wait for translator step 4.
- **GAP (§3):** useful cross-worker PS5 disk-cache loading is absent; the old NULL hooks/untrusted re-emission path and separate-branch success do not meet it.
- **GAP (§6):** complete alias-aware SMC invalidation within allowed mechanisms is not established.
- **GAP (§7 step 4):** an accepted exclusive worker-translation cutover preserving the restored protocol is not established; premature blanket deletion is withdrawn.
- Shared mapping charges across N runners remain unproven; no cache-sharing requirement becomes optional on that account.
- Step-4 completion, full Ubuntu acceptance and any claimed wall-time effect of the old projections remain unproven. No new verification was run for this plan cleanup.
