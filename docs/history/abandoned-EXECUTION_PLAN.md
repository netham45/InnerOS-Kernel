# Unified execution plan: guard-free 16K→4K memory, runner translator, shared code cache

Branch `ps5-launch`, HEAD `86da869`. The runner protocol and coupled worker, translator and zygote consumers are restored to `ae1613b`; W1 patches `0190–0193` and `src/lkl/ext_objects.c` are removed. This is a planning-document correction, not implementation or qualification. No build, test, probe, VM or console operation was performed for this correction.

## Open conflicts for the user

These conflicts remain explicit; this plan neither edits nor supersedes `AGENTS.md` or `IMPLEMENTATION_PLAN.md` (IP). A plan, Main's ruling, prior-art example or passing fixture is not user approval to change the fixed design.

1. **MIXED guards.** IP: “Translated memory guards are the correctness path for `MIXED`.” IP also says: “Translated guards consult a supervisor-published resident table in worker memory”. The later user instruction is: “A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE”. The target here removes memory-access translation; it does not retain or optimize guards as an exception. **GAP: a complete guard-free mapping mechanism consistent with the remaining fixed invariants has not been established.**
2. **Permission union and holes.** IP: “They must not be made direct by exposing absent neighbors, taking a permission union, recognizing an ELF layout, or requiring an order-2 allocation.” The later user instruction is: “THE ONLY GODDAMN THINGS YOU ARE ALLOWED TO FUCKING DO BE GODDAMN SYSCALLS AND FUCKING PAGE MAPS”. Prior-art union proposals do not establish permission to weaken the quoted protection contract. No user approval of permission union was found. This plan does not authorize union permissions, accessible holes or fixture changes accepting either.
3. **First touch and Linux authority.** `AGENTS.md`: “The Linux `mm` is authoritative and FreeBSD mappings are its projection. Map installs and permission upgrades are fault-driven and lazy.” It also requires: “External-user-mode uaccess must walk the bound task's Linux page tables into LKL physical memory, fault through Linux MM, and preserve partial-copy and `-EFAULT` semantics.” The user approved “ruling 1 (kernel demand paging as the first-touch path)” with “fine”, and separately said: “Faults from BSD are not acceptable to rely on. Signals from BSD are not acceptable to rely on”. Host-internal paging is approved; eliminating Linux PTEs or substituting object-window uaccess was not. **GAP: how to apply the approved first-touch mechanism to Linux-owned backing without the banned guards or intercepted faults remains unresolved.**
4. **Testing location.** IP: “A Linux build machine may produce fixture binaries, but all runtime acceptance tests execute on FreeBSD.” Its qualification section names the official FreeBSD/amd64 14.4 image. The later user instruction is: “please don't waste time testing on freebsd we've learned all we can from it”, followed by “Why are these agents constantly wasting time running fucking tests on the freebsd VMs?” No FreeBSD VM runtime campaign is authorized here; the older acceptance text is left unchanged for the user to reconcile.
5. **Runner creation.** IP: “Prefer `posix_spawn` for runner creation, or a separately created single-threaded spawner if needed. Verify the selected implementation in FreeBSD.” The PS5 user instruction is: “Use a 'zygote' payload that only forks. The runner is loaded into the forked child by mapping its code RX … Never fork the big supervisor”, followed by “The zygote route was never up for alteration or debate”. Preserve the working early zygote and pool route; do not turn the generic spawn preference into PS5 exec, elfldr or live-runner fork.

This plan coordinates, but does not override, the corrected companion documents:
- `GUARD_FREE_MIXED_PLAN.md` (GF): 4 KiB Linux semantics and guard-free native 16 KiB projection within Linux memory authority; unresolved mechanisms remain GAPs.
- `JIT_CACHE_PLAN.md` (JIT): hash/index lookups, one translation domain per process shared by its threads, one reusable cache shared across all workers, real disk persistence/loading, demand-zero backing and prior-art eviction.
- `TRANSLATOR_IN_WORKER_PLAN.md` (TIW): preserve actual runner-local step 3 and the restored protocol; step 4 is not accepted and must not be bundled into another step.

Historical sources: `local://REPO_RULES.md`, `local://DECISION_HISTORY.md`, and the reports `agent://HistMem16K-3`, `agent://HistZygoteFork-3`, `agent://HistTranslatorRunner-3`, `agent://HistCache-3`, `agent://HistBusyBoxUbuntu-3`, `agent://HistPerfNextLifecycle-3`, `agent://HistMainDecisions-2`. Prior-art references already collected in `PAGE_SIZE_PRIOR_ART.md`, `CACHE_AUDIT.md`, `FUNDAMENTAL_REVIEW.md` and the companion plans are research inputs, not permission to change the spec.

Abbreviations: W = `host/freebsd/worker.c`, WP = `src/lkl/worker_process.c`, TW = `translation_worker.c`, TE = `translation_emit.c`, DS = `translation_dispatch.S`, TH = `translation.h`, XD = `x86_decoder.c`, RTR = `runner_translator.c`, RT/RTS = `runner_trampoline.c/.S`, CP/CPH = `control_page.c/.h`, PM = `projection_model.h`.

---

## 0. How to use this plan

**Immediate scope:** repair these plans against the fixed design and existing evidence before implementation. The actual requested implementation is caching and 16 KiB page handling, not replacement of the working runtime.

**Roles.**
- Main orchestrates, reads results, supplies all current user rules and preserves stage order. Main's invented rules are not user requirements.
- One integration owner coordinates shared files and any later bounded batch. Package agents do not independently operate the console.
- Planning/review uses the user's prescribed Opus 5.5; implementation uses `gpt-6.1-sol` under the recorded user exceptions only. This document correction does not itself dispatch implementation.

**Step rule.** Stage N+1 is not dispatched before stage N completes. Overlapping file ownership is not a reason to bundle later translator deletion, memory-model replacement, cache restructuring or lifecycle rewrites into the current step. Independent slices within the current accepted step may run in parallel with explicit ownership and batched integration.

**No baseline/probe wave.** W0 already happened and failed. Do not replay it, its memory-facts probe or already-run gate fixtures. Existing profiling and artifacts supply the historical evidence; missing evidence stays missing rather than becoming authorization for another experiment.

