# Code cache: systematic review and correction plan

**Subject:** the code cache built on the `fc979ca` runtime to `LIB_ADOPTION_PLAN.md` (the "spec"), commits `2c0e780..a41dcf4` (127 commits). The `a41dcf4` receipts are `0fc54c8`, `41efb39`, `7ddd598`, `a07a193` and `3b80ea2`.

**Why this plan exists:** fixes so far have been reactive, one PS5 failure at a time. This plan replaces that with four steps:
1. a cost budget the cache must meet;
2. one parallel read-only review against that budget and the spec;
3. a fix list the user approves;
4. host acceptance before any console run.

**Standing rule:** no code changes to the cache between the start of the review (§2) and the user's approval of the fix list (§5).

## 0. Where it stands (evidence)

Times are reboot guest seconds unless marked; BEGIN→EXIT is given in brackets.

| Fact | `7c00d8e` | `a41dcf4` (overflow log, persister, resize handshake, install timers) | Source |
|---|---|---|---|
| Functional (545 calls, `orderly=1`, disk restore, `integrity_failures:0`, plain and diagnostic) | PASS | PASS | `SPEED_HISTORY.md:1747-1793` |
| Plain cold / warm | 6.279 / 5.619 [6.374 / 5.711] | **6.692 / 6.871 [6.782 / 6.959]: warm is slower than cold (102.6%)** | `:1749,1757,1781,1785` |
| Diagnostic cold / warm | 12.467 / 12.384 | 12.627 / 12.813 (warm 101.5% of cold) | `:1765,1773,1789,1793` |
| Warm decode / emit / translation time, as % of cold | 9.80 / 10.08 / 17.3 | 5.25 / 5.22 / 13.5. **Both fail the ≤5% gate.** | `:1761`; Main from `a07a193` |
| Warm emits that are `miss_no_entry` | 1,288 of 1,288 | 660 of 660 | same |
| Warm `reject_fetch` | 3,606 | 3,631 | same |
| **Warm LOADs, runner side** | 2,769 / 470.5 ms (170 µs avg, wait 429.4 ms, max 44.15 ms) | **4,559 / 747 ms (164 µs avg, wait 670 ms)** | `:1761`; `a41dcf4` diag prefix fields, 32/32 images |
| Warm manager lookups (`ram_hits` + `ram_misses`) | 2,614 + 155 | 2,634 + 155 = 2,789 (vs 4,559 runner LOADs) | `ccm_stop` in the raw logs |
| Warm install calls | 4,767 / 797.6 ms (167 µs each) | 6,783 (the ns subtotals are clipped, see below) | same |
| Warm publish | 1,284 / 18.6 ms | 1,199 / 18.5 ms, overflow 0 | same |
| Cold publish | 12,769 / 823.9 ms, of which **backpressure 701.0 ms** (max 38.1 ms) | backpressure replaced by the overflow log | `:1753` |
| Cache-off cold (frozen `20989b7`) | 5.113 s; decode 67,175, emit 58,988, `translation_wall_ns` 925.1 ms | — | `:35-37` (`a29cb4c`) |
| Reverted uncached baseline (P0.3) | 5.381 s | — | `LIB_ADOPTION_PLAN.md:304` |

**The `no_entry` diagnostic** (`artifacts/ps5/20261026T000443Z-p4-a41dcf4-diag-warm/04-payload-log.stdout`; the same in plain warm `…000320Z…`):
- The capped sample holds the first 64 `ccm_no_entry_publish` records, spread over 9 groups (17, 16, 9, 8, 4, 4, 3, 2 and 1 records).
- In all 64, `ram_group:true ram_member:true disk_exact:true disk_equal:true alternate:false disk_status:0`.
- **So the manager held each missed entry in RAM, under the same key and with equal bytes, and the runner still did not install it.**

**The telemetry is incomplete.** The console collector splits lines at 1,024 bytes, and that splits 5–7 per-image JSON records per run. Full per-image sums are therefore unavailable for `a41dcf4`, and the install-phase subtotals are clipped. Only the prefix fields cover all 32 images.

**Reconciliation (`7c00d8e`, where full sums exist) [INFERENCE]:** the cache costs add up to the observed regressions, which suggests they sit on the boot's critical path.
- **Cold:** translate 0.249 + publish 0.824 + load 0.366 + install 0.655 = 2.094 s. That is 1.169 s more than cache-off's 0.925 s, against an observed +1.166 s.
- **Warm:** 0.043 + 0.019 + 0.470 + 0.798 = 1.330 s, a predicted +0.405 s against an observed +0.507 s. **0.10 s is not attributed.**

