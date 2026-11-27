# Process code cache: one manager, reusable neutral entries, actual disk recall

Planning only, against `ps5-launch` at `fc979ca28fb6304b1eaf636a68068462b2874acb` (2026-10-23). This file is the active cache plan. Files moved to `abandoned/` are superseded background, **not requirements or implementation instructions**. No source changes, builds, tests, console operations or VMs were performed for this plan. Source inspection, retained-artifact inspection and upstream research are not fresh runtime qualification.

## 1. Scope and decisions

Implement the user's design literally: a new process-code-cache manager owns one hashed translation-data store for all workers/processes, keeps useful entries available in memory, persists them, and recalls them on demand. Workers request entries through the existing shared-control-memory + doorbell + `_umtx_op` wait/wake transport. Decode and emission on a miss remain worker-local. Every worker installs returned code into its **own process-local executable JIT storage**.

**Caching only. Leave software memory guards, native-MIXED descriptors, SHARED_PRE/POST, projection semantics and their emitted behavior exactly as they are.** Their wider design conflicts are not being solved or extended here. Preserve the early pre-LKL zygote/pool creation route, Linux ownership, accumulated lifetime fixes and restored runner protocol. Add cache messages; do not replace that protocol, activate native-runner fork, use ptrace or intercepted BSD faults/signals, edit guest ELFs, change the launcher, or edit `AGENTS.md`/`IMPLEMENTATION_PLAN.md`.

**User rulings, superseding the former cache contract:**

> “Disk input is untrusted: < existing system needs trashed, it's all defective. This is a replacement not additional work”

This is a clean replacement, not an adaptation, compatibility layer or additional cache. Delete the entire legacy cache system at the C2 activation cutover (§7.1); the replacement must not call, import or fall back to any legacy cache loader, codec, store, lookup or trust/regeneration path. Prior implementations remain research/evidence only. `IMPLEMENTATION_PLAN.md` is not edited, but its old untrusted-disk cache requirement is superseded by this user ruling: a structurally intact new-store entry matching the complete key, translator/emitter namespace/version and current content digest loads directly, with **zero guest decode and zero block emission**. Corruption, bounds and exact-content checks remain.

> “supervisor thread works for me I dgaf”

The supervisor-owned manager is accepted. The user's subsequent decisions are:

> “Only manager maps store, this is meant to remove that from the workers. manager can be multi-threaded if needed to serve read requests but write is serial. 500kb can be negotiated later on let's review where we are and make decision then”

Only the manager maps the store; workers never map it. Read-serving threads are permitted if needed; writes, mutation and publication remain serial under one writer. The 500 KB figure is a measurement/review checkpoint, not a blocker for C2/WP6 acceptance: measure the aggregate ledger and present it to the user for a decision, without inventing a new limit or claiming unmeasured compliance.

> “I have a plan to restore signals later on using ptrace but that's a later project so leave self-modifying code as an outstanding task”

Arbitrary self-modifying code—native in-place writes to writable/executable code without a syscall—is an **outstanding task deferred to that later project**, not a prerequisite or open conflict blocking this cache replacement. No stage implements or depends on signal restoration, ptrace or an SMC-detection mechanism. Linux mm-event/page-table invalidation remains in scope.

Recommended choices, with justification and limitations developed below:

| Open question | Recommendation |
|---|---|
| Hash algorithm | `XXH3_64` for the manager's live composite-key hashmap; SHA-256 for guest-content, module-content, codegen-namespace and payload digests. Full keys and exact current guest bytes, not bucket hashes alone, authorize matching. Use new standalone hash dependencies, not code extracted from the legacy cache. The immutable on-disk cdb index uses its specified 32-bit hash, with full-key comparison. |
| Neutral rebasing | New compact native templates plus complete typed relocation/PC/exit records, never legacy records, live structs/pointers or patched direct links. Resolve guest-root, installed-code and runtime-symbol bases in a new worker installer; retain instruction translation and native lowering, not the old cache codec/relocator. |
| Related entries | Learn demanded roots per module; partition their cached records into bounded page/region manifests. Load every mandatory member of the selected manifest together. Do not recursively load its outgoing control-flow graph. |
| Key division | `(codegen namespace, module content identity, module-relative entry offset, source-window digest/length, decode policy)`. Metadata shortcuts locate candidates; actual current mapped bytes remain authoritative. |
| Manager placement | One supervisor-owned service object, with a serial writer and optional read-serving threads, **not a new process or worker-spawn route**. All endpoint requests reach this one owner. |
| Storage | One immutable, read-only-memory-mapped cdb generation, with compact bundle/profile values and a bounded live pending hashmap. Build a replacement generation and atomically rename it; never mutate or resize a mapped published file in place. |
| Worker state | Delete all legacy cache layers and per-thread cache ownership atomically when the replacement activates in C2. Retain only the replacement's process installation domain and tiny per-LWP execution/request state; executable bytes remain process-local. |
| Eviction | Kernel paging for immutable mapped data; bounded manager admission/whole-bundle eviction under capacity pressure; demand-grown local JIT units reclaimed at existing cooperative safe points. No age-based root expiry merely because discovery stopped. |

These are proposals rather than measured PS5 capabilities except the explicitly accepted replacement/direct-load policy, supervisor-owned manager, manager-only store mapping and permitted read concurrency. Aggregate memory is measured and reviewed with the user at C2/WP6, not an activation blocker. Arbitrary SMC remains deferred and blocks no cache stage.

## 2. Verified starting point and evidence boundaries

### 2.1 Checkout and actual baseline payloads

Inspection found HEAD `fc979ca`, whose subject is “Roll back runtime to pre-W0 7a0183b.” Comparing `7a0183b..HEAD` for `host`, `src`, `include`, `patches`, `probes`, `fixtures`, `Makefile` and `sources.lock.json` produced no differences. Changes elsewhere are documentation/history. Existing unrelated uncommitted work is not part of this plan and is not modified.

The retained baseline BusyBox ELF has SHA-256 `d2525ad9016fa4fc0e54ca00526a523cb2b9d493fb254db7d1dffeb29c6e3785`; the retained Ubuntu build ELF has SHA-256 `7be9f7b752cdcbfb51cf855b9e63bf4b32f5698de0fce1a629d1367b5c7e5863`. Both match the baseline report, and both contain `terminal_runner_translation`, a diagnostic compiled only inside `#if RUNNER_LOCAL_TRANSLATION` in `host/freebsd/worker.c:2433-2436`. This is direct artifact/source evidence of the flag-on payloads, not an inference from the Makefile default, which is still **0** (`Makefile:352-354`). `ps5/build-console-stages.sh:21-23,47-48` passes the effective flag into compilation.

Historical baseline, not rerun here: [`artifacts/ps5/20261023T150357Z-pre-w0-baseline/RESULTS.md`](artifacts/ps5/20261023T150357Z-pre-w0-baseline/RESULTS.md), especially lines 13-45:

- BusyBox PASS: `status=0 root_exit=0 forks=8 execs=10 calls=545 orderly=1`, payload EXIT 0, zero leftover handles. Its capture begins during shutdown; a reliable full boot duration is **not available**.
- Ubuntu FAIL: runtime bound 390 s, `status=-110`, `root_exit=-1`, 311,860 Linux calls, no SSH/poweroff, zero leftover handles. Guest `network.target` at **323.968974 s**; `basic.target`, dbus startup, multi-user and authenticated SSH were not observed. Journald starting/started at 45.990428/73.273079 s.
- The wrapper's 371.841 s elapsed time is not a replacement for the guest/runtime timeout. Parseable control-request totals are explicitly partial because log records interleave.

### 2.2 What is actually cached now

Verified in the current sources, not copied from the abandoned plans:

| Fact | Source |
|---|---|
| Old persistent record format is **10**, with an 8 KiB source window and 4 KiB root page | `host/freebsd/translation_worker.c:61-74` |
| `LKL_TRANSLATION_RECORD_CACHE` gates file opening | same file, `1107-1120` |
| Loaded records use `record_cache_allocate(..., false)` | same file, `1181-1187` |
| A useful native hit requires `cache_found && cache_trusted`; untrusted hits call the emitter and replace the record | same file, `4414-4419,4465-4501` |
| Runner `rt_stream_open` and `rt_config` return NULL | `host/freebsd/runner_translator.c:713-719,784-789` |
| Runner host wiring has no `.source` provenance hook; page-image lookup requires `world_readable`, which this runner cannot establish | `runner_translator.c:1197-1227`; `translation_worker.c:4130-4139,4185,3590-3593` |
| Separate `rt_slots[].worker`, with separate translator stack ownership | same file, `143-160,1173-1177,1227,1376-1383` |
| Runner limits are 128 source slots (roughly 1 MiB of source caching), **4 MiB record** and **4 MiB page-image** caches | same file, `49-51,841-843`; source windows above explain the approximate source footprint |
| Translator stacks are **256 KiB**; initial heap grant is **16 MiB**, and this pre-W0 source grows grants geometrically | same file, `32-39,418-425` |
| Initial dispatch table has 8,192 entries; block scratch embeds maximum-sized arrays | `translation_worker.c:38,2417-2432`; `translation.h:202-204,340-349` |
| JIT/control resources have process ownership distinct from the per-LWP translator objects | `runner_trampoline.c:187-195`; existing lifetime paths must be preserved |

Thus the old file path is not useful PS5 native disk recall: the runner cannot open it, and the other loader's disk-native records are re-decoded/re-emitted. Do not “enable” it by teaching every runner libc/file I/O or relabel regenerated records as disk hits.

There is a second enablement gap beyond file I/O: the runner cannot qualify public file-backed **page-image** reuse without the missing provenance hook. This does not mean all record/content cache hits are impossible: ordinary record admission checks `identity.valid`, not `world_readable` (`translation_worker.c:1436-1444`). Preserve that distinction. New manager requests must use the supervisor's LKL-bound `translation_source` path (`worker.c:10116-10170`) for mapping/file provenance and full-window eligibility, while current mapped bytes still come from the worker's existing permitted fetch. No native-mapping guess or file-name hint establishes public-page-cache provenance.

### 2.3 Prior implementation as research and historical evidence only

`~/lkl-cache-impl/host/freebsd/translation_cache.c/.h` and `translation_image.c/.h` contain the separate compact persistent store. Its header defines format 2, image/profile kinds, SHA-256 checksums, root coverage and collect/validate/union callbacks (`translation_cache.h:9-35,53-67`); its image format uses 4 KiB roots, 8 KiB source windows and sorted root offsets (`translation_image.h:7-22,41-59`). These demonstrate useful compact-record and profile ideas, but **none of this old cache/store/codec code or either old file format is imported or adapted into the replacement**. Implement the new manager, codec, namespace and installation path independently from the documented requirements and cited prior art. The actual instruction decoder/emitter, native lowering, transport and memory-emulation semantics are not legacy cache systems and remain in place.

Historical evidence: `~/lkl-cache-impl/PROFILE_REPORT.md:2439-2449` records first dynamic exec **19.440 ms disk-warm versus 89.978/86.354 ms no-directory baselines**, **2 versus 280 discovery stops**, **66 disk-image hits**, and **0 versus 4,826 qualified decode/emits**. These are FreeBSD branch results, not PS5 measurements or proof of a full warm Ubuntu boot improvement. Its whole-PID1 timing qualification remained weaker than its first-exec evidence.