**Budget rule.** The aggregate 500,000 B preallocation-waste ceiling applies at every stage, including intermediate implementations. Known HEAD violations are defects to fix, not permission to defer enforcement to W3. No accepted intermediate design may add or retain an over-cap allocation on the promise of a later wave.

**GAP: the first accepted implementation transition is not defined.** The restored runner has 16 MiB heap grants and 256 KiB per-slot translator stacks, as well as descriptor/control/cache costs; those constants are not themselves a complete waste measurement. Memory-first W1/W2 cannot assume that later cache-domain S2 reductions have already happened, and cache S1 cannot silently absorb S2 to satisfy the cap. Before any implementation brief is runnable, establish one common first transition with exact allocation changes, process/thread/transient/shared attribution, preserved runtime contracts and explicit dependencies between memory work and JIT S0→S1→S2→S3→S4. No compatible transition is established here: keep the dispatch block, rather than waive the cap, reorder stages by implication or invent a bundled solution. W labels below classify work; they do not establish an executable memory-before-cache order.

The W0–W5 labels below preserve the plan's structure, not the obsolete W1 architecture or authorization to execute. Contracts or briefs marked GAP are not ready for dispatch. Nothing here authorizes console contact.

---

## 1. Starting state (facts)

- `86da869` restores the runner/control/worker/translator/zygote family to `ae1613b`, with control ABI 31. W1's host-object, handle-map and exec-range interfaces are not current. The four W1 patches and `ext_objects.c` are absent.
- Non-`CLONE_VM` child creation uses `worker_pool_claim` and the established zygote pool. Dormant `RUNNER_REQUEST_FORK`/raw `SYS_fork` plumbing remains in the exact restored baseline. Do not activate it or falsely claim all such code was removed.
- Linux VMAs, 4 KiB PTEs and canonical LKL physical pages remain authoritative. DIRECT requires four present, aligned, contiguous, equal-R/W slots. Other valid shapes remain MIXED; grouping/layout reduce their frequency but are not correctness proofs.
- The restored code still has banned memory guards, native-MIXED descriptors/aliases and residual scratch/PRE/POST handling. Rollback did not approve them or solve the guard-free requirement. The pure-user measurements attributing large slowdowns to this machinery are historical, not new measurements of HEAD.
- Native VSIB gather/scatter decoder support is retained, but its historical native host tests used a fault-driven path. HEAD still classifies these instruction families as fault-driven; XlateMove9 left VGATHER* unresolved on PS5. Those tests do not qualify the signal-free PS5 route. **GAP: supported enabled gather/scatter instructions must be covered by the complete native mapping/admission solution without vector emulation, memory guards or caught-fault recovery.**
- Existing runner-local `rt_fetch` already reads descriptor-authorized canonical aliases without faulting natively, reports explicit fetch denial and uses the existing Linux page-resolution transport. Fetch-time source permission validation is not instrumentation around guest loads/stores. Preserve this working path; its integration GAP concerns backing/descriptor coherence when guard-only data machinery changes, not inventing signal-free fetch again.
- Runner-local translation step 3 exists behind `RUNNER_LOCAL_TRANSLATION`; the default build setting remains off. Actual flag-on historical five-gate success exists at `4560c23` and later fixes. Some earlier purported flag-on runs were really flag-off because the wrapper dropped the flag. No full Ubuntu acceptance followed. Step 4 supervisor-path deletion is not accepted; the restored supervisor/old transport paths remain.
- Old record, page-image and source caches and separate translators per LWP remain. Partial notifier and full-storage-flush repairs are retained, but no complete process-wide domain, sector eviction or universal indexed invalidation exists.
- The old format-10 record-file path is not useful PS5 persistence: runner configuration/open hooks return NULL, and untrusted records elsewhere are decoded/emitted again. The compact image/profile implementation on `cache-impl` really loaded reusable disk data, but its `translation_cache.c/.h` are absent from this branch. Do not conflate those histories.
- Preallocation is still MiB-scale in restored structures; the combined 500 KB cap is not proven or enforced. NOBITS reservations, mapped/charged VA, committed bytes, RSS and unused capacity are different quantities and must not be conflated. Existing accounting was incomplete.
- The rollback did not remove every W1 policy residue: `config/lkl-systemd.config:6–12` still says “User memory is host-object backed; Linux must not migrate or swap it” and disables SWAP, COMPACTION, MIGRATION, KSM, TRANSPARENT_HUGEPAGE and USERFAULTFD. This is a HEAD configuration defect to reconcile narrowly with the restored Linux-owned design, not a restored-policy claim. The audit identified pre-W1 `CONFIG_SWAP=y`; compare each other symbol with its own pre-W1 baseline before changing it. No blanket enable/disable policy or kernel rebuild is authorized by this observation.
- `ae1613b` records **W0 FAIL**, not a universally green baseline. Historical five-gate success did not establish the probe facts, full layout/accounting/bench evidence or Ubuntu acceptance. The last W0 Ubuntu run regressed and timed out; no accepted PS5 multi-user.target + actual SSH + orderly shutdown exists.
- Preserve proven lifecycle work: Linux-visible projection release ordering, dual Linux-reap/native-EXIT ownership, shared-thread image retention, native-death retirement, callback/tombstone lifetimes, endpoint cleanup, pause coherence, serialized handoffs, range-only deferred releases, io_uring continuation reset and DNS/socket repairs. Cache changes must not undo them.
- BusyBox has a real historical PID1 boot/fork/exec/poweroff proof. Completion uses PID1 `exec poweroff -f`, not PID1 exit or a child poweroff command. It is not an interactive-getty or Ubuntu proof. Existing storage, host sockets and frontend work remain unchanged; launcher work is outside this repair.

## 2. Unified design

### 2.1 The one-paragraph design