**Conclusion: the cache costs more than translating, and LOADs are the largest term.**
- At `a41dcf4`, warm spends 0.75 s on round trips alone, plus the installs. That is against 0.925 s of total translation that a perfect cache could remove.
- Main attributes the jump from 2,769 to 4,559 warm LOADs to the direct-load memo change. That change roughly doubled the round trips and made warm slower than cold.

## 1. Cost budget

### 1.1 Unit cost and ceiling

- **Unit:** $T_x$ = **15.7 µs per emitted block** on the PS5 (cache-off cold: 925.1 ms ÷ 58,988 emits; 13.8 µs per decode). Every budget below is also stated as a fraction of $T_x$, so the host can check it (§4).
- **Demand:** a BusyBox boot needs about **58,988 block installs across all LWPs** (the cache-off emit count). Cache-on cold emits only about 12,700, because LWPs share through the manager.
- **BusyBox ceiling:** a perfect cache removes at most the 0.925 s of translation, **18.1% of the 5.113 s cache-off boot** (floor ≈ 4.19 s).
- **Ubuntu ceiling: unknown on this runtime.** No Ubuntu run on `fc979ca` or later recorded translation counters (`artifacts/ps5/20261023T150647Z-ubuntu-init` has none).
  - Estimate [INFERENCE]: the only Ubuntu count, WP11 on another runtime, is about 152k decode/emits (`SPEED_HISTORY.md:127`). At $T_x$ that is about 2.4 s: about 3% of journald (73.3 s) and under 1% of network.target (324 s).
  - Ubuntu boot time is dominated by syscall cost (null syscall 80.4 µs, `SPEED_HISTORY.md:709`), not translation.
  - The Ubuntu console step (§6) therefore starts with a cache-off run that records `translation_wall_ns`, which replaces this estimate.

### 1.2 The central budget: LOAD count × round-trip cost

Total warm LOAD time is the number of LOADs times the cost of each round trip, and **both factors must drop**:

| | LOADs | × round trip | = time | Share of the 0.925 s it is meant to save |
|---|---|---|---|---|
| `a41dcf4` today | 4,559 | 164 µs | 747 ms | 81% |
| Fix the count only | ≤ 96 | 164 µs | 16 ms | 1.7% |
| Fix the cost only | 4,559 | 20 µs | 91 ms | 9.9% |
| **Budget (both)** | **≤ 96 warm, including CONTINUEs** | **≤ 20 µs (RAM hit, ≤ 64 KiB reply)** | **≤ 10 ms** (≤ 60 ms with disk first-touch) | ≤ 6.5% |

- **Why the count limit is ≤ 96 (≤ 3 per image):**
  - Spec §5.4 expects "about one LOAD per process for static BusyBox, and about one per module region for dynamic programs". The anchor's reply carries its learned followers.
  - The whole store is only 157 groups. Today's 4,559 is 29 LOADs per group.
  - A per-page LOAD (one per LWP per page) is the design the spec rejected.
  - The review must also explain why the runner issues 4,559 LOADs and the manager makes only 2,789 lookups (RC1, RC5).
- **Why the round trip limit is ≤ 20 µs:**
  - It is a hash lookup and a copy, plus at most one wake per side.
  - The wake syscall alone measured 12–13 µs per LOAD at `7c00d8e` (33.9 ms ÷ 2,769), so it is affordable only if it is the only syscall.
  - Large anchor replies are bounded by copy bandwidth, not by the protocol: ≤ 20 µs + 0.05 µs per KiB.
- **Cold:** every LWP's first touch of a page that no LWP has published yet is a real miss. Cold LOADs may therefore exceed 96, but the round trip budget applies, and total cold LOAD time must be ≤ 60 ms.

### 1.3 Other per-operation budgets (PS5, plain build)

