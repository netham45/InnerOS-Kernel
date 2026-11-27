# Code cache: completion plan from the `f719ca5` rollback

Status: plan only. Nothing here has been built or tested.

- **Repository:** `~/lkl-ps5-launch`, branch `ps5-launch`.
- **HEAD:** `910f859`, which is `f719ca5` plus the restored `REPO_RULES.md`.

Every item below is labelled either as **the user's decision**, with a quote and time, or as a **Main decision**, with its justification. Main decisions are open to the user's correction. Agents must not treat them as user words.

## 1. Where we are

### 1.1 Rollback

- **Rolled back to `f719ca5`** ("Correct inline cache fallback and singleton recall", 2026-10-24 06:11 UTC). This is the last commit before the parallel-reads plan was executed. The plan was discussed and approved 06:02–06:30 UTC. Execution began with G0 `8ba748b` at 06:33.
- **Discarded:** everything from `8ba748b` through `5e5e632`, plus the uncommitted rectification work. The user called it garbage.
  - The commits are still reachable from the reflog. The old HEAD was `5e5e632`.
  - The uncommitted diff is saved at `/tmp/lkl-ps5-launch-discarded-wip.diff`.
  - The untracked files are saved in `/tmp/lkl-ps5-launch-discarded-untracked.tgz`.
  - A stray LKL `.config` fragment, written during the forbidden Linux-LKL build attempt, is saved at `/tmp/lkl-ps5-launch-discarded.config`.
  - None of this is a source of design or code.
- **Kept:** `REPO_RULES.md` at its pre-rollback content, plus the new direct-linking rule (commit `910f859`). Every rule in it is user-sourced.

### 1.2 What `f719ca5` contains

- **`CODE_CACHE_PLAN.md` WP0–WP14,** the replacement cache: new manager, codec, installer, profiles, cdb store, runtime journal and pressure/mm acceptance. It ends at `1201b4e`.
- **CacheCoload** (`8b5cacb`, `eba1d9c`): persisted co-load and isolated console configuration.
- **CachePerf** (`ec3c144`): profiling, a one-exchange inline recall, and bounded journal co-load of up to 16 same-page singletons.
- **R1Verify** (`f719ca5`): fixes to that recall.

Concurrency at `f719ca5` is exactly what the user diagnosed at 05:41: "the 'reads from cache are parallel' rule was dropped and it's all serialized behind locks and crap for no reason".
- one manager service thread (`reader_threads` ≤ 1);
- one event owner for every CACHE event;
- `m->lock` held across reads, journal `pread`, SHA and profile updates.

### 1.3 Measured at or near `f719ca5` (BusyBox, PS5)

| Build | Cold | Warm | Source |
|---|---|---|---|
| Pre-W0 `7a0183b` | 3.6 s guest | — | `artifacts/ps5/20261022T192058Z-xl4x9e-busybox-init` |
| WP14 `1201b4e`, fresh store | — | 35.43 s, 3 replies per hit | `artifacts/ps5/20261024T032634Z-wp14/FINAL.md` |
| `f719ca5` | 55.3 s | **119.4 s**, 1 reply per hit | `artifacts/ps5/20261024T060100Z-r1-verify/RESULTS.md` |

The warm regression at `f719ca5` has a known cause. Group recall runs inside IDENTIFY, on the single serial thread, under the global lock: the manager spent 64.9 s serving IDENTIFY. One regression test was also missing: the companion block installed before the lookup.

### 1.4 Known defects at `f719ca5` that the work below must remove

These come from the Opus reviews of 2026-10-24, which were review only.
- **ScopeReviewEra1** covers the WP0–WP14 era, which is still present.
- **CacheRewriteReview** and **DeepReview\*** reviewed later code. Their findings are listed here only where the same design exists at `f719ca5` or would be rebuilt by the plan as written.

Each item gets an owner in §5.