Keep the restored early zygote, worker pool, runner protocol and Linux process/memory authority. Fix the native 16 KiB projection of 4 KiB Linux pages without translating ordinary memory accesses, software guards, instruction emulation, ptrace or reliance on delivered BSD faults/signals. Keep guest ELFs unchanged. Use the approved host-internal demand-zero first-touch mechanism and approved whole-VMA **copy fallback** only where consistent with Linux ownership and the unresolved fixed protection contract. Fix caching using indexed/hash lookup, small demand-grown storage, correct source matching/invalidation/eviction from prior art, a process-local translation domain shared by threads, and one persisted data cache actually loaded and reused by all workers. Worker executable JIT installations remain private because PS5 executable objects are worker-owned. Every stage must satisfy the aggregate budget. **GAP: a complete guard-free mapping and budget implementation within the unchanged protocol and exact Linux ownership/protection rules has not been established; the rejected W1 object model is not a solution to that gap.**

### 2.2 Components and where they come from

| Component | Reference | Retained requirement / boundary |
|---|---|---|
| 4 KiB Linux PTEs and canonical physical memory | AGENTS/IP; memory history | Preserve; no host-object replacement, extent-only mm or object-window uaccess |
| Early zygote and fresh pool worker for fork | zygote history; R5 | Preserve unchanged; Linux owns fork/COW/private-file state |
| Guard-free mapping | corrected GF; prior-art research | Required; protection and first-touch GAPs remain explicit |
| Host-internal demand paging | user U561; R1 | Approved, not an intercepted-fault mechanism or approval of W1 |
| Whole-VMA copy fallback | user U561; R3 | Approved exception; not a ban and not general eager population |
| Runner-local step 3 | corrected TIW | Completed repair must actually decode/emit in workers with no supervisor translation fallback; verify effective build mode separately from later step-4 cleanup |
| Supported enabled native ISA | translator history; VSIB audit | Complete mapping/admission must cover gather/scatter without relying on delivered faults; preserve native decoder support without claiming PS5 qualification |
| Continuing executable-content coherence | IP; `PAGE_SIZE_PRIOR_ART.md` §7.2.1; R7 | Required after installation for guest/kernel/alias writers across mms, executing code and links; permitted detection/retirement mechanism remains a GAP, not solved by projection invalidation or installation hashes |
| Guest-page index and hash lookup | corrected JIT; QEMU/FEX/DynamoRIO | Implement within existing invalidation and lifecycle contracts |
| Shared process translation domain | corrected JIT | Thread reuse without per-thread caches/stacks/islands as fixed waste; budget from the first accepted step |
| Demand-grown code and safe eviction | corrected JIT; Valgrind/QEMU/DynamoRIO | Small fixed footprint; reclaim only after safe quiescence and link retirement |
| One cross-worker reusable data cache | corrected JIT; cache history | Real shared reuse, not independent caches called “shared”; local JIT installation |
| Disk persistence and loading | corrected JIT; cache-impl evidence | Actual reusable disk hits, not writing files that are never opened or are re-emitted |
| Packed slots/carriers/image diet | former GF/execution proposals | Not adopted as runtime redesigns; minimum necessary budget fix remains a GAP |

### 2.3 Overlaps resolved, and corrections to the source plans

1. **Fork/zygote:** remove both native-runner-fork and resident-host-object-copy substitutions. Preserve the existing pool route and LKL fork/COW; no zygote protocol or fd-packing rewrite.
2. **Linux memory authority:** remove classes A–E as replacement ownership, no-user-PTE managed mms, window-based uaccess, native private-file COW and host-object futex identity. Restored projection and Linux uaccess remain the boundary.
3. **Guards:** remove pass-through, leaner, temporary and extended guard designs. Deleting guards requires the complete guard-free mapping fix, not simply emptying shared ranges and exposing inaccessible pages. No guard-retaining deployment is an accepted stage.
4. **Fetch/descriptors:** preserve the implemented signal-free descriptor-authorized fetch/denial/Linux-resolution transport; do not delete it or introduce W1 exec-range transport by plan fiat. **GAP: coherent migration of its backing/descriptor view when guard-only data machinery is removed remains unspecified; ordinary-data first touch is the separate unresolved mapping problem.**
5. **Budget:** discard the combined 427,780 B “final” budget as a compliance claim; it relied on unapproved exclusions, redesigned slots/carriers and unmeasured quantities. All thread, cache, supervisor and Linux overhead must be accounted together immediately (§4).
6. **File coherence/layout:** remove raw root-image native mappings, ext4 coherent-mode replacement, mandatory window allocation and image relayout as correctness architecture. Prior art may inform a minimal projection fix, but cannot replace Linux page-cache authority, relax semantics or authorize ELF edits. Whole-VMA copy fallback remains approved.
7. **Translator stages:** step 4 is not accepted merely because step 3 has short-gate successes. Do not delete the flag, old transport, supervisor path or dependent cache layers in a memory wave. Current cache/domain/mapping repairs are independent prerequisites that may precede the separately gated step-4 cleanup; TIW's former “After the move” items 5–7 are cross-references to those repairs, not stages that must await step 4. Completing actual worker-local translation without supervisor fallback is a behavior requirement, distinct from deleting obsolete callers/transport. No accepted Ubuntu or effective flag-on result is invented.
8. **Cache stages:** a page index, shared process domain, sector eviction, cross-worker store and disk loading are distinct implementation steps. Shared files do not justify bundling S2–S4. Every accepted intermediate must already meet the cap and preserve correctness.
9. **Cache correctness:** content hints and file identity do not authorize stale reuse. Preserve exact source/provenance and emitter/CPU compatibility checks. Avoid expiring useful learned roots merely because successful preinstallation removes discovery stops.
10. **Revocation/lifecycle:** preserve per-mm synchronization and established pause/retirement ownership. Remove the proposal to delete revoke barriers on the assumption host mapping syscalls alone replace Linux notifier semantics.

## 3. Rulings and PS5 facts

### 3.1 User decisions and unresolved mechanisms

**R1. Host-internal demand paging is approved.** The user accepted kernel demand paging as first touch. No runtime handler, signal, debugger or ptrace path may be added. This approval does not transfer canonical Linux user pages into runner-owned objects. Unrelated eager whole-VMA population is not authorized; the expressly approved whole-VMA **copy fallback** in R3 remains the exception, subject to Linux authority and the combined cap.