| Operation | Budget | × $T_x$ | Today | Rationale |
|---|---|---|---|---|
| Runner memo/table check per miss | ≤ 0.2 µs, 0 syscalls | 0.013 | n/a | Runs on every dispatcher miss; it must be noise. |
| Window digest (XXH3-128, 8 KiB) | ≤ 2 µs | 0.13 | in `load_validate` 2.7–3.0 ms total | Once per LWP per page; a memory-bandwidth operation. |
| Follower/anchor validation (fetch + 8 KiB `memcmp`) | ≤ 2 µs | 0.13 | in install; 3,631 `reject_fetch` per warm | One per group; must stay far below the ~72 blocks it admits. |
| Load, disk hit (first touch of a group) | p50 ≤ 300 µs, max ≤ 5 ms; ≤ 160 per warm boot | — | inside the 164–170 µs avg; max 44 ms | Happens once per group per run (155 warm disk hits). |
| Reader serve (claim → REPLY store, RAM hit) | ≤ 5 µs + 0.05 µs/KiB copied; 0 `ccs_*` calls, 0 allocations | 0.3 + copy | not measured | It is a hash lookup plus a copy. |
| **Install per entry** (alloc + `cce_install` + metadata + table insert) | ≤ 1.0 µs | 0.064 | ≈ 2.3 µs if all ~72 members/group are installed [INFERENCE] | 58,988 installs × 1 µs = 59 ms. |
| **Install per group, fixed** (window check, island select, `publish_code_batch`) | ≤ 15 µs, ≤ 1 protection/map syscall per group | ~1 | 167–201 µs per install call (`7c00d8e`); `a41dcf4` makes 6,783 calls | One install call per group per LWP that uses it: 3,336 × 15 µs = 50 ms. |
| Publish per entry (runner side) | avg ≤ 5 µs, max ≤ 100 µs, **0 waits**; overflow ≤ 50 µs per record (one `pwrite`), ≤ 1% of publishes | 0.32 | `7c00d8e` cold: 64.5 µs avg, max 38 ms; `a41dcf4` warm: 15.4 µs avg, overflow 0 | This is pure cold overhead: 12,800 × 5 µs = 64 ms. |
| Writer ingest per publish (off path) | ≤ 10 µs; ring occupancy never reaches full in BusyBox cold | — | not measured | Keeps the overflow path exceptional. |
| Persister commit/sync | never blocks ingest or readers | — | split in `43d46a1`; the cold overflow count is not yet extracted | User rule (continuous sync, readers never wait). |
| `ccm_start` / `ccm_stop` inside BEGIN→EXIT | ≤ 20 ms / ≤ 100 ms | — | not measured | Fixed per-boot cost. |

### 1.4 Aggregate budget (32 images summed, plain BusyBox)

| | Translate | Publish | LOADs (incl. disk) | Install | Cache total | Predicted boot |
|---|---|---|---|---|---|---|
| Cold | ≤ 0.25 s (today) | ≤ 0.065 s | ≤ 0.06 s | ≤ 0.11 s | ≤ 0.485 s vs off 0.925 s | ≈ 4.67 s |
| Warm | ≤ 0.046 s (5% of off) | ≤ 0.01 s | ≤ 0.06 s (≤ 96 LOADs) | ≤ 0.11 s | ≤ 0.226 s | ≈ 4.41 s |

The §6 acceptance numbers are these predictions plus 3% noise.

## 2. Review phase (read-only, parallel)

### 2.1 Setup
- **Pinned commit:** the review runs on one commit: `a41dcf4`, or HEAD at review start if later. Each report cites `file:line` at that commit.
- **No code changes** land during the review (REPO_RULES "Review means review only").
- **Reviewers:** six independent read-only reviewers, one per slice, on the model §8 uses (`openai-codex/gpt-6-sol`; REPO_RULES "Model selection", no switch without approval). They are not the agents that wrote the code.
- **What each reviewer reads:** the spec (`LIB_ADOPTION_PLAN.md` §1–§7 including the Main amendments), REPO_RULES "Runtime cache sync" and "Cache manager concurrency", this budget, and its slice's commits in `2c0e780..HEAD`.
- **What reviewers may run:** the existing host probes and new throwaway host measurements under `/tmp` (≤ 2 min each, in the background). No PS5 runs, no VMs, no tree edits.
- **Output:** each reviewer writes `artifacts/cache-review/R<n>-<slice>.md`. Main commits all six with an explicit pathspec.
- **Report contents:**
  1. **Findings table:** `id | severity | file:line | checklist item / defect class | evidence (code quote or measured number) | proposed fix | regression test | budget impact`.
  2. **Budget table:** each operation of §1.2 owned by the slice, with the cost estimated from code (copies, loops, syscalls, allocations) or measured on the host.
  3. **Design verdict per piece:** **KEEP**, **KEEP+FIX**, or **REDESIGN**. REDESIGN requires evidence that no local fix can meet the budget or hold the invariant.
  4. **Root-cause answers** (§3) assigned to the slice.
- **Severity:**
  - **S0:** wrong code executed, a crash or hang, store corruption, or a user-rule violation (a lock or wait on the read path, disk before RAM, a silent drop).
  - **S1:** a latent race or lifetime bug, or a budget miss above 2×.
  - **S2:** a budget miss up to 2×, a silent fallback without a counter, a missing or wrong counter, or a missing test.
  - **S3:** cleanup or dead code.

### 2.2 Common checklist (every slice; every item answered yes/no with file:line)

