# Guard-free 16K→4K plan

## Open conflicts for the user

This is a plan cleanup, not an implementation or a change to fixed requirements. The conflicts below remain open; neither `AGENTS.md` nor `IMPLEMENTATION_PLAN.md` is changed. No implementation step below authorizes choosing a conflicting branch.

1. **MIXED guards versus the user's ban.** `IMPLEMENTATION_PLAN.md` §3, lines 138–145: “Translated memory guards are the correctness path for `MIXED`.” It requires an explicit `SHARED_POST` after a decoded operation. Lines 349–352 also say: “Translated guards consult a supervisor-published resident table in worker memory”. The later user instruction is: “A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE”. This plan requires removal, not a leaner guard, but cannot treat a replacement as settled while the specification conflict remains.
2. **Permission union and accessible holes have no user approval.** `IMPLEMENTATION_PLAN.md` lines 133–136: “They must not be made direct by exposing absent neighbors, taking a permission union, recognizing an ELF layout, or requiring an order-2 allocation.” The user also said: “why are you rewriting goddamn fixed requirements! reaudit the entire plan … stop throwing shit out you don't fucking understand!” No actual user approval for permission union was found. The earlier version of this plan adopted union permissions and non-faulting holes; Main's later fixture ruling did not authorize either. They are not the target here.
3. **Lazy installs versus signal-free first touch.** `AGENTS.md` says: “The Linux `mm` is authoritative and FreeBSD mappings are its projection. Map installs and permission upgrades are fault-driven and lazy.” The user says: “Faults from BSD are not acceptable to rely on. Signals from BSD are not acceptable to rely on”. The later approval of “ruling 1 (kernel demand paging as the first-touch path)” permits host-internal paging, not delivered fault handling or replacement of Linux ownership. GAP: a compliant connection between Linux-authoritative page state, native map installation and that approved first-touch mechanism is not specified by this plan.
4. **FreeBSD qualification text versus current testing restriction.** `IMPLEMENTATION_PLAN.md` §5 says: “Use FreeBSD 14.4-RELEASE amd64 as the initial source-aligned baseline” and calls for “rerunning the trace probes.” The later user says: “please don't waste time testing on freebsd we've learned all we can from it”. This plan schedules no FreeBSD VM testing and does not rewrite the fixed acceptance text.
5. **Generic spawn preference versus fixed PS5 zygote.** `IMPLEMENTATION_PLAN.md` line 1171 says: “Prefer `posix_spawn` for runner creation, or a separately created single-threaded spawner if needed.” For PS5 the user says: “Use a 'zygote' payload that only forks. The runner is loaded into the forked child by mapping its code RX … Never fork the big supervisor”, and later: “The zygote route was never up for alteration or debate”. The working PS5 route is retained, not replaced under this generic preference.