**R2. The combined cap is immediate.** At most 500,000 B preallocation waste per process across all systems, including instruction-cache and thread allocations. About 12 KB page-rounding waste is the user's ideal, not an extra exclusion. “Zero per-thread waste”, 510-thread budget formulas and exemptions for stacks/table slack were Main/agent design claims, not user rulings.

**R3. Whole-VMA copy fallback is approved.** The user explicitly answered “fine” to “the whole-VMA copy fallback in ruling 3”. No later user reversal was found. Remove `whole_vma_copy == 0` gates and blanket rejection of residual private copy cases. This is the approved copy exception, not permission for unrelated eager population or an object-owned memory model. **GAP: its compliant integration with Linux PTE/backing authority and the cap is not yet specified.**

**R4. Restored runner protocol stays.** No new object-map/handle/exec-range/control-slot ABI, descriptor deletion or protocol rewrite is authorized by this plan. Change internal cache/mapping behavior only within the fixed contract; unresolved interface needs stay GAPs.

**R5. Fork uses the established zygote/pool route.** No native runner fork, fork of active supervisor/LKL, elfldr worker spawning or PS5 unsigned exec. Do not modify Linux fork/COW or copy parent host-private memory to repair an unapproved ownership design.

**R6. Upload approval is one-time, not a campaign.** U561 approved one-time uploads, including the 4 GiB Ubuntu image. Review recorded delivery; do not repeat it or demand redundant confirmation. Do not relayout/reupload images as a standing wave prerequisite. No per-test full image uploads, unsolicited overlays or launcher changes.

**R7. Executable-content coherence remains required.** Preserve IP's qualification boundaries for write-then-execute and rejection of unqualified SMC/W+X/shared-writable executable aliases; do not assume HEAD consistently enforces every boundary. Projection invalidation on PTE/backing/permission changes and exact-byte matching at cache installation do not establish continuing coherence of installed translations. Cover guest writes into RWX code, Linux uaccess/syscall/kernel writes, dual RW/RX backing aliases and another mm's `MAP_SHARED` writer, including currently executing code, incoming links and invalidate-before-resume ordering. **GAP: no complete permitted mechanism for detecting and coherently retiring all such content changes is established.** Do not import descriptor-store guards, software store-miss checks, fault interception or an invented checksum ruling as the answer.

**R8. No software memory guards at any accepted repair stage.** No pass-through wave, helper for ordinary loads/stores, footprint-driven access emulator or reduced guard checks. Native relocation/dispatch correctness is not permission to emulate guest instructions.

**R9. Fixed protection and authority conflicts stay open.** The top-of-plan quotes govern disclosure. No permission unions, accessible absent neighbors, changed fixtures or spec rewrites are dispatched to conceal the conflict.

### 3.2 PS5 facts: use existing evidence, do not repeat probes

The former F1–F13 table was a proposed probe program, not established PS5 fact. W0's memory-facts probe crashed with inadequate capture; the exact operation and several outcomes remain unknown. Do not rerun it, build a replacement experiment or infer success from unrelated fixtures.

| Former facts | Treatment in this plan |
|---|---|
| F1 hole punching, F5 object residency/zero-fill, F6 direct image mapping | Remove as prerequisites for rejected host-object architecture; approved demand paging is not a reason to re-probe it |
| F2/F3/F7/F10/F13 charging, aliases, commits, image footprint | Existing evidence distinguishes reservation/mapping/commit/residency; complete combined accounting remains a GAP, not a new baseline campaign |
| F4 zygote-route object-copy fork | Remove invented object-copy requirement; preserve settled zygote/pool behavior |
| F8 fd delivery/limits, F9 shared-store I/O | Do not alter zygote fd/protocol to support an unreviewed store; cache integration under existing transport remains a GAP |
| F11 mapping/copy timing | Existing profiles are historical; no arbitrary 10k-op probe or fork-time percentage ruling |
| F12 CPUID/XSAVE | Reuse existing actual enabled-state sizing and retained XSAVE fixes; no fresh capability probe |

Console-crash cause is not mechanically proven by a surviving kernel log. The unapproved live-runner-fork risk and architecture violation are independently established; do not fabricate crash causation.

## 4. Budget: ≤500,000 B per process at every stage

The cap covers unused preallocation across runner, supervisor and LKL together. This plan does not exempt waste by calling it global, proportional, live or demand-zero. Count unused stack depth, fixed buffers, minimum cache/table capacity, free arena tails, control padding, rounding, inherited unused writable data and duplicated thread storage according to actual allocation/charge; report shared attribution without hiding cost or double-counting physical pages as if that were a measured platform fact.

| Category | Required treatment |
|---|---|
| Translator state and emit scratch | Small process-wide state shared by threads; no per-thread MiB caches or fixed code islands |
| Heap and executable backing | Grow on demand with bounded slack; reservations and actual PS5 charge both reported; demand-zero alone is not a waste exemption |
| Dispatch and invalidation tables | Hash/index lookup, bounded minimum capacity, useful eviction and reclamation; unused capacity counts |
| Control/dispatch/XSAVE/stacks | Include every process/thread allocation and retained actual XSAVE sizing; no unapproved slot/protocol rewrite |
| Supervisor/LKL support | Include process-attributable unused support allocations; pooled/global labels do not automatically make their cost zero |
| Cross-worker/disk cache | One bounded reusable data store; small per-process read/install state, no whole-store mapping or replicated fixed caches |
| Guest data and required live state | Distinguish actual live state from unused capacity; report guest page-rounding waste, not an automatic exemption |

**GAP: no complete source-backed allocation/charge ledger or feasible ≤500,000 B implementation under the unchanged runtime contracts is established.** The old table's stack/scratch sizes, per-thread allowances, carrier pool, inherited-image ceiling and spare margin were proposals, not measurements or approved exceptions. No later step may be used to justify violating the cap now. Reachable cache fixes may proceed in reviewed source work, but an over-budget runtime cannot be called an accepted intermediate.

**GAP: first-transition allocation/dependency closure is blocked.** The complete ledger must include live versus unused capacity, temporary coexistence during migration and shared-cost attribution, not just final steady state. Source-backed reductions that make the first accepted transition compliant have not been specified. Reconcile the cache-domain prerequisite and memory work before dispatch; do not call W1/W2→W3 a runnable sequence or quietly fold S2 into S1. This is the same common block in §0, not a separate accounting/probe wave.