1. **Spec deviations:** every place the code differs from spec §3–§5. For each, state whether it was a recorded amendment.
2. **Read path:** enumerate every lock, spinlock, condvar, `nanosleep`, `ck_epoch_synchronize`/`barrier`, umtx/futex wait, and bounded or unbounded retry loop reachable from runner request → reply → wake, the dispatcher probe, mirror lookup and memo. Writer-side locks must be unreachable from a reader. **RAM first:** a RAM hit makes zero `ccs_*` calls. **Grouped loading:** one LOAD returns the group and its followers.
3. **Monotonic and bump assumptions:** every use of a cursor or high-water mark, address order, allocation order, "never reused" or "only grows", a sorted array whose order came from allocation, a binary search over such an array, positional (index-based) pagination, 32-bit offsets or counters, and ring wrap arithmetic. TLSF broke these three times; assume more remain.
4. **Silent fallbacks:** every `continue`, MISS, skip, drop, or error remap without a dedicated counter and trace. Also errors reclassified into a different outcome (a fetch failure treated as a REJECT).
5. **Per-request syscalls and allocations:** a count per operation on every hot path, compared with §1.2.
6. **Concurrency:**
   - every release/acquire pair, named;
   - single-producer and single-writer claims, checked against fork, thread creation and LWP reuse;
   - epoch section boundaries and COW retirement;
   - wake/sleep protocols checked for lost wakes (check-then-sleep order, shared vs private wait/wake ops, timeouts that mask lost wakes);
   - state cached across requests (memos, cursors, anchors), and when it is invalidated.
7. **Lifetime:** register/retire/destroy order; fork child, exec reimage and thread exit; supervisor stop drain; LMDB map resize against open readers and renewed txns.
8. **Layout and ABI:**
   - alignment (CK records, ring buffers, slot stride against the 16 KiB granule);
   - static sizes against the worst case (mailbox, reply area, counters);
   - `_Static_assert` coverage, `RUNNER_CONTROL_VERSION`;
   - every fd count at every send and receive site.
9. **PS5 portability:** SDK clang C11 with `-Werror`; umtx semantics; no robust mutexes; JIT RW/RX alias rules; `-fno-stack-protector`, and `check-translator-symbols.sh` for runner objects.
10. **Telemetry:** each counter the slice owns exists, measures what its name says, is emitted on every exit path (normal retire, clean exit, reimage, fatal), and appears in the image record.
11. **Tests:** for each invariant above, the test that would catch its violation, or "none" plus a proposed regression test.
12. **Defect classes:** check the slice against the classes in §2.4.

### 2.3 Slices