Sources for exact user quotations and authority: [REPO_RULES](local://REPO_RULES.md), especially A6, A10–11, C38, F53 and its final conflict list; [DECISION_HISTORY](local://DECISION_HISTORY.md) §§1–4. Reporting a conflict is not permission to edit either side.

## The rules

The scope is fixing 16 KiB native handling of 4 KiB Linux pages **within HEAD `86da869`'s restored working design**. The user asked: “I TOLD YOU TO FIX CACHING AND 16KB PAGES NOT FUCKING DESTROY EVERYTHING.”

The translator's two jobs are syscall interception into LKL and 16K→4K page handling. The only allowed mechanisms are syscalls and page maps. Ordinary guest loads, stores, atomics and control instructions execute natively; they do not pass through memory-access translation or an emulation layer.

Preserve:
- one supervisor-owned LKL and authoritative Linux `mm`, PTEs, page contents, uaccess, fork/COW and lifecycle semantics;
- the early pre-LKL zygote, inherited runner/worker pool, active `worker_pool_claim` child route and restored runner/control protocol;
- the existing Linux 4 KiB ABI and unmodified guest ELF files;
- the retained lifetime, projection, invalidation, native relocation and umtx fixes.

Do not introduce:
- software memory guards, per-access descriptor/alias redirection, ordinary-instruction emulation, or a leaner version of these;
- ptrace/debugger runtime mechanisms, delivered BSD faults/signals, PS5 kernel-memory writes, launcher changes or specification rewrites;
- native runner fork, runner-owned private host COW as Linux authority, a host-object replacement for Linux pages, or W1's protocol;
- general eager whole-VMA population. **Exception:** the user approved whole-VMA *copy fallback* (U561); retain that approval without expanding it to unrelated eager commitment;
- probe/baseline waves, unchanged or already-run gate reruns, risky console experiments, FreeBSD VM tests, timeout increases or repeated full-image uploads.

The hard limit is **500,000 bytes of combined pre-allocation waste per process**, across runner, supervisor, LKL, cache and all threads, at every stage. No later-wave exception, slack exclusion invented by this plan, or per-subsystem allowance applies. About 12 KiB of page-rounding waste is the user's ideal, not an exemption from honest accounting.

Caching remains required: hash lookups, a shared cache reused across all workers, actual disk persistence **and loading**, demand-zero storage, prior-art matching/invalidation/eviction, and a small fixed footprint. Share reusable translation data; retain worker-owned executable JIT storage required by PS5. This file does not implement or replace the cache plan.

Historical research: `agent://GuardFreeMixed5.MemAccessPath`, `.NativeMemoryModel`, `.DemandPaging`, `.Layout16K`, `.PreallocBudget`, `agent://PriorArt2`, `agent://PlanVsPriorArt`. Their proposals are research, not user approvals. Current-state corrections come from all seven decision-history reports linked in [DECISION_HISTORY](local://DECISION_HISTORY.md). No new measurements or qualification are claimed here.

## 0. Root cause

At `86da869`, Linux pages and PTEs remain authoritative. Projection deltas largely revoke native mappings; guard/fetch paths explicitly invoke Linux page resolution before native access. Four Linux slots form each native 16 KiB block. Strict DIRECT requires present, aligned, contiguous canonical backing with identical R/W; other valid shapes are MIXED.

The restored memory emitter still inserts guards. Native MIXED aliases/descriptors removed many supervisor transactions but retained per-instruction dispatcher work and residual pin/scratch/PRE/POST handling. Historical pure-user benchmarks measured roughly 492× read and 581× copy slowdowns; these are old results, not measurements of this cleanup or a new HEAD qualification.

The previous conclusion “Linux keeps the VMAs, not the pages” was an architectural replacement, not a caching/page-size fix. It is removed. So are its five native backing classes and native-fork premise. `86da869` removed W1 patches 0190–0193 and `ext_objects.c`, restoring matching `ae1613b` consumers.

**Required fix:** remove memory-access translation and arrange correct native page maps while retaining Linux ownership, the zygote and the runner contract. Approved host-internal demand paging may satisfy first touch without an event delivered to this runtime. That approval does not prove an entire Linux-authoritative map scheme.

**GAP: general MIXED representation.** Arbitrary 4 KiB holes, discontiguous backing and different permissions cannot simply be projected as one exact native 16 KiB page. Prior art does not prove otherwise. This plan does not resolve that gap by silently widening permissions, exposing holes, using guards or replacing the memory model.

## 1. Memory model (sections NativeMemoryModel + DemandPaging)

### Current

- The restored projection model derives EMPTY/DIRECT/MIXED from four independent Linux slots.
- Uaccess and instruction resolution still use Linux page state and the ext-user APIs. Preserve partial-copy and `-EFAULT` semantics.
- Native MIXED uses canonical backing aliases/descriptors for supported accesses and pin/scratch fallback for residual accesses. Both depend on the banned translated guard path.
- Production non-`CLONE_VM` child creation claims a pre-created pool worker. Dormant `RUNNER_REQUEST_FORK`/raw `SYS_fork` plumbing exists in the exact restored baseline; its presence does not mean production forks the runner, and this plan must not activate it.
- **Surviving W1 configuration residue:** `config/lkl-systemd.config:6–12` still says “User memory is host-object backed; Linux must not migrate or swap it” and disables SWAP, COMPACTION, MIGRATION, KSM, TRANSPARENT_HUGEPAGE and USERFAULTFD. The runner rollback did not restore this fragment. `agent://AuditGuardFreePlan` traces it to `c0b7bb6` and records the previous `CONFIG_SWAP=y`; do not describe the current memory-policy configuration as fully restored.

### Prior art

- [UML host TLB synchronization](https://github.com/torvalds/linux/blob/master/arch/um/kernel/tlb.c) demonstrates deriving native map operations from Linux page-table state. It is a mapping precedent, not permission to substitute UML as the runtime.
- [gVisor memory model](https://github.com/google/gvisor/blob/master/pkg/sentry/mm/README.md) explains host objects and internal paging, but has a different memory authority. It is not a drop-in replacement for this project's Linux `mm`.
- [QEMU linux-user mapping](https://github.com/qemu/qemu/blob/master/linux-user/mmap.c), box64, Android and Wine document host-page compromises and copy fallbacks. Their permission unions and ABI rejections are not approved project semantics.
- Gramine resident copying and host `mincore` observations do not authorize a new fork route. File-cache residency is not proof of runner-private COW content or Linux-owned private state.

### Target

**Ownership.** Retain Linux VMAs, PTEs, physical backing, private-file contents and Linux fork/COW authority. Native maps remain a projection. Do not add a second authoritative native-object extent model, raw ext4 image mappings, runner-private uaccess RPCs, or an alternate futex identity model.

**First touch.** Use the approved host-internal demand-zero/paging principle only where it preserves that authority and correct backing. No delivered native fault, signal handler or per-access software test may be the first-touch transport. GAP: the previous plan's approved demand-paging principle has no specified compliant integration with restored Linux projection yet; class A–E/W1 interfaces cannot fill the gap.

**Projection lifecycle.** Retain transactional publication, per-mm synchronization, exact invalidation, synchronous revocation and existing stop/retirement ownership. Do not assume native `mmap`/`mprotect` atomicity removes the Linux revocation barrier. A map must not become usable before its backing, permissions and Linux state agree.

**Code-content coherence.** Map/PTE invalidation and byte-exact cache matching at installation do not establish continuing coherence of installed translations. The target must cover guest writes to translated RWX memory, Linux syscall/uaccess/kernel writes, dual RW/RX views of the same backing and another mm's writable shared alias. Account for currently executing translations, incoming links and invalidation/publication ordering, coordinated with the JIT and worker-translator plans. `PAGE_SIZE_PRIOR_ART.md` §7.2 identifies this as a source-supported inference, not a measured HEAD failure. Preserve the fixed specification's admission/qualification requirements; do not assert that external-user mode already enforces all of them. GAP: no complete code-write detection/coherence mechanism under the allowed syscall/page-map constraints is established. Neither software store guards/descriptor masks nor intercepted faults are available answers.

**Copies.** Preserve the approved whole-VMA copy fallback for otherwise incompatible file mapping layouts, with Linux-owned destination state and correct copy semantics. It is not permission to copy every VMA, remove Linux private pages or inherit runner-owned private mappings. GAP: the removed host-class formulation did not supply a compatible integration or a proved bound for these copies.

**Fork and shared memory.** Keep the working zygote pool and Linux COW, `CLONE_VM`/vfork, shared-memory identity and visibility. Do not use native runner fork, host-private file COW inheritance, or a new resident-block-copy fork implementation. The interrupted ForkZygote adaptation was superseded by rollback, not approved as the new target.

**Other mm operations.** Preserve mmap, mprotect, munmap, brk, mremap, madvise, truncate and reclaim semantics. Zero reused anonymous slots correctly without exposing unrelated backing. GAP: exact partial-native-page revocation, protection, remapping and discard without guards remain part of the unresolved general MIXED case; do not mask it with `EINVAL`, `EACCES`, disabling Linux features or eager population.

**Uaccess and fetch.** Keep Linux-authoritative permission checks and page resolution, partial-copy behavior and existing protocol. Signal-free local fetch already exists: `rt_fetch` checks descriptor R/X metadata, copies through canonical aliases without native faults, and returns explicit denial; `RUNNER_TRANSLATOR_FETCH_FAULT` carries the denial through the established Linux-resolution transport. Fetch-time source validation is not a guard inserted around a guest load/store. Preserve that required metadata and its callers when removing guard-only data machinery. GAP: coherently retain or migrate this existing fetch backing/descriptor view when the accepted mapping representation replaces guard-only dependencies; do not invent signal-free fetch again, conflate it with unresolved ordinary-data first touch, add an exec-range protocol or schedule a capability experiment.

### What happens to each feature that used to wait for a later fault

| Feature | Required treatment within the fixed design |
|---|---|
| Anonymous demand zero and file first touch | Approved internal paging principle; Linux backing/authority preserved; integration GAP above |
| Private file writes and fork | Linux private pages/COW and working pool route, never runner-owned private COW |
| Stack growth | Preserve Linux semantics; no invented fixed-stack or full-rlimit commit policy |
| Partial `MADV_DONTNEED`/`MADV_FREE`, mremap and reuse | Preserve neighbor bytes, zero/discard semantics and sharing; unresolved MIXED representation is explicit |
| Truncate, unmap and permission downgrade | Existing Linux notifier, revocation and retirement ordering remains binding |
| Swap/reclaim/migration/compaction/KSM/THP/userfaultfd | Reconcile the surviving host-object config residue with restored Linux ownership; compare each symbol against its pre-W1 baseline, rather than blanket-disabling or blindly enabling facilities |

There is no “host paging forbidden” branch: the user already approved internal paging. Remove the former commit-at-map fallback that eagerly touched every accessible byte and knowingly exceeded the cap.

**Configuration reconciliation.** Correct the stale host-object assumption and narrowly reconcile `config/lkl-systemd.config` with the Linux-owned baseline before treating the repair configuration as accepted. The audit establishes previous `SWAP=y`; GAP: the pre-W1 settings of the other disabled symbols must be compared before deciding their individual restoration. This is a source/configuration discrepancy, not authorization for a new policy, kernel rebuild, probe or console run. This plan cleanup changes no configuration file.

### Delete

The eventual completed guard-free replacement must remove the obsolete per-access guard/descriptor/redirect and scratch-access machinery and its callers. **This is not authority to delete their currently required protocol or Linux backing APIs before a coherent replacement exists.**

Remove from this plan the blanket deletion of Linux fault/PTE/uaccess helpers, the projection model and transactional queues, grouped-memory patches, notifier state, storage builder and working runner operations. Their historical line numbers are not a current deletion checklist. W1 patches 0190–0193 are already absent at HEAD; do not reintroduce them.

## 2. Translated memory access (section MemAccessPath)

### Current

`emit_guarded_copy`, memory dispatcher entry/post paths, resident checks, descriptor redirection and SHARED_PRE/POST remain in the restored baseline. Ordinary memory instructions, including DIRECT accesses, still pay this cost. BT* guard extension remains too. These are outstanding violations, not newly approved because the runner was restored.

Native RIP-relative relocation and VSIB decoding, freestanding runtime callbacks, umtx waits and runner-local translation step 3 survive. Step 4 deletion was not accepted; the supervisor fallback and old transport remain. **Known VSIB limitation:** `x86_decoder.c` still classifies gather/scatter families as `fault_driven_memory_instruction` and skips normal footprint collection. Historical native host tests do not qualify those instructions on PS5's signal-free route. GAP: the complete native mapping/admission solution must cover supported enabled gather/scatter instructions without vector emulation, guards or caught-fault recovery. No new probe or negative console test is implied.

### Prior art

QEMU linux-user, box64, Rosetta and FEX illustrate native memory operations, but do not jointly prove exact 4 KiB protection on this unchanged 16 KiB host. FEX's rejection of non-4K hosts and [Asahi's separate 4K VM](https://asahilinux.org/2024/10/aaa-gaming-on-asahi-linux/) identify platform differences, not available substitutions here.

### Target

- Remove memory-access translation, not merely its IPC. Loads, stores, vector/LOCK/REP operations and implicit stack accesses execute natively; no software checks or redirection around them.
- Preserve established correctness-preserving native relocation and syscall interception. Do not add new POPF, FXSAVE, CALL/RET or guest-GS lowerings under a page-map cleanup without their own established requirement.
- Preserve the current runner stop, pause, recovery and lifecycle contracts. No new dispatcher stack/control-slot relocation protocol or blanket signal-handler deletion is part of this page repair.
- Do not delete supervisor translation, COPY_IN/OUT, DISCOVERY/CODE_MAP, the local-translation flag or old transport as an unaccepted step 4 bundled with this work.
- Required completion behavior remains actual worker-local decode/emission on the completed route, with the effective build mode established and no supervisor translation fallback on that route. Preserving dormant transport until separately accepted step 4 is not permission to complete the repair with production translation still in the supervisor.
- Code-content coherence must cover the writers and backing aliases described in §1, not just source-byte authentication at installation or projection invalidation. The known VSIB gather/scatter admission case above also belongs to the native-map solution.
- GAP: guard removal is not safely executable until the §0–§1 native mapping gap is closed within the fixed semantics. Keeping or extending guards is not an acceptable resolution.

### Delete

Once that replacement is complete, remove memory entry/post stubs, effective-address/footprint guard checks, resident/descriptor memory redirects, per-access trap handling, guard-only context fields, statistics and recovery classes **together with their affected consumers**. Keep unrelated native relocation, guest-PC recovery, pause and syscall machinery, including required fetch validation/denial metadata and callers until coherently migrated. No control ABI/event rewrite is authorized here; distinguish obsolete internal guard machinery from the restored public runner contract. Each accepted replacement removes its obsolete callers/state/docs in that same stage; no deferred cleanup wave tolerates dead machinery.

## 3. 16K layout (section Layout16K)

### Current

Linux `PAGE_SHIFT` and ELF page size remain 4 KiB. Patches 0143–0147 provide anonymous allocation, grouped mutation, placement, initial-stack and file/shmem grouping; 0173 repairs writable sibling PTEs and 0177 handles missing neighboring anon_vma. These optimizations cannot guarantee all four slots are present, contiguous and equally protected.

Stock Ubuntu's 4 KiB PT_LOAD layout includes incongruent segments. The prior W0 layout census failed: 6,526 failed blocks and 1,204 whole-VMA fallbacks were reported. It did not prove zero fallback or accepted Ubuntu boot. No new census is scheduled here.

### Prior art and the main choice

Keep the 4 KiB Linux ABI and unmodified ELFs. Changing `PAGE_SHIFT`/`AT_PAGESZ` or rewriting ELF headers is not the fix. Android compatibility copying is relevant to the approved copy fallback, not proof that raw rootfs extents or broad host-page union are compatible here.

### Target

- Retain established quartet/grouped-COW and 16 KiB placement optimizations where valid. Linux permissions remain authoritative; allocation/layout is not a correctness proof.
- Do not substitute filesystem physical-residue placement for Linux virtual/file semantics, introduce an ext4 window-ownership architecture, or require a relaid rootfs to execute stock guests.
- Retain whole-VMA copy fallback where the user approved it, rather than demanding zero fallback or changing guest ELFs.
- Do not add universal 16 KiB VMA gaps, stack-offset policy, accessible holes, union RELRO or union mprotect semantics. A later inaccessible page is not a replacement for an exact 4 KiB stack guard, and a native worker death is not proof that a Linux guest SIGSEGV handler ran.
- Do not narrow shared mapping or mprotect semantics with invented `EINVAL`/`EACCES` returns.
- GAP: arbitrary `MAP_FIXED`, partial permissions, holes and mixed backing remain the general exact-mapping problem. Prior-art compromises require resolving the open spec conflict, not silent adoption.

### Delete

Remove this plan's proposed physical-residue image builder, ext4 allocation/truncate/punch redesign, permission unions, non-faulting holes and two-state-only replacement. Do **not** delete the restored grouping patches, strict projection flags/model, canonical backing or census definitions merely because the rejected host-object model no longer used them.

## 4. Pre-allocation, ≤500 KB per process for any thread count (section PreallocBudget)

### Definition used for the gate

Count combined per-process pre-allocation waste everywhere the process is served, including all threads and instruction caches. Distinguish live guest/runtime state, unused committed storage, charged reservations and aliases; report the platform's charges honestly. A global pool is not automatically free: include its fixed footprint and attributable unused capacity. Do not exempt unused stack depth or rounding/slack by calling it live state.

No stage may introduce or accept over 500,000 bytes of aggregate waste. The restored baseline is not proved compliant; its violations do not authorize continuation until a later wave. If the next implementation depends on an over-cap state, do not dispatch that state as acceptable.

### Current, per runner, before running one guest instruction

The restored lineage still has large control/reservation structures, a 1 MiB descriptor reservation, 256 KiB translator stacks, per-slot translators/islands, MiB-scale caches and 16 MiB heap grants. W0 included later ENOMEM/fresh-slot/accounting fixes absent from the old `b03cb36` description. Do not repeat its obsolete claim that every decode allocation failure still returns `-ENOEXEC` or assert that its nominal NOBITS sum is a measured HEAD waste total.

Reservations, charged sparse capacity, physical residency and unused live allocations are different quantities. Existing W0 accounting was incomplete; neither a theoretical final budget nor historical five-gate passes proves compliance.

### Prior art

QEMU shared translation regions, FEX shared code-buffer design, box64 small allocation chunks and Valgrind sector recycling inform bounded storage. Use the existing cache research and implementation evidence; no carrier-pool/continuation redesign is needed merely because those systems have different schedulers.

### Target

- Coordinate a single combined budget with `JIT_CACHE_PLAN.md`; no separate 176 KiB memory budget plus independent cache allowance.
- Small demand-zero growth, fixed bounded metadata and reclamation must include memory-map support, cache, control, stack and thread overhead. One process-wide translation domain is planned cache work, not existing HEAD functionality or permission to rewrite runner transport here.
- Preserve required cross-worker reusable data and actual disk-load functionality; do not delete caching to meet the cap. Process-local JIT installation remains required even when cache data is shared.
- Retain the fixed runner/control layout and lifecycle contract. Do not invent packed moving control slots, GS-reload acknowledgements, per-thread stack removal, `thr_new` bootstrap replacement or supervisor carrier/fiber scheduling changes.
- GAP: no complete, evidenced ≤500,000-byte budget compatible with the restored contract and the guard-free mapping requirement is established here. The previous 176 KiB total depended on deleting/replacing working systems and excluded unbounded thread costs; it is withdrawn.
- GAP: the first legal implementation transition is undefined. Memory-first ordering cannot depend on later cache-domain reductions while every intermediate must meet the cap and stage N+1 cannot be bundled into N. Before dispatch, the plans need one common first accepted transition with exact allocation changes and complete process/thread, transient and shared-footprint attribution, preserving the fixed contracts. No such transition is established here; a ledger alone or “resolve GAP” is not an implementation mechanism. Do not silently move a later cache stage earlier or waive the cap.
- GAP: the companion cache stages also need a concrete existing-contract-compatible shared/disk-store access/publication path and safe reclamation contract before dispatch. Real `cache-impl` persistence evidence answers format/provenance questions, not current PS5 worker delivery or the combined cap. The existing native syscall/runtime callback route is an avenue identified by `agent://AuditExecPlan`, not proof that currently stubbed callbacks already provide disk loading. This page plan neither invents a new wire protocol nor treats “resolve GAP” as a store implementation.

### Budget (worst-case waste, KiB)

| Item | Required accounting |
|---|---|
| Mapping metadata, backing and partial native pages | Linux ownership retained; include unused capacity and page rounding |
| Runner/control state and all thread stacks | Include unused/charged capacity; preserve working protocol |
| Translation storage, metadata and shared-store buffers | Combined cache-plan budget, demand-zero and bounded reclamation |
| Supervisor and LKL allocations serving the process | Include attributable overhead, not a zero-cost global-pool assumption |
| **Total** | **Hard cap 500,000 B immediately; a compliant concrete allocation is a GAP, not a measured pass** |

### Delete

Delete the plan's speculative compaction protocol, fixed carrier/kernel-stack pools, global uaccess-window replacement, unsupported thread-independent 176 KiB proof, 10,000-thread claim and slack exclusions. Actual oversized allocations must be fixed compatibly, not hidden, relabeled or postponed to W3. Do not delete required control COPY slots, projection mirrors, per-task drivers or supervisor transport under this plan.

## 5. Build order

This cleanup authorizes no implementation, builds, console actions, probes or reruns. Re-audit these plans against known history before line-by-line user review. It is not another W0 measurement wave. The completed deliverable is a corrected scope/evidence document, **not a dispatchable implementation plan**: exact mapping, data first touch, copy/fetch integration, code coherence, VSIB admission and the first compliant allocation transition remain blockers; the companion cache plan must also close concrete store access/publication and safe-reclamation contracts.

**Current-stage sequence:**

1. Resolve the explicit fixed-spec conflicts and the general MIXED/first-touch integration gaps before selecting a native mapping implementation. Use the already-collected source/prior-art evidence; do not substitute new probes or a known-forbidden design for the missing specification.
2. Specify the smallest page-map repair within Linux ownership and the restored runner contract, with complete per-operation semantics and the immediate combined 500,000-byte budget. Establish the common first legal allocation/dependency transition in §4 before dispatch; do not sequence memory work ahead of an undefined later cache-footprint prerequisite. A proposal needing a new zygote, protocol, native memory authority or guard fails this requirement.
3. Implement only that accepted current stage. Guard removal and its required map implementation must be coherent; stage N+1, translator step 4, BusyBox, Ubuntu, launcher or desktop work must not be bundled into stage N. Current cache/page repairs fix implemented translator step 3 in place and may precede the separately gated step-4 deletion; they do not depend on that deletion. Cache work uses its own accepted interfaces, corrected step boundaries and the same combined cap. Each replacement includes its obsolete-code/caller/doc removal, not a later cleanup wave.
4. Batched verification belongs to the integration owner after completed changes, not to concurrent plan workers. Review existing artifacts first. Do not rerun already-run probes/gate fixtures or launch risky experimental console code; no FreeBSD VM tests, timeout increases or additional disk-image uploads are implied. A distinct necessary safe acceptance action must be identified under current rules, not added as a routine five-gate-per-step campaign.

**Acceptance obligations, not commands to rerun fixtures:** Linux fork/COW/shared visibility; exact mapping, partial unmap/mprotect, remap, discard and zero reuse; stock ELF compatibility; guard-free native memory execution including supported enabled VSIB gather/scatter; preserved Linux uaccess, existing signal-free fetch denial and lifecycle; coherent code-content invalidation for guest/Linux writers and writable aliases, including executing translations and ordering; reconciled Linux-owned configuration; immediate combined budget and legal first transition; actual worker-local decode/emission with established effective build mode and no supervisor fallback on the completed route; and actual shared/disk cache reuse when its stage is complete. Do not change fixtures to accept union permissions or weaken failures to obtain a PASS.

Historical artifacts remain historical. BusyBox PID1 proof exists; full stock PS5 Ubuntu multi-user.target + actual SSH + orderly shutdown remains unaccepted. `ae1613b` recorded W0 FAIL; `86da869` restored working subsystem contracts, not universal qualification. Established runtime bounds remain unchanged (Ubuntu 390 s; BusyBox 145 s, with their established outer bounds). No 1,024-thread campaign, raw-fork probe, stack-overflow fault experiment, new fork-cost threshold or arbitrary 3×/10 ms performance gate is scheduled.

## 6. Rulings needed

### Already settled; do not ask or probe again

1. **Host-internal first touch:** approved kernel demand paging. It does not require or authorize delivery of BSD faults/signals, and does not transfer Linux private memory authority to the runner.
2. **Whole-VMA copy fallback:** expressly approved at U561. No later user reversal was found. Its bounded compatible integration remains a GAP; an agent's “banned again” note cannot revoke approval.
3. **Zygote, Linux ownership and runner protocol:** fixed, restored at `86da869`. No raw runner fork, host-private-COW replacement or W1 protocol revival.
4. **Budget:** immediate combined 500,000-byte ceiling. No ruling is sought to exempt thread costs, slack or earlier waves.
5. **Cache:** actual hashed, cross-worker reused, disk-loaded, demand-zero, bounded prior-art cache remains required; never drop it because qualification failed.
6. **Safety and scope:** preserve the console and existing process-stop protocol; no repeated experimental probes/gates, VM campaign, ELF edits, launcher changes or expanded time/upload policy.

### Still open

The exact quotations and conflicts are listed at the top: MIXED guards, permission union/holes, lazy install/first touch, FreeBSD qualification and generic spawn wording. No new ruling is proposed here to relax exactness, guest signal behavior, shared-mapping ABI or self-modifying-code requirements.

**GAP: consolidated dispatch blockers.** General exact MIXED native representation (§0); Linux-authoritative ordinary-data first-touch integration (§1); compatible copy fallback and partial-page operations (§1); preservation/migration of the already-working signal-free fetch backing/descriptor view (§1); code-content coherence across guest/Linux writers and writable aliases, including executing translations and invalidation ordering (§1); comparison/reconciliation of residual host-object configuration against pre-W1 settings (§1); coherent guard removal and supported enabled VSIB gather/scatter admission (§2); arbitrary layout edge cases (§3); complete compatible aggregate budget and common first legal allocation/dependency transition, coordinated with concrete shared/disk-store access/publication and safe-reclamation contracts in the cache plan (§4). These are explicit unresolved contracts, not implementation mechanisms or claims of a runnable plan. Partial-page/layout cases derive from the general MIXED gap; fetch transport already exists and needs coherent migration, not reinvention. The next audit must assess these blockers without rewriting fixed requirements, silently reordering/bundling stages or rebuilding the already-working architecture.