## 5. Contracts between packages

Package interfaces are the restored HEAD interfaces, not new ABIs below. Preserve one owner for each touched shared file. Do not dispatch incompatible producers/consumers and call the resulting nonbuilding tree a planned base.

- **C-BUDGET:** aggregate accounting requirement only. Remove the proposed control ABI bump and fixed 24-item wire struct. Reuse available accounting outside the protocol where possible. **GAP: complete accounting and minimum compliant allocation changes are unspecified.**
- **C-OPS:** preserve ordered Linux PTE projection, acknowledgment and revocation semantics. Remove `MAP_OBJECT`, handle-install/drop and new native-op APIs.
- **C-HOST:** removed. No `lkl_ext_user_mm_host_ops`, replacement `ext_objects.c`, object-resident/discard callbacks or global window-owned user memory.
- **C-EXEC:** preserve Linux execute authority and current fetch correctness. Remove new `EXEC_ADD/REMOVE` transport and seqlock exec-range design. Mapping/fetch GAP is in §2.3.
- **C-FAULT:** no delivered BSD-fault dependence, fatal-signal invention or lazy-path deletion. Preserve established Linux error/lifecycle behavior; do not convert every unexpected runner failure into a fabricated guest SIGSEGV.
- **C-UACCESS:** retain Linux PTE-based uaccess, partial-copy/`-EFAULT`, futex and page ownership. No runner-private authoritative buffers or replacement windows.
- **C-FILE:** retain Linux page-cache/shmem/file authority, GUP and file-operation semantics. Remove ext4 raw-image direct-window ABI, write-through/invalidate “coherent mode”, buffered `O_DIRECT` substitution and blanket GUP refusals.
- **C-PLACE:** retain established 4 KiB ABI/grouping/layout optimizations without assuming they solve arbitrary MIXED. No required order-2 allocation, compulsory VMA gaps/config removals or ELF mutation.
- **C-FORK:** unchanged LKL fork/COW and zygote pool contract; no resident-object copy, pending object-map batches or fd additions.
- **C-SLOT:** unchanged runner/control protocol. Remove moving slots, GS-reload compaction, new dispatch stack ABI and carrier/thread model. Budget GAP is not permission to redesign them.
- **C-XLATE:** cache-internal domain/locking/index/eviction requirements follow corrected JIT. Quiescence must preserve live code, links, recovered PCs and the retained pause/lifecycle lock order. Do not publish new host-vtable signatures before the existing runtime interface is reconciled.
- **C-STORE:** one cross-worker reusable data cache persisted and actually loaded; validated matching before relocating into worker-private JIT storage. No hardcoded new fds 9–11, zygote mask/packing changes or REIMAGE protocol additions. Existing worker-native `rt_syscall`/`runner_trampoline_syscall6` and runtime stream/config callbacks are an avenue to analyze alongside corrected JIT's immutable-file `pread` approach and cache-impl publication/locking prior art. Current stream/config implementations are stubs, not persistence. Analyze path/config discovery, worker authorization, bounded native file I/O and supervisor publication/locking through those existing facilities before treating unchanged-protocol access as an intrinsic blocker. **GAP: the concrete safe access/configuration/publication integration remains unspecified and unqualified; the callback/syscall avenue is not a PS5 capability guarantee or a new design approval.** No console probe is authorized.
- **C-TRACE:** reuse existing bounded counters/artifacts for real changes. Missing records are “absent”, never zero. No instrumentation-first wave, forced expensive census, stack-painting campaign or new diagnostics/control ABI as a substitute for the fix.

## 6. Waves, packages and file ownership

The former broad ownership tables authorized deleting correct subsystems and recreating W1. They are replaced below by constrained scopes. Before dispatch, owners and actual files must be reconciled with HEAD and the corrected companion plans. Build files remain integration-owned; no blanket patch removals, nonbuilding base or mandatory worktree/cherry-pick workflow is prescribed. Preserve uncommitted user work and the no-new-branches consolidation rule.

### W0: historical evidence; no new probes or baseline

W0 is recorded FAIL. P0.1–P0.6 are not a new execution wave. Do not recreate or rerun memory probes, baseline boots, relaid images, accounting campaigns or old gates. Retain useful already-landed fixes/evidence, including ENOMEM propagation/recovery, shutdown cleanup and opt-in instrumentation; do not blindly replay older heap patches.

### W1: guard-free 16 KiB mapping within Linux authority

P1.LC/P1.SW/P1.SP/P1.R/P1.T may describe only the minimum Linux-projection/translator change that satisfies the top conflicts and cap while preserving protocol and fork. The previous `0190–0193`, class A–E, ext4, shared-object and placement cutover is removed. P1.LS/P1.LE/P1.LP do not authorize shmem, file-cache or broad configuration rewrites; narrowly reconciling the identified surviving host-object config residue with its pre-W1 baseline is necessary, not a new policy.

**GAP:** no complete compliant mapping design is established. These briefs are withheld; there is no atomic W1 replacement base to merge or console-run. Do not remove restored patches, descriptors, pins or lifecycle synchronization in advance of a correct replacement.

### W2: memory-guard deletion; no separate guard-retaining deployment

The target is deletion of memory-access guards and their obsolete helpers once the complete native mapping replacement is ready. It is not a wave to make guards pass-through first, nor a packed-slot/carrier/zygote rewrite. W1 and W2 labels must not be interpreted as accepting guards between stages: the mapping implementation is not accepted for deployment until its required guard-free behavior is complete. Do not add TIW step 4 to this change.

### W3: cache internals; each accepted step separately

Use corrected JIT's exact sequence: **S0 first-transition accounting/allocation dependency closure, then S1 guest-page index → S2 one process domain → S3 demand-zero storage and safe eviction/reclaim → S4 hash-table completion**. Existing hashed dispatch is not a reason to move S4 before S3. These are separate accepted steps, not a single S2–S4 bundle. Parallel slices may share a current step only after ownership/interfaces are settled. Preserve source invalidation, Linux reservations and lifecycle ordering. No intermediate step receives a budget exemption. The common first-transition GAP in §§0/4 must be closed before this sequence or memory-first ordering can be dispatched.