| # | Slice | Files (at the pinned commit) | Slice-specific checks | Seed suspects (unverified; confirm or refute each) |
|---|---|---|---|---|
| R1 | **Manager and store** | `code_cache_manager.{c,h}` (1,522 lines), `code_cache_manager_read.c` (496), `code_cache_store.{c,h}` (360), start/stop in `src/lkl/worker_process.c`, `probes/code_cache_manager_test.c` | RAM-superset invariant (writer reads disk members before creating a RAM group); `ck_ht` SPMC use (one writer only); negative groups; dedup; writer → persister hand-off (`43d46a1`): ordering, durability, ≤100 ms sync; resize/remap protocol; quarantine; reader txn renew/reset; stop drain completeness | `code_cache_manager.c:1099-1100` 1 ms `nanosleep` loop during resize; `code_cache_manager_read.c:290` replies MISS while resizing (a silent miss?); `ccm_bell_wait` 50 ms timeout (`:113`) may mask lost wakes |
| R2 | **Transport** | `control_page.{h,c}` (mailbox, bell, register/retire, overflow drain, layout asserts), `code_cache_client.{c,h}`, bell/mailbox mapping and `fork_child_enter` dup2 in `runner_trampoline.c`, `runner_protocol.h`, `zygote_client.c`/`runner_zygote.c` fd plumbing | request/reply state machine; bitmap claim exactly-once; `readers_sleeping` check-then-sleep race; spin limit against wake cost; publish ring SPSC across fork; overflow log (`a41dcf4`) append/read ordering, fatal-on-failure, drain at stop; reply chunking (`more`/`cursor`) with a 288 KiB reply area (`control_page.h:39`); mailbox retire during a reply; round-trip cost against the §1.2 central budget | `code_cache_client.c:52-61` waits with no timeout while the manager waits with 50 ms; does the runner ever miss the REPLY wake? The 44 ms max ≈ 50 ms timeout. Does the 288 KiB reply force several CONTINUEs per group? At `a41dcf4` the runner sent 4,559 LOADs and the manager made 2,789 lookups. |
| R3 | **Runner client and install** (**owns RC1, the `no_entry` misses, and RC5, the LOAD count**) | `translation_worker.{c,h}` cache paths: `resolve_block` (`:2885`), memo (`cache_memo_slot`) and the direct-load path, window fetch (`:400-415`), group install (~`:3450-3960`), `allocate_reachable_jit` (~`:2800`), `new_island` (`:1541`), `recovery_block_at` (`:4137`), invalidation/retirement (`:5490-5570`), `publish_code_batch`/`publish_cache_batch`; `rt_worker` callbacks (`runner_translator.c:1290-1335`) | when a miss issues a LOAD, and when the memo suppresses one; whether every member of every reply chunk reaches install or a counted refusal; anchor group atomic visibility; follower table "load eagerly, install lazily"; TLSF JIT reuse against NX/retired pages, recovery and dispatch; island eligibility not gated on the cursor; memo invalidation; REJECT vs skip; count of syscalls per group install | the manager held all 64 sampled `no_entry` members (§0), so the loss is runner-side: no LOAD issued (memo), the member not carried (CONTINUE/pagination), or dropped at install without a counter; `:3625-3632` the batch flushes whenever TLSF picks another island, so several `publish_code_batch` calls per group; `:3605-3610` O(n²) already-staged scan; `:3686` `cce_install` into scratch, then a second copy; `:3634-3674` cursor/bump path still present (RLT=0 only?) |
| R4 | **Runner lock-free core** | `runner_translator.c` heap (`rt_malloc` ~`:177-480`, `rt_heap_ensure`), ranges (`:265-310`, `:1425-1494`), pending `ck_ring` (`:1214`), slot epoch records, reimage; fork paths in `runner_trampoline.c`; TLSF configuration (`tlsf_assert`); `probes/runner_heap_test.c` | spec §3.4 table row by row; heap spinlock still taken per resolve (`:397`, `:475` are under `rt_heap.lock`: which callers are on the resolve path?); epoch record registration/reset across fork and reimage; range snapshot retirement | the heap lock at `:398`/`:476`, and whether `rt_heap_want` runs per resolve |
| R5 | **Codec and identity** | `code_cache_entry.{c,h}`, key layout (`code_cache_store.h`), window/digest construction, decode flags, follower COW (manager) and validation (runner), anchors, namespace generation (Makefile, `da48667`) | encode/decode symmetry; checked-width fixups; root offset/page arithmetic for blocks that cross the page or window; are `decode_flags` identical at publish and load?; entry key = what the runner looks up; follower delta sign and ordering; anchor ±256 MiB selection; namespace covers every input that changes code | the 64 `ccm_no_entry_publish` records show an exact key with equal bytes and no alternate key. Confirm that the runner derives the same group and offset when it consumes a reply (a runner-side key or offset error would look like this). |
| R6 | **Telemetry and build** | `worker.c` image records, counter split (`control_page.h`, 40 + 36 words, `a41dcf4`), `translation_worker.c:5960-6000`, the console collector and `ps5/run-probe.py` line handling, `Makefile` probe targets, `ps5/build-console-stages.sh`, `sources.lock.json`, vendor patches (`bcbdaa6`, LMDB private mutex), `scripts/check-translator-symbols.sh` | **Record size and format:** the collector splits lines at 1,024 bytes, which split 5–7 per-image records per run at `a41dcf4` and clipped the install-phase subtotals. Every record must fit (≤ 1,000 bytes, or fixed-schema numbered subrecords that a parser rejoins and checks), and a host test must assert the maximum record length. **Coverage:** every §1.2–§1.3 operation has count/ns/max counters in plain builds; LOADs split into first LOAD / CONTINUE / memo-suppressed, so runner LOADs reconcile with manager lookups; `entries_installed` is printed by the worker but absent from the receipts; `install_count` counts calls, not entries; the 0.10 s of warm time not attributed; aggregation rules (sum vs max). **Build:** a PS5 SDK clang `-Werror` compile-only check of every cache TU (none exists: `build-console-stages.sh` offers only full builds); runtime knobs for the §6 sweeps (none exist) | — |

### 2.4 Defect classes found reactively → slice that must recheck the whole class

| Class (fixing commit) | Recheck in | Generalized question |
|---|---|---|
| TLSF vs bump: NX page reuse (`b454256`), binary search by allocation order (`f9d094b`), cursor gating island choice (`231c959`) | R3, R4 | Any remaining code that assumes addresses grow or are never reused? |
| CK alignment (`989245e`) | R4, R1, R2 | Every CK object meets the alignment it requires, in every allocator? |
| `SCM_RIGHTS` descriptor count (`9043e32`, `85c9901`) | R2 | One constant used at every send and receive site? |
| Unaligned slot stride (`0c9e200`) | R2 | Every per-slot or per-LWP region aligned to the mapping granule? |
| Oversized static mailbox (`0860728`, `6a4844e`) | R2, R6 | Every static size checked against the worst case and the reservation? |
| Fetch failure treated as REJECT (`daebef1`) | R3, R5 | Every error mapped to its true class? |
| Stale follower memo (`daebef1`) | R3 | Every cached "already asked" state invalidated on every relevant event? |
| Positional pagination cursor race (`cdec460`) | R1, R2 | Any other index-based cursor over a mutable array? |
| LMDB remap races (`e315715`, resize pause) | R1 | Every reader and txn quiesced, with no reader wait? |
| Missing clean-exit counter (`92c5f0b`, `fa1b92e`) | R6 | Counters emitted on every exit path? |
| Writer commits stalling the ring (`43d46a1`) | R1, R2 | Any other place a slow consumer stalls a producer? |
| Publish backpressure (`a41dcf4`) | R2 | The overflow path is correct and drained, its failure is fatal, and its cost is bounded? |