1. **Whole-file SHA-256 module identity** (`worker_source_digest`, `ext_cache_identity`) instead of the build-id. One cold BusyBox boot computed 736 digests over 1.87 GB.
2. **Per-lookup hashing.** The 8 KiB window is hashed about 3× per IDENTIFY, and each bundle about 4× per hit. The store and journal are re-hashed on open and checkpoint.
3. **The 256 MiB per-worker code-store reservation,** which `CODE_CACHE_PLAN` §7.2 said to delete.
4. **Co-load fires only through a forced checkpoint** that production never calls. Profiles and grouping don't produce warm co-load.
5. **The compaction loop never produces a cdb:** each flush restarts a full journal re-read.
6. **The journal stops persisting** at a fixed 512 MiB cap, and the disk generation is capped at 64 MiB / 8,192 rows.
7. **Invalidation and retirement** scan one domain-wide list.
8. **Counters that are printed but never incremented** (per-module miss reasons and others).
9. **Test harnesses substitute for production paths:** identity, the checkpoint, quiescence and the pressure flush. Several fixtures were rebased or loosened to pass.
10. **The 500 KB runtime data the user asked for was never produced,** and a "dropped" ledger was attributed to the user.
11. **A corrupt store disables persistence for every later boot.** Old namespace directories are never cleaned up.
12. **CACHE_REPLY waits up to 10 s** while holding `cache->lock` and the resume lock.

## 2. Authority

In order of precedence:

1. **The user's own words in the session record,** with the latest statement in a scope winning. `REPO_RULES.md` records the standing ones with sources.
2. **`CACHE_PARALLEL_READS_PLAN.md` as approved.**
   - It was discussed 05:56–06:30 UTC. The user received the full summary at 06:09, then said "okay build a dep graph for execution for this real fast" and "okay when it comes back execute the task on GPT 6 sol".
   - It includes the dispatcher with spawn-per-read, the `clamp(cores, 2, 8)` read cap with a FIFO deferred list, R1, R3, and M1/M2 replacing R2.
   - Its §2.6/§11.2 "helper slot" text was added during the discarded execution, not approved. It is retained only as design (§4 D-16).
3. **`CODE_CACHE_PLAN.md`,** for everything the parallel-reads plan does not replace: codec, key, installer, store format, invalidation, metrics. Where a later user decision contradicts it (identity, disk caps, depth search), the user decision wins (§4).
4. **This file:** amendments and Main decisions.

`CACHE_REQUIREMENTS.md`, `CACHE_RECTIFY_PLAN.md`, the D-1…D-5 decisions and the T1–T48 test list belonged to the discarded attempt. They have no authority.

## 3. Scope

**In scope:** completing the code cache per §2: parallel reads, R1, M1, M2, persistence, identity and the §1.4 defects, with the measurements the user asked for. R3 is dropped (D-10).