### W4: one reusable cache across all workers

Implement the shared-data cache requirement from corrected JIT without changing zygote/runner protocol. Local executable installation is necessary, not a replacement for shared cached translations. **GAP:** C-STORE's actual access/publication path under the fixed protocol is unresolved. Do not dispatch the removed fd-packing package.

### W5: actual disk persistence/loading and bounded lifecycle

Persistence is required, not a disposable optional optimization. Implement real open/load/reuse and bounded disk eviction/atomic publication from prior art; records that must be fully decoded/emitted again are not useful disk hits. Keep this step separate from W4 rather than silently bundling future work. Finish each step's obsolete-code/doc changes with that step, not a final cleanup wave that tolerates dead scaffolding or prohibited code until W5.

## 7. Batched testing (later integration-owner constraints)

This document cleanup authorizes no verification or console operation. Later implementation validation must concern the actual current fix, use already-collected evidence first, and comply with all safety/stage restrictions.

1. Integrate understood current-step changes only. Do not strip baseline patches or create an intentionally nonbuilding base. Packages hand off exact files/contracts, provenance, risks and only checks actually exercised.
2. Any future compile/source review is batched by the integration owner, not a parallel package build storm. Reuse cached LKL; no kernel rebuild every iteration. No FreeBSD VM or local TCG runtime campaign.
3. No rerun of W0 probes or already-run file-refault, projection-16k, dynamic-translated, fork-threads or BusyBox gate fixtures. Historical results remain historical. No replacement risky experiments, exception/death tests or intentional faulting stress runs.
4. Review existing artifacts and changed-path safety before proposing new PS5 work. Nothing that could remotely crash the PS5 is allowed. Written review is an integration procedure, not a quotation of a user-invented gate or proof of safety.
5. No automatic B1/B2/B3-plus-Ubuntu batch per wave, persistent benchmark queue, blanket retry loop or baseline rebuild. A failed result is retained and investigated; no unchanged rerun, raised timeout or skipped crashing item treated as success.
6. Keep established bounds: Ubuntu runtime/watchdog/collector 390/420/450 seconds; BusyBox 145/175/180; other existing bounded tasks at most 180 seconds. These exact recorded harness numbers originated with Main/agents, not a new user quote. Never raise them; the one-time 30-minute benchmark exception is not reusable.
7. No full-image reupload/restore campaign or invented overlay policy. Retain recorded image state when interpreting timing; do not claim paired equivalence without evidence.
8. Follow existing console ownership and stopping protocol: console flock, `ps` before/after, owned `lklfb-` processes, established `tools/ps5ctl kill PID [--force]` and payload `_exit`. Do not edit the unrelated tooling repository. `ps5/run-ubuntu.py` owns its lock; do not self-deadlock it with an outer flock. Surviving processes or console instability stop the batch, not trigger unsafe kills or experiment retries.
9. No ptrace/debugger-based runtime mechanism, delivered BSD fault/signal dependence, kernel-memory writes, guest ELF edits or launcher changes. Do not misattribute a blanket ban on gdb as a debugging tool to the user; no debugger operations are part of this assignment.

The old benchmark-image builder, ELF byte-patcher, destructive `kill -9 -1` cleanup, new stack-overflow/500-thread fixtures and queue boots are removed from this plan. Broad historical lmbench/stress-ng results remain useful evidence; they do not compel repeating the campaign before building the fix.

## 8. Metrics and exit gates

### 8.1 Evidence for actual fixes, not a new measurement wave

| Requirement | Evidence boundary |
|---|---|
| Native memory access | Generated code has no ordinary-memory guard/dispatcher/helper path; correctness covers arbitrary permitted 4 KiB shapes without silently widening protection |
| Supported enabled native instructions | Include the known VSIB gather/scatter admission/mapping GAP; old fault-driven host checks are not PS5 signal-free qualification; no vector emulation, guards or caught-fault recovery |
| Worker-local translation | Completed repair actually decodes/emits in workers without supervisor translation IPC/fallback; effective built mode and execution route must be evidenced, not inferred from a requested flag or historical run; step-4 cleanup remains separate |
| Linux memory authority | PTE/backing/uaccess/fork-COW remain authoritative; no runner-private source of truth or object-only mm |
| Budget | Complete aggregate process/thread ledger and compliant bounded allocation behavior from the first accepted repair step; no theoretical final budget presented as measurement |
| Indexed cache operations | Hash dispatch/store lookup and guest-page invalidation indexing; no all-history scan on the lookup/invalidation hot path |
| Eviction | Safe quiescence, incoming-link/continuation retirement and real storage reuse; old flush runs with flush count zero do not prove eviction |
| Cross-worker reuse | Distinct workers consume the same reusable translated-data entries; private JIT install is distinguished from decoding/emitting |
| Persistence | Real store open/load and reusable disk-hit evidence, not merely files written or old NULL hooks |
| Matching/invalidation | Exact source/provenance/CPU/emitter compatibility and Linux mapping/backing invalidation; no root expiry caused solely by absence of rediscovery |
| Continuing code-content coherence | Account for guest, Linux uaccess/syscall/kernel and cross-mm writable-alias writes after installation; exact cache-entry matching and projection invalidation alone do not close detection/retirement/order GAPs, including executing code and live links |
| Product acceptance | BusyBox historical proof is separate; Ubuntu still needs real multi-user.target, actual SSH/full PTY and orderly shutdown within bounds; desktop remains the eventual goal |
| Safety/hygiene | Real exit status, orderly cleanup, no surviving owned processes; no inference of success from a marker or zero handles alone |

Historical requests/call, pure-user ratios, 85.7% record-hit rate, mapping census totals and ~330-second Ubuntu progress are context, not fresh HEAD measurements or universal target thresholds. The cache-impl disk-hit results are real separate-branch FreeBSD evidence, not PS5 qualification.

### 8.2 Exit gates and unresolved prerequisites