## 3. Root causes the review must settle (with evidence, not a guess)

Each item is owned by the slice named. An answer states the cause with `file:line`, the confirming experiment (a host reproduction, or arithmetic from the receipts), and the fix.

- **RC1, the warm `no_entry` misses** (R3 owns; R1, R2 and R5 assist).
  - **Facts:**
    - every warm emit is `miss_no_entry`: 1,288 at `7c00d8e`, 660 at `a41dcf4`;
    - `miss_no_group` = 0;
    - warm re-publishes are deduplicated (LMDB +2 rows at `7c00d8e`, +1 at `a41dcf4`);
    - all 64 sampled `ccm_no_entry_publish` records (9 groups) show the member present in the manager's RAM group and on disk, same key, equal bytes, no alternate, `disk_status=0`;
    - `reject_fetch` = 3,631.
  - **The manager had each entry, so the loss is between the manager and the runner's table.** Only three explanations remain, and the review must decide among them:
    - (a) **no LOAD was issued:** the memo or the direct-load path marked the page as asked or served, e.g. after a skipped follower (fetch failure) or a partial install;
    - (b) **the reply did not carry the member:** reply pagination, a CONTINUE cursor, truncation by the 288 KiB reply area, or a MISS during resize;
    - (c) **install dropped it silently:** a refusal or `continue` path without a counter.
  - **Settle by:** a host reproduction in `probe-code-cache-install-host` that mirrors the sampled shape: groups of the sizes the 9 sampled groups have, follower fetch failures, and multi-chunk replies. LWP A publishes, then a fresh LWP B demands every root. Every miss is classified as (a), (b) or (c) by per-root tracing in the probe.
  - **Fallback:** if the host cannot reproduce it, the fix list carries a trace-only diagnostic change for the first diagnostic warm in §6: for the first N misses, pc, page, memo state, LOAD issued (y/n), chunks received, and the member's presence in each chunk.
- **RC2, about 170 µs per install** (R3).
  - **Settle by:** the `a41dcf4` phase counters (validate, source, neutral copy, range, lookup, alloc, cce, code copy, metadata, publish, dispatch) measured on the host (M2), because their console totals are clipped (R6). Also count members installed per install call, members used later, `publish_code_batch` calls per group, and syscalls per group.
  - **Expected kinds of cause [INFERENCE]:** installing all members eagerly, batch splits per island, and per-batch protection syscalls.
  - Also explain the growth from 4,767 to 6,783 warm install calls.
- **RC3, about 164–170 µs per LOAD, up to 44 ms** (R2 leads; R1 assists).
  - **Split the round trip** into runner spin, wake syscall, reader claim latency, serve, reply wake and runner resume (M3).
  - **Test lost wakes** against the 50 ms `ccm_bell_wait` timeout (the 44 ms maximum is suspiciously close to it), and contention for the 4 readers or the writer.
  - **The LMDB first-touch cost** (M4).
- **RC4, cold overhead against cache-off (+1.17 s at `7c00d8e`, +1.58 s at `a41dcf4`) and the 0.10 s of warm time not attributed** (R6 leads).
  - Confirm the §0 reconciliation from per-image records, which first needs the R6 record-size fix for `a41dcf4`.
  - Find the remainder (`ccm_start`/`ccm_stop`, fork or reimage, supervisor CPU contention, persister and writer CPU) and state which costs overlap.
  - Explain why cold got slower from `7c00d8e` to `a41dcf4` (6.279 → 6.692 s) although backpressure was removed, and check the overflow path on the host (M5).
- **RC5, warm slower than cold, and the LOAD count** (R3 owns; R2 assists).
  - **Facts:** warm LOADs went from 2,769 to 4,559 (747 ms) at `a41dcf4`; Main attributes this to the direct-load memo change. The manager made only 2,789 lookups for those 4,559 runner LOADs. Warm is 102.6% of cold.
  - **Answer:**
    - what each LOAD is for (first LOAD per page, CONTINUE, repeat after a refusal, follower refresh);
    - why runner LOADs exceed manager lookups;
    - why the anchor/follower design (spec §5.4: about one LOAD per process) is not cutting the count to ≤ 3 per image.
  - **Verdict:** whether the memo and LOAD trigger logic is KEEP+FIX or REDESIGN, sized against the §1.2 central budget.

## 4. Host microbenchmarks and correctness gate