Carry forward root-retention fix **`997e748`** (`~/lkl-cache-impl/README.md:1418-1422` and that commit's profile logic): successful preinstallation removes later discovery stops. A root not rediscovered for 32 execs is not necessarily unused. Keep roots until actual bounded-capacity pressure, not an exec-count timer. Historical reports `agent://HistCache-3`, `agent://HistTranslatorRunner-3` and `local://DECISION_HISTORY.md` explain this distinction; current source and retained artifacts take precedence over their older HEAD descriptions.

## 3. Identity, key division and hashing

### 3.1 Separate identity from location

Use explicitly serialized, length-delimited, little-endian fields; never hash native struct padding:

```
Namespace = SHA256(format/relocation ABI
                   || built translator/emitter/decoder/dispatch object identities
                   || effective codegen options and existing guard-policy ABI
                   || effective host CPU + guest CPU policy + xstate requirements)

ModuleId = SHA256(original guest file contents)             [ordinary file module]
SourceId = SHA256(window_length || exact current guest window bytes)
EntryKey = (Namespace, ModuleId, module_entry_offset,
            window_offset, window_length, SourceId, decode_policy)
```

The old 8 KiB authenticated source window is an appropriate initial granularity: keep its precise root offset, fetched length and any short-boundary semantics rather than hashing guessed or inaccessible padding. Retain a coverage description for every source byte on which the record depends, including a second page. Hash original guest instruction bytes **before instrumentation**, not native emitted bytes or an address-normalized approximation of arbitrary guest constants. The payload has its own digest covering code, relocations, PC maps, exits and source descriptors.

The namespace includes actual built objects, not just a hand-maintained version number or current git SHA. Source-identical builds with different codegen/Capstone/dispatch layouts must not collide. Include the **current** guard/SHARED_PRE/POST emission contract; this cache task does not switch to a different memory policy. Include relocation codec version, pointer width, endianness, page-size assumptions, CPUID/XCR0 policy and host features that affect lowering. Exclude host scheduling/APIC identity only when it has been proved nonsemantic to the generated result; do not alter guest-visible CPUID semantics to make keys stable. FEX's machine/process buckets and box64's independent file/dynarec/architecture version gates are relevant prior art. [FEX-Disk] [Box64]

### 3.2 File module identity

- **Authority:** a SHA-256 content identity for the original guest file, plus its mapped-segment/file-offset description. Main ELF, loader and each library are separate modules. Module offsets are stable ELF/image coordinates, independent of ASLR; record the mapping's file offset and segment virtual-address relationship, not merely `guest_pc - first_native_mapping`.
- **ELF build-id:** a useful lookup hint and diagnostic, not a replacement for content validation. GNU `ld` explicitly says build-id is not a file checksum and does not change when later tools modify the file. [Build-ID]
- **dev/inode/generation/size/mtime/ctime (and an authoritative content generation if available):** session-local memoization hints and file-handle diagnostics. They are not cross-run content authority: timestamps can repeat, inodes are reused, and in-place changes need not replace an inode.
- **Path:** diagnostic only; moving or installing identical content elsewhere must not defeat reuse. Do not use a BSD path as a guest-file authority through the ext4 image.
- Compute the full module digest once per stable file version, using an LKL-authorized file/source reader, not a manager dereference of guest VA or a native-path guess. Stream it without whole-file buffering. Compare authoritative version state around the read; an unstable file gets no persistent module identity. Until identity is available, serve exact-window ephemeral entries rather than delay all execution on a speculative whole-module translation. A metadata shortcut may select a candidate, but every installed window is checked against actual current mapped bytes, including private COW/text-relocation differences.

This is deliberately stronger content matching than some upstream shortcuts. Rosetta binds artifacts to original-image identity; DynamoRIO persists at module granularity with module validation; neither inode nor path alone is sufficient here. [Rosetta] [DR-Paper]

### 3.3 Anonymous code and guest JITs

Use a tagged anonymous identity, not a fake inode: `(anonymous, source/region digest, root offset, decode policy)` in the shared in-boot store; retain `(mm identity, mapping/content generation)` only as installation/coherence metadata. Exact identical bytes can share neutral data across processes if every generated dependency is symbolically representable. Do not store another process's absolute pointers or assume identical virtual addresses imply identical code.

Default disk admission is stable file-backed text and already-qualified **write-then-execute** regions with a stable source snapshot. Anonymous/JIT snapshots can be keyed by bytes and persisted without a per-file profile; subsequent `mprotect`, `mmap`, `munmap` and PTE replacement invalidate the replacement's installations through Linux mm notifications. Arbitrary in-place writes to writable/executable code without a syscall, including such writes through aliases, remain the explicit deferred outstanding task in §9.2. This is not a cache-stage prerequisite. Content checks happen when matching/loading/installing entries, not at every block entry; add no SMC mechanism now. [FEX-Disk] [QEMU] [Local-Contract]

### 3.4 Algorithms and collisions

1. **Live lookup buckets:** `XXH3_64(EntryKey)`, using a pinned xxHash implementation. It handles small composite keys well and is used for FEX's bucket/lookup keys. A bucket hash is never an entry identity. [xxHash] [FEX-Disk]
2. **Content validation:** SHA-256 for `SourceId`, module identity, namespace identity and payload corruption checks, supplied by a new standalone reviewed hash implementation rather than salvaged legacy-cache code. FEX demonstrates the faster alternative, XXH128 plus footprint/length; it is a viable measured optimization, not required for the first implementation. The user has settled direct native loading; these hashes are matching/integrity checks, not a reason to add an authentication or template-regeneration stage. [FEX-Disk] [Local-Cache]
3. **On-disk hashmap:** use stock cdb's specified 32-bit `h = h*33 XOR byte` hash and open addressing, **not a private modified cdb variant**. Its key is the complete serialized key; short hash collisions merely add probes. The file format already specifies empty slots, probing and byte order. [cdb]
4. **All collisions:** compare the complete key, lengths and policy, then compare stored authenticated guest-window bytes with the actual current bytes before installation. Retain multiple candidates rather than overwriting on a short-hash match. A digest-equal/bytes-different candidate is a miss/collision, not permission to execute it. Source bytes can be deduplicated once per bundle/window. Full module-digest collisions cannot authorize wrong code when every dependency window is checked exactly; profiles remain hints. Tests force bucket and digest collisions to prove this behavior.
5. **Payload checksum failure:** reject that record as corrupt and take the replacement's genuine miss path. A matching intact entry loads directly under the user ruling in §1; there is no separate untrusted/regeneration state.

No claims about PS5 SHA/xxHash throughput are made from upstream workstation benchmarks.

## 4. Neutral entries and local installation

“Neutral” means a translation **template whose representation has no live address ownership**. It need not be a byte string that can execute unchanged at every address. A worker applies explicit fixups, checks range constraints, copies into its own JIT aliases and publishes only the completed installation.

### 4.1 New neutral representation and installer

Use the existing translator as an address-dependency inventory, not as a cache implementation to adapt. `translation.h:222-239` currently describes guest/execution/dispatcher-relative and absolute fields; `translation_emit.c:285-304,902-938` identifies guest/host addresses in exit and memory records. The old `freebsd_translation_relocate` at `:1634-1711` is legacy cache rebasing and is not called by the replacement. Its unused `context_pc` illustrates why a complete new symbolic representation is needed. Preserve the actual instruction emitter/native far-RIP lowering and unchanged guard semantics; make the emitter export the new neutral metadata directly.

Define a new compact schema and new relocation installer, independently of the old cache record/image codecs. Each fixup specifies:

- field offset and width; signedness/encoding; next-instruction offset for RIP-relative fields;
- target class: guest-root + addend, installed bundle/code + offset, or named per-install runtime symbol + addend;
- for an optional inter-entry link, the target entry identity/root offset and expected installation generation, never a host pointer.

Normalize address fields to zero/placeholders in serialized native bytes; store PC maps and guest start/end as offsets. Persist the complete neutral native template, including terminal bytes and their fixups, so an intact disk hit needs **no guest decode, block emission or terminal-stub regeneration**. Installation only copies, applies explicit relocations and publishes local metadata. Preserve current guard-related instruction behavior exactly. [Local-Reloc] [FEX-AOT] [ELF-Reloc]

### 4.2 Relocation inventory and behavior

| Address dependence | Neutral representation and installation |
|---|---|
| Copied guest RIP-relative data/LEA operand | Target is guest root + signed delta, not the original guest absolute address. Compute displacement against the new host next-RIP. Use the existing native far-RIP form when the short displacement cannot fit. |
| Internal host branches/literals | Bundle-relative offsets; checked signed relative fixups against the new installed-code base. |
| Dispatcher, context/helper, time-fastcall and existing memory PRE/POST targets | Named runtime symbols resolved from this worker's current dispatcher/context. GS/context offsets remain ABI-versioned offsets; serialize no process/thread context pointer. |
| Direct branch/call exit targets | Guest target coordinates in exit metadata. The runner-local JUMP and Jcc/fallthrough exits use process-local direct links after their targets have been published; neutral templates always retain an unlinked 8-byte slot. CALL remains on the dispatcher: its guarded return-address store can require SHARED_PRE, redirect delta and SHARED_POST before the transfer. The supervisor translator still uses its dispatcher because its staging buffer is not a live atomic RW/RX alias. |
| Absolute host addresses, recovery/continuation PCs, local table/record pointers | Installed-code offsets or runtime-symbol fixups. No old heap/JIT/table pointer survives serialization. |
| Guest-PC constants | Root-relative guest PCs for syscall RCX/fallthrough, call return addresses, PC recovery, exits and memory records; rebase all of them. The prior time-fastcall guest-fallthrough bug is a regression to retain. |
| Ordinary guest immediates that happen to resemble addresses | Preserve them literally unless their meaning is identified by the decoder/relocation metadata. Do not scan for pointer-looking integers. Actual ELF text relocation changes alter current source bytes and therefore matching. |

A near-form encoding is not universally movable. Admit a persistent template only when its address dependencies are representable under the new installer's placement contract: use preserved native far-RIP lowering for guest-address references, bundle-relative forms for internal branches, and named runtime-symbol fixups/nearby veneers for helpers. Do not persist an entry that would require guest decode or block emission to become installable at another valid layout. For a matching intact entry, choose a compatible local JIT placement or an already-stored encoding variant and apply fixups; a placement/resource failure is an installation failure, **not permission to re-decode/re-emit that hit**. Unsupported neutralization remains an explicit non-cacheable cold translation, never an old-cache fallback. Do not retain/call the old cache relocator or expand overflowing instructions in place. [Local-Reloc] [FEX-AOT] [Box64]

Cross-module links are optional hints, not mandatory native dependencies. The conservative FEX disk-cache filter rejecting unrepresentable cross-region targets is relevant: records with a process-layout dependency that cannot be represented safely are not persisted. [FEX-Disk]
Installed runner-local links use an aligned atomic eight-byte source slot and a local, flag-preserving pause poll with an aligned atomic 64-bit target cell, so cross-unit jumps are not limited by rel32 reach. Each target tracks incoming source sites; invalidation revokes them before target retirement, while quiescence retains old code for running LWPs and saved recovery/SHARED_PRE/POST continuations. Fork copies the JIT aliases into a child-private object at the same addresses and keeps local edges; reimage unlinks all edges and keeps only inert neutral FILE candidates. The decode/codegen policy version changes with the terminal layout so previously persisted entries cannot skip the new slot. This follows QEMU's TB-chain incoming-link undo and FEX's runtime delinker; no native link or process pointer is written to a manager bundle.


### 4.3 Worker install transaction

1. Resolve a current, permitted guest source snapshot through the existing fetch/projection path. Capture current mm/image/content generations; no fault-catching read is introduced.
2. Look up the new manager entry/bundle; retrieve immutable bytes into existing transport bulk storage in bounded chunks. Check complete key, namespace/version, structure, payload integrity, source coverage and exact current guest bytes for **every** mandatory member. Matching disk entries proceed directly to relocation/install with zero decode/emission.
3. Allocate actual needed JIT/data/PC-map space in the worker's existing process-owned RX/RW-alias mechanism. There is no shared executable descriptor and no ordinary shared-RX experiment.
4. Apply all fixups in the writable alias/staging, resolve runtime symbols, check integer overflow, widths, branch reach and recovery-map bounds. Build local exit/table metadata. Recheck source generations under the existing invalidation/publication synchronization.
5. Publish the complete manifest's dispatch entries with release ordering only after all members are installed. Other LWPs either see the old installation or the complete new one. A failed member rolls back unpublished allocation; the demanded root can then follow the ordinary local-miss path as a separate installation.
6. Runtime dispatch hits remain entirely in-worker. No manager request on a hot block entry, return, memory access or direct transfer.

This copies new neutral DATA once into necessary local executable storage; it retains no second worker-local reusable-template cache. FEX's staged relocation/publication and box64's relocated installation are prior art. The historical local compact codec is evidence only, not code used by this path. Their Linux signal/remap mechanisms are **not** adopted for PS5. [FEX-AOT] [Box64] [Local-Cache]

## 5. Related-entry grouping: learned demand, not graph distance

### 5.1 What prior art actually supports

| Option | Evidence and evaluation |
|---|---|
| Per-module learned working set | FEX codemaps record `(FileId, BlockOffset)` and its offline compiler unions observed roots. DynamoRIO persists executed basic blocks per module. box64 saves translated blocks per mapped binary/library. These support learned module demand. Rosetta AOT is whole-image, image-identity-bound service reuse, **not evidence that Rosetta learns profiles**. [FEX-AOT] [FEX-Offline] [DR-Paper] [Box64] [Rosetta] |
| Page/region bundles | The historical compact-store format demonstrates 4 KiB roots/8 KiB windows, but its codec is not reused. FEX serializes code pages/entrypoint tables and finalizes a bounded page range to cover its fixups. New independently encoded bundles give bounded I/O/install cost and explicit co-load membership; whole-module preload can install large cold regions unnecessarily. [Local-Cache] [FEX-AOT] |
| Direct-link-graph closure | QEMU can unchain a missing/invalid target and fall back to lookup. Graph reachability is not a working set; indirect edges are unknown, calls reach cold libraries and cycles can pull in a whole program. FEX does not generally persist its `BlockLinks` graph in the inspected AOT header path. Do not use a fixed depth or transitive closure as the loader policy. [QEMU] [FEX-AOT] |
| Traces/superblocks | More formation policy, duplicated code and invalidation/recovery coupling. DynamoRIO's documented persistent path supports basic blocks, not traces. The existing instruction emitter already emits blocks; the replacement needs a new record schema, not a different translation-unit formation policy. [DR-Docs] [DR-Paper] |

### 5.2 Recommended lookup/load algorithm

- Retain current translation blocks as the semantic entry unit. Keep one bounded learned root set per module/namespace, including loader and library roots, accumulated from actual **demanded** cache lookups/translations. Do not add execution instrumentation or translate unreachable blocks just to fill a profile.
- Build immutable manifests anchored initially on the current 4 KiB root page/8 KiB source window. Combine adjacent learned pages into a region only when it reduces requests within the explicit byte/root budget. Start with no automatic beyond-page graph exploration. A complete single entry that is larger than the preferred bundle target is streamed as its own bundle, not truncated.
- Each manifest explicitly lists entry keys, required source windows, root coverage, compact data/PC/relocation records and mandatory shared helpers. A manifest is independent of other manifests: outgoing control transfers use dispatch unless an independently installed target is available.
- On module admission or first module miss, fetch its learned-root manifest index. Select the demanded bundle first, then additional **previously demanded** bundles within a fixed install-byte budget; the learned order is a locality/prefetch hint, never permission to execute without exact source checks.
- `LOOKUP(module, offset, source identity)` is a hashmap lookup. Entry metadata points directly to its bundle; `BATCH_LOAD` retrieves those manifest members. There is no scan of every stored chunk, BFS depth, guessed indirect target or whole-program graph closure.
- “Load related entries at the same time” has a precise boundary: **all mandatory members of the selected manifest are staged, validated and published together**. If one fails, that group is not partially published. Other module bundles are optional independent groups and need not delay the demanded group. This definition prevents an unbounded “all related code” requirement.
- Merge newly observed roots/coverage into a new immutable bundle/profile revision; do not freeze the first sparse image. Retain old revisions while a load transaction uses them. Evict useful roots only for capacity pressure; `997e748` rules out discovery-age expiry. [Local-Cache]

Initial **tuning limits**, not measured optimums: target at most 64 KiB of compact data per normal bundle, stream replies in at most 64 KiB chunks using existing bulk slots, cap any one entry at its validated existing code/metadata maxima, and cap preinstall work by bytes rather than “N degrees.” The codec must derive the maximum complete entry size from `translation.h` bounds, including PC/relocation metadata; 64 KiB is the existing **code-only** bound, not a safe total-record limit. Host tests cover oversized-but-valid single entries. Tune budgets only from hit/first-exec/footprint measurements, without changing entry semantics.

## 6. Manager placement, transport, API and concurrency

### 6.1 One owner, no process-route change

The manager is one supervisor-owned cache service object, not a Linux guest process, second LKL instance, new zygote child or replacement worker route. It owns the global registry, pending hashmap, mapped generation, capacity policy and file I/O. One writer serializes mutation and publication; optional read-serving threads use immutable generation leases. Only the manager maps the store; all worker processes/LWPs request data through cache IPC. No per-application shard or per-worker file/mapping.

The service is initialized in the existing supervisor/service lifetime, after the established early zygote creation where appropriate, and shut down with the existing orderly service teardown. Never fork the live supervisor to obtain it. A manager thread doing storage work does not execute Linux semantics without the existing bound-task/CPU-ownership callbacks. Rosetta is prior art for one narrow-IPC cache owner, not for importing its Mach service or privileged process architecture. [Rosetta]

Store files are outside the guest ext4 filesystem, e.g. `/data/lkl-code-cache/`, selected through supervisor-side cache configuration. Add no runner file-opening requirement and no launcher/image policy. Cross-payload reuse is through the same namespace file; cross-process reuse in a payload is through the single manager.

### 6.2 Extend the existing event/reply path

Current control ABI is **30** (`control_page.h:23`), not the version in older rollback reports. `control_page.h:97-121,124-148` has syscall/ISLAND worker events and supervisor request/reply operations. Its existing bulk area has 16 slots of 64 KiB (`:31-40`). Append `RUNNER_EVENT_CACHE` and `RUNNER_REQUEST_CACHE_REPLY`, with LOOKUP/BATCH_LOAD/PUBLISH inside a bounded wire header. Preserve existing state ownership, event sequences, doorbell publication/rearm and wait/wake order. Bump the protocol version coherently for these additions only; extend `request_ops[RUNNER_REQUEST_ISLAND_REPLY + 1]` and related bounds in `control_page.c`/`worker.c`. Retain `sizeof(page) <= RUNNER_CONTROL_FIXED_BYTES`; do not enlarge every endpoint's fixed prefix. Do not revive W1 object interfaces or repurpose SYSCALL as a cache syscall.

The concrete template is `runner_trampoline_island_request`/`island_request_body` (`runner_trampoline.c:4015-4061`): publish a RUNNING→PARKED event, use the existing service loop on `page->state`, and return to the inline translator only after the final reply. On the supervisor side, extend `control_wait_event` beside ISLAND and add a cache reply helper shaped like `freebsd_control_island_reply` (`control_page.c:2860-2888`), which enqueues the final reply, publishes REPLY_READY and wakes the state word (`control_page.c:539-548`). No new socket, mailbox or syscall transport.

For asynchronous manager work, the **proposed** cache handler copies a bounded request into an endpoint-owned pending descriptor, records `claimed_sequence`/`resume_generation`, releases the resume owner and returns the existing internal no-event result rather than blocking the event thread on disk. The manager release-publishes completion to that descriptor and calls the existing `guest_worker_event_kick` (`worker.c:5186-5191`; interface contract `include/guest_worker.h:449-460`). Before claiming another endpoint event, its normal owner checks completed cache work, reacquires the resume/transaction ownership, verifies live/image/sequence identity and sends CACHE_REPLY. It does not let the manager thread independently claim or resume a worker. Cancellation removes the pending descriptor's endpoint reference and makes late completion harmless. The existing ISLAND handler's unlock/relock and stale-generation checks (`worker.c:5956-5975`) are the local ordering model. Host state-machine tests must prove no lost kick or completion/reimage/exit race.

Bulk transfer must respect the existing private-range checks: `copy_memory_unlocked` rejects the runner-private image range (`control_page.c:1483-1540`). Use the control mapping's bulk area directly while the cache event owns it, or an already Linux-reserved metadata/heap staging range permitted by the existing COPY path; never borrow an arbitrary runner pointer. Reserve local space before a load transaction or suspend/restart that transaction explicitly if ISLAND space is needed. The cache-wait service loop must retain the existing incompatible-op exclusions and terminal-reply ordering, while leaving projection, EXIT and the existing SHARED_PRE/POST behavior intact.

Path: missing LWP → existing shared endpoint/cache event → ordinary doorbell/wake → normal supervisor event owner → global cache service → completion kick to that owner → CACHE_REPLY + `_umtx_op` wake → missing LWP continues. Disk work holds no event/resume owner, Linux CPU lock, projection lock or process installation lock. This extends delivery, not worker creation or Linux memory authority.

### 6.3 Client API and wire semantics

A small freestanding client API in the runner translator, using no libc TLS:

```
cache_lookup(source_identity, root, policy) -> MISS | HIT(descriptor)
cache_batch_load(manifest, cursor, destination_span) -> chunk + next_cursor
cache_publish(neutral_manifest, demand_roots) -> accepted | deduplicated | not_stored
```

The descriptor is a manager-generation/record handle, not a pointer or guest address. Requests carry protocol version, operation, endpoint sequence, image/mm generation, namespace, key and lengths; replies echo request identity, integrity/match result, manifest revision, total length and cursor. Existing bounded bulk slots carry source descriptors and new compact data. No native pointer is accepted as a wire offset. Handles cannot outlive their bounded load transaction. A matching intact disk entry is an ordinary HIT, never UNTRUSTED.

- **LOOKUP:** candidate match and group descriptor; source/content identity included. A miss translates on the worker, not on the supervisor. Module-profile metadata can be returned with the descriptor.
- **BATCH_LOAD:** exact immutable manifest revision, bounded byte range, mandatory-members list and checksums. Chunking does not make partially installed code visible. End-of-transfer/cancellation releases its manager-generation lease.
- **PUBLISH:** worker-generated neutral records plus exact source snapshots/coverage and demanded-root updates. The manager validates serialization/namespace and deduplicates/merges coverage before publication. `accepted` means live shared-cache visibility; it is distinct from durable-checkpoint completion. `not_stored` under capacity/I/O pressure is a counted cache-admission failure, not a guest execution failure: installed correct local code remains usable. Do not conceal repeated admission failure as “cache success.”

The protocol has no dedicated translate operation. Installs, not invocations, incur cache IPC. Existing syscall, SHARED_PRE/POST, projection, reserve/release and lifecycle messages are otherwise unchanged.

### 6.4 Concurrency and lock ordering

- One writer serializes entry/profile mutation, publication and generation switches; optional read-serving threads use immutable snapshots and leases. No per-app lock hierarchy. Requests are bounded per endpoint and chunked fairly.
- Concurrent publishes of the same full key compare content/coverage and produce one immutable union, or retain distinct collision candidates. Concurrent first misses may both emit; first correct publication wins/deduplicates. Do **not** add a distributed translation-claim/lease scheduler just to avoid this rare duplicate work.
- Local installation is single-flight per `(process, root, image generation)` so siblings do not install the same bytes repeatedly. LWP execution contexts, FS/GS, guest registers and outstanding continuations remain separate.
- Shared process scratch/decoder ownership is acquired for local CPU work only. Before any manager/ISLAND/supervisor wait, turn the operation into a bounded resumable install descriptor and release scratch/installation ownership. No shared private stack or live C frame may be handed to another LWP while its owner is parked. Pending records/source bytes needed after the wait have explicit request ownership, not borrowed decoder scratch.
- Invalidation has priority over a stale install: before publish, compare the process image/content generation and drain existing deferred invalidations. REIMAGE/EXIT cancels pending requests; late replies are discarded without touching a new image or freed endpoint. A waiting cache caller must remain reachable by existing cooperative pause/termination paths.
- Manager map references are short leases while copying a reply; workers never dereference its mapping. Retire an old generation only after leases drain. Do not hold manager ownership while waiting for a worker acknowledgment or the Linux CPU.

These apply existing immutable-publication and safe-retirement patterns rather than altering process semantics. [DR-Paper] [FEX-AOT] [Local-Cache]

## 7. Worker cutover and memory accounting

### 7.1 What disappears and what remains

**C2 is the atomic replacement activation and complete legacy-deletion stage.** C0/C1 create and host-test only new independent components; they neither adapt old cache components nor add a second active runtime cache. Every retained translation build mode uses the same new manager interface after C2; no compatibility switch, dual write, old-record importer, old format reader or legacy fallback remains. Actual decoder/emitter/native execution, projection, SHARED_PRE/POST, zygote and transport primitives stay; their old cache ownership does not.

The deletion inventory is mandatory and belongs entirely to **C2**, with affected callers/tests/tool settings changed in that same stage:

| Delete | Exact replacement boundary / affected source |
|---|---|
| Format-10 file magic/version/header/record serialization, append/load/recovery, persistent counters and `LKL_TRANSLATION_RECORD_CACHE` loader | Remove the `persistent_record_*` / `record_cache_*persistent*` machinery in `translation_worker.c`; no format-10 file is read, migrated or consulted by the new manager. Existing files are ignored, not silently deleted outside the cache's ownership. |
| `trusted` record classification, `cache_trusted` checks, validation/regeneration allocations and untrusted re-decode/re-emit branch | Delete the legacy paths inventoried at `translation_worker.c:1181-1187,4414-4419,4465-4501`; the new store's matching native entries install directly. Keep only the replacement's genuine miss/corruption/namespace-mismatch path. |
| All source-identity/source-content, record and page-image caches | Delete their legacy structs, tables, locks, hashing, admission, pinning, unions, LRU/capacity policy, lookup/store functions, cache-specific stats and shutdown/reimage resets in `translation_worker.c`/`.h`. New manager and installation indexes are independent implementations, not renamed old layers. |
| Old decoder memoization/shared cache | Remove old cache tables/counters/lookup/insert/reset ownership from `x86_decoder.c`/`.h`; retain the instruction decoder itself for cold misses. No legacy decoder-cache shortcut survives under another name. |
| Per-thread `rt_slots` cache/translator domains | Delete `rt_slots[].worker`, its old `rt_slot` array/cache ownership, per-slot creation/destruction/reimage/invalidation/counter plumbing, 256 KiB translation stacks and old fixed cache bounds. Move necessary registers/FS/GS/continuations to new tiny active-LWP execution state and installations to the replacement process domain; do not retain the old `rt_slots` cache as a compatibility path. |
| Old cache-backed heap/code-store allocation policy | Remove cache-owned initial 16 MiB heap grants, large up-front tables and code-store reservations when switching to the new demand allocator. Preserve non-cache protected-range/guest-memory semantics and existing Linux reservation transport. |
| NULL `rt_config` and `rt_stream_open` hooks | Delete these functions and their runtime-table registrations in `runner_translator.c`, plus cache-only stream/config callback slots, helpers and libc wrappers when their last consumers are removed. Any unrelated translator diagnostic options are supplied explicitly through the retained non-cache configuration path, not through a resurrected NULL hook or compatibility adapter. |
| Legacy cache config/environment | Remove `LKL_TRANSLATION_RECORD_CACHE`, old cache-file naming/setup and `LKL_TRANSLATION_IMAGE_VERIFY`, plus `source_cache_slots`, `record_cache_bytes`, `page_image_cache_bytes`, `RT_SOURCE_CACHE_SLOTS`, `RT_RECORD_CACHE_BYTES`, `RT_PAGE_IMAGE_CACHE_BYTES` and cache-only runtime locks/callbacks. Do not recognize these settings as aliases for new manager options. Do not import branch-only `LKL_TRANSLATION_CACHE_DIR` / `LKL_TRANSLATION_CACHE_BYTES` / `LKL_TRANSLATION_IMAGE_CACHE_BYTES` machinery. |
| Legacy cache test/tool wiring and active documentation | Replace old cache expectations/settings in `Makefile:297`, `scripts/perf-suite.py:95`, `scripts/probe-exec-performance.sh:44`, `scripts/probe-performance.sh:31,70` and legacy counter parsing in `scripts/summarize-performance.py`. Replace cache-only tests with new-system tests; preserve native instruction/rebase correctness cases as independently specified cases. Update active non-spec documentation in C2; historical artifacts and abandoned plans are not rewritten. |
| Old cache record/image codec/rebaser interfaces and glue | Delete after migrating every caller in C2, including cache-only `freebsd_translation_relocate`, cache-specific image verification and `freebsd_translation_worker_forget_globals` ownership. No old cache-impl codec/store source is imported. New neutral metadata comes directly from the preserved instruction emitter; new installer/codec code is independent. |

The new manager has new explicit supervisor-side options and counter names, with no legacy aliases. No cache-specific option is retained merely for historical scripts. This inventory changes only the plan now; implementation removes the named source in C2, not in this planning task.

One **native process** installation domain replaces `rt_slots[].worker` domains for threads sharing that native address space: shared installed-PC hash lookup, PC-recovery metadata, guest-page→installed-block index, JIT allocation units and incoming-link metadata. These are necessary executable-installation state, not a second reusable translation store. Different native processes, including zygote-pool fork children, retain separate executable installations. They reuse manager DATA; they do not inherit another process's executable JIT objects.

Per LWP retain only its existing execution context/FS/GS/recovery/continuation state and a small request/install continuation. No per-LWP translator, decoder, source cache, JIT arena, 256 KiB translation stack or heap grant. Cache request state should be tens of bytes, with a **128-byte maximum added per active LWP** as a design target; use active allocation, not a fresh 64-slot reserved array. Necessary suspended operation data is demand-allocated and charged, not hidden under this number.

The freestanding translator still needs a real stack on a miss. Allocate/reuse process-owned service scratch/stack on demand, with explicit exclusive ownership and the resumable handoff above. Do not just shrink 256 KiB to an unproved small constant. Establish maximum stack use and bounded decoder/emitter scratch with the host tests before selecting its size; release idle scratch when it is not needed rather than allocating one copy per thread.

### 7.2 Demand allocation, bounded JIT storage and eviction

- No initial 1/4/4 MiB cache allocations, 16 MiB heap grants, 8,192-slot empty installation tables, or 256 MiB code-store reservation for the new cache path.
- Allocate exact required compact metadata, growing by the native 16 KiB allocation granule where required. Keep table capacity proportional to **live installed** blocks; tombstones and retired historical records do not cause permanent high-water growth. Include simultaneous old/new table and allocation-unit tail slack in accounting.
- Use small demand-grown executable units with existing PS5-owned JIT aliases and placement constraints. The kernel may page their backing, but no large unused sparse reservation is assumed free. Keep generation/local-page indices so retirement touches affected live blocks, not all historical records.
- On local capacity pressure, stop affected process LWPs at existing safe points, remove dispatch entries, undo any incoming links and remove recovery/index metadata **before** reusing units. A unit with an outstanding SHARED_PRE/POST continuation, recovery PC or executing LWP cannot be reused. Preserve that path exactly; defer reclamation rather than rewrite its memory semantics.
- Implement safe full-domain flush/retry in the **new** installation allocator when selective reclamation cannot be proved; do not retain the old cache allocator/flush implementation as a fallback. Coarse cache-unit recycling may avoid needless flushes without a new per-block policy. Preserve the existing execution safe-point/continuation semantics while replacing the cache-owned storage logic. QEMU's full-buffer flush and DynamoRIO's coarse unit organization provide prior art. [QEMU-Flush] [DR-Paper]
- Local eviction does not remove the neutral manager entry, so a later install can be a cache hit without decode/emission. Manager eviction does not revoke already-installed executable code; source invalidation is separate.

### 7.3 Aggregate memory measurement and user review

Use **500,000 bytes per process across all systems** as the current review reference, negotiable by the user after measurement, not a C2/WP6 acceptance blocker. Count unused committed memory, rounding/slack, resize overlap and unused reservations in a separate sparse-VA ledger too. Demand-zero does not prove zero waste; distinguish used guest/translated data from unused capacity.

The proposed cache has no unconditional per-worker allocation and reuses endpoint bulk storage. Initial cache-slack design targets, subject to the measured user review, are:

| Owner | Cache-owned unused/slack ceiling, including transients | Notes |
|---|---:|---|
| Worker process | 65,536 B | JIT/metadata tail slack, hashmap spare slots and scratch retained while idle, combined; active-LWP state is allocated only for active LWPs and still charged |
| Manager's supervisor process | 196,608 B | Both cdb-generation empty-slot overhead during replacement, pending-map slack, allocation tails and added thread-stack unused capacity combined |

These are design ceilings, **not measured footprints or exemptions from other systems' allocations**. Set the immutable-store row cap initially to 8,192 total typed rows: stock cdb's two-slots-per-row format then costs approximately 64 KiB of empty slots per generation, or 128 KiB during replacement, plus its 2 KiB header per generation. The pending table and scratch must fit the remaining manager ceiling. Stored payload data is demand-mapped, not duplicated as a fully resident 64 MiB heap cache. A manager thread's default libc stack reservation is not exempt: explicitly size/account it after stack-use evidence, or the proposed supervisor ceiling fails.

For each process report the measured terms against the current reference:

```
non_cache_waste + cache_waste + per_thread_waste + transition_slack <= 500000
```

The current unchanged runner already reserves a large descriptor table, control/service/signal stacks and alias arena (`runner_trampoline.c:329-368`; `control_page.h:31-40`). Their reservation, commitment and use are different quantities; this plan cannot honestly prove the equation from existing comments or from an RSS total. The worker's proposed 64 KiB is not automatically available if the other systems use more than 434,464 B.

**C2/WP6 review checkpoint:** produce the source-derived and measured aggregate ledger, show any excess over the current reference, and present the results to the user for a decision. An excess is not a blocker for WP6 activation or acceptance. Do not claim compliance by excluding allocations, silently raise the limit, or redesign non-cache memory systems; a negotiated budget or wider memory change requires the user's later decision.

## 8. Mapped hashmap storage, publication, growth and eviction

### 8.1 Why an immutable mapped hashmap

Use the kernel's ordinary demand pager on a manager-only, read-only mapping of the published file. This satisfies the user's mapped-hashmap idea without embedding locks, native pointers or mutable live structs in a shared file. Workers do not each map the full store; they use the manager and retain only their installed code. No `mlock`/eager read of every payload. Normal kernel-internal page faults are allowed; catching BSD faults in the runtime is not introduced.

Choose **stock cdb** for the immutable hashed outer index: simple documented format, full-key probing, no added database engine. Do not invent a mutable mmap hashmap with torn bucket writes, recovery locks and allocator metadata. LMDB is good prior art for a single writer, immutable/COW reader roots and the dangers of long reader lifetimes, but bringing in a B+tree engine or imitating its dual-meta-page transaction machinery is unnecessary for a small rebuildable cache. [cdb] [LMDB]

The replacement has a new compact payload codec and a new hashed mapped outer index under one manager. Neither format-10 nor cache-impl's format-2/LTCIMG02/multi-pack implementation is retained, imported or adapted. Their compactness, root-retention and measurement lessons are prior art only; they provide no runtime dependency or compatibility format.

### 8.2 File and value format

One `Namespace.cdb` active generation in the supervisor cache directory. The cdb outer layout is its standard 2,048-byte header, sequential length-prefixed key/value records and 256 open-addressed hash subtables, with 32-bit little-endian offsets and a less-than-4-GiB format limit. The proposed disk cap is far below that. [cdb]

Use typed keys/values:

- `META`: magic, cache schema/compact-codec/relocation versions, namespace hash, generation, byte/row limits and generator identity.
- `ENTRY + EntryKey`: bundle/revision identity and root index; allow enumerated collision candidates, not a destructive overwrite on digest equality.
- `BUNDLE + bundle identity`: exact source-window bytes/coverage, sorted root offsets, compact emitted bytes, guest/host PC records, relocation records, exits and complete member list. No pointers, link generations, lock state or process-local permission cache. Each value carries its checked length and SHA-256 of its canonical payload.
- `PROFILE + module/namespace`: bounded learned root/region records and demand ordering. Profile data is a preload hint; its checksum or module identity never bypasses exact source validation.

Bundle identity includes its member/content digest and revision. Referenced bundle/member rows must exist in the same complete generation; publication may not leave an entry pointing into a missing pending object. Reject unknown required fields/kinds/versions, malformed lengths/counts, integer overflow, out-of-range indexes, invalid relocation coverage and duplicate mandatory roots. A validated complete single-entry maximum is derived from the existing emitter limits; a malicious length is not an allocation instruction.

Keep the content bytes required for collision checks once per bundle/source window. Do not persist native `freebsd_translation_block` padding or its maximum unused arrays. [Local-Cache]

### 8.3 Atomic live and durable publication

There are two visibility points, separately counted:

1. **Live:** manager validates a complete worker publish, merges/deduplicates it, then inserts its immutable descriptor into the pending hashmap. All workers can retrieve it. A partially received multi-chunk record is not visible.
2. **Durable:** stream old retained records plus pending updates into an exclusive same-directory temporary cdb, finish its index, validate the new structure, flush file data, rename over `Namespace.cdb`, then sync the directory. Only then report the checkpoint durable. Follow the existing cache-impl/box64 temp→flush→rename pattern. [Local-Cache] [Box64] [Rename]

Keep the old file descriptor/mapping until all generation leases finish; rename does not invalidate its inode. Never `ftruncate` or overwrite a published mapped inode: that could turn ordinary reads into SIGBUS and would require a forbidden recovery assumption. Never expose a mapping of an incomplete temporary file. Crash before rename leaves the old generation; crash after publication leaves a complete new generation, subject to actual filesystem durability. A failed sync/rename leaves the old usable generation and a counted error, not a fabricated durable hit. Remove only manager-owned orphan temporary files during later orderly recovery.

Implement a new nonblocking writer lock and generation/namespace leases, following the cited single-writer/immutable-reader pattern rather than reusing old cache lock code. This prevents two payload instances from writing/collecting one namespace concurrently. A loser may use the replacement's live manager and read a complete immutable generation; it reports persistence unavailable rather than corrupting the file. Console sync/rename behavior is exercised through normal orderly checkpoint/reopen, not a crash experiment.

### 8.4 Growth and eviction

Initial tuning caps: **64 MiB active disk generation**, **8,192 total typed rows**, and at most **4 MiB of actual pending payload** before a checkpoint/admission decision, with the pending index itself demand-sized. These are manager-global caps, not per process. An individual record still has a smaller checked codec-derived maximum. Include profiles, sources, hash-table space and metadata in the disk cap; do not count only native code bytes. A replacement needs up to another active-generation-sized temporary file and an overlapping mapping; document that transient disk/VA cost explicitly.

Growth is a new immutable generation, never a live remap/rehash. Commit the journal during runtime within the bounded sync interval, independently of new publishes and cdb work. Build and atomically publish bounded cdb compactions only on the background runtime thread, coalescing active writes; service lookups and journal appends continue while it builds. Shutdown only stops and joins those threads: it never requests a checkpoint or flush, and store close never supplies missing durability. A crash may lose only the unsynced bounded-latency journal tail; it may not expose half a native entry or cdb generation. The append-only journal retains its fixed row/byte admission cap after compaction because safe reclamation would require a journal-generation manifest and offset migration.

At capacity, evict **whole independent bundles** and their orphan ENTRY rows, and then profile roots that can no longer be retained. Use least-recent-demand/clock-style bounded metadata or oldest-demand ordering at checkpoint; prefer the already-demonstrated bounded profile policy over an elaborate global optimizer. Root removal happens for capacity, never merely because successful preinstallation stopped rediscovery. Do not mark every prefetched root “demanded” just because it was seeded. Old/invalid namespaces are removable only when inactive; never unlink an active namespace out from another payload. box64's invalid-first/oldest pruning and the local bounded root replacement are the relevant disk-pressure prior art. [Box64] [Local-Cache]

Kernel page eviction handles physical residency of clean mapped payload pages; the manager does not need a second LRU copy of all mapped bytes. Logical file-size eviction and local executable-code eviction remain separate responsibilities.

### 8.5 Direct native disk recall: user ruling applied

The user explicitly replaced the old policy:

> “Disk input is untrusted: < existing system needs trashed, it's all defective. This is a replacement not additional work”

The old untrusted-disk/template-regeneration contract **does not apply to the new cache**. `IMPLEMENTATION_PLAN.md` remains untouched; this later user ruling is the authority for the replacement. There is no UNTRUSTED status, disk-specific re-decoder, emitted-template verifier, signature service or authentication prerequisite.

On lookup/load, check the new file's structural bounds, complete entry key, translator/emitter namespace/version, effective CPU/policy identity, current guest-content digest/exact bytes and payload corruption checksum. **If they match, load, relocate and install the native entry directly, with zero guest decode and zero block emission.** A matching entry from a previous payload start follows exactly the same installer as a live-manager entry. Host and PS5 warm-restart tests must demonstrate this, not merely file reads.

Malformed/truncated/corrupt entries and key/content/version mismatches are rejected as real misses. The replacement's worker-local translator emits only for those misses or genuinely absent/non-cacheable entries, then publishes to the new manager. It never consults an old cache or re-emits an otherwise matching disk hit. Hashes remain integrity/matching tools; the user ruling removes an authentication requirement rather than making hashes signatures.

Published files remain manager-owned immutable snapshots. Never resize a mapped inode or catch a BSD fault to recover from truncation; use a complete private snapshot before mapping if a source file cannot be kept immutable. That is mapped-file lifetime safety, not an untrusted-native-code state or a reason to regenerate code. [cdb] [Box64] [Rename]

## 9. Linux mm invalidation, deferred self-modifying code and open decisions

### 9.1 Cache matching and Linux mm-event invalidation

**Reusable data matching:** after bytes change, they do not match an old source key. Immutable old neutral records can remain in the global store for another mapping/run whose bytes still match. No need to delete all translations of a file on every private COW.

**Installed-code invalidation on Linux mm events:** retain invalidation for `mprotect`, `mmap`/`MAP_FIXED`, `munmap`, PTE replacement/COW and exec/image changes. When the existing Linux notification path changes execution authority or replaces source backing, retire affected installed entries before the corresponding resume, preserving synchronous projection/pause/recovery semantics. Implement new cache-owned page indexes, incoming-link revocation and safe reclamation; retain none of the old cache implementations. Index every guest page used by a translation, including cross-page windows, and preserve already-supported alias associations. A permission-only change need not evict unrelated content-addressed manager records, but still receives the existing local authority/dispatch handling. [QEMU] [Local-Contract]

Cache requests carry mm/image/content generations. If a Linux mm event arrives between LOOKUP, BATCH_LOAD and publication, cancel the stale installation. Unmap/remap, permission changes, PTE replacement, exec and existing write-then-execute transitions update local installation identities/indexes before resume. Existing file/truncate notifications continue to invalidate where already provided; this plan adds no new all-writer detection requirement. Private COW can retire one process's installation without deleting neutral manager records that still match another process's bytes.

### 9.2 Outstanding task — arbitrary self-modifying code, deferred

The user has explicitly set the boundary:

> “I have a plan to restore signals later on using ptrace but that's a later project so leave self-modifying code as an outstanding task”

**Outstanding/deferred:** detecting and coherently invalidating native in-place changes to code on writable/executable pages **without a syscall**, including unnotified writes through writable aliases. Current install-time hashes and Linux mm notifications do not detect every such later write. Record that limitation honestly; do not claim the replacement solves arbitrary SMC.

The user plans signal restoration via ptrace in a **later project**. This plan neither designs nor implements that project. Arbitrary SMC is **not a prerequisite, open conflict, stage gate or acceptance criterion** for C0–C6; no cache stage waits for it. The cached code's normal Linux mm-event invalidation in §9.1 proceeds independently.

Do **not** add per-block entry hashes/checks, per-store instrumentation, write-protection/fault interception, signal handlers, ptrace, new polling, or any other SMC detection mechanism now. Source digest/exact-byte checks during a requested cache load/install remain ordinary matching/collision checks, not a continuing SMC-monitoring scheme. Software guards and SHARED_PRE/POST remain exactly unchanged. QEMU/box64 SMC mechanisms are research context only, not requirements for this work. [QEMU] [Box64]

### 9.3 Explicit conflicts, not silently resolved policy

1. **Aggregate memory review:** measure all-system allocations and slack, compare with the current 500,000 B reference, and present the C2/WP6 ledger to the user for a decision. This is not a WP6 acceptance blocker or permission to redesign non-cache systems.
2. **Guard policy:** repository history/spec conflict over software guards remains, but the **current explicit assignment is to leave them exactly unchanged**. This plan neither removes, optimizes nor expands them; cached entries are versioned for the actual current emitter policy.
3. **Host acceptance venue:** the fixed documents mention FreeBSD runtime acceptance, while current instructions prohibit another VM campaign. Here “host first” means portable codec/hash/storage/concurrency/allocator tests on the development host and reference fixture results where appropriate, **not** using a Linux VM/FreeBSD VM as the runtime under test. Real runtime acceptance is on the PS5 within the current bounds.
4. **Storage access — decided:** only the manager maps the store; workers never map it. Optional manager read-serving threads are allowed, with serial writes and publication.

**Resolved:** supervisor-owned manager, manager-only mapping, optional read concurrency with one serial writer, and replacement/direct-disk loading are user decisions. Arbitrary SMC is deferred with no cache-stage dependency. Aggregate memory remains a measured user-review decision at C2/WP6, not an activation/acceptance gate. No unimplemented work is claimed qualified.

## 10. Small stages and current-stage-only briefs

Each brief contains only its named change/proof/tests and the relevant fixed constraints. Do not dispatch stage N+1 in a stage N brief. Host tests run first; console work is only the changed stage's bounded normal operation, never a new risky capability/crash probe or an unchanged baseline rerun. No tests are run by this planning task.

**Unchanged console limits:** BusyBox runtime/watchdog/collector **145/175/180 s**; Ubuntu **390/420/450 s**; other established stages **180 s**. Use existing orderly termination, ownership/EXIT/status collection and before/after process evidence. Do not increase timeouts, upload a root image per test, change the launcher/zygote, run VMs or substitute a printed PASS for actual exits. A later foreground-zygote assignment is unrelated and is not incorporated into cache testing.

| Stage / current-stage brief | What it proves; host first | Bounded console evidence and explicit non-goal |
|---|---|---|
| **C0 — independent replacement core and allocation contract** | Specify the exact cache/non-cache ledger, new neutral schema, new relocation installer and bounds. Implement standalone host-testable codec/hash/installation-domain components without importing or invoking legacy cache code. Tests cover hash vectors, forced collisions, short/cross-page windows, root unions, corrupt counts/offsets, two guest bases/unrelated host bases, far displacement boundaries and guest RCX/return-PC fidelity. Establish stack/scratch sizing. | No console run for standalone core/ledger work. No old cache is adapted, activated as a dependency, or used to validate a new hit. The existing runtime is merely the unmodified starting point until C2; record any aggregate allocation deficit before activation. |
| **C1 — independent new manager and cache transport** | Implement the supervisor-thread manager and LOOKUP/BATCH_LOAD/PUBLISH transport against the C0 schema, including bounded admission, immutable live entries, cancellation and endpoint lifetimes. Host tests exercise real new-manager publish→lookup→load between clients, simultaneous endpoints, chunks, duplicate publishes, queue pressure, teardown and late completion. No legacy cache adapter, dual write, old loader or codec; no disk work in this brief. | No production cache activation or console cache run before C2. Transport integration is compiled/host-tested against preserved transport primitives; its first real-runtime console exercise is the complete replacement cutover in C2. This avoids depending on the old cache or allocating both systems. |
| **C2 — atomic replacement activation and total legacy deletion** | Activate the new manager/client and process installation domain for every retained translation mode; implement demand-grown bounded miss/JIT allocation. Delete **every item in §7.1 in this stage**, including format-10, all old caches, untrusted re-emission, per-thread ownership, NULL hooks, old settings/callbacks/aliases and affected tests/tools. No compatibility/fallback. Host tests cover cold/direct hits, siblings, fork/vfork/exec/threads, FS/GS/recovery, invalidation, safe flush and transition accounting. | Changed dynamic/fork/thread ≤180 s, then BusyBox 145/175/180. Prove cross-worker zero-decode/emit installation and process-local JIT ownership. Measure aggregate allocations and present the ledger to the user for a decision; 500 KB is negotiable, not an acceptance blocker. Prove old machinery absent, not flag-disabled. No profile/disk work. |
| **C3 — new learned-module profiles and co-load bundles** | Extend only the replacement with authoritative module/offset identities, new immutable root unions, profiles and bounded group selection. Test libraries, ASLR/path changes, same-inode/mtime/build-id replacement, COW, anonymous snapshots, group rollback/missing members, valid large entries and capacity-retention behavior specified independently from historical `997e748`. Import no old profile/image code or format. | Changed dynamic exec/library workload ≤180 s; BusyBox only if its startup changes. Prove complete selected-group publication and fewer warm requests/stops without speculative decode. No restart-persistence claim. |
| **C4 — new mapped store and direct zero-decode disk recall** | Add only the new stock-cdb store, compact typed values, manager-owned mapping, bounded replacement/eviction and writer leases. Host failure tests cover receive/build/fsync/rename/directory-sync boundaries, corrupt/oversized/wrong-version/wrong-content records, collisions, disk-full and concurrent access. Matching intact entries must load directly; no UNTRUSTED or regeneration branch exists. No old-format import/reader. | Normal orderly checkpoint→payload restart→lookup/install, other stage ≤180 s. Prove actual disk hits and **zero decode/emits on the first matching disk-warm execution**. Corruption/mismatch cases are misses, not revalidation of valid hits. No console crash/corruption experiment, and no Ubuntu campaign in this brief. |
| **C5 — pressure and Linux mm-event invalidation acceptance** | Exercise bounded new-cache recycling and the retained invalidation contract: `mprotect`, `mmap`/`MAP_FIXED`, `munmap`, PTE replacement/COW, exec, cross-page windows and source-generation changes during load. Preserve existing file/truncate/alias notifications where available. Host forced-small-cap tests repeatedly recycle storage without freeing live continuations/links. Arbitrary in-place SMC is deferred and not tested or required here. | Only changed relevant established fixture(s) ≤180 s; BusyBox 145/175/180 if lifecycle paths change. Prove affected old installations disappear before resume after Linux mm events, fresh installations reflect the new mapping/content, and storage stays bounded. Add no per-entry/per-store SMC checks, faults/signals or ptrace; leave guards/PRE/POST unchanged. |
| **C6 — cache acceptance against the retained baseline** | Freeze the implementation identity/configuration and verify the per-run metric accounting. Host first: matched cold/live-warm/restarted-disk-warm fixture runs and allocation/counter consistency; no unrelated benchmark or launcher project. | BusyBox within 145/175/180; stock Ubuntu within 390/420/450. Compare progress to the retained pre-W0 artifact, and compare empty-store/live-warm/restarted-warm runs of the **new** payload under matched settings. Capture actual exits, progress and failure. Ubuntu improvement is evidence, not a guarantee cache-only work fixes its other failures. |

C0 and C1 build only independently specified new components and do not route any new functionality through the old cache. C2 is the single coherent activation **plus deletion** of the whole legacy cache; no temporary adapter, dual cache, intentionally cacheless interval, compatibility importer, old setting alias or fallback is allowed. All later stages extend only the replacement. Each stage retains already-established size, invalidation and admission bounds; C5 adds pressure coverage, not the first implementation of bounds. None of these stages changes software guards, SHARED_PRE/POST or the zygote route.

**No stage depends on arbitrary self-modifying code support or the user's later signal/ptrace project.** C2/C5 invalidation work is Linux mm-event/page-table handling only, as specified in §9.1.

## 11. Metrics and acceptance receipts

Use per-image/exec identities, not just native PID (exec-in-place reuses it). Distinguish:

1. **Lookup rates:** total demand lookups; live-manager hits; disk-index candidates; direct disk-native hits; byte/namespace/structure/relocation rejects; genuinely cold misses. There is no untrusted/regenerated-record category. Report root/bundle denominators separately; prefetch is not demand.
2. **Avoided work:** guest decode count, block emit count, relocation count, content-check bytes/time, local installs and duplicate misses. Every matching live/disk-native hit installs with zero guest decode, zero block emission and no stub regeneration. A file read alone is not a hit.
3. **IPC and grouping:** LOOKUP/BATCH_LOAD/PUBLISH count/bytes, chunks, group members, partially failed groups, preload usefulness, first-demand stalls, manager queue/checkpoint time. Cache queries must not appear on steady installed execution.
4. **Latency:** first `exec` through first guest progress/completion under matched definitions; main/loader/library install times; in-boot repeated exec versus **fresh-payload disk-warm first exec**. Report actual distributions/sample counts and both absolute/relative changes; no unsupported statistical claim from a single pair. Preserve cold overhead, not just best warm time.
5. **Footprint:** report manager active/pending/checkpoint bytes/rows, mapped versus resident bytes, worker JIT/data, unused tails, transition peak, sparse VA, all reader/writer thread stacks and per-active-LWP overhead. Present measured per-process aggregate waste against the current 500,000 B reference at WP6 for the user's decision; report the outcome without treating excess as an automatic acceptance failure.
6. **Correctness/lifecycle:** executed source versions, cancelled stale installs, generation leases, handles before/after, root/payload exits, shutdown/reap outcomes and any unexpected native death. No discarded failed samples.
7. **Ubuntu comparison:** report journald start/started, network.target, basic.target, dbus startup, multi-user, authenticated SSH and orderly poweroff if observed. Baseline anchors are 45.990428/73.273079 s for journald, **323.968974 s network.target**, no basic/dbus/SSH and **311,860 calls at runtime timeout**. Count progress and calls within the same bounds, and preserve timeout as FAIL. There is no reliable retained baseline BusyBox boot duration to fabricate.

Every receipt records source/namespace identity, payload SHA-256, effective `RUNNER_LOCAL_TRANSLATION=1`, CPU/codegen policy, root-image identity, new cache mode/file generation, integrity/match result, limits, raw logs and real command/payload statuses. A restarted payload with kernel filesystem pages still warm is a valid disk-recall case if the old manager is gone and records demonstrably come from the file; label it accurately.

Acceptance requires complete legacy deletion without fallback, cross-worker reuse, direct disk-native recall with zero decode/emits, exact matching/rebasing, bounded complete groups, Linux mm invalidation, bounded pressure reuse, a measured aggregate-memory ledger and user-review checkpoint, and honest bounded BusyBox/Ubuntu receipts. The 500 KB reference is negotiable, not an automatic WP6 blocker. Arbitrary SMC remains deferred; direct disk admission is settled. Historical 19.4 ms is motivation, not a PS5 threshold.

## 12. Cited prior art and local sources

Upstream sources were inspected for this plan; mutable main/master references are observations as of 2026-10-23 and should be pinned to an exact revision before implementation copies code. Their allocation sizes, security assumptions, signals and process models are not requirements here.

- **[xxHash]** [xxHash v0.8.3 README](https://github.com/Cyan4973/xxHash/blob/v0.8.3/README.md): XXH3 64/128 variants, small-key/hash-table use, portability and collision properties. Performance numbers there are not PS5 measurements.
- **[FEX-Disk]** [FEX `DiskCache.cpp`](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/Source/Interface/Core/DiskCache.cpp): `MakeLookupKey`, machine/process buckets, module-offset keys, guest-footprint XXH128 checks, multimap candidates and relocation filtering. [Config options](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/Source/Interface/Config/Config.json.in) show disk/AOT/lazy caching is opt-in/WIP; do not represent it as universally qualified behavior.
- **[FEX-AOT]** [FEX `CodeCache.cpp`](https://github.com/FEX-Emu/FEX/blob/741e146/FEXCore/Source/Interface/Core/CodeCache.cpp): `ParseCodeMap`, `AppendBlock`, `SaveData`, `SelectCodeRangeToFinalize`, `FinalizeCodePages`; learned offsets, page tables, relocations and staging. Its fault-driven lazy finalization is not adopted.
- **[FEX-Offline]** [FEX offline compiler](https://github.com/FEX-Emu/FEX/blob/main/Source/Tools/FEXOfflineCompiler/Main.cpp): codemap aggregation and compilation of recorded offsets for a FileId, `.new` cache output. Profiles are not permission to translate arbitrary targets.
- **[Rosetta]** [Apple Platform Security: Rosetta 2](https://support.apple.com/guide/security/rosetta-2-on-a-mac-with-apple-silicon-secebb113be1/web): system-service query, read-only artifact handles, original-image identity binding and deterministic AOT. Apple's signatures are its own platform design, not a requirement or open blocker for this user-approved replacement.
- **[Box64]** [box64 `dynacache.c`](https://github.com/ptitSeb/box64/blob/main/src/tools/dynacache.c), [installation in `custommem.c`](https://github.com/ptitSeb/box64/blob/main/src/custommem.c), [block byte checks](https://github.com/ptitSeb/box64/blob/main/src/dynarec/dynablock.c), [author's release explanation](https://box86.org/2025/10/new-box64-v0-3-8-released): per-file/options reuse, three version gates, relocation, `.tmp`/fsync/rename, invalid-first/oldest pruning. Its path/size shortcuts and X31 checks are not our content/trust authority.
- **[DR-Paper]** [Bruening and Kiriansky, *Process-Shared and Persistent Code Caches*, VEE 2008](https://www.burningcutlery.com/derek/docs/procshared-VEE08.pdf), §§2.2–4: module unit, executed basic blocks, OS demand paging, identity/validation, trusted producer and temp/flush/rename publication; traces deliberately excluded.
- **[DR-Docs]** [DynamoRIO binary-translation API: persistent caches](https://dynamorio.org/API_BT.html#sec_pcache): basic-block-only persistence, module/client/TLS compatibility. TLS-offset sensitivity is a caution to use symbolic local references, not a reason to key this cache by another process's actual TLS pointer.
- **[QEMU]** [QEMU translator internals](https://www.qemu.org/docs/master/devel/tcg.html): page→block lists, incoming-link undo, cached target lookup and why SMC needs continuing detection. Its SIGSEGV/software-MMU mechanisms are not allowed PS5 solutions.
- **[QEMU-Flush]** [QEMU `translate-all.c`](https://github.com/qemu/qemu/blob/master/accel/tcg/translate-all.c): full-buffer flush/retry under exclusive/serialized execution on allocation pressure; simple safe fallback rather than unsafe live per-block recycling.
- **[cdb]** [D. J. Bernstein, *A structure for constant databases*](https://cr.yp.to/cdb/cdb.txt): exact immutable hashmap file format, 256 subtables, empty-slot sentinel, linear probing, 32-bit offsets/hash and full stored keys.
- **[LMDB]** [LMDB documentation](http://www.lmdb.tech/doc/) and [design slides](http://www.lmdb.tech/media/20130329-devox-MDB.pdf): single writer, COW snapshots, page reuse and long-reader reclamation constraints. Architectural comparison, not a proposed new dependency.
- **[Build-ID]** [GNU ld `--build-id`](https://sourceware.org/binutils/docs/ld/Options.html#index-build_002did): build-id explicitly is not a checksum of later file contents.
- **[ELF-Reloc]** [System V ABI relocation](https://refspecs.linuxfoundation.org/elf/gabi4+/ch4.reloc.html): explicit field offset, symbol/type and addend model. The JIT record format is not an ELF rewrite.
- **[Rename]** [FreeBSD `rename(2)`](https://man.freebsd.org/cgi/man.cgi?query=rename&sektion=2&format=ascii): same-filesystem name replacement and atomic existence guarantee. Durability still requires checked file/directory synchronization on the actual target filesystem.
- **[Local-Reloc]** `host/freebsd/translation.h:222-239,390-395`; `translation_emit.c:285-304,902-938,1634-1711`; existing `probes/freebsd_translation_rebase.c` and `probes/freebsd_translation_far.c` are the local native-rebase regression starting points.
- **[Local-Cache]** `~/lkl-cache-impl/host/freebsd/translation_cache.c/.h`, `translation_image.c/.h`, root-retention commit `997e748`, and branch evidence in §2.3: research/history only. No old cache/store/codec/profile code or format is imported, adapted or used as a runtime fallback.
- **[Local-Contract]** `REPO_RULES.md:285-311,321-351`; `IMPLEMENTATION_PLAN.md:324-347` for private installations, alias-aware invalidation and bounded storage. Its old disk-untrusted clause at `:375-378` is superseded for this replacement by the verbatim user ruling in §1/§8.5; the document itself is not edited. The current caching-only scope and later user rulings control this plan; superseded plans provide no requirements.

## Execution graph

This is a dispatch plan, not implementation or qualification. Paths below are relative to this checkout; newly named files are proposed files, not claims that they exist at HEAD. Inspection anchors are `control_page.h:23,97-148`, `translation.h:202-220,330-395`, `runner_translator.c:143-160,1197-1227`, and `worker.c:5186-5191,10116-10201`. The control ABI starts at 30; CACHE is appended **after FETCH_FAULT**, not inserted before it. Each stage closes before any next-stage WP starts. Within a stage, only the actual interface dependencies below serialize work.

### WP0: contracts frozen before fan-out

WP0 is the first C0 package. It publishes `host/freebsd/code_cache_contract.h`, `host/freebsd/code_cache_client.h`, `host/freebsd/code_cache_manager.h`, `host/freebsd/code_cache_store.h` and `host/freebsd/code_cache_install.h`, plus canonical byte-vector tests in `probes/code_cache/contracts/`. These headers declare the following contract, with compile-time layout assertions and portable explicit LE encode/decode functions declared, not packed-struct casts. WP0 owns declarations; implementation WPs must not edit them concurrently. A contract correction returns to the integration owner and blocks affected consumers until the revised vectors land.

**Common encoding and errors.** On-wire/on-disk integers are little-endian, two's-complement for signed values; no native padding, pointers, `bool`, `size_t` or enums are serialized. The C shapes below specify field order; repeated arrays follow their count in the stated order. Reserved fields are zero and unknown flags/required versions are rejected. `cc_digest` is 32 bytes. Success statuses are `CC_OK=0`, `CC_MISS=1`, `CC_HIT=2`, `CC_DEDUP=3`, `CC_NOT_STORED=4`, `CC_DONE=5`; failures are `CC_BAD_FORMAT=-1`, `CC_VERSION=-2`, `CC_STALE=-3`, `CC_CANCELLED=-4`, `CC_BOUNDS=-5`, `CC_INTEGRITY=-6`, `CC_CONTENT=-7`, `CC_PLACEMENT=-8`, `CC_CAPACITY=-9`, `CC_IO=-10`, `CC_BUSY=-11`, `CC_UNREPRESENTABLE=-12`. These are cache-domain codes, not BSD/guest errno numbers. MISS permits cold translation; PLACEMENT on a matching hit does not. NOT_STORED does not fail already-correct guest execution.

**K — key and namespace.**

```c
typedef struct { uint8_t b[32]; } cc_digest;
struct cc_key {                         /* canonical length 128 */
    cc_digest ns, module, source;
    uint64_t entry_offset, window_offset;
    uint32_t window_length, decode_policy, identity_kind, reserved;
};
```

`identity_kind=1` means full original-file SHA-256; `2` means anonymous stable snapshot digest; `3` means ephemeral exact-window identity with module zero and no disk/profile admission. Offsets use original file/image coordinates for kind 1 and snapshot-relative coordinates for kind 2/3. Source is SHA256(LE32(window_length) || exact bytes). Initial window is at most 8192 bytes, with actual short length, never padded. Live hash is XXH3_64(canonical 128 bytes, seed 0), pinned xxHash v0.8.3; disk hash is stock cdb starting at 5381, `h=(h*33)^byte` modulo 2^32. Both compare full keys and exact source bytes; collision candidates remain distinct. Namespace input is an ordered TLV sequence: LE16 tag, LE32 length, bytes, increasing unique tags for codec/reloc ABI, built decoder/emitter/dispatch/translator object digests, effective codegen flags, current guard ABI, pointer/endian/page assumptions, CPUID/XCR0 and effective host lowering features (§3.1). WP0 specifies those tag numbers 1–8 and canonical flag strings; the integration owner supplies actual object digests, never a git-SHA substitute.

**N — neutral entry and fixups.**

```c
struct cc_entry_header {                /* canonical length 196 */
    uint8_t magic[8];                   /* "CCENT001" */
    uint16_t schema, reloc_abi;          /* both 1 */
    uint32_t total_bytes;
    struct cc_key key;
    uint32_t code_bytes, fixup_count, pc_count, exit_count, source_count;
    cc_digest payload_sha;              /* SHA256(bytes after header) */
};
struct cc_fixup {                       /* 32 bytes */
    uint32_t field_offset, next_offset, target_member, symbol;
    int64_t addend;
    uint8_t width, encoding, target, flags;
    uint32_t reserved;
};
struct cc_pc {                          /* 24 bytes */
    int64_t guest_delta;
    uint32_t code_offset, code_length, guest_length, kind;
};
struct cc_exit {                        /* 40 bytes */
    uint32_t kind, code_offset, stub_offset, flags;
    int64_t guest_delta, next_delta, target_delta;
};
struct cc_source {                      /* 56 bytes, then exact source bytes */
    int64_t root_delta;
    uint32_t length, flags;
    cc_digest digest;
    uint32_t first_guest_page, page_count;
};
```

Canonical order is header, code, fixups, PC rows, exit rows, one 40-byte exit extension per exit, then source rows with immediately following bytes. Each extension is LE32 exit_index, LE32 flags, and the full 32-byte canonical operand frozen by WP0. Exit flag bit 0 is TARGET_PRESENT (distinguishes absent target from guest-root delta zero); extension flag bit 0 is OPERAND_ADDRESS_PRESENT; other flag bits are rejected. Guest/source deltas are signed relative to entry guest root, never host PCs. `first_guest_page` is signed root-relative floor-divided page coordinate encoded in 32 bits; page_count covers all dependencies including the second page. Source flags are zero. PC and exit kinds retain current semantic numeric meanings, not live structs. WP0 freezes the operand/recovery field inventory; unrepresentable dependencies are rejected, never omitted.

Fixup width is 1/2/4/8; encoding `1=unsigned absolute`, `2=signed absolute`, `3=signed PC-relative`; target `1=guest root`, `2=member installed-code base`, `3=runtime symbol`. target_member is a manifest member index for target 2, otherwise zero. symbol is zero except target 3. `next_offset` is zero except encoding 3; computation is target base + addend minus installed entry base + next_offset, with checked signed arithmetic and width. All serialized patched fields are zero; overlapping fixups are rejected. Flags are zero. Runtime symbol ids are `1=context`, `2=dispatcher`, `3=memory_pre`, `4=memory_post`, `5=time_fastcall`, `6=recovery`, resolved to the current process/LWP ABI without persisted context pointers. Any further current emitter symbol must be explicitly inventoried and assigned by WP0 before fan-out. Optional direct links are never persisted; exits dispatch until the independently installed target and current generation permit local linking. Complete terminal bytes are included.

Code ≤65536, fixups ≤6176, PCs ≤2306, exits ≤2, source descriptors ≤2 with total exact bytes ≤8192. The exact complete entry cap is **327172 bytes**: 196 + 65536 + 6176×32 + 2306×24 + 2×(40+40) + 2×56 + 8192. Sources partition depended-on coverage without gaps. No 64 KiB total-record assumption; HIT installation never expands instructions or regenerates terminal stubs.

**B — bundles and profiles.**

```c
struct cc_bundle_header {               /* 64 bytes */
    uint8_t magic[8];                   /* "CCBND001" */
    uint64_t revision;
    uint32_t total_bytes, member_count, source_count, flags;
    cc_digest digest;
};
struct cc_member {                      /* 140 bytes */
    struct cc_key key;
    uint32_t entry_offset, entry_bytes, root_index;
};
struct cc_profile_header {              /* 88 bytes */
    uint8_t magic[8];                   /* "CCPRF001" */
    cc_digest ns, module;
    uint64_t revision;
    uint32_t root_count, reserved;
};
struct cc_profile_root {                /* 56 bytes */
    uint64_t root_offset, demand_ordinal;
    cc_digest bundle_digest;
    uint32_t flags, reserved;
};
```

Bundle identity is SHA256(LE64(revision) || canonical bytes after its header); header digest contains it. Members sort by entry_offset then full key; every member is mandatory and duplicate roots are rejected. Bundle-relative entry ranges are checked and do not overlap tables. Bundle flag bit 0 selects shared sources: each entry source reference is a checked LE32 bundle-source index instead of an inline source row, with exact source windows stored once in the bundle. Other bundle flags are rejected. WP0 vectors freeze shared and inline forms; standalone entries are self-contained. Profile roots sort by root_offset; demand_ordinal records actual demand, never prefetch; profile flags are zero. At most 8192 roots and 8192 total typed rows. Normal bundle target ≤65536 bytes; oversized valid singleton streams whole. Additional preinstall budget is 65536 compact bytes beyond the demanded group; never truncate mandatory members. Root revisions union until capacity eviction, never exec-age expiry.

**W — existing-transport wire.**

```c
struct cc_wire {                        /* 136 bytes */
    uint8_t magic[8];                   /* "CCWIRE01" */
    uint16_t version, op;               /* 1; LOOKUP=1,BATCH_LOAD=2,PUBLISH=3 */
    uint32_t flags;
    uint64_t sequence, endpoint_cookie, image_gen, mm_gen, content_gen;
    uint64_t transaction, manager_gen, revision;
    uint32_t total_bytes, cursor, chunk_bytes, bulk_slot;
    int32_t status;
    uint32_t reserved;
    cc_digest digest;
};
```

The header is 136 canonical bytes; WP0's vector asserts 136 and the wire header length constant is 136, independent of native struct padding. Header is at start of one existing 65536-byte bulk slot, leaving 65400 bytes per chunk. Existing event/request scalar fields carry slot index and header length; there is no new fixed-prefix array. Cache event is numeric 12, appended after FETCH_FAULT=11; CACHE_REPLY is appended after ISLAND_REPLY, preserving every existing value. The integration owner bumps control ABI 30→31 once and updates all bounds/producer/consumer checks coherently. No new transport, syscall, wake word or independently resumed endpoint.

Flags are FIRST=1, LAST=2, CANCEL=4, RELEASE=8; other bits rejected. All requests and replies echo op, sequence, cookie and three generations. `digest` is SHA256(complete canonical transaction body), not the individual chunk. LOOKUP has transaction=0, one complete K followed by source descriptors/exact bytes; HIT reply body is bundle digest plus LE32 mandatory count and LE32 total bundle length. It returns a nonzero endpoint-scoped transaction lease, manager_gen and immutable revision. MISS returns no lease. BATCH_LOAD names that exact lease/revision, empty request body, requested cursor and chunk limit; reply body is immutable bundle bytes, contiguous cursor, total size constant. LAST/DONE ends copying and releases lease; RELEASE with zero chunk releases early. Source checks for every member remain worker-side authoritative.

PUBLISH first chunk uses transaction=0; manager assigns a nonzero endpoint-scoped receive id and echoes next cursor. Body is LE32 bundle_bytes, LE32 demanded_root_count, complete B bundle, then that many LE64 root offsets. Subsequent chunks name the receive id; cursor must exactly equal bytes received. FIRST/LAST with full-body digest is required; no partial publication. LAST returns OK/DEDUP/NOT_STORED and releases receive state. CANCEL releases either receive/load transaction. Handles are never reused within an endpoint cookie; no handle crosses an endpoint/image lifetime. One outstanding transaction per endpoint; per-LWP callers serialize through the existing endpoint owner and keep ≤128 added active-LWP bytes. Endpoint-owned buffers survive asynchronous waits; a completion carries claimed sequence/resume generation and can only be replied by the normal endpoint owner after identity recheck. Late completion is STALE/discarded. Manager never holds event/resume, projection, Linux CPU or install locks across disk I/O.

**A — worker/client and service APIs.**

```c
struct cc_client; struct cc_manager; struct cc_domain; struct cc_load;
struct cc_span { uint8_t *data; uint32_t bytes; };
struct cc_match { struct cc_key key; const uint8_t *sources; uint32_t bytes; };
struct cc_handle { uint64_t transaction, manager_gen, revision; uint32_t bytes, members; };
int cc_lookup(struct cc_client *, const struct cc_match *, struct cc_handle *);
int cc_batch_load(struct cc_client *, struct cc_handle *, uint32_t cursor,
                  struct cc_span destination, uint32_t *written, uint32_t *next);
int cc_publish(struct cc_client *, const uint8_t *bundle, uint32_t bytes,
               const uint64_t *demand_roots, uint32_t count);
void cc_cancel(struct cc_client *, struct cc_handle *);
int cc_manager_submit(struct cc_manager *, uint64_t endpoint_cookie,
                      const uint8_t *request, uint32_t bytes);
void cc_manager_cancel(struct cc_manager *, uint64_t endpoint_cookie);
int cc_install_stage(struct cc_domain *, const uint8_t *bundle, uint32_t bytes,
                     struct cc_load **);
int cc_install_commit(struct cc_domain *, struct cc_load *);
void cc_install_abort(struct cc_domain *, struct cc_load *);
```

Client calls return only after final existing-transport reply, not by parking with shared decoder scratch held; caller-owned input/output spans remain valid until return. Batch destination never exceeds its stated capacity; bytes are copied, no manager pointers escape. `cc_manager_submit` copies the complete bounded request before return; completion callback supplied at manager creation transfers an owned reply buffer to endpoint pending state and kicks its owner. Manager-create callbacks are explicit alloc/free, completion/kick, and bound-LKL source-reader hooks; no implicit libc TLS. WP0 freezes their exact prototypes and the domain allocator/safe-point/runtime-symbol resolver callbacks in the owned headers from the above ownership rules before consumers start. Installer stages own unpublished allocation until commit/abort; commit generation-checks and publishes all members atomically; failure leaves none visible. An existing Linux mm event invalidates affected page-indexed installations before resume.

**S — store.** Stock cdb outer format is unchanged (§8.2), <4 GiB, capped at 64 MiB and 8192 typed rows. Typed key prefix is one byte: META=0 (key length 1), ENTRY=1 (128-byte K plus LE32 collision ordinal), BUNDLE=2 (32-byte digest), PROFILE=3 (32-byte namespace +32-byte module). Every value begins `LE16 schema=1, LE16 kind, LE32 payload_bytes, digest[32]`, SHA256 of following payload. META payload is `"CCSTORE1"` + namespace[32] + LE64 generation + LE64 byte_cap + LE32 row_cap + LE32 codec_abi + LE32 reloc_abi + generator_digest[32] (100 bytes). ENTRY payload is bundle_digest[32], LE64 revision, LE32 root_index, LE32 reserved. BUNDLE/PROFILE payloads are B above. Collision ordinals start at zero, contiguous per exact key; enumeration stops at first missing ordinal and has checked row limits. Referenced rows must be in the same generation; pending publication owns a complete object graph.

Store API in WP0 freezes `cc_store_open/lookup/release/checkpoint/close` with opaque generation leases, borrowed immutable spans valid until release, and a streaming checkpoint iterator. Only the manager maps structurally validated immutable snapshots; workers never map the store. One writer mutates pending state (≤4 MiB payload), serializes publication/checkpoints and holds the nonblocking inter-payload writer lease. Optional manager read-serving threads hold generation leases; retirement waits for all leases. Never truncate/overwrite a mapped inode. Durability is separate from PUBLISH. Storage access is decided and is not a WP11 blocker.

### Work packages, ownership and acceptance

Size is relative: S = small isolated component, M = several implementation/test files, L = cross-cutting runtime integration. Each package includes its own tests in the exclusive directory listed. Existing shared files are owned only by the stage integrator; other WPs deliver callable modules, not competing patches to them. Ownership transfers only across the explicit wave barrier.

| WP / stage / goal / size | Exclusive editable paths (no concurrent owner) | Inputs → published outputs | Host acceptance; console acceptance |
|---|---|---|---|
| **WP0 / C0 / freeze contracts / M** | Five headers listed above; `probes/code_cache/contracts/` | Whole plan + current emitter/transport inventory → K/N/B/W/A/S, byte vectors, exact callback and exit-extension inventory | Canonical sizes/vectors, reject malformed fields, complete emitter dependency inventory; no console |
| **WP1 / C0 / allocation ledger / M** | `probes/code_cache/ledger/`, `artifacts/code-cache-ledger/` | WP0 allocation/ownership contracts + existing allocations → source-derived committed/use/slack/VA ledger and stack-sizing evidence | Account all systems and transition overlap per worker/supervisor; explicitly flag deficit against 500000; no console |
| **WP2 / C0 / hashes and codec / M** | `host/freebsd/code_cache_codec.c`, `host/freebsd/code_cache_hash.c`, `host/freebsd/code_cache_hash.h`, `vendor/code_cache_hash/`, `probes/code_cache/codec/` | WP0 K/N/B/S → canonical codec/hash implementation and bounded validators | SHA/XXH vectors, forced bucket/digest collisions, short/cross-page bytes, malformed counts, oversized valid singleton; no console |
| **WP3 / C0 / independent installer/domain / L** | `host/freebsd/code_cache_install.c`, `probes/code_cache/install/` | WP0 N/A + mock host aliases/source/safe-point callbacks → independent relocation, atomic domain/index/reclaim implementation | Two guest/unrelated host bases, far boundaries, RCX/return PCs, rollback, invalidation race, live continuation recycling; no console |
| **WP4 / C1 / live manager / M** | `host/freebsd/code_cache_manager.c`, `probes/code_cache/manager/` | C0 gate, WP0 A/W/B, WP2 codec → bounded immutable live manager, completion queue and leases | Real publish→lookup→load between clients, dedup/collisions, chunk cancellation, capacity/queue pressure, teardown; no console, no disk |
| **WP5 / C1 / transport/client integration / L** | `host/freebsd/code_cache_client.c`, `host/freebsd/control_page.c`, `host/freebsd/control_page.h`, `host/freebsd/runner_trampoline.c`, `host/freebsd/runner_trampoline.h`, `host/freebsd/worker.c`, `include/guest_worker.h`, `probes/code_cache/transport/` | C0 gate + WP0 W/A; manager stub obeying A while WP4 runs → ABI31, dormant CACHE transport/client, endpoint ownership/cancel plumbing | Actual shm state machine with manager harness, late replies, REIMAGE/EXIT, private-range/bulk checks, no lock over wait; no console/activation |
| **WP6 / C2 / atomic activation and legacy deletion / L** | `host/freebsd/translation_worker.c`, `.h`, `host/freebsd/runner_translator.c`, `.h`, `host/freebsd/translation_emit.c`, `host/freebsd/translation.h`, `host/freebsd/x86_decoder.c`, `.h`; all WP3/WP4/WP5 paths after C1 closes; affected probes/scripts in §7.1; `probes/code_cache/cutover/`; active non-spec cache docs | C1 gate + WP1 ledger + WP2–5 → all retained modes on replacement, complete §7.1 deletion | Lifecycle/correctness/deletion tests; measure aggregate ledger and present to user at WP6 (500 KB is negotiable, not a blocker); dynamic/fork/thread ≤180 s then BusyBox 145/175/180 |
| **WP7 / C3 / authoritative module identity / M** | `host/freebsd/code_cache_identity.c`, `.h`, `probes/code_cache/identity/` | C2 gate, K + bound-LKL source callback → streaming module digest, mapping offset authority, ephemeral/anonymous policy | ASLR/path moves, same inode/mtime/build-id replaced content, COW/private bytes, unstable-file read; no standalone console, WP9 exercises it |
| **WP8 / C3 / learned profiles and grouping / M** | `host/freebsd/code_cache_profile.c`, `.h`, `probes/code_cache/profile/` | C2 gate + WP0 B/K → immutable root union/selection and mandatory-group assembly | No graph walk, sparse→union revision, capacity-only retention, missing member rollback, >64KiB singleton; no standalone console, WP9 exercises it |
| **WP9 / C3 / integrate profiles / M** | `host/freebsd/code_cache_manager.c`, `host/freebsd/code_cache_client.c`, `host/freebsd/runner_translator.c`, `host/freebsd/worker.c`, `probes/code_cache/group_runtime/` | WP7 + WP8 → demanded-group runtime selection, identity fetch and metrics | End-to-end library/ASLR/multi-member zero-emission reuse and complete-group publication; changed dynamic/library ≤180 s, BusyBox only if startup changes, 145/175/180 |
| **WP10 / C4 / independent cdb store / L** | `host/freebsd/code_cache_store.c`, `probes/code_cache/store/` | C3 gate + S/B/K → mapped hashed store, streaming checkpoint, leases and whole-bundle eviction | Build/fsync/rename/dir-sync injected failures, restart/corruption/version/content/collision/disk-full/concurrent writers; no console |
| **WP11 / C4 / integrate direct disk recall / M** | `host/freebsd/code_cache_manager.c`, `host/freebsd/worker.c`, `probes/code_cache/disk_runtime/` | WP10 + frozen manager-only mapping contract → manager lifecycle, disk metrics, orderly persistence | Manager teardown/reopen, zero-decode/emit first warm install; orderly console checkpoint→restart ≤180 s, no crash/corruption/Ubuntu runs |
| **WP12 / C5 / pressure acceptance / M** | `probes/code_cache/pressure/`, `fixtures/code-cache-pressure/` | C4 gate + new allocator/lease APIs → forced-small-cap pressure suite and receipts | Repeated recycle, active/recovery/PRE/POST pinning, bounded ledger/rows/pending; relevant changed established fixture ≤180 s |
| **WP13 / C5 / mm-event acceptance / M** | `probes/code_cache/mm/`, `fixtures/code-cache-mm/` | C4 gate + Linux invalidation hooks → event-race/source-version suite and receipts | mprotect/MAP_FIXED/unmap/PTE/COW/exec/cross-page/cancel-before-publish, available alias/truncate notifications; relevant fixture ≤180 s; BusyBox if lifecycle changes 145/175/180 |
| **WP14 / C6 / matched acceptance and evidence / M** | `scripts/code-cache-acceptance.py`, `artifacts/code-cache-acceptance/` | C5 gate, frozen payload/configuration + §11 → cold/live/restarted-warm comparison with real metrics/statuses | Host accounting/counter consistency and matched fixtures; serialized BusyBox 145/175/180 and stock Ubuntu 390/420/450, truthful failures/progress versus retained baseline |

WP12/13 are acceptance packages, not permission to postpone correctness until C5. If they expose an implementation defect, the integration owner assigns a **serialized repair** to the relevant source owner, then repeats only affected bounded acceptance; the test WPs do not race edits to shared source.

### DAG, waves and integration ownership

```mermaid
flowchart TD
    WP0 --> WP1
    WP0 --> WP2
    WP0 --> WP3
    WP1 --> G0[C0 host gate]
    WP2 --> G0
    WP3 --> G0
    G0 --> WP4
    G0 --> WP5
    WP4 --> G1[C1 host gate]
    WP5 --> G1
    G1 --> WP6
    WP1 --> R[WP6 measured ledger review]
    WP6 --> R
    WP6 --> G2[C2 cutover gate]
    G2 --> WP7
    G2 --> WP8
    WP7 --> WP9
    WP8 --> WP9
    WP9 --> G3[C3 gate]
    G3 --> WP10
    WP10 --> WP11
    WP11 --> G4[C4 gate]
    G4 --> WP12
    G4 --> WP13
    WP12 --> G5[C5 gate]
    WP13 --> G5
    G5 --> WP14
```

| Wave | Dispatch concurrently | Real prerequisite / closing gate |
|---|---|---|
| 0 | WP0 | Contract/header inventory and canonical vectors freeze first |
| 1 | WP1, WP2, WP3 | WP0; close C0 standalone host gate |
| 2 | WP4, WP5 | C0 closed; close C1 host gate, no active new runtime cache |
| 3 | WP6 only | C1 closed; C2 host + bounded console gate and measured ledger presented to user; 500 KB is not a blocker |
| 4 | WP7, WP8 | C2 accepted |
| 5 | WP9 only | WP7/8; close C3 gate |
| 6 | WP10 only | C3 accepted; independent host storage implementation |
| 7 | WP11 only | WP10; manager-only mapping already decided; close C4 gate |
| 8 | WP12, WP13 | C4 accepted; console portions serialized; close C5 gate |
| 9 | WP14 only | C5 accepted; close C6 final acceptance |

WP1 supplies the ledger, not permission to repair non-cache systems. WP6 measures the integrated aggregate ledger and presents it to the user for a decision; excess over 500 KB blocks neither activation nor acceptance. Only the manager maps the store, so no storage-access decision blocks WP11. SMC is not a gate.

**Integration owner:** the main executing agent, using gpt-6.1-sol workers, exclusively owns `Makefile`, `sources.lock.json`, generated namespace/build-identity wiring and stage-gate receipts in `artifacts/code-cache-integration/`. Only this owner registers new tests/sources/dependencies and pins standalone reviewed SHA/xxHash dependencies; component WPs provide source/test entrypoints and exact required compiler settings. WP5 owns the ABI31 source edit; the integration owner checks all consumers at the C1 gate and does not introduce a second version bump. WP6 owns all activation/deletion shared-source edits, including non-runner retained translation modes and every last config/callback caller. Active docs change with the relevant integrator, never spec docs or historical artifacts.

Each WP builds/lints its owned target **once at its end**, with no mid-flight checking or parallel full-repo builds. After all packages in a wave land, the integration owner alone runs one batched full supported build/lint and relevant host suites; stage gates additionally run the table's bounded console acceptance, never a next-stage campaign. WP12/13 may prepare host suites concurrently, but the integration owner queues their console receipts under the existing console lock. Before acquiring it, follow the repository console procedure and current ownership; retain before/after process evidence, orderly EXIT/status collection, raw logs, payload/image hashes and real exit/timeout statuses. No console run is authorized by this planning edit.

**Critical path:** WP0 → max(WP1, WP2, WP3) → max(WP4, WP5) → WP6 → max(WP7, WP8) → WP9 → WP10 → WP11 → max(WP12, WP13) → WP14. WP6 includes measured memory review, not an external budget gate. Stage acceptance remains ordered. WP6 activation and legacy deletion land together across retained modes and shared lifecycle/allocation files. WP9/11 serialize shared-file integration. Writes/publication, endpoint resume ownership and console use serialize for correctness; optional manager read-serving threads may run concurrently under immutable generation leases.

### Ready-to-dispatch briefs

Each following paragraph is a complete bounded assignment when handed together with the frozen WP0 headers and its named dependency receipts. The repeated restrictions are intentional.

**WP0:** Read the whole cache plan and current emitter/control definitions; own only the five `code_cache_{contract,client,manager,store,install}.h` headers and `probes/code_cache/contracts/`. Freeze K/N/B/W/A/S above, correct canonical-size comments to their field sums, finish the explicit exit/operand/runtime-symbol and callback inventory, and publish bounded layout/vectors sufficient for independent consumers. Accept via portable canonical/negative vectors and complete address-dependency inventory; no console. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF edits or launcher changes; no spec-doc edits, FreeBSD VMs or console outside this WP's own bounded acceptance under the console procedure. Build/lint only at the WP end; do not implement other packages.

**WP1:** Own only `probes/code_cache/ledger/` and `artifacts/code-cache-ledger/`; derive all-system worker/supervisor allocation, slack, transition and sparse-VA ledgers, establish source/test-based stack sizing and explicitly identify any aggregate deficit against 500000 bytes. Accept via complete per-process equations and reproducible host accounting; no console, no non-cache redesign. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF edits, launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP2:** Own only codec/hash sources, private hash header, `vendor/code_cache_hash/` and `probes/code_cache/codec/`; implement WP0 canonical codecs and independently pinned hashes, never legacy cache code. Accept via vectors, forced collisions, malformed/short/cross-page cases and complete oversized singleton bounds; no console. Do not edit shared build files or frozen headers. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP3:** Own only `code_cache_install.c` and `probes/code_cache/install/`; implement independent process-domain staging/fixups/indexing/atomic commit/reclaim through frozen callbacks, with no runtime activation or legacy relocation calls. Accept via unrelated bases, displacement limits, RCX/return fidelity, rollback, generation race and continuation-safe bounded recycling; no console. No shared-source/header edits, zygote or protocol changes beyond cache requests, ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP4:** Own only `code_cache_manager.c` and manager tests; after C0 implement one bounded live service, serial writes/publication and optional read-serving threads with immutable leases, plus owned completion/cancellation. Accept host two-client/collision/chunk/queue/teardown tests; no disk, activation or console. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under console procedure. Build/lint only at the end.

**WP5:** Own only the transport/client paths listed in the ownership table; after C0 append CACHE/CACHE_REPLY and coherently bump ABI31, preserve existing shm/doorbell/umtx ordering and all old request values, and implement dormant client/pending-completion delivery. Accept with real host shm state-machine tests, bulk/private-range checks and stale/teardown replies; no production activation or console. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP6:** After C1 own the C2 paths, activate all retained modes and delete all §7.1 legacy machinery/callers/settings atomically. Preserve emitter/guards/SHARED_PRE/POST. Accept host lifecycle/correctness/deletion tests and bounded dynamic/fork/thread ≤180 s, BusyBox 145/175/180 under console procedure/lock. Measure the aggregate ledger and present it to the user for a decision: 500 KB is negotiable and not an activation/acceptance blocker. No fallback/profile/disk stage, zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs. No console except own bounded acceptance; build/lint only at end.

**WP7:** After C2 own only `code_cache_identity.c/.h` and identity tests; implement authoritative bound-LKL streamed original-file identity/segment offsets, stability checks and anonymous/ephemeral policy without modifying worker integration. Accept replacement-content/ASLR/path/COW/unstable-read host tests; console belongs to WP9, none here. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP8:** After C2 own only `code_cache_profile.c/.h` and profile tests; implement independently encoded learned-root unions/revisions, bounded group assembly/selection and capacity-only retention, never graph closure or discovery-age expiry. Accept unions, complete-group rollback, missing members and oversized singleton host tests; console belongs to WP9. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP9:** After WP7/8 own only the C3 integration files in the table; connect authoritative source identity and learned mandatory-group selection to the new manager/client, leaving emitter/guard behavior unchanged. Accept end-to-end host group publication/reuse, then changed dynamic/library ≤180 s and BusyBox 145/175/180 only if startup changed, under console procedure/lock. No persistence stage, speculative decode, zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs. No console except this WP's own bounded acceptance; build/lint only at the end.

**WP10:** After C3 own only `code_cache_store.c` and store tests; implement stock-cdb typed immutable manager store, bounded streaming checkpoint/eviction, writer/generation leases and failure accounting, independently of all legacy formats/code. Accept injected host receive/build/fsync/rename/dir-sync failures, collisions, corruption, limits and writer races; no console or runtime integration. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance under the console procedure. Build/lint only at the end.

**WP11:** After WP10 own only C4 integration paths; integrate manager-only store mapping (workers never map it), serial writes/publication, optional read-serving threads with leases, and live/durable metrics. Prove direct matching disk-native zero-decode/emit installation via host teardown/reopen and orderly console checkpoint→restart ≤180 s under procedure/lock. Storage access is decided, not a blocker. No console crash/corruption/Ubuntu campaign, old reader or regeneration branch. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except own bounded acceptance. Build/lint only at end.

**WP12:** After C4 own only pressure tests/fixtures in the table; exercise forced-small-cap new-cache recycling, leases, incoming links and live/recovery/PRE/POST continuation protection, plus complete memory accounting. Accept host loops and only relevant changed established console fixture ≤180 s under console procedure/lock; report source defects to the integrator rather than race repairs. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance. Build/lint only at the end.

**WP13:** After C4 own only mm tests/fixtures in the table; exercise existing Linux mprotect/mmap/MAP_FIXED/munmap/PTE/COW/exec/alias/truncate notifications, cross-page dependencies and generation changes between load and commit. Accept host stale-install-before-resume tests and relevant console fixture ≤180 s, BusyBox 145/175/180 only if lifecycle changes, under console procedure/lock; no arbitrary SMC work or shared source repair. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance. Build/lint only at the end.

**WP14:** After C5 own only acceptance script/artifact paths; freeze payload/namespace/configuration and produce §11 matched cold/live/restarted-warm receipts, actual exit/progress/failure and all-process ledger, comparing honestly to retained baseline. Accept host counter consistency, serialized BusyBox 145/175/180 and stock Ubuntu 390/420/450 under console procedure/lock; no invented BusyBox baseline timing or guarantee of unrelated Ubuntu fixes. No zygote or protocol changes beyond cache requests; no ptrace, BSD faults/signals, guest ELF/launcher/spec-doc edits or FreeBSD VMs; no console except this WP's own bounded acceptance. Build/lint only at the end.