Every accepted implementation step must preserve protocol/zygote/Linux authority, meet the immediate cap, leave no banned memory-access translation in an accepted memory repair, preserve lifecycle correctness and remain within the current stage. The completed repair must actually use worker-local translation without supervisor translation IPC/fallback, with its effective build mode evidenced; retaining unused legacy machinery until its separate cleanup stage does not relax that behavior. No gate changes fixture semantics to make failures pass. No new probe, fixture rerun or console operation is authorized to supply these evidence obligations.

| Label | Honest completion condition |
|---|---|
| W0 | Historical FAIL remains; no replay required or authorized |
| W1/W2 memory repair | Complete guard-free mapping under fixed ownership/protection/protocol and budget; unresolved top conflicts/GAPs prevent claiming a runnable design today |
| TIW step 3 | Preserve implemented behavior and historical limits; completion requires actual worker-local decode/emission with effective mode evidenced and no supervisor translation fallback; no accepted Ubuntu result is invented |
| TIW step 4 | Separate cleanup only after preceding TIW acceptance; current cache/domain/mapping repairs may precede it and do not depend on completing it; never bundle its deletion into those repairs |
| W3 cache steps | Each corrected JIT step closes its own indexed/domain/eviction criterion and cap before the next begins |
| W4 shared reuse | Real reuse by all workers through one cache, with unchanged runtime contracts and small fixed footprint; C-STORE GAP must be resolved |
| W5 persistence | Actual disk loading of reusable entries with bounded safe publication/eviction; no dropping the cache after failure |

Remove former arbitrary 3×/5× performance targets, ±10% gates, 10 ms stop gate, 80% emission reduction, 1.2 requests/call, 5%-of-Ubuntu fork-copy allowance, whole-VMA-copy-zero requirement and mandatory 500-thread console acceptance. Those were plan/agent choices, not settled user requirements. The user's performance goals still apply: fork/exec essentially zero cost, MIXED not slower than DIRECT, and worthwhile warm-cache gains despite an acceptable slightly slower initial run. Do not substitute numerical inventions for those goals.

## 9. Package briefs

### 9.0 Common header (prepend only when a current step is ready)

> Work only on the current accepted step in `~/lkl-ps5-launch`; ownership/work location is assigned explicitly, not inferred from an old package table. Read the authoritative rules, decision history, AGENTS/IP, this corrected plan and relevant corrected companion sections before editing. Later actual user instructions override older summaries; unresolved spec conflicts stay explicit.
>
> Fix caching and 16 KiB handling within HEAD `86da869`'s working design. Preserve the early zygote, pool/fork route, runner protocol, Linux `mm`/PTE/backing/uaccess authority and proven lifecycle fixes. No W1 host-object recreation, native runner fork, private host-COW authority, ELF edit, launcher change, software memory guard, ordinary instruction emulation, ptrace/debugger runtime mechanism, delivered BSD fault/signal reliance, kernel-memory write or unrelated eager whole-VMA population. Approved whole-VMA copy fallback remains permitted.
>
> The aggregate preallocation-waste cap is 500,000 B per process at every stage, including every thread/cache/system contribution. Demand-zero and shared cache data must actually be used; hash lookups, correct prior-art matching/invalidation/eviction and real disk loading/reuse across all workers are requirements, not optional later omissions.
>
> No console, VM, probe or fixture rerun. No builds/tests unless the actual assignment explicitly requests them. Preserve user work; edit only assigned files; message the owner for genuine shared-contract needs. No invented worktree/branch/cherry-pick policy. No step N+1 bundled into N.
>
> Return exact changes, contracts, prior-art basis, only checks actually run, and unresolved GAPs/risks. Never claim a platform capability or passing acceptance from a build, a printed PASS, stale report or absent record.

### 9.1 Wave 0 briefs

- **P0.1 memory-facts probe:** removed; no new payload/probe or repeat of crashing experiments.
- **P0.2 layout builder/census/relaid images:** remove mandatory relayout/build/upload and any ELF modification. Retain historical layout failures as evidence; they do not authorize rewriting ownership or guest binaries.
- **P0.3 accounting/census/stack painting:** remove diagnostics-first wave and control ABI expansion. Combined accounting remains necessary for a real repair; existing incomplete evidence stays explicit (§4).
- **P0.4 translator stabilization:** retain already-landed baseline fixes, not the obsolete uncapped 16 MiB grant instructions. No new intermediate large allocations or blanket ENOMEM recovery invention. Review the actual failing allocator/eviction path within the accepted cache step.
- **P0.5 bench/metrics/fixtures:** remove new benchmark image, ELF byte patching, queue boots and gate reruns. Use existing artifacts; no benchmarking in place of implementation.
- **P0.6 ext4 window ownership:** remove filesystem-wide allocation/truncate/punch changes as prerequisite architecture. Prior-art alignment is not permission to replace Linux semantics or spend hidden disk/memory preallocation.

### 9.2 Wave 1 briefs (Linux-authoritative mapping; GAP)

- **P1.LC:** no extent-only mm, removal of user PTEs/struct pages, object-window uaccess, replacement GUP/futex/proc/mincore/exec behavior or native-op ABI. **GAP:** compliant guard-free Linux projection design.
- **P1.LS:** no host-only shmem/memfd/SysV data, forced order-2 kernel rings or blanket unsupported-map errors. Preserve actual shared-page and seal semantics.
- **P1.LE:** no root-image fd direct maps, ext4 coherent mode, `O_DIRECT` downgrade, `whole_vma_copy == 0` gate or invented EOF behavior. Approved copy fallback cannot discard Linux file semantics. **GAP:** minimum file-backed mapping changes under fixed authority.
- **P1.LP:** no ELF layout edits, mandatory gap/stack relocation, overcommit retuning or unrelated Linux config removals. Existing grouping/layout stays optimization only. Reconcile the surviving host-object-policy fragment in `config/lkl-systemd.config` narrowly: restore the evidenced prior SWAP setting only in the eventual scoped correction and compare the other disabled symbols individually with their pre-W1 baseline; no blanket enablement. This plan edit changes no config.
- **P1.SW:** preserve restored projection, notifier, pause/revoke and lifecycle contracts. No blanket deletion of PM/native-MIXED/pin/scratch mechanisms before a correct replacement; no bundled supervisor translator deletion.
- **P1.SP:** no `ext_objects.c`, pooled object windows, new fork copy or fabricated native-death SIGSEGV semantics. Keep bound-task Linux entry and cleanup ownership.
- **P1.R:** no ring ABI rewrite, handle table, changed zygote start/fd packing, COPY/CODE_MAP/DISCOVERY deletion or child bootstrap replacement.
- **P1.T:** no W1 exec-range fetch, empty-range pass-through guard stage, flag removal or bundled TIW step 4. Cache invalidation indexing belongs to its own accepted JIT step.