- **Constraints:** each check is a `probes/*.c` → `build/<name>` → `probe-*-host` target, deterministic (fixed corpus and seeds, pinned with `taskset`, median of ≥ 5 repetitions), ≤ 2 min, run in the background, never the full suite.
- **Pass rule:** median ≤ (§1.2–§1.3 budget × $T_{x,\text{host}}$ / 15.7 µs). Syscall, allocation, LOAD and `ccs_*` counts are exact and need no scaling.
- **Counting:** syscalls are counted at the probe-only wrappers (`ccc_wait`/`ccc_wake`/overflow `pwrite`, `host.memory`/`host.code_map`, `ccm_bell_*`).

| ID | Measures | Pass |
|---|---|---|
| M0 | decode + emit over the P1 corpus (rebase/far fixtures plus decoded BusyBox text pages) → $T_{x,\text{host}}$ | calibration; reported |
| M1 | `cce_neutralize` / `cce_validate` / `cce_install` per entry | install ≤ 0.064 $T_x$ |
| M2 | group install into a fresh worker: 72-member group and the corpus size mix, single and multi-island, after TLSF free/reuse and retired NX pages | ≤ 0.064 $T_x$ per entry + ≤ 1 $T_x$ per group; ≤ 1 protection/map syscall per group |
| M3 | load round trip: memfd mailboxes, forked fake runners 1/4/8 against 4 readers, RAM hit; spin-path and sleep-path | p50 ≤ 1.3 $T_x$, p99 ≤ 6.4 $T_x$, max ≤ 2 ms; ≤ 1 wake per side; 0 `ccs_*`; 0 lost wakes in 10⁶ requests (no timeout ever fires) |
| M4 | disk load: store of 11,350 entries in 157 groups, reopened, first-touch group read | p50 ≤ 19 $T_x$; RAM promote, then the next load is a RAM hit |
| M5 | publish burst: 12,800 entries from 4 producers while the persister commits; tiny ring to force overflow | avg ≤ 0.32 $T_x$, max ≤ 100 µs, 0 producer waits; overflow records all ingested; injected `pwrite` failure is fatal and reported |
| M6 | end to end: LWP A publishes the corpus, fresh LWPs B (same image) and C (forked) demand every root, with follower fetch failures and multi-chunk replies | 0 decode/emit; 0 `no_entry` for entries the manager holds; installed bytes = fresh emit; **LOADs (including CONTINUEs) ≤ 3 per image**; runner LOAD count = manager lookups + counted CONTINUEs |

**Correctness (all must pass, each run once):**
- the existing probes: `probe-code-cache-entry-host`, `probe-code-cache-manager-host` (ASan/UBSan and TSan), `probe-code-cache-install-host` and `-ubsan`, `probe-runner-heap-host`, `probe-runner-jit-alias-host`, `probe-translation-repeat-recovery-host`;
- `check-translator-symbols.sh`;
- the `nm` lock audit of `code_cache_manager_read.o`;
- every new regression test from the fix list;
- **the PS5 SDK clang `-Werror` compile-only check of all cache TUs** (R6 adds this target).

## 5. Correction phase

1. **Consolidate.** Main merges R1–R6 and RC1–RC5 into `CACHE_FIX_LIST.md`, deduplicated and ordered:
   1. S0;
   2. root-cause fixes;
   3. S1;
   4. budget fixes ordered by seconds saved (from §1.4), with the LOAD count and round trip (§1.2) first;
   5. S2 telemetry and tests;
   6. S3.

   Each item lists: finding ids, owner, files, the regression test, the microbenchmark it must pass, and the expected saving. REDESIGN verdicts appear as separate items with the design written out.
2. **User approval.** The user reviews and approves the list item by item. Nothing is implemented before that; scope is exactly what was approved.
3. **Implement per slice.** Owners: R1/R2 → `CacheManager`, R3 → `RunnerCache`, R4 → `RunnerLockFree`, R5 → `RunnerCache` (codec) with `CacheManager` (keys), R6 → `CacheVendor`. Each owner:
   - works in the shared tree and makes new commits with an explicit pathspec;
   - adds the regression test and makes its own slice's probes and microbenchmarks pass, once, at the end;
   - runs no PS5 build.

   Cross-slice items go through `agent://` before anyone touches a shared hunk.
4. **Integrate once.** `CacheIntegrate` is the single integration owner. It takes the landed commits and runs the whole §4 gate once on committed HEAD. A failure goes back to that item's owner with its finding id. A failure is never patched in place.

## 6. Console phase (only after §4 passes on committed HEAD)

**Run rules:**
- `INTCache` runs everything; Main authorizes each step.
- Frozen ELF from committed HEAD, fresh store per pair, one `flock` probe per run, existing deadlines (175 s / 180 s).
- Any failure stops the sequence. The next run needs a diagnosed change that has gone through §5 (approved, with a host test).