**Out of scope (the user's decisions):**
- **Translator work, including direct block linking:** "Drop direct block linking … that needs to come as part of the translator optimization which is after cache, it's out of scope here" (2026-10-24, recorded in `REPO_RULES.md`). Also: "We are not fucking working on that system!" (06:58). The parallel-reads plan's prior-art references to pre-W0 lookahead stay as cache-side prefetch only (M2); no emitter or linking change.
- **Software memory guards, the Ubuntu boot regression, and the 500 KB decision:** "the rest is out of scope at the moment" (06:56). The Ubuntu regression is tracked only: "Track it but don't act on it yet" (05:02).
- **Self-modifying code:** "leave self-modifying code as an outstanding task" (10-23).
- **Disk space housekeeping** (2026-10-24 17:34).
- **Noted for the later translator optimization:** on a cold miss, `translation_emit.c` hashes the source window again (about `:2066` and `:2091-2092`) after the runner has computed it. This is a translator-internal cold-path cost and is left unchanged here (WP8b report).

## 4. Decisions

### User decisions that amend the approved plans

**D-1. Module identity is the build-id.**
- Source: "why tue fuck are you hashing modules they already have a fucking hash" (12:59), and REPO_RULES "Module identity uses the existing build-id".
- This replaces `CODE_CACHE_PLAN` §3.2 `ModuleId = SHA256(file contents)` and parallel-reads §5 "digest reuse via `cache_file_digest_lookup`".
- The note is read once per file version, through the pinned file. A file with no build-id gets a one-time content hash persisted per file version.
- **Main decision (encoding):** the 32-byte `module` field is `SHA256(LE16 length ‖ build-id bytes)`, computed once per file version.
  - Justification: the key layout (`cc_key`, 128 bytes) stays unchanged. Build-ids vary in length (8/16/20/32 bytes), and the length prefix keeps them from colliding. Hashing ≤34 bytes once per file is not "hashing modules".

**D-2. Hashes are stored, not recomputed per lookup.**
- Sources: 14:35, "are you like hashing every cache block as you look instead of storing hashes?"; 15:11, "rehashing them every lookup even when you have enough metadata to make a match".
- **Main decisions, implementing it:**
  - The **lookup key for FILE entries excludes the source digest:** (ns, module, entry offset, window offset/length, decode policy), with collision candidates as in `CODE_CACHE_PLAN` §3.4. **Candidate discovery** (IDENTIFY) also ignores window length, because the request carries a full window and stored entries consumed shorter prefixes (parallel-reads §2.3); `cc_key_candidate_hash`/`compare` therefore exclude length and digest, and only the exact key includes length. A candidate is accepted by an exact `memcmp` of its stored consumed source bytes against the request's window bytes.
    - Justification: the build-id identifies the file version, so the window digest adds no information the byte comparison doesn't already decide. `CODE_CACHE_PLAN` §3.4 already makes exact bytes the authority. The runner's install-time comparison against live memory remains the correctness check.
  - **Anonymous and ephemeral entries** have no module identity. They are keyed by (ns, kind, region-relative offset, length, policy) and matched by `memcmp`. No digest is computed on the lookup path.
  - **Integrity is checked once per entry per manager lifetime:** at PUBLISH by the writer, and at first recall of a disk frame, before promotion to a verified RAM row (parallel-reads §2.7). It is never checked again on later hits.
  - **Replies** carry the stored digest; neither side recomputes it. Opening the store does not re-hash the store or the journal: the journal tail is verified only during recovery.
  - Wire digests over request payloads are removed. Requests come over private shm from the same supervisor, so framing and size checks are kept.

**D-3. No disk cap, no disk eviction; eviction is from memory.**
- Sources: "I never defined a fucking disk cap" (15:24); "eviction is from fucking memory you gaping fucking asshole, not from fucking disk" (15:25).
- This replaces `CODE_CACHE_PLAN` §8.4's 64 MiB / 8,192-row generation cap, its fixed journal admission cap, and its whole-bundle disk eviction.
- RAM `row_cap` and `pending_bytes` bound memory only. A row evicted from RAM is still served from disk.
- **Main decisions, implementing it:**
  - **The journal** is trimmed only of frames the current cdb already holds, by rotation after compaction, retired through the epoch.
  - **Stock cdb's 32-bit format** limits one file to under 4 GiB. When the active generation would exceed that, compaction starts an additional immutable cdb segment. Lookups probe segments newest-first.
    - Justification: this keeps stock cdb (`CODE_CACHE_PLAN` §8.1) without imposing a cap the user never set. Until 4 GiB there is exactly one segment, so the cost is nil.
  - **Stale namespaces** (build identities the current build can never use) are deleted at manager start. That is cleanup, not eviction.
  - **A corrupt store** is quarantined (renamed, reason recorded) and a fresh store is opened. Persistence stays enabled.
    - Justification: "Persist the translation cache to disk, actually load and use it" (REPO_RULES "Persistent cache and worker reuse").

**D-4. Runtime sync, never at close.**
- Source: "cache should be being atomically synced to disk during runtime and not flushed at close" (03:45).
- As parallel-reads §2.3/§2.4: the writer publishes to RAM, then appends to the journal; the sync helper runs `fsync` within ≤100 ms; compaction runs at runtime. Shutdown only stops and joins.

**D-5. Warm must be a few percent of cold.**
- Source: "the warm load for something like busybox should be a few percent of the cold load" (01:58).
- Reported per landing as a ratio, on both guest time and decode/emit counts. **No numeric threshold is invented:** the user's words are the criterion, and the measured ratio is reported against them.

**D-6. Co-load test.**
- Source: "We also need a test verifying that related transition blocks get loaded when the first one does for a module" (04:50).
- Covered by the M1 host test: production-linked, publish a module's related blocks, restart, look up only the first. The related members must install in the same load with no extra lookups. A PS5 warm receipt reports members per bundle hit.

**D-7. M1/M2 only move work around and add none.**
- Source: "there's zero reason for them to do any more work, they just shuffle where work is done" (14:35).
- Approved principles (14:36, "please do fix it"): hash once; rebuild the catalog only on membership change; a single capped sort for seed selection; lock-free background enqueue with a tried set.
- These are acceptance conditions for M1/M2:
  - zero SHA per BFS node and per hit;
  - catalog rebuilds = 0 on repeat hits, and ≤ 1 per writer pass;
  - seed selection O(R log R) or better, capped at what the walk can use;
  - no global lock on the read-thread enqueue;
  - roots that failed only because module text was not loaded are re-queued when the text arrives;
  - the tried set is bounded.

**D-8. The 500 KB budget is a placeholder; runtime data is produced.**
- Sources: "500kb can be negotiated later on let's review where we are and make decision then" (10-23 16:39); "I can't make a decision on the 500kb until I can see some runtime data … Put in a dummy value and we'll update it later" (10-23 17:50); "are we hitting 500kb cache limits? what's the eviction/load from disk rate?" (04:50).
- Production exit records report per-process allocation, slack and reservation for every cache component (parallel-reads §3.5/§6.5, `CODE_CACHE_PLAN` §7.3/§11.5), plus eviction and disk-load rates. The budget constant stays a named placeholder. Nothing gates on it, and nothing is attributed to the user beyond those quotes.

**D-9. Direct block linking is excluded** (§3). `CODE_CACHE_PLAN` §4.2's runner-local linking text stays in the plan unimplemented, and the translator emits as it does at `f719ca5`.

### Main decisions where the approved plan's premise doesn't hold

**D-10. R3 is dropped (the user's decision).**
- **Fork half:** parallel-reads §6 R3 says "the child already holds a copy of the parent's domain and JIT memory". But a non-`CLONE_VM` guest fork claims a zygote pool runner (`worker_pool_claim`), which starts with an empty domain. The zygote route is fixed (REPO_RULES "PS5 zygote and runner creation"), so the child cannot inherit the domain.
- **Reimage half:** WP7 found that a retained-code check before any CACHE exchange can't be built through the existing interfaces. The runner has no file or build-id identity for the new image's mappings: `runner_translator.c:710-717` rejects FILE coordinates, `runner_trampoline.c:3500-3545` clears the old image at REIMAGE, and source identity is supervisor-only. Supplying it would need a control ABI change, which parallel-reads §8 forbids. Matching after IDENTIFY would save the bundle transfer but not the exchange.
- **The user chose "Drop R3"** over "R3 as approved (match after IDENTIFY)" and "add a mapping table at REIMAGE (ABI change)". No retention across exec or fork.
- **Fork children and exec'd images** get their code through M1: the first exchange in each module of a new process image receives the writer-built seed group in bulk.

**D-11. R1 miss path.**
- Parallel-reads R1 says an IDENTIFY miss returns the key "as today", and at `f719ca5` the runner then sends a LOOKUP with the same key. DeepReviewRunner measured about 14% extra exchanges from this.
- **Decision:** after an IDENTIFY miss the runner sends no LOOKUP. It translates locally and PUBLISHes with the key IDENTIFY returned. Justification: R1's own goal is "at most one exchange per hit", and a cold miss has no reason to probe twice.

**D-12. ELF seed coordinates.**
- Parallel-reads WP9 says "Offsets are in `cc_source_info.image_offset` coordinates", but the key path uses file offsets. For ET_EXEC (BusyBox, `python3.12`), p_vaddr ≠ p_offset (DeepReviewIdentity).
- **Decision:** seeds are converted from virtual addresses to the key's file-offset coordinates through their containing PT_LOAD, and the text cache uses the same coordinates. Vectors include ET_EXEC with p_vaddr ≠ p_offset.

**D-13. Identity memo granularity.**
- Parallel-reads §5 specifies a per-VMA memo keyed by `{vma_start, vma_end, inode, device, file_offset, size}`.
- **Decision:**
  - The memo is shared by every projected granule inside that VMA and carried across snapshot republication and fork. It is not attached to one `runner_mapping` entry. Justification: DeepReviewIdentity/Transport measured 1 module → 799 identities and pins when it was per-granule.
  - A memo-miss bounce posts the owner's event queue (§5 "post-event"), not the control word, so there is no 100 ms idle stall.
  - Pins are released on a bound thread **during runtime**, not only at service stop.

**D-14. Production configuration equals test configuration.**
- The M1/M2 knobs ship at the plan's defaults (§6.6: 3/128/256 KiB and 2/8/65,272) when M1 and M2 land, and the sweep (§6.6) then picks the final values.
- Host tests use the production config values, including the `pending_bytes` contract. Every counter that is printed is incremented on the production path.
- Justification: the discarded attempt hid zero production knobs and dead counters behind test-only configuration.

**D-15. Stage order.** Parallel-reads §11.3, with DirectLink and WP7/R3 removed. The landing order is §11.3 steps 1–8 without step 5 (R3).

**D-16. Epoch helper slots.**
- Long-lived threads need epoch participation without consuming the `C` reader slots: the writer, compaction, sync and the background translator.
- **Decision:** keep the `C` reader slots plus `H` helper slots, as in the §11.2 text added during execution.
- Justification: otherwise a busy helper would reduce read concurrency below `C`, which contradicts §3.4.

**D-17. No change word; the pin keeps the file unchanged.**
- Parallel-reads §5 and WP6 added an LKL per-file change word to detect a pinned file being modified. But the existing identity pin calls `deny_write_access`: while it's held, the file can't be opened for write or truncated, so its bytes can't change. The word guarded a condition that can't occur. The user pointed this out.
- **Decision:** WP6 is dropped, and patch 0186 is reverted (`c3c395d`). A per-VMA identity memo is valid for as long as its pin is held. It's invalidated by VMA change or unmap, reimage or teardown, which releases the pin on a bound thread. There's no per-lookup recheck.

**D-18. RAM bounds return to the plan's values; the disk constant goes.**
- At `f719ca5`, `code_cache_contract.h` has `CC_MAX_ROWS` 262,144, `CC_MAX_PENDING_BYTES` 16 MiB and `CC_MAX_DISK_BYTES` 512 MiB. `CODE_CACHE_PLAN` §8.4 specified 8,192 rows, 4 MiB pending and a 64 MiB disk generation. The raises (32×, 4×, 8×) were made during WP execution without a user decision (ScopeReviewEra1 "contract caps raised 8-32x").
- **Decision:**
  - `CC_MAX_ROWS` goes back to 8,192 and `CC_MAX_PENDING_BYTES` to 4 MiB, now as RAM-only bounds (D-3); rows evicted from RAM are served from disk.
  - `CC_MAX_DISK_BYTES` is deleted (D-3).
  - Fixtures use these production values (D-14).
  - The D-8 ledger and sweep report whether the RAM bounds bind.


**D-19. Where corruption is detected decides what happens.**
- **Structural corruption, detected at open:** store header, index, bounds, META, and old-format (pre-segment) stores. The store is quarantined with its reason recorded, a fresh store opens, and persistence stays on.
- **ENTRY, BUNDLE and PROFILE payload corruption:** not checked at open (D-2). The manager's first use rejects it, with `integrity_failures` +1, a miss, nothing served, and the profile unused. A republish supersedes it. No quarantine.
- The legacy single-cdb (`index=1`) open path, which was a compatibility reader, is deleted (`238c8c9`). Justification: `CODE_CACHE_PLAN` §3.4 item 5 rejects a corrupt record and takes the miss path; REPO_RULES requires a clean cutover with no compatibility readers.

**D-20. Endpoint release comes before the reply.**
- `endpoint_exit` happens before `ops.reply`. Each endpoint has one request in flight, and the runner can't post again until it has the reply (parallel-reads §4).
- Backpressure is tested as queue backpressure across endpoints. A same-endpoint `CC_BUSY` is a state the protocol can't reach.

**D-21. Writer-built co-load rows until M1.**
- Stage 3 kept the `f719ca5` co-load behaviour as immutable, writer-built, persisted group rows that LOOKUP prefers. They're verified once, no read-side SHA, and they count in `row_cap` as bundle plus members (`3388388`).
- WP8a's M1 commit replaces that grouping policy with the M1 seed-group BFS, and IDENTIFY (R1) prefers a valid persisted group over the inline singleton.

**D-22. A corrupt journal-tail payload is row-level.**
- During recovery, a payload digest mismatch in the last committed journal frame marks that frame corrupt: it's counted and missed at first recall, and the store is kept.
- Only structural journal damage (header, commit record, bounds) quarantines the store, consistent with D-19.

**D-23. Verification is once per entry per manager lifetime, across checkpoints.**
- The manager's verified-entry memo is keyed by bundle digest and bytes, not by store generation, so compaction doesn't re-hash entries already verified.
- The memo's size is O(distinct entries verified in this manager's lifetime). Each entry is a compact record (digest plus location) with O(1) lookup and no per-generation duplicates. Negative and physical records are pruned on journal rotation. Its bytes are reported in the D-8 supervisor ledger. No repeat hashing.

**D-24. Assembled M2 replies are transient, unhashed bundles.**
- M2 assembles a new multi-member bundle per hit on the read thread. Hashing it would break D-2/D-7, and it is never stored.
- **Decision:**
  - The codec gains a reply-only bundle flag, `CC_BUNDLE_TRANSIENT` (bit 1). With it set, the header digest is zero, and each member carries its stored entry digest unchanged.
  - PUBLISH, the writer and the store reject the flag; only CACHE replies may carry it.
  - The runner validates a transient bundle by structure checks and by exact source-byte comparison against live memory at install; it never hashes it.
  - Writer-built seed groups (M1) are stored bundles with real digests, computed once at build.

**D-25. Per-stage console measurement uses runtime configuration.**
- G0 deliberately left the tree unbuildable until integration, and the WPs' commits interleave. The §11.3 per-stage landings therefore can't be rebuilt and console-run one commit at a time.
- **Decision:** INT integrates and builds HEAD once, then measures the stages on the PS5 in the plan's order using the production knobs:
  1. M1 and M2 off (`seed_depth = seed_max_nodes = 0`, `link_depth = 0`): Stages 1–6 + R1;
  2. M1 at its defaults with `link_depth = 0`: plan step 7;
  3. M1 and M2 at their defaults: plan step 8.
  Then the §6.6 sweep runs.
- Each step is BusyBox cold, then warm, on a fresh store. Production defaults remain the §6.6 values (D-14); the knob-off runs are measurement configurations only.

**D-26. Read threads are kept alive (the user's decision, replacing spawn-per-read).**
- Measured on the PS5 (warm BusyBox): `pthread_create` costs 191 µs, create-to-start about 200 µs and join 38 µs: about 240 µs of lifecycle per exchange, against a 69 µs serve, over about 23,000 exchanges per boot. Peak in flight was 2.
- The user chose "Kept-alive reader threads" over keeping spawn-per-read and over spawning then keeping warm:
  - up to `C = clamp(cores, 2, 8)` reader threads, created once by the dispatcher;
  - each waits on its own umtx word and is woken per claimed read through the dispatcher's existing ready-list and FIFO path;
  - stacks of size S stay allocated (C × S counted in the D-8 ledger);
  - no per-read `pthread_create` or join.

**D-27. Cache memory limits are effectively unlimited (the user's decision; supersedes D-18).**
- Measured on the warm OFF run at `8ba7486`:
  - the manager's 4 MiB `pending_bytes` cap was full, against a 13.7 MB working set;
  - 60% of hits went back to disk, and 52% of lookups evicted something;
  - the runner's `live_byte_cap` pressure reclaim stalled installs for up to 105 ms.
- The user's words: "yea, raise all of the memory limits to be effectively unlimited."
- Every cache memory cap is raised to effectively unlimited:
  - the manager RAM tier (`CC_MAX_PENDING_BYTES`, `CC_MAX_ROWS`);
  - the runner live-code cap and code storage limit;
  - the speculative budget;
  - the BT queue and text cache.
- Structural bounds stay: wire/schema maxima and integer widths.
## 5. Work

Execute `CACHE_PARALLEL_READS_PLAN.md` §11 (G0, Wave 1, Wave 2, INT), with these assignments for §1.4 and §4:

| WP (parallel-reads §11.3) | Adds from this plan |
|---|---|
| **G0** (frozen interfaces) | D-1 key encoding; D-2 lookup key without the source digest, plus stored digests in replies; D-11 miss path; D-3 segment-aware store API with 64-bit journal cursors; D-16 helper slots |
| **WP2 Store** | D-3 (no caps, rotation after compaction, segments, quarantine, stale-namespace cleanup); D-2 (no re-hash on open or checkpoint); §1.4 items 5, 6 and 11 |
| **WP3 Manager core** | D-2 (verify once, promote, no per-lookup SHA); D-3 RAM-only eviction served from disk; D-7 catalog rules |
| **WP4 Dispatcher** | As approved: `C = clamp(cores, 2, 8)`, FIFO deferred list, "`pthread_create` failure keeps the read deferred", `S` measured |
| **WP5 Transport + identity** | D-1; D-13; §1.4 item 12 (no lock held across the reply wait) |
| **WP6 LKL change word** | Dropped (D-17) |
| **WP7 R3** | Dropped (D-10) |
| **WP9 ELF seeds** | D-12 |
| **WP10 Background translator** | D-7 enqueue and tried-set rules |
| **WP8a / WP8b / WP11** | R1 with D-11; M1/M2 with D-6, D-7, D-14; D-8 exit records |
| **INT** | §1.4 items 3 (code-store reservation → demand growth up to the existing live-code limit), 7, 8, 9 and 10; the landing order; measurements |

Every §1.4 item must be closed by the WP that owns its file, with a test on the production path.

## 6. Tests and measurement

Per parallel-reads §7 and §11.4 INT, and `CODE_CACHE_PLAN` §9.3 item 3, constrained by the user's rules:

- **Host:** ASan/UBSan and TSan lanes for portable units only (codec, store, manager core, dispatcher, epoch, ELF parser, background translator), using the `cc_wait` futex shim and `setarch -R` for TSan. Production code is linked; only the OS boundary is substituted.
- **No Linux build of LKL:** "WHY THE FUCK ARE YOU BUILDING LKL FOR LINUX! DO NOT DO THAT!" (15:58). No FreeBSD VMs, no local TCG.
- **Runtime acceptance on the PS5:** "TESTS RUN ON THE FUCKING PS5! THAT HAS NOT FUCKING CHANGED!" (15:59).
  - Anything that needs LKL runs on the console.
  - After each landing in §11.3 order: BusyBox cold, then warm, on a fresh `PS5_CODE_CACHE_DIR`, with real exit statuses. Results go into `SPEED_HISTORY.md` with:
    - guest seconds against pre-W0 3.6 s;
    - the warm/cold ratio (D-5);
    - exchanges per hit, per Linux call and per image;
    - members per bundle hit;
    - catalog rebuilds;
    - bytes hashed per hit;
    - the D-8 ledger;
    - `spawn_ns`, `start_ns` and `join_ns`.
  - Console runs are batched through one test-manager agent (REPO_RULES "Batch testing"). The procedure and bounds are unchanged: BusyBox 145/175/180 s, others 180 s, Ubuntu 390/420/450 s. If the console drops, report exactly "PS5 needs restart".
- **Ubuntu** runs only as the plan's informative sweep and the tracked-regression record, never as a fix target.
- **A test asserts the plan's requirement.** Changing an existing assertion is not approved by Main (REPO_RULES "Build to spec, no reinterpretation"). If a planned test cannot run as written, the agent reports that, with evidence, to the user via Main.

## 7. Process

- **Models:** implementation agents run `openai-codex/gpt-6-sol` (06:30, "execute the task on GPT 6 sol"), never Astra; sub-agents set their model explicitly. Reviews run Opus and produce reports only (REPO_RULES "Review means review only").
- **One shared tree:** `~/lkl-ps5-launch`. Concurrent WPs own disjoint files per §11.3. No worktrees and no new branches (15:52; REPO_RULES consolidation rule). Shared build files belong to INT only.
- **Main orchestrates and tracks state.**
  - Every brief carries the user's applicable words.
  - Main approves no deferral, scope cut, design change or test-expectation change.
  - Anything that genuinely cannot be built as written goes to the user with evidence, not to a Main-invented answer.

## 8. Done

- Every §11.3 landing is committed, each with its host lanes and its PS5 BusyBox cold/warm receipt.
- Every §1.4 item is closed by a production-path test.
- The M1/M2 sweep is recorded, and the defaults are set from it.
- The final BusyBox warm/cold ratio and the per-process ledger are reported to the user against D-5 and D-8.