These are scope corrections, not dispatchable implementation briefs. Missing mechanisms remain GAPs rather than guessed contracts.

### 9.3 Wave 2 briefs (guard deletion, not runtime redesign)

- **P2.T:** target no software memory guards, footprint checks, SHARED/PRE/POST access translation or supervisor implementation of guest memory/control semantics. Preserve native relocation, architectural state and dispatch correctness. Do not blindly copy fault-dependent forms or remove protected state without the complete mapping solution. **GAP:** deletion dependencies under the fixed protocol.
- **P2.R/P2.SW:** remove moving-slot/compaction/control-object/GS-stack redesign. No signal-handler or event-kind deletions simply to meet a symbol gate; protocol and required Linux behavior stay intact.
- **P2.SP:** remove carrier-pool/fiber/kernel-stack ownership rewrite. The combined cap still applies; no speculative 16 KiB stack declaration or budget exemption.
- **P2.D:** remove linker-section/image-unmap/zygote rewrite. Existing inherited-image cost remains part of the budget GAP, not permission to alter the working route.

### 9.4 Wave 3 briefs (separate cache-internal steps)

- **P3.T:** implement only the current corrected JIT step in exact **S1 page index → S2 process-domain/thread reuse → S3 demand-zero storage plus safe eviction/reclaim → S4 hash-table completion** order, after the common first-transition block is resolved. Existing hashed dispatch does not move S4 ahead of S3. Derive matching/lifetimes from known working prior art; no blind deletion of generations, links or recovery metadata. Do not bundle S2–S4 because files overlap, and do not make current cache/page repairs await TIW step-4 cleanup.
- **P3.R:** support the current cache step within existing runner/private-range interfaces; small demand-grown backing, no per-thread fixed cache surfaces. Preserve worker-private executable JIT objects and safe pending continuations. **GAP:** exact combined-budget-compliant allocation plan and existing-interface fit.
- **P3.SW:** minimum existing-interface bookkeeping only; no protocol/census expansion or arbitrary range/thread cap increases. Keep Linux VMA reservation and release ordering.

### 9.5 Wave 4 briefs (cross-worker reusable data)

- **P4.T:** real shared-entry lookup/install, exact source and compatibility matching and hashed indexing, with emitted versus installed counters distinguished. Share reusable data; install locally into each worker's own executable storage. Corrected JIT supplies the cache format/design rationale, not a new runtime protocol.
- **P4.Z:** removed: no new zygote masks, fixed fds 9–11, packing limit or REIMAGE transport.
- **P4.S:** bounded shared cache publication/eviction from prior art, not a per-worker replica or invented unbounded merge service. **GAP:** fixed-protocol access/publication contract C-STORE; do not dispatch until specified.

### 9.6 Wave 5 briefs (actual persistence/loading)

- **P5.S:** real disk open/load/reuse, compatible relocatable entries, bounded storage and safe publication/eviction following corrected JIT and useful cache-impl prior art. Do not re-emit purported hits or treat an arbitrary 256 MiB disk quota as a user ruling. Preserve useful demand roots under capacity-based eviction, not rediscovery-age expiry.
- **P5.C:** each accepted step removes only code genuinely made obsolete by its replacement and updates affected docs then. No final sweeping deletion of restored protocol/zygote/lifecycle code; never edit AGENTS/IP. No emitter-freeze rule that forces deferred correctness cleanup merely to manufacture a warm-cache comparison.

## 10. Risks and out of scope

**Outstanding GAPs.**
- **GAP:** complete guard-free 16 KiB mapping with 4 KiB Linux ownership/protection, approved first touch/copy fallback and unchanged protocol, explicitly covering supported enabled VSIB gather/scatter without the inherited caught-fault assumption.
- **GAP:** coherent preservation/migration of the already-working descriptor-authorized signal-free fetch/denial/Linux-resolution path when data mapping and guard-only machinery change; no fresh fetch architecture is called for.
- **GAP:** complete aggregate allocation/charge accounting and exact first-transition reductions/dependencies, including process/thread/transient/shared costs; no demonstrated cap-compliant memory/cache first step or permission to bundle S2 into S1 exists.
- **GAP:** concrete cross-worker/disk-store access, path/config discovery, authorization and safe publication/locking under existing contracts; analyze the existing native syscall/stream/config avenue before treating access as intrinsically impossible.
- **GAP:** continuing code-content coherence after installation for guest RWX writes, Linux uaccess/syscall/kernel writers, dual RW/RX aliases and other-mm shared writers, including executing translations, links and invalidation ordering. Projection changes and installation-time hashes do not solve this.

**Open conflicts:** the five quoted items at the top remain for the user; do not resolve them by widening permissions, rewriting spec or labeling the rejected W1 design approved.

**Safety/evidence risks:** no surviving exact kernel crash trace; no current full Ubuntu acceptance; W0 facts/accounting/layout failures remain failures; passing historical gates and useful separate-branch disk results do not establish a safe runnable combined implementation. The plan must not turn those gaps into another risky baseline/probe campaign.

**Out of scope:** launcher/frontend changes, desktop expansion during the current stage, zygote/runner/fork replacement, Linux memory-model or filesystem ownership replacement, guest ELF edits, kernel writes, unrelated syscall/synchronization optimizations, new block-chaining/return-cache projects and vvar redesign. Keep existing `vdso=0`, storage, host-socket and lifecycle fixes. Ubuntu/systemd/SSH/full PTY and eventually desktop remain product goals, not claims closed by this plan cleanup.