| Step | Runs | Acceptance (reboot guest s; counters summed over 32 images; maxima are maxima) |
|---|---|---|
| C1 functional | plain cold, then warm on the same store | payload `EXIT 0 failures=0`; `PASS busybox_init` 545 calls, `orderly=1`; cold `empty_at_open:true`; warm `disk_hits>0`; `integrity_failures:0`; `publish_dropped:0`; warm decode and emit each ≤ 5% of cold; 0 `ccm_no_entry_publish` records (no miss for an entry the manager holds); every per-image record arrives unsplit |
| C2 measured | a cache-off cold control, then plain cold ×3 and warm ×3 (warm on the cold store), then one diagnostic pair | **cold median ≤ 4.80 s and ≤ 0.94 × the same-session cache-off; warm median ≤ 4.55 s and ≤ 0.89 × cache-off; warm < cold**; **warm LOADs ≤ 96 including CONTINUEs**, warm LOAD total ≤ 60 ms, `load_max_ns` ≤ 2 ms; cold LOAD total ≤ 60 ms; warm install ≤ 110 ms; cold publish ≤ 65 ms, max ≤ 100 µs, overflow ≤ 1% of publishes; warm `translation_wall_ns` ≤ 46 ms. The diagnostic pair must pass C1; its timing is not judged. If the cache-off control drifts more than 3% from 5.113 s, the relative limits govern. |
| C3 Ubuntu | cache-off cold (records `translation_wall_ns`, which sets the Ubuntu ceiling), then cache-on cold, then warm | journald ≤ 73.3 s, network.target ≤ 324 s, calls ≥ 311,860 in the same window (spec §7); warm journald and network.target ≤ cold; `integrity_failures:0`; no failure mode that the `fc979ca` row (`SPEED_HISTORY.md:344`) does not have |
| C4 D-25 staging | one build with runtime knobs (added by R6, approved in §5): (1) cache off; (2) page groups only, followers off; (3) groups + followers (default). BusyBox cold → warm each, fresh store | each stage passes C1; the time deltas between stages are recorded per `CACHE_COMPLETION_PLAN.md` D-25 |
| C5 §6.6 sweep | one axis at a time from the defaults, then a joint check: max anchors {4, 8, 16}; follower cap {256, 1024, 4096}; reply bytes {64 Ki, 288 Ki}; readers {1, 2, 4}; group install eager-all vs demanded + followers | selection rule from `CACHE_PARALLEL_READS_PLAN.md` §6.6: lowest warm guest time, with install accuracy (executed / installed) ≥ 0.5; chosen values recorded in `SPEED_HISTORY.md` |

## 7. Process rules (to stop the past failure modes)

1. **One integration owner** (`CacheIntegrate`). Nobody else merges, builds PS5 payloads, or decides that a run is due.
2. **Frozen builds come only from committed HEAD.** The receipt records the commit SHA and the ELF SHA-256. No build is made from a tree with uncommitted changes to tracked files: the integrator checks `git status --porcelain -uno` is empty before building, and agents commit or stash before the build window opens.
3. **The PS5 SDK clang `-Werror` compile-only check is part of every targeted check set** that touches a runner or shared TU (it would have caught `7c00d8e`). A host-only pass is not "done".
4. **No reactive fixes.** A console or host failure produces a finding (symptom, evidence, suspected slice), never a direct code change. It goes to the slice reviewer, who answers within the §2.2 checklist (which class, where else it occurs). It enters `CACHE_FIX_LIST.md` and is approved by the user before implementation. The only exception is a build break of committed HEAD, which the integration owner may revert, not patch.
5. **No console runs without a passing host gate** (§4) on the same commit, and no second run of a failing configuration without an approved, diagnosed change.
6. **Targeted checks only,** ≤ 2 minutes each, in the background, never the full host suite; no VMs; no TCG.
7. **Every number cited in a receipt or plan comes from a raw artifact.** Plain and diagnostic runs are never compared with each other.

```mermaid
flowchart LR
  R[§2 six reviewers, read-only, pinned commit] --> RC[§3 root causes settled]
  RC --> FL[§5 CACHE_FIX_LIST.md]
  FL -->|user approves line by line| IMP[per-slice owners + regression tests]
  IMP --> INT[CacheIntegrate: §4 host gate once on HEAD]
  INT -->|fail: finding to owner| IMP
  INT -->|pass| C[§6 C1 → C2 → C3 → C4 → C5]
  C -->|fail: finding, not a patch| FL
```

**Status of console runs:** the `a41dcf4` plain and diagnostic pairs ran before this plan was adopted. Their data is review input only (§0, RC1, RC4, RC5) and does not justify any direct fix. No further console run happens until §4 passes (rule 5).
