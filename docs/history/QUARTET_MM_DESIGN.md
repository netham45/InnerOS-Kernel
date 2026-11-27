# Quartet-correct guest memory under Linux compaction, migration, reclaim and fragmentation

Stage 4 of `MEMORY_ARCHITECTURE_REVIEW.md` §5 (options A–D in §4).
This is the plan of record; stage-4 implementation and off-console proofs
are recorded in §13. Host-only tests do not exercise a PS5 console.

**Citation conventions**

- `vendor/lkl/...:N` refers to the tree with patches 0001–0236 applied, as read on 2026-10-27 before Main reset `vendor/lkl` to pristine. Pristine line numbers are different. Where it matters, the patch file is cited instead.
- Host files are cited at their current state.
- Anything I did not observe directly is marked **[INFERENCE]**.
- The P1 result is preliminary (Main, 2026-10-27, `agent://BudgetProbe`): **private mappings are charged again at fork**; nothing else about the charging model is confirmed.

---

## 0. Summary

Linux keeps compaction, migration, reclaim of unmapped cache, and OOM. All of them stay enabled. The design makes the 16 KiB quartet a unit that Linux's own machinery either moves whole or leaves alone, and every native change happens while the affected mm is parked.

1. **D: a quartet-only user zone.** Boot with `movablecore=`. `ZONE_MOVABLE` admits only movable allocations of order ≥ 2. Today the only ones are the five quartet allocators. Fragmentation there is bounded by construction: every allocation and every complete free is a 16 KiB buddy unit. Kernel order-0 churn lives in `ZONE_NORMAL`.
2. **B: quartet-atomic migration.**
   - An O(1) membership marker (`PG_arch_1`, unused on LKL) is set when the quartet is split.
   - Compaction skips intact quartets for `cc->order ≤ 2`, which is Linux's own large-folio rule. Otherwise it isolates all four members together.
   - `migrate_pages()` moves a quartet as one transaction into one aligned order-2 destination: pre-check all four, unmap all four, commit-check all four, then copy and switch all four. Any failure before the commit rolls back all four to the original PFNs, and nothing native changes.
3. **The migration ticket.** It replaces 0231's per-PTE hold.
   - A migration transaction carries a ticket.
   - The first migration PTE in an mm *parks* that mm with no native mapping change (no RESERVE, no translation retire).
   - At the end of the transaction the ticket reconciles each parked mm once. That is one `MAP_FIXED` per moved quartet per mapping mm, merged across adjacent quartets, followed by one resume.
   - A resume oracle checks the review §4 invariant before every resume. If it ever finds a non-DIRECT guest-accessible block, a deferred heal (option C, from a reserved order-2 pool) rehomes it while the mm stays parked.
4. **The same commit replaces 0233/0234 and 0231's hold machinery**, so no build in the series lacks protection. 0215 is reverted after B is verified. 0187, 0188, 0235 and 0236 stay; 0235 gets a one-line refinement. 0232 is removed after verification.
5. **A (order-2 folios through LKL THP/mTHP plus a page-cache minimum order) is the long-term convergence.** It retires B's grouping code (marker, sibling isolation, group transaction) and keeps D, the ticket, the oracle and the heal unchanged.

Native cost per moved quartet goes from today's 4 stops, about 8 `MAP_FIXED`-class operations and 4 translation invalidations (§11) to at most 1 `MAP_FIXED` per mapping mm, with stops amortised to one per mm per migration batch. Rolled-back and skipped quartets cost 0 native mapping operations.

---

## 1. Requirements and invariants

The user's direction: compaction and fragmentation cannot be avoided, and designs must stay correct while Linux migrates, compacts and reclaims (`MEMORY_ARCHITECTURE_REVIEW.md:5`; user decision 4, 2026-10-27). The fixed constraints (no guards, emulation, ptrace or fault handling; a native fault kills the runner; Linux mm is authoritative) come from `REPO_RULES.md:149-173,313-321,866-891`.

| # | Invariant | Enforced by |
|---|---|---|
| **I1** | After any Linux mm operation, every block a guest of mm *M* can access is DIRECT in *M*'s native mirror, at the PFNs Linux's PTEs (or the owner pins for ghosts) name, before any runner of *M* resumes (review §4) | ticket reconcile + resume oracle + heal (§6) |
| **I2** | Every page projected natively into *M* is either PTE-mapped in *M* (so rmap finds *M*) or pinned by one of *M*'s owner blocks (0188a) | existing ghost/owner design. Any migration of a page that *M* projects therefore reaches *M*'s notifier, or fails on the pin |
| **I3** | While a page's bytes are copied, no native writer can run: every mm that maps it is parked | ticket parks on the first migration PTE in each mm. Ghost-projected pages are pinned and never copied (I2) |
| **I4** | A migration that fails before its commit point changes nothing natively | park-only protocol: the old native mapping stays valid, so rollback needs only a resume |
| **I5** | Intact quartet members migrate only together, into one aligned order-2 destination | B isolation and the group transaction. Any other path gets `-EBUSY` (O(1) marker check) |
| **I6** | The native mapping-change rate is bounded | per-batch coalescing + migration budget (§11) |

Spec note: `IMPLEMENTATION_PLAN.md:131-135` says partial quartets "must not be made direct by … requiring an order-2 allocation". The quartet allocators (0143/0147) already require order-2, and D builds on them. `REPO_RULES.md:313-329` records that the guard-free ruling (D1–D4) supersedes this text. This design adds no new conflict.

---

## 2. Facts the design rests on

| Fact | Source |
|---|---|
| Quartets are `alloc_pages(order 2)` + `split_page`. There are five sites: anon group `memory.c:3414-3418` (callers: fork early copy ~1264, rebuild 3546, `alloc_anon_quartet` 5083); `filemap.c:1913-1916`; `readahead.c:217-220` (0237 adds the `->private` reset); `shmem.c:1835-1840`; `ext_user/mm.c:951-959` (`block_prepare`) | `agent://QuartetDesign.LklThpScout` §2 |
| `alloc_anon_quartet`-allocated anon quartets and page-cache quartets have **no owner pin**, so they migrate one 4 KiB slot at a time. Owner blocks come only from rehome (`block_prepare`), edge adoption (`block_adopt`, anon only, `ext_user/mm.c:1079-1164`) and writable shared file pins (`:735-848`). Each pins all four pages | `ext_user/mm.c:930-972,1144-1147,831-834` |
| An anon folio with extra references is skipped before isolation (`(ref-1) > mapcount`) | `compaction.c:1120-1122` |
| File folios with extra references are isolated anyway. The refcount check runs only in the move phase, **after** migration PTEs are installed and the TLB is flushed. On final failure, `migrate_folio_undo_src` → `remove_migration_ptes(src,src)` | `migrate.c:780-781,1159-1166,1440-1450,1903-1905` |
| `migrate_pages_batch` is two-phase: unmap everything in the batch, flush the TLB, then move everything | `migrate.c:1751-1949` |
| The SYNC fallback retries failed folios **one at a time** | `migrate.c:2011-2021` |
| `try_to_migrate_one` sends one `MMU_NOTIFY_CLEAR` range per mapping VMA, one folio long (4 KiB per quartet member) | `rmap.c:2051-2053`; scout §9 |
| Migration replaces the PTE through `set_pte_at`, which queues a 4 KiB UNMAP (`lkl_ext_user_pte_update`). The host turns that into a MIXED block and **RESERVEs** the whole 16 KiB block | `ext_user/mm.c:1532-1552`; `projection_model.h:250-272` |
| `skip_isolation_on_order` skips folios of order ≥ `cc->order`, except for order −1 (`/proc/sys/vm/compact_memory`, proactive compaction) | `compaction.c:835-851`; pristine `compaction.c:2892` (proactive `.order = -1`) |
| `COMPACTION_HPAGE_ORDER` on LKL is `PMD_SHIFT − PAGE_SHIFT` = 9, the order proactive compaction scores against; default proactiveness is 20 | pristine `compaction.c:76-80,1923,2198-2264` |
| `compaction_alloc` takes the smallest isolated free block ≥ the source order and splits it down. Order-0 sources land anywhere | `compaction.c:1856-1901` |
| `pageblock_order` is 10; `MAX_PAGE_ORDER` is 10; THP cannot be selected on LKL | scout §1, §7 |
| `ZONE_MOVABLE` always exists. `GFP_HIGHUSER_MOVABLE` → `ZONE_MOVABLE`. `movablecore=` is an early parameter, parsed before `bootmem_init`. `find_zone_movable_pfns_for_nodes` needs only memblock. memblock allocates top-down, so `mem_map` lands inside the movable range as reserved pages [INFERENCE] | scout §6 |
| Longterm GUP (`FOLL_LONGTERM`) migrates folios **out** of `ZONE_MOVABLE` with `MR_LONGTERM_PIN`. `CONFIG_IO_URING=y` | `gup.c:2326,2377-2427`; `mm.h:1991-2009`; `build/ps5/lkl-systemd/.config:169` |
| Migration sources in this build: compaction (direct, kcompactd, proactive, `/proc`) and longterm GUP. NUMA, CMA, memory hotplug, memory-failure, DAMON, KSM and userfaultfd are absent or off | `.config:336,339,347,353`; scout §6 |
| Guest `mlock`/`munlock`/`mlockall`/`munlockall` are no-ops for managed mms. `def_flags` keeps `VM_LOCKED` on every managed VMA | `mlock.c:623-627,691-694,788-791,816-819`; `ext_user/mm.c:533` |
| `try_to_unmap_one` refuses VMAs with `VM_LOCKED`, so reclaim cannot unmap managed pages regardless of the folio's `mlock_count` | `rmap.c:1695-1705` |
| The host has no "begin" op. An UNMAP flagged `INVALIDATION_OPEN` increments a per-vmspace depth; `translation_invalidate_end` decrements it; runners resume at `guest_worker_invalidation_dispatch_complete` when depth is 0 | `worker.c:513-541,15825-15846,15887-15930,15956-15980`; `worker_process.c:2280-2335` |
| Re-MAPping a DIRECT block at a new offset is a single `mmap(MAP_SHARED|MAP_FIXED)` with no RESERVE first. Adjacent MAPs with contiguous offsets merge into one call | `runner_trampoline.c:2678-2716` |
| Exec descriptors hold guest VA plus R/W/X masks, **not** physical offsets. The stale-slot rule retires translations whenever a slot's backing changes | `projection_model.h:75-101,197-221` |
| No LKL-only compaction harness exists. `probe-ext-user-compaction` needs the FreeBSD VM and asserts that PFNs **never change** (`fixtures/ext_user_compaction_writer.c:144-146`, exit 26). `tests/lkl_compaction_native_host.py` only checks source text. Runner CPU_FAULT recovery has no off switch | `agent://QuartetDesign.HostProjectionScout` §4–5 |
| At 73 s in the 512M run, kernel non-user memory was slab 27.6 MiB, page tables 1.9 MiB, stacks 0.3 MiB and reserved 8.8 MiB. Free memory was all order 0/1 (650×4 kB + 554×8 kB) | `artifacts/ps5/20261027T225013Z-ubuntu-init/04-payload-log.stdout:5551,5104-5107,5114` |

---

## 3. Overview

```mermaid
flowchart TD
  A[order-2 quartet alloc, marked PG_arch_1] -->|ZONE_MOVABLE only admits order>=2 movable| Z[(ZONE_MOVABLE: 16 KiB units)]
  K[kernel order-0 / bdev / slab / fallbacks] --> N[(ZONE_NORMAL)]
  C[compaction / longterm pin] --> I{intact quartet?}
  I -- "no (orphan / unmarked)" --> S[ordinary order-0 migration, still ticketed]
  I -- "yes, cc->order<=2" --> SK[skip 4 pfns]
  I -- "yes, pinned / over budget / unsupported mapping" --> SK
  I -- yes --> G[isolate all 4]
  G --> T[group transaction: precheck → unmap 4 → commit-check 4 → copy+switch 4]
  T -- fail before commit --> RB[restore 4 PTEs to src; mm resumes, 0 native MAPs]
  T -- commit --> RS[restore 4 PTEs to dst]
  S --> D[ticket done]
  RB --> D
  RS --> D
  D --> O{oracle: every accessible block DIRECT?}
  O -- yes --> M[one merged MAP batch per parked mm; resume]
  O -- no --> H[keep parked; deferred heal via rehome from order-2 pool]
  H --> M
```

---

## 4. D: the quartet-only user zone

### 4.1 Mechanism

- **Zone split.** The Ubuntu `mem=2048M` stage command lines in `ps5/stages/runtime_stage.c` use `movablecore=1536M`; smaller diagnostic/probe commands (`ps5/launcher/supervisor.c`, `probes/lkl_process_abi.c`, `scripts/build-lkl.sh`) omit a MOVABLE zone and retain the same quartet safety rules in `ZONE_NORMAL`. This is scoped to the Ubuntu stages while their zone headroom is measured.
  - LKL's `bootmem_init` (`arch/lkl/mm/bootmem.c:49-59`) already passes all RAM to memblock and only `ZONE_NORMAL` to `free_area_init`. `find_zone_movable_pfns_for_nodes` carves `ZONE_MOVABLE` off the top (scout §6).
  - Add `memblock_set_bottom_up(true)` before LKL's early memblock allocations so that `mem_map` (16 MiB at `mem=1024M`) and other early reservations stay in `ZONE_NORMAL` [INFERENCE: verify the ordering of LKL's early allocations relative to `bootmem_init`].
- **Admission gate.** One hunk in `mm/page_alloc.c:prepare_alloc_pages()`: if `CONFIG_LKL_EXT_USER`, `ac->highest_zoneidx == ZONE_MOVABLE` and `order < 2`, clamp `highest_zoneidx` to `ZONE_NORMAL`. The gate is generic ("ZONE_MOVABLE only holds movable units of ≥ 16 KiB"), so A's real order-2 folios pass it unchanged.
  - Order-0 `GFP_HIGHUSER_MOVABLE` allocations go to `ZONE_NORMAL`. These are the `alloc_anon_folio` fallback when a quartet does not fit the VMA (`memory.c:5066-5067,5248`), page cache read outside a managed mm (`filemap.c:1906-1908`), and other order-0 movable users.
  - `compaction_alloc` does not pass through the gate (`compaction.c:1856-1901`). Order-0 orphan moves inside `ZONE_MOVABLE` are allowed and are how orphans are consolidated (§5.2).
- **Fallback.** When `ZONE_MOVABLE` is exhausted, quartet allocations fall back to `ZONE_NORMAL` through the zonelist. `lowmem_reserve` protects `ZONE_NORMAL` from movable fallback (the default ratio for NORMAL is 32, pristine `page_alloc.c:228-239`). Quartets in `ZONE_NORMAL` are handled by B exactly as in MOVABLE, because B keys on the marker, not the zone.

### 4.2 Why order-2 allocations succeed in `ZONE_MOVABLE` whenever it has free memory

- Every allocation there is one aligned order-2 run.
- A run's pages are freed one by one (four order-0 folios), but buddy merging restores the order-2 block once all four are free.
- The only way to get sub-16 KiB free fragments is an **orphan**: a quartet with some members freed and others still live. Examples are reclaim of one unmapped page-cache slot, or a COW-shared slot whose sibling was freed.
- Orphans are never part of a DIRECT block (I2: a projected block keeps all four pages through PTEs or owner pins). So order-2 compaction may move orphans freely as order-0 pages and merge the holes. That is Linux's own machinery, unchanged.
- **Optional, measured in stage 4.1:** when vmscan frees an unmapped clean page-cache quartet member, also try to reclaim its clean, unmapped siblings, as a large folio would be reclaimed. This lowers orphan production. It is not needed for correctness.

### 4.3 Sizing

- `ZONE_NORMAL` must hold slab, page tables, kernel stacks, bdev page cache, order-0 user fallbacks and early reservations, plus the per-zone watermarks.
- The 512M census at 73 s gives about 40 MiB of non-user kernel memory (§2). The initial Ubuntu split reserves 512 MiB NORMAL (one quarter of `mem=2048M`) and 1536 MiB MOVABLE, leaving roughly 12× that measured kernel demand before user fallbacks. The sizing rule for subsequent full Ubuntu images is NORMAL ≥ max(128 MiB, `mem`/4); stage 5 replaces this conservative initial split using measured zone pressure.
- `movablecore` is rounded to `MAX_ORDER_NR_PAGES` = 4 MiB (scout §6).
- Too small a `ZONE_NORMAL` gives kernel OOM while user memory is free. The stage-4 harness counts `ZONE_NORMAL` low-watermark hits.

### 4.4 Native budget

D changes no native mapping. It works entirely inside the guest-RAM shm object. Under the preliminary P1 result, that object's views are not re-charged at fork.

---

## 5. B: quartet-atomic migration

### 5.1 Membership marker

- In the LKL arch headers, define `PG_lkl_quartet` as an alias of `PG_arch_1`, plus `PageLklQuartet`/`SetPageLklQuartet` helpers.
  - The LKL arch never uses `PG_arch_1`; generic code only reports it (`fs/proc/page.c:214` → `/proc/kpageflags` `KPF_ARCH`, which tests can read).
  - It is cleared on free (`page_alloc.c:1127`, `PAGE_FLAGS_CHECK_AT_PREP`) and checked at allocation (`:1452`).
  - `folio_migrate_flags` does not copy it (scout §8).
- **One split helper replaces all five allocation sites.** `lkl_quartet_alloc(gfp, mpol…) → struct page *` performs `alloc_pages(gfp, 2)` → `split_page` → for each member: `set_page_private(0)` (this generalises 0181/0237) and `SetPageLklQuartet`.
- **Intact test** (`lkl_quartet_intact(page)`, O(1)): base = `pfn & ~3`; for each of the 4 pages: `!PageBuddy && PageLklQuartet`. It is racy without locks; isolation rechecks under each folio's LRU isolation.
- **Correctness does not rest on the marker** (§6.4). The marker drives skip and grouping decisions. If a page reaches a DIRECT block without one, the ticket oracle catches it and heals it before resume.

### 5.2 Compaction isolation (`mm/compaction.c:isolate_migratepages_block`)

This replaces 0233's hunk, which sat after the LRU check at `compaction.c:1131-1155`. The new hunk goes before `folio_get_nontail_page` (around `:1080-1111`), so skipped quartets cost no refcount traffic. For a page with `PageLklQuartet && lkl_quartet_intact`:

1. **Order rule.** If `!is_via_compact_memory(cc->order) && cc->order <= 2`, skip the quartet: `low_pfn = base + 3` and `goto isolate_fail` (no reference held). This is exactly `skip_isolation_on_order(2, cc->order)` (`:835-851`): moving a quartet cannot create a free order-2 block.
2. **Pin rule.** If any member has references beyond its expected count, skip the quartet. Expected is 1 + mapcount for anon (the generic test at `:1121`), and 1 + mapcount + 1 (+1 if private) for page cache. An owner pins only slots without a present PTE (ghosts and not-yet-installed slots); present slots rely on the PTE reference. Therefore fully mapped managed quartets can pass this rule and move; ghosts, longterm pins, and other extra references make the group immovable. Nothing native happens on a skip.
3. **Mapping rule.** Every member must be anon, or belong to one mapping at four consecutive indices whose `a_ops->migrate_folio` is `migrate_folio` or `filemap_migrate_folio`, or `buffer_migrate_folio*` with `!folio_test_private` on all four (shmem and the ext4 mapped-text case). Anything else is skipped: it stays where it is, which is Linux's own outcome for unmovable folios.
4. **Budget rule** (§11.3). If any member is `folio_mapped` and the move would exceed the native remap budget, skip the quartet for this pass.
5. **Otherwise, isolate all four** in pfn order with the existing per-folio sequence (`folio_get_nontail_page` → LRU, dirty and writeback checks → `folio_test_clear_lru` → `lruvec_del_folio`).
   - If any member fails, put back the members already isolated (`folio_putback_lru`) and skip the quartet.
   - `cc->nr_migratepages` may exceed `COMPACT_CLUSTER_MAX` by up to 3. Alternatively, stop before a quartet when fewer than 4 slots remain.
   - The members sit consecutively on `cc->migratepages`.
6. A scan that resumes in the middle of a quartet handles the whole quartet from its base.

**Owner-pin lifetime proof (native free-after-revoke rule).** A newly allocated or adopted owner initially holds a reference to every slot while publishing the block. Installation of a present PTE takes its own reference before the owner releases that slot's reference; a shared-file owner similarly releases references only for slots whose present PTE was verified. Before an ordinary last-PTE zap drops its page reference, `block_zapped` takes a ghost reference under the PTE lock if the block still owns that slot. A migration zap instead parks each natively mapping mm before replacing the PTE; the owner holds no extra reference for a present slot, and its slot pointer updates to the destination while the mm remains parked. A ghost slot retains its page reference and forces a whole-group skip. A non-migration revoke synchronously stops/revokes the native mapping before a frame can be freed; an owner only releases ghost references when its block is retired after the native revoke. Exit and OOM release the native vmspace before retiring ghost pins. Thus a page whose native mapping can be accessed cannot return to the allocator: it is covered by its present PTE, a ghost pin, a synchronous revoke, or a still-parked ticket. The stage-4 free-after-revoke test inspects the mirror on every observed page free and fails if an unparked native mapping still refers to that PFN.

`ISOLATE_UNEVICTABLE` (`:1157-1161`; 0215) gates mlocked folios before step 5. After 0215 is reverted (§8), mlocked quartets are isolated as above.

### 5.3 Destination: one aligned order-2 run

- **Compaction:** `compaction_alloc_quartet(cc, struct folio *dst[4])`. It takes the smallest `cc->freepages[k]` list with k ≥ 2 (isolated buddy blocks are naturally aligned), splits that block down to order 2 exactly as `compaction_alloc` does (`:1886-1892`), runs `post_alloc_hook(order 2)`, then calls `lkl_quartet_alloc`'s split/mark tail. If nothing is available it calls `isolate_freepages` once, then returns failure. The matching `compaction_free_quartet` returns the order-2 run to `cc->freepages[2]` when all four references drop.
- **Other sources:** `alloc_migration_target_quartet(src, private)` calls `lkl_quartet_alloc` with the migration target's gfp. For `MR_LONGTERM_PIN` that gfp has no `__GFP_MOVABLE` (`memalloc_pin`, `sched/mm.h:264-265`), so the run lands in `ZONE_NORMAL`.
- **Destination clustering (optional, a churn reduction):** when one batch holds VA-adjacent quartets of the same mm, carve their destinations from one higher-order free block, in VA order. The runner's MAP merge (`runner_trampoline.c:2678-2716`) then issues one `MAP_FIXED` for the run [INFERENCE: FreeBSD coalesces the resulting vm_map entries; stage 4 measures the entry counts].

### 5.4 The group transaction (`mm/migrate.c`)

New function `migrate_quartet(src[4], get_new_quartet, put_new_quartet, private, mode, reason, ticket)`. `migrate_pages()` (`:2052`) calls it before the ordinary batch. Grouping is recognised as four consecutive list entries at pfns `base..base+3`, all marked. Ordinary folios keep the existing batch path. The SYNC one-by-one fallback (`:2011-2021`) moves a recognised group as a group, never a single member.

| Step | Action | On failure |
|---|---|---|
| P1 | `folio_trylock` all four in pfn order. In SYNC mode, back off (unlock all, `cond_resched`) and retry up to `NR_MAX_MIGRATE_SYNC_RETRY`. Never hold one member's lock while sleeping on another (no lock-ordering assumptions) | `-EAGAIN` for the group; nothing has been touched |
| P2 | Pre-check all four: writeback (`-EBUSY` in non-SYNC modes; SYNC waits, as at `:1278-1292`), pin rule, mapping rule | `-EBUSY`/`-EAGAIN`; unlock; nothing has been touched |
| P3 | `get_new_quartet` → `dst[4]`, all locked | `-ENOMEM`; unlock; nothing has been touched |
| U | With the ticket current (§6), `try_to_migrate(src[i])` for i = 0..3, then `try_to_unmap_flush()` | if any member is still mapped: `remove_migration_ptes(src[j], src[j])` for every j already unmapped → **rollback**, with no native mapping change (I4) |
| C1 | Commit check: `folio_ref_count(src[i]) == expected_i` for all four | rollback as in U |
| C2 | `folio_mc_copy(dst[i], src[i])` for all four. This is upstream's order: copy before freeze (`:783-787`) | rollback as in U (the copies are discarded) |
| C3 | Page cache/shmem: under one `xas_lock_irq` on the mapping, `folio_ref_freeze` all four. If any fails, unfreeze the frozen ones and roll back. If all succeed, replace the four xarray entries and unfreeze with the new counts. Anon: no freeze, as upstream does for small anon folios (`:503-521`) | rollback as in U |
| — | **Point of no return** | |
| M | For each i: `folio_migrate_flags` (plus `SetPageLklQuartet(dst[i])`), memcg migrate, `folio_add_lru(dst[i])`, `remove_migration_ptes(src[i], dst[i], 0)` with the ticket current | — |
| F | Unlock everything; put the sources. The source run returns to the buddy allocator as one order-2 block once all four are free | — |

- **Anon atomicity.** Upstream already accepts the window between the refcount check and the copy for small anon folios: no PTE can reach the page through a migration entry, and transient speculative references do not use its data. C1 → M inherits exactly that rule.
- **Page-cache atomicity.** C3 freezes all four or none, under one lock.
- **No partial success is possible.** Hence no reverse migration. (Reverse migration was considered and rejected: a migrated-out source is not a valid fresh destination.)
- **Retries.** `-EAGAIN` from P1/C1/C3 retries the whole group in the next pass. The failed-pass count is charged as one failure per group.
- **Large-folio split.** With A, a quartet is an order-2 folio. `migrate_pages_batch` would split a large folio on `-ENOMEM` (`:1834-1863`). For managed quartets that split must be refused: treat them as `nosplit` and fail the migration instead (§12).

### 5.5 Other migration entry points

- **Ungrouped intact members.** The 0233 hunk in `migrate_folio_unmap` (`migrate.c:1268-1274`, an rmap walk) becomes an O(1) check: `PageLklQuartet && lkl_quartet_intact && !grouped` → `-EBUSY`. Any source that hands `migrate_pages()` a single intact member gets a permanent failure, as today, but with no rmap walk, no trylock heuristic and no "contended counts as DIRECT" rule (0234).
- **Longterm pin** (`gup.c:collect_longterm_unpinnable_folios`, `:2326`). When a collected folio is an intact quartet member, also collect its three siblings (the same isolation helper as §5.2 step 5). They are passed as a group with `alloc_migration_target_quartet`, so the quartet moves whole to an order-2 run in `ZONE_NORMAL` and is then pinned there (immovable from then on).
  - If the siblings cannot be isolated, or no order-2 run exists in `ZONE_NORMAL`, GUP fails with Linux's ordinary error (`-ENOMEM`/`-EAGAIN`, returned to `io_uring_register` etc.). That is visible to the guest and correct.
  - [INFERENCE] Today this path silently breaks quartets in the rare case of a guest longterm pin, because 0233's `-EBUSY` only covers DIRECT-detected folios.
- **Orphans and unmarked folios** migrate through the ordinary batch. They are still ticketed (§6): every migration of a page mapped in a managed mm parks that mm and is reconciled and checked before resume.

---

## 6. The migration ticket: the quartet-granular hold that replaces 0231

### 6.1 What 0231 does today, and why it is replaced

0231 (`patches/lkl/0231-ext-user-migration-reprojection.patch`) works per 4 KiB range:

- Each `try_to_migrate_one` notifier **start** queues an UNMAP with `INVALIDATION_OPEN|EXEC_CONTENT` (`ext_user/mm.c:1784-1792`). The host stops the mm, RESERVEs the whole block (it is now MIXED), retires translations and publishes descriptors.
- **End** records a `[start,end)` hold if a migration PTE remains (`:1819-1833`), found by walking page tables (`:1676-1713`).
- `remove_migration_pte` calls `migration_restore` (`migrate.c:359-363`). That walks every hold for remaining migration PTEs, reconciles (MAP, or RESERVE if still MIXED) and ends the invalidation (`:1719-1756`).

That is four stop/RESERVE/MAP cycles per quartet (`200709:4369-4388`), with a native `RESERVE` + `MAP_FIXED` pair on each one. Holds are keyed by VA, so a migration entry that is zapped (`munmap` by a thread already inside LKL, or `exit`) or moved (`mremap`) before restore leaves a hold that nothing will ever end. That pins the mm's invalidation depth above zero and parks its runners forever [INFERENCE: not observed; it follows from the code shape].

### 6.2 The ticket

`struct lkl_ext_user_migration_ticket` lives on the stack of `migrate_pages()` (and of `migrate_quartet`'s caller). It holds:

- a small array of `{struct lkl_ext_mm *ctx; struct mm_struct *mm; bool parked; ranges}` entries;
- the reconcile ranges, kept as a sorted set of 16 KiB bases per mm (the bases of every notifier range and every restored address).

API in `asm/ext_user_mm.h` (stubs when `!CONFIG_LKL_EXT_USER`):

| Call | Where | Effect |
|---|---|---|
| `lkl_ext_user_migration_ticket_begin(t)` / `_end(t)` | `migrate_pages()` entry/exit | Sets/clears an arch per-task pointer (`current_thread_info()->ext_migration_ticket`). The notifier and `remove_migration_pte` run synchronously in the migrating task, so no rmap signature changes |
| notifier start, `MMU_NOTIFY_CLEAR` with a current ticket | `ext_user/mm.c:lkl_ext_user_invalidate_notifier` | Bump `uaccess_generation` (0224's cache must not keep the old PFN). Flush pending ops. On the first sighting of this mm: queue one **PARK** op (§7) and flush; `mmgrab(mm)`; record the base. **No UNMAP, no translation retire** |
| `pte_update` / `pte_clear`, present → migration entry, with a current ticket on a parked mm | `:1512-1627` | Clear the `mapped` bit as today, but queue **no** UNMAP. The native mapping of the old PFN stays valid while the mm is parked (I3, I4) |
| `pte_update`, migration entry → present (in `remove_migration_pte`) | `:1581-1592` | Unchanged: set the `mapped` bit; a new present PTE queues nothing |
| notifier end with a current ticket | `:1795-1843` | No `translation_invalidate_end`, no reconcile. Both are deferred to `done` |
| `lkl_ext_user_migration_restored(mm, addr, len)` | replaces the 0231 hook at `migrate.c:359-363` | Append the restored base to the ticket. **No native call** here: the PTE lock and folio locks are held |
| `lkl_ext_user_migration_ticket_done(t)` | end of `migrate_pages()`, after every batch and group has finished (success or rollback), with no folio locks held | For each entry: skip it if the mm is `dying`/`failed`/released. Otherwise reconcile the union of recorded bases (§6.3); run the oracle (§6.4); call `translation_invalidate_end` once; `mmdrop` |

Properties:

- **Quartet-granular.** A quartet's four migration PTEs belong to the same transaction, so the mm is parked once, before the first slot is unmapped, and resumed once, after all four are restored.
- **Batch-coalesced.** One park and one resume per mm per `migrate_pages()` call, however many quartets the batch moves. Compaction batches are at most `COMPACT_CLUSTER_MAX` = 32 pages, i.e. 8 quartets.
- **Leak-free.** The migration code always completes the ticket on both success and rollback paths, so it never depends on finding a migration PTE again. A zapped migration entry simply leaves a base that reconciles to an UNMAP or EMPTY. An `mremap`-moved one is restored at its new address, which `remove_migration_pte` records.
- **0231's useful parts stay:** the `mapped` bits tracking present PTEs rather than the original owner PFN (`0231` hunks at mm.c 1398-1446), and `block_has_present_pte` in reconcile.
- **0231's other parts are deleted in the same patch:** `struct lkl_ext_user_migration_hold`, `migration_mutex`, `migration_holds`, `lkl_ext_user_has_migration_pte`, `lkl_ext_user_migration_restore`, and the hold branch of notifier end.

### 6.3 Reconcile at `done`

- `done` calls `lkl_ext_user_block_reconcile` over the recorded bases, which already batches and merges per range (`ext_user/mm.c:2707-2771`). A moved DIRECT quartet produces one MAP op (16 KiB, new offset, unchanged protection) flagged `CONTENT_PRESERVED` (§7). Unchanged quartets (rollback) produce MAP ops that equal the mirror, so the host diff emits no native op (`worker.c:15423-15449`).
- **Migration entries seen by other projection paths.** `lkl_ext_user_lookup_projection` must classify a migration-entry PTE as **busy** (`-EBUSY`), never as UNMAP or hole.
  - Callers that run under a parked ticket simply skip it: `done` will reconcile that base.
  - Callers on an mm the ticket has not parked wait with `migration_entry_wait` and retry. This covers attach/populate of a fork child or exec image racing a migration, and project calls from another thread already in LKL.
  - Today such a lookup returns UNMAP or a ghost MAP (`:1463-1484`), and the block goes MIXED.
- **Locking.** `done` runs without `mmap_lock`, like today's `migration_restore` (rmap context), and uses the existing page-table walk. It takes only `blocks_mutex`.
  - Deadlock check: direct compaction can run inside a syscall of mm *M* that holds *M*'s `mmap_lock`, and the ticket may then park *M*. Parking waits only for *M*'s **native** runners to reach a poll point. Threads inside LKL count as stopped (`worker.c:12606+`, `shared_stop_for_revoke`). This is the same dependency 0231 has today [INFERENCE: no new deadlock class; the stage-4 harness runs direct compaction from inside managed syscalls].

### 6.4 Resume oracle and heal (option C as a backstop)

- **Oracle.** Before `translation_invalidate_end`, for each recorded base: if any slot is guest-accessible, meaning a VMA with any of R/W/X covers it, or a D1 accessible hole (an owner-block ghost), the four slots must classify DIRECT. That means present PTEs (or owner pins for ghosts) at `pfn0..pfn0+3`, with `pfn0` aligned. This is `projection_model.h:15-51` evaluated on the Linux side.
  - It costs one page-table walk per recorded base. It is compiled in production because it is the I1 enforcement point.
  - Counters `quartet_oracle_ok` and `quartet_oracle_heal` are exported through the 0236 census line.
- **Heal.** If a base fails the oracle (expected never with B; possible with an unmarked page, or a source outside §5.5):
  1. Keep the mm parked: skip `translation_invalidate_end` for it.
  2. Queue `lkl_ext_user_heal_work(mm, bases)` on an ordered workqueue.
  3. The work takes `mmap_read_lock` and rehomes each failing base with the existing rehome (`memory.c:5428-5527`, `lkl_ext_user_fault_block`) using a fresh aligned order-2 allocation from `ZONE_MOVABLE`. The four base-page lifetimes are independent after splitting, so returning the run to an order-2 page mempool would be unsafe without a new lifetime registry.
  4. If the order-2 allocation fails, keep the mm parked and retry with backoff for up to 1 s, then log the failure and call `lkl_ext_user_fail_mm` (SIGKILL; the native release tears the vmspace down). Never resume with a non-DIRECT accessible block.
- **Approved deviation from the original §6.4 pool:** Main chose bounded parked retries from `ZONE_MOVABLE`, without a mempool/ownership registry. D preserves order-2 runs in that zone under the expected workload; allocation failure still fails the mm rather than compromising the native DIRECT invariant. This is C only as a rare-path backstop, not the main mechanism. In tests, `quartet_oracle_heal > 0` is a failure.

### 6.5 Interactions

| Event during a parked ticket | Outcome |
|---|---|
| `munmap` by a thread already in LKL | Its own CLEAR notifier (no ticket on that task) opens and closes a normal invalidation. Depth nests (`worker.c:15825-15846`). `done` reconciles the base: EMPTY, or a ghost MAP if adopted |
| `mremap` | The migration entry moves; `remove_migration_pte` records the new base; `done` reconciles both. mremap's own projection treats the migration entry as busy (§6.3) |
| fork | The child is not attached; its populate waits for migration entries (§6.3). The parent stays parked |
| exec / exit / OOM kill | The release notifier sets `dying` (`ext_user/mm.c:1845-1867`). `done` skips the mm and `mmdrop`s it. The native release tears down the runners |
| mm failure (`fail_mm`) | Same as above |
| Native MAP failure at `done` | `fail_mm`, as today for any projection failure (`:1387-1390`). Under stage 2 (F2) the governor keeps native headroom, so this does not happen in practice |

---

## 7. Host protocol changes (FreeBSD side; not LKL patches)

These go in the ABI header (`tools/lkl/include/lkl_ext_user.h`, created by the LKL series) and in host code. Main routes them to the owners of `host/freebsd/worker.c`, `host/freebsd/projection_model.h` and `src/lkl/worker_process.c`.

1. **`LKL_EXT_USER_PROJECT_PARK`.** One zero-range operation with only
   `kind = PARK` and `mm_id` populated; permissions, flags, reserved, address,
   length and physical offset must all be zero. In `guest_worker_vm_project`:
   - set `barrier_required` and stop every member of the mm;
   - increment `projection_invalidation_depth`;
   - leave the native mapping, registry, descriptors, residents, projection
     generation and translations unchanged. Pure PARK does not issue native
     MAP/RESERVE or an invalidation.

   `translation_invalidate_end(mm_id, 0, 0)` closes the ticket. An owner-loop
   event marks completion pending; after crossing the LKL lease barrier,
   `complete_invalidation_dispatch` resumes that mm's stopped endpoints.
   This also covers kcompactd tickets without another syscall in the vmspace.
2. **`LKL_EXT_USER_PROJECT_CONTENT_PRESERVED`**, on a MAP. In `runner_projection_block_stale_slots` (`projection_model.h:205-221`), a slot whose `physical_offset` changed under this flag is not stale, so no translation is retired.
   - Justification: the bytes are copied by Linux while every mm that maps them is parked (I3).
   - The descriptor (`:75-101`) holds VA and masks only, so it is unchanged and no DESCRIPTOR op is needed [INFERENCE: confirm that `native_direct_publish` skips unchanged descriptors].
   - `requires_stop` (`:165-195`) is true for the offset change, but the mm is already parked, so no second stop happens.
   - `runner_projection_block_equal` ignores this one-shot flag when physical offsets, permissions and other flags are unchanged. Repeated MAPs for a rolled-back quartet therefore do not produce a native remap.
3. **Resume trigger for kernel-thread tickets.** `translation_invalidate_end(mm_id, 0, 0)` marks the owner event pending on depth → 0. The process owner loop crosses the LKL lease barrier and runs `complete_invalidation_dispatch`, even when compaction originated in kcompactd, a proactive kernel thread, or `/proc` from another mm. It does not directly wake runners inside the LKL notifier callback. T2 checks eventual resume of kcompactd-originated tickets.
4. **Test-only fatal fault gate.** `LKL_FATAL_CPU_FAULT=1` turns a runner `CPU_FAULT` on a managed page into a test failure instead of recovery (`worker_process.c:3055-3104`, `runner_trampoline.c:4386-4483`). This answers review §2.3: host tests must not pass by silently recovering a fault the console would die on.
5. **Per-resume oracle.** With `LKL_RESUME_ORACLE=1`, `guest_worker_invalidation_dispatch_complete` runs `projection_stop_oracle` (`worker.c:2898-2957`) for the vmspace before broadcasting `resume_condition`, and fails the run on any `mixed_blocks` that cover accessible pages. Today it runs once, at the first syscall stop (`:7103`).

---

## 8. mlock / `VM_LOCKED` (0187), reclaim, and 0215

- **0187 stays, with a narrower job.** `def_flags |= VM_LOCKED` plus no-op guest mlock syscalls (§2) make **every managed VMA `VM_LOCKED`**. That is what blocks reclaim from unmapping projected pages: `try_to_unmap_one` checks the VMA flag, not the folio's `mlock_count` (`rmap.c:1695-1705`). `MADV_COLD/PAGEOUT` skip `VM_LOCKED` VMAs too. This is robust and stays the reclaim guard (M4).
  - The unevictable LRU placement also keeps vmscan from rescanning about 455 MB of projected pages (`225013:5557`), which is a CPU benefit, not a correctness one.
- **Migration no longer relies on mlock** (M2). The kernel documentation says mlock does not prevent migration and that `mlock_count` errs low (`Documentation/mm/unevictable-lru.rst:244-246,327-334`). B makes every migration quartet-safe whatever the folio's mlock state. Linux carries mlock across migration itself (`PAGE_WAS_MLOCKED`, `migrate.c:1275-1276,1406-1408`; `remove_migration_pte` → `mlock_drain_local`, `:342-343`).
- **0215 is reverted after B is verified** (stage 4.3). It changed `COMPACT_UNEVICTABLE_DEFAULT` to 0 (`patches/lkl/0215-…`; `config/lkl-systemd.config:15-19`). Reverting restores Linux's default of 1, so compaction sees mlocked quartets and moves them atomically.
  - Keeping 0 would leave which quartets move dependent on `mlock_count` accuracy, which is exactly the inconsistency behind `200709` (review open question 1).
  - Correctness holds at either value. Every test runs at 1, the worst case for movement.
- **Unmapped page cache stays reclaimable** as Linux decides (the 0147/0216 quartets are on normal LRUs once unmapped). Reclaim of a single member makes an orphan, which order-2 compaction consolidates (§4.2).
- **Writeback.** The `rmap.c:1039-1043` skip of writable shared PTEs and the 0212/0214 re-dirtying are unchanged. Writable shared file quartets are owner-pinned and never move (§9).

---

## 9. Ghost slots

- A ghost is a slot whose PTE is gone while siblings in that mm stay mapped. It is still pinned by the owner block and projected from `block->pages[slot]` (`ext_user/mm.c:1463-1477`; 0188a/b).
- **Rule:** any quartet with an owner pin in any mm has references beyond expected, so §5.2 rule 2 skips it before isolation. §5.4 P2/C1 reject it if a pin appears later. Ghost quartets therefore **never move**, and `block->pages[]` can never go stale (I2).
  - This is Linux's own rule (pinned pages are not migrated), not a special case.
  - It replaces 0233's hole: blocks whose fourth slot is a ghost fail 0233's four-present-PTE test (`ext_user/mm.c:588-619`). For the file case they were isolated and unmapped, and failed only at the move-phase refcount check, after a full native stop/RESERVE/MAP cycle.
- **Cost.**
  - Ghosts measured 1.4–4.0 MB (`230717:3711,5292`).
  - Owner blocks in total were 21,840 × 16 KiB ≈ 341 MiB (`230717:5292`). They are immovable in `ZONE_MOVABLE`. That defeats only high-order compaction there, and nothing in this build needs high-order movable memory (§4.2). It does not affect order-2 availability.
- **No pin transfer is designed.** Under A an owner pin is a folio reference, and Linux still refuses to migrate pinned folios. Ghost quartets stay immovable in every option.
- **Census.** 0236's `lkl_ext_ghost` line gains `pinned_skip=` (quartets skipped by rule 2) and `ghost_bytes`. Tests assert that ghosts are never in a moved set.

---

## 10. OOM reaper (0235)

- **Keep 0235's native safety rule.** The OOM reaper's notifier is
  nonblockable and cannot park runners: it must never unmap an mm whose
  native vmspace is still attached. Refused notifier starts still have
  no-op ends. The ticket design does not change this.
- **Refinement (stage 4.5, 0248).** Skip only while a native vmspace is
  attached: `lkl_ext_user_mm_native_attached(mm)` reads `context->vmspace`
  under the managed-mm check. Once native release clears that pointer,
  the notifier start returns before its nonblockable check and the reaper
  may reclaim anonymous memory without touching native state.
  This prevents OOM stalls and unnecessary `MMF_OOM_SKIP`.
- **Tickets and OOM.**
  - A parked victim exits through the release notifier (§6.5). `done` skips `dying` mms, so a ticket never blocks OOM progress.
  - Under memory pressure, quartet destination allocation fails and rolls back with no native change (I4).
  - A heal that cannot get an order-2 unit fails the mm after a bounded retry (§6.4). That frees memory and never resumes an invalid mapping.

---

## 11. Native operation counts and console hazards

### 11.1 Per event

Notation: T = runner threads of the mm, S = number of mms mapping the quartet, k = moved quartets per mm in one batch.

| Event | Today (0231 + 0233/0234) | This design |
|---|---|---|
| Order ≤ 2 compaction meets a projected DIRECT quartet | rmap walk with trylock (0233/0234); 0 native ops if detected; contention counts as DIRECT | O(1) marker skip; 0 native ops |
| Order ≤ 2 compaction meets a quartet 0233 misses (ghost 4th slot; mlocked folio munlocked early; file) | per slot: stop (T pause+acquire), RESERVE 16 KiB, translation invalidate, DESCRIPTOR, then a MAP or RESERVE at restore. ×4 slots | skipped (pinned or intact); 0 |
| Order > 2 / order −1 compaction moves one quartet mapped in S mms | per slot per mm: 1 stop, 1 RESERVE, 1 translation invalidate, 1 DESCRIPTOR round trip, 1 MAP (or RESERVE if still MIXED). **Per quartet per mm ≈ 4 stops + 8 `MAP_FIXED`-class ops + 4 translation invalidates**, and MIXED (PROT_NONE) windows between slots | per mm per batch: 1 PARK (one stop of T threads), ⌈k/128⌉ apply round trips carrying ≤ k `MAP_SHARED|MAP_FIXED` (fewer when merged), 0 RESERVE, 0 translation invalidates, 0 DESCRIPTOR [INFERENCE], 1 resume. **Per quartet per mm: ≤ 1 `MAP_FIXED`** |
| Migration attempt fails (pin, lock, writeback, no destination) | for file folios with extra refs: a full unmap/restore cycle per slot, as above | caught in P1–P3 before unmap: 0 native ops. Failure after U/C1–C3: 1 PARK + 1 resume, 0 `MAP_FIXED` |
| Longterm pin of a quartet member | [INFERENCE] single-slot migration, so MIXED, then death on touch | one group move to `ZONE_NORMAL`: 1 `MAP_FIXED` per mapping mm, or a guest-visible GUP error |
| Heal (backstop) | n/a | 1 rehome MAP per healed base; expected 0 |

### 11.2 Hazard analysis

- **MAP_FIXED churn.** The `200709` loss came 3 s after a per-4 KiB reprojection storm began (review §2.4). Under D, quartet moves only happen for order > 2 or order −1 compaction in a zone where no consumer needs high orders, plus rare longterm pins.
  - Every move is ≤ 1 `MAP_FIXED` per mapping mm, with no PROT_NONE replacement in between.
  - The budget (§11.3) caps the rate.
- **Private-mapping charge (P1).** RESERVE is a private `MAP_ANON` PROT_NONE mapping (`runner_trampoline.c:2726-2732`). P1 shows private mappings are re-charged at fork. Runners are not natively forked (W1 is banned), so the charge itself does not multiply. This design still removes the RESERVE churn from migration entirely. It adds no native mappings: the ticket metadata and marker are guest RAM or kernel memory; the heal's rare order-2 allocation is guest RAM.
- **vm_map entry growth.** Re-MAPping one quartet inside a merged run splits that FreeBSD entry into up to 3 [INFERENCE]. Destination clustering (§5.3) limits this. Stage 4 records per-runner entry counts before and after forced compaction (T2).
- **Stop latency.** One PARK per mm per batch, and the batch's copy work is at most 32 pages per compaction call. Ticket park duration is logged (min/median/max) in the harness.

### 11.3 Migration budget (I6)

`vm.lkl_quartet_move_budget` uses a token bucket of native remaps (initially 64 per 100 ms; final value from stage-4/5 measurements). The charge for moving a mapped quartet is the sum over its four members' mapcounts, capped at one per mm. The budget is checked at §5.2 rule 4 and in §5.5 for longterm pins: a pin that exceeds the budget waits for tokens, because a pin must succeed or fail, not be skipped.

- A quartet over the budget is skipped for that pass, which is the same outcome Linux has for any temporarily unmovable page. Correctness is unaffected.
- Unmapped page-cache quartets cost 0 and are never throttled.
- **Proactive compaction** (proactiveness 20, scored against order 9) will find `ZONE_MOVABLE` "fragmented" and run order −1 passes. The design does not rely on turning it off. The budget bounds its native cost, and stage 5 records how many moves proactive compaction causes. Any change to `vm.compaction_proactiveness` is a sizing decision for the user, not a correctness mechanism.

---

## 12. Option A as the long-term target

**Target state.**

- Anon quartets are order-2 large folios (`hugepages-16kB`: `always`; PMD order: `never`).
- shmem uses order-2 folios.
- Regular files use `mapping_set_folio_min_order(mapping, 2)`.
- Compaction then skips order-2 folios for `cc->order ≤ 2` and moves them whole otherwise. That is generic Linux behaviour (`compaction.c:835-851,1067-1078,1244-1251`; `compaction_alloc` gives aligned order-2 destinations, `:1867-1897`).

**Prerequisites.**

1. **LKL THP build.**
   - Select `HAVE_ARCH_TRANSPARENT_HUGEPAGE` in `arch/lkl/Kconfig`.
   - Provide the PMD helpers that are missing from `arch/lkl/include/asm/pgtable-mmu-3level.h`: `pmd_trans_huge`, `pmd_mkhuge`, `pmd_mkold/young/dirty/clean`, `pmd_young/dirty/write`, `pmd_wrprotect`, `pmd_mkwrite_novma`, `pmd_modify`, `pmd_mkinvalid`, `set_pmd_at`, `mk_pmd`, `pmdp_set_access_flags`, `pmdp_test_and_clear_young` [INFERENCE: exact list from a build] (scout §1).
   - Guarantee that no PMD leaf is ever created for a managed mm: default `never`, khugepaged off, and a `WARN` plus refusal in `do_huge_pmd_anonymous_page` for managed mms.
   - Side effect: `pageblock_order` becomes 9.
2. **ext4 large folios.** fs/ext4 in this tree never calls `mapping_set_large_folios` (scout §3). A backport is required [INFERENCE: upstream added it after 6.12]. Until then, ext4 keeps the 0147/0216 grouping, so B's grouping code stays for ext4 page cache only.
3. **Audit every quartet path for large-folio semantics:** 0143/0144/0147/0173/0181/0188/0189/0219/0220/0237.
   - Large mapcount and `PageAnonExclusive` per page.
   - Partial munmap leaves a partially mapped folio on the deferred split queue. Splitting a managed quartet must be refused while any slot is projected. An owner pin already makes the split fail on refcount; unpinned partially mapped quartets must not be queued.
   - In 6.12, COW of an anon large folio copies one page [INFERENCE], so 0144/0189's whole-quartet rebuild and early copy stay.
   - memcg charges one unit.
   - Large-folio split on migration `-ENOMEM` must be treated as `nosplit` for managed quartets (`migrate.c:1834-1863`).

**What A retires:** the marker, `lkl_quartet_alloc`'s split, §5.2 sibling isolation, §5.4's group transaction, and §5.5's ungrouped `-EBUSY`. Linux does all of this natively.

**What stays unchanged:** D's admission gate (order ≥ 2), the ticket, PARK/`CONTENT_PRESERVED`, the oracle, the heal, the budget, 0187 and 0235. That is why A is a convergence step rather than a redesign.

**Verification:** the stage-4 suite (§14) runs unchanged (review §5 row 6).

---

## 13. Patch-level staged plan

0239 is occupied by the governor-audit fix, 0240 starts the host harness, 0241 is D, and 0242 repairs the unlimited-stack projection window; B therefore uses 0243–0246. Each LKL change is a patch file plus a `sources.lock.json` entry. `vendor/lkl` is never committed; Main resets it on request and serialises PS5 stage builds. There are **no console runs in stage 4**.

| Step | Content | Series surgery | Verification (off-console) |
|---|---|---|---|
| **4.0 Harness** | `0240-ext-user-quartet-selftest-hooks.patch`: host-only `CONFIG_LKL_EXT_USER_QUARTET_SELFTEST` (default n) and debugfs `ext_user/quartet/compact_order` for orders 2..9. Native memfd mirrors, guest PTE/byte checks and the two-zone workload live in `probes/lkl_quartet_host.c`, `probes/quartet_projection_backend.c` and `tests/lkl_quartet_host.py` (`make probe-lkl-quartet-host`). Fault gates and counters requiring the new migration transaction land in stage 4.2. | none | On the current 0233/0234 series, projected DIRECT quartets do **not** move; record this baseline while checking both zone workloads, native mirrors, Linux PTEs, and byte integrity. After 4.2, moved projected blocks are mandatory. |
| **4.1 D** | `0241-lkl-zone-movable-quartets.patch`: `prepare_alloc_pages` gate (order ≥ 2 only in `ZONE_MOVABLE`); `bootmem.c` bottom-up memblock. Ubuntu `mem=2048M` command lines gain `movablecore=1536M` (§4.1); small diagnostics keep their unchanged single-zone command lines | none | T1 fragmentation; zone counters; 0233/0234 still present and unchanged |
| **4.2 B + ticket (one commit)** | `0243-mm-quartet-marker.patch` (marker + `lkl_quartet_alloc` at the five sites; 0181/0237's per-tail `->private` reset moves into the helper and their now-dead loops are removed). `0244-ext-user-migration-ticket.patch` (ticket API, notifier/PTE hooks, busy migration entries in lookup; **deletes 0231's hold list, `has_migration_pte`, `migration_restore` and the `migrate.c` hook**, keeping 0231's `mapped`-bit semantics). `0245-mm-quartet-atomic-migration.patch` (§5.2 isolation, §5.3 destinations, §5.4 group transaction, SYNC grouping, §5.5 O(1) `-EBUSY` and longterm sibling collection, §11.3 budget). `0246-ext-user-resume-oracle-heal.patch` (§6.4) | **Same commit:** delete `0233-…` and `0234-…` and their `sources.lock.json` entries. Refresh 0236's `ext_user_mm.h` hunk context and 0240's `mm/compaction.c` include context. Host ABI changes (§7.1–7.3) land in the same reversible series through their owners. Rewrite `tests/lkl_compaction_native_host.py` to assert the new structure (no 0233/0234 strings; ticket, PARK, marker present) and update `fixtures/ext_user_compaction_writer.c` (§14.2) | T1–T10 in the LKL-only harness; then the FreeBSD-VM `probe-ext-user-compaction` with `LKL_FATAL_CPU_FAULT=1 LKL_RESUME_ORACLE=1 LKL_MIXED_CENSUS=1` |
| **4.3 Revert 0215** | delete `0215-compaction-preserve-native-mlock.patch` and its lock entry; remove `CONFIG_COMPACT_UNEVICTABLE_DEFAULT=0` and its comment from `config/lkl-systemd.config:15-19`; update the static test | — | T2/T3 already ran at `compact_unevictable_allowed=1`; rerun the suite on the default config |
| **4.4 Remove 0232** | delete `0232-ext-user-migration-pfn-diagnostics.patch` (review §4 table). This also removes the `LKL_EXT_DIAGNOSTIC` prints it adds in `ext_user/mm.c` and at `migrate.c:345-352` (`lkl_ext_migration_pte`). The ticket's counters and `trace_remove_migration_pte` replace them | refresh later patches' contexts | static test; harness unchanged |
| **4.5 0235 refinement** | `0248-ext-user-oom-reap-after-release.patch` (§10) changes the OOM eligibility guard; `0249-ext-user-real-oom-selftest.patch` adds host-only PARK/native-release gates and reaper counters. `CONFIG_MAGIC_SYSRQ=y` is confined to the host fixture; 0247 is the stage-4.2 fork-attach correction below | — | T10: real SysRq OOM kill during PARK; reaper refuses attached vmspace, then frees anon pages after native release |
| **5 Sizing** | choose `mem=`, `movablecore`, the budget and (user decision) proactiveness from stage-0/4 measurements | — | host Ubuntu in the FreeBSD VM; then **one** console Ubuntu run with census and mixed census on (review §5 row 5) |
| **6 A** | LKL THP build; mTHP 16 KiB anon; shmem order 2; ext4 large-folio backport; quartet path audit; then delete 0243's marker and grouping parts and the hand-made allocators | revert-and-replace per the review | stage-4 suite unchanged; one run |

**Stage-4.2 fork-attach correction.** The B+PARK console gate reached a fork
child attach and faulted in ticket lookup while rehoming a projected quartet.
LKL's `arch_alloc_thread_stack_node` uses nonzeroing `kmalloc`; `init_ti` had
not initialized the new ticket pointer. Moreover fork-child rehome sends
`MMU_NOTIFY_CLEAR`, the same event as migration, so event alone cannot
authorize PARK. Patch `0247-ext-user-migration-ticket-origin.patch`
initializes the pointer and tags only the reverse-map migration notifier
range; the ext-user notifier accepts a ticket only for a tagged real
migration, not fork rehome or nested reconciliation. The host fork attach
regression checks that rehome never opens PARK. The later OOM refinement
therefore moves to 0248.

**Stage-4.3 compaction cutover.** The obsolete 0215 patch and both
`COMPACT_UNEVICTABLE_DEFAULT=0` config overrides (systemd and host-only)
are removed together. The host suite requires the effective kernel default
`CONFIG_COMPACT_UNEVICTABLE_DEFAULT=1` and exercises both NORMAL and MOVABLE
zones. Longterm GUP's `migrate_pages()` ticket can finish on an ordered worker
after the registration syscall returns: the host mirror waits for the PARK
barrier to close, then compares all four native PFNs to Linux's PTE PFNs
before asserting that the quartet moved to NORMAL. A bounded timeout or
any post-resume PFN difference is a test failure.

The 108-patch pristine-archive host replay passed with the effective default
of 1: NORMAL moved 3 projected blocks (1412 MAPs, 21 PARKs) and MOVABLE
moved 63 (1585 MAPs, 25 PARKs), with T3 rollback, T5 longterm pin and T9
mapped-file reclaim. `tests/lkl_compaction_native_host.py` passed. No PS5
build or console proof was run for this cutover.

**Stage-4.4 diagnostic retirement.** The old 0232 per-PTE migration PFN
prints and restore-barrier prints belonged to the deleted 0231 hold path.
Remove 0232 from the lock, remove its patch, and refresh only the affected
0244 hunk contexts against the earlier base. The ticket, native PARK and
existing `trace_remove_migration_pte` behavior remain unchanged.

The 107-patch pristine-archive replay and unchanged host harness passed:
NORMAL moved 7 projected blocks (1416 MAPs, 21 PARKs) and MOVABLE moved
63 (1585 MAPs, 25 PARKs). The static quartet lock test passed. No console
proof was run for this retirement.

**Stage-4.5 real-OOM proof.** The host-only fixture holds a migration ticket's
finish worker while the native mm is PARKed, requests an actual Linux SysRq
OOM kill of the managed victim, and checks the delayed reaper first skipped
the still-attached vmspace. The fatal exit releases the native mirror and
pauses before the final `mmput`; the same reaper must then free the victim's
anonymous pages before the release gate opens. Both gates and counters are
compiled only under `CONFIG_LKL_EXT_USER_QUARTET_SELFTEST`.

The 109-patch pristine-archive host replay with the T6 and T10 assertions
passed in both zones: NORMAL moved 1 projected block (1415 MAPs, 22 PARKs)
and MOVABLE moved 63 (1585 MAPs, 25 PARKs). The partially unmapped
quartet retained its source PFN across compaction, with `pinned_skip` > 0;
the first-OOM 0236 census reported
`blocks=3136 mapped=12540 ghost=4 ghost_bytes=16384 skipped_mms=0`.
An isolated old-0235-guard negative control reached that actual OOM
but failed T10 with `reaped_after_release=0`; the refined guard reached
`attached_skips=1 reaped_after_release=1` in both zones. These are
Linux-host proofs, not console results.

**0251 native group-fatal exit hook.** Patch
`0251-external-task-group-exit-commit.patch` exports the bound-task,
non-PID1 `lkl_external_task_group_exit_commit` API. It invokes Linux
`do_group_exit` without changing the existing ordinary exit protocol.
T12's negative control exits the leader first, then a sibling with
`SIGSEGV|0x80`, then the final sibling with status 0: the old API gives
the parent `wait4` status 0, whereas 0251 preserves the fatal 139.
This is a Linux-host proof, not a console or containment end-to-end result.

**0252 Linux-only foreign arena.** Patch
`0252-ext-user-foreign-arena.patch` exports
`lkl_ext_user_reserve_foreign_arena(handle, address, length)`. It installs
a separate `[lkl-foreign]` special VMA, not a native `PROT_NONE` view:
exact repeat reservations succeed, including from fork-inherited mms and
`CLONE_VM` siblings; overlaps and wrong reservation kinds fail `-EEXIST`.
Guest MAP_FIXED and partial/full munmap return `-ENOMEM` without changing
the arena; guest mremap source returns `-EFAULT` and mremap destination
returns `-ENOMEM`. Linux mm teardown releases the marker. T13 is an
off-console Linux-host proof; the PS5 foreign-allocation census is
separate and unverified here.

**0253 unprojected special VMAs.** Patch
`0253-ext-user-unprojected-special-vmas.patch` requires CODE,
METADATA/HEAP and foreign grants to start and end on 16 KiB boundaries.
It suppresses ownerless absent-PTE UNMAP projections for those and
birth-native special VMAs: a neighboring guest PTE table can otherwise
make an empty special slot look like a guest UNMAP, which the host turns
into a native `RUNNER_PROJECT_RESERVE`. A guest `MAP_FIXED` of 4 KiB
inside CODE is the one transient exception: after the native island has
been retired, ghost slots **owned by the guest quartet** must still MAP
so the real guest page remains in a DIRECT native 16 KiB block. They are
not projected *for* the special VMA. Ordinary guest `PROT_NONE` keeps
its current behavior until the later RESERVE→munmap cutover.
T14's old-series negative control projects a foreign arena with a
neighboring PTE and incorrectly returns success; 0253 returns `-EFAULT`
without native RESERVE. T15 checks the 4 KiB CODE-overlap quartet stays
DIRECT and misaligned special-grant requests fail `-EINVAL`. Host claim
handoff must separately clear placeholders made **before** a new grant.

**Unproved T4 condition.** The current host fixture verifies that direct
order-2 compaction does not isolate an intact quartet
(`order2_isolated=0`), but does not prove that page-cache orphans move
or that a subsequent order-2 allocation succeeds. A scratch-only test
punched one 4 KiB page out of each of 256 cached tmpfs quartets, then
observed zero successful orphan migrations during forced order-2
compaction. The exploratory hook and failing test were not shipped.

**Stage 4.0 split.** The host-only `0240-ext-user-quartet-selftest-hooks.patch`
adds `CONFIG_LKL_EXT_USER_QUARTET_SELFTEST` and the order-2..9 debugfs
compaction control. The destination, pin, freeze, and native MAP fault gates
land with the stage-4.2 transaction they exercise; exposing them before that
transaction would not test its rollback. `make probe-lkl-quartet-host` builds
the complete locked patch series from `git -C vendor/lkl archive HEAD` in
`build/lkl-quartet-host/`, never modifying the vendor working tree or enabling
test hooks in a console kernel. The baseline 0233/0234 guard skips projected
DIRECT quartets, so baseline `moved_blocks=0` is expected; after stage 4.2
the same proof requires actual movement. The host-only patch also guards
generated syscall wrappers with LKL-prefixed syscall numbers instead of
Linux-host libc's unrelated `__NR_*` definitions.

The host-only config enables both ext4 and tmpfs: the fixture mounts tmpfs
before exercising shmem and shared-file projections.

Stage 4.0 also deletes the obsolete compile-time
`LKL_EXT_USER_DIAG_NO_SHARED_QUARTET` /
`LKL_EXT_USER_DIAG_NO_RO_DIRECT` branches in GUP, shmem, and the
managed-fault path. Those undeclared one-off diagnostics prevented a clean
build of the locked series without external `KCFLAGS`; the normal shared
and file-backed quartet paths remain enabled.

The Linux-host proof needs `gcc`, GNU `ar`, `make`, `flex`, `bison`, `m4`, and
`git`. It applies patches only to its `build/` archive and never resets
`vendor/lkl`.

**Why 4.2 is one commit.** Deleting 0233/0234 first would bring back the MIXED kills (review §4 "What happens to the existing patches"). Landing B on top of 0233/0234 would leave two competing rules for the same folios. One commit keeps protection in place at every build in the series.

---

## 14. Tests

### 14.1 LKL-only harness (Linux host; no FreeBSD, no runner, no console)

`probes/lkl_quartet_host.c` boots LKL in-process, like `probes/lkl_boot.c:248`, with a 16 KiB projection granule reported through host ops. `probes/quartet_projection_backend.c` registers a `lkl_ext_user_projection_ops` implementation (`ext_user/mm.c:1877-1888`).

**The backend:**

- keeps a per-mm mirror using `host/freebsd/projection_model.h`, which is header-only and already host-compiled by `make probe-projection-model-host`;
- models PARK/depth/resume exactly as `worker.c:15825-15980` does;
- maps the guest-RAM memfd `MAP_SHARED` at mirror offsets, so it can read and write bytes the way a runner would;
- treats **any access to a non-DIRECT accessible block as a fatal fault**, i.e. a test failure. This is the §2.3 rule enforced by construction.

Managed mms are created through the external-task API (`tools/lkl/include/lkl_external_task.h`, `tools/lkl/tests/ext-user-entry.c`) [INFERENCE: whether an external task can be attached without a FreeBSD worker is confirmed in 4.0; if not, the backend implements the attach contract itself]. Guest-side state is read with `lkl_ext_user_vma_snapshot`/`page_state` (`ext_user/mm.c:2979,3080`), `/proc/<pid>/pagemap` and `/proc/kpageflags`.

**Oracle at every resume** (every time depth returns to 0 and runners would be released):

- (a) every guest-accessible block of that mm is DIRECT in the mirror, and its offsets equal the Linux PTE PFNs (or owner pins for ghosts);
- (b) bytes match the workload's shadow copy;
- (c) no RESERVE was emitted for a block that was DIRECT both before and after (zero MIXED intermediates);
- (d) `quartet_oracle_heal == 0`.

Configs: `mem=256M movablecore=192M`; `compact_unevictable_allowed=1`; `compaction_proactiveness=100`. Every test runs once with D and once without D (`movablecore` absent), because B and the ticket must be correct in `ZONE_NORMAL` too.

| Test | Workload | Asserts |
|---|---|---|
| **T1 fragmentation** | 16 managed mms. Churn: random `mmap`/`munmap` 4 KiB–1 MiB, partial `munmap` inside quartets (makes ghosts), `mprotect` up/down, `madvise(DONTNEED)`, fork+exit, file text maps, shmem, writable shared file. Interleaved kernel order-0 pressure: pipes, sockets, many small files read from a non-managed context, slab growth | Every quartet allocation succeeds while `ZONE_MOVABLE` free ≥ high watermark + reserve (`lkl_quartet_alloc_fail` = 0). `ZONE_MOVABLE` buddyinfo shows no order-0/1 free blocks beyond the orphan count. `ZONE_NORMAL` low-watermark hits are recorded. Oracle (a)–(d) at every resume |
| **T2 forced high-order compaction on projected memory** | T1 plus, every round: `/proc/sys/vm/compact_memory` (order −1) and debugfs `compact_order` for orders 3..9 on both zones; kcompactd proactive runs in the background | Quartets **do** move (`lkl_quartet_moved` > 0; pagemap PFNs change), so compaction is exercised, not avoided. Oracle at every resume. Per moved quartet per mapping mm ≤ 1 MAP, 0 RESERVE, 0 translation retires. Parks ≤ migrate batches. kcompactd-originated tickets resume (§7.3). Park duration and native-entry deltas are recorded |
| **T3 rollback** | fault injection: destination allocation failure; an extra reference on member *k* between U and C1; a freeze failure in C3; native MAP failure | (1)–(3): 0 MAP ops, PFNs unchanged, the mm resumes, the oracle passes. (4): that mm fails cleanly, other mms are unaffected, no hang |
| **T4 order ≤ 2** | direct compaction at order 2 under pressure | `quartet_isolated` = 0 for intact quartets; orphans move; order-2 allocation then succeeds |
| **T5 longterm pin** | `io_uring_register(IORING_REGISTER_BUFFERS)` on quartet memory in `ZONE_MOVABLE` | the quartet moves whole to `ZONE_NORMAL` (PFNs aligned and contiguous); the oracle passes; later compaction skips it as pinned. Siblings that cannot be isolated produce a guest-visible error, not MIXED |
| **T6 ghosts and pins** | build ghosts with partial `munmap`, then T2 | ghost quartets are never in a moved set (`pinned_skip` > 0); bytes intact; 0236 census consistent |
| **T7 marker** | every allocator path | `KPF_ARCH` set on all four members of every allocated quartet; the oracle never finds a DIRECT block of unmarked pages |
| **T8 races** | threads doing `mremap`, `munmap` and fork/exec of regions while T2 runs; attach of fork children during migration | no leaked park (depth returns to 0); oracle; attach waits on busy migration entries |
| **T9 reclaim** | page-cache pressure with mapped file quartets | no mapped managed page is unmapped by reclaim (`VM_LOCKED`); unmapped cache is reclaimed; orphans are consolidated by T4-style compaction |
| **T10 OOM** | OOM-kill a managed mm while a ticket has it parked; 4.5: reaper after native release | no hang; `done` skips the dying mm; with 4.5, the reaper frees the victim after release |
| **T11 translation/metadata protection** | Guest overwrites a CODE grant or metadata special VMA; host explicitly defers CODE overlap release | CODE grant releases only after native mappings retire; host omission logs once per mm, metadata overwrite is refused unchanged |
| **T12 group-fatal wait status** | Leader exits before two sibling threads; first sibling dies with core-dump `SIGSEGV`, final sibling exits 0 | Bound group-fatal API makes parent `wait4` return status 139, not the ordinary exit API's zero |
| **T13 foreign arena VMA** | Reserve 256 MiB without a native view, retry in a CLONE_VM thread and fork child, attempt guest MAP_FIXED/munmap/mremap source and destination | Exact original reservation survives unchanged; wrong-kind and partial retries are rejected; inheritance is checked before either child retries |
| **T14 Linux-only native hole** | Project a foreign-arena address while an adjacent guest page retains a PTE table | LKL emits no UNMAP, native RESERVE or ghost MAP for its special VMA; the baseline 0252 project-page call succeeds incorrectly |
| **T15 aligned grants and 4 KiB CODE overlap** | Reject unaligned CODE and foreign grants; MAP_FIXED one 4 KiB guest page within an aligned CODE grant, retire the native island then check its 16 KiB projection | Guest page and its owner ghost siblings remain DIRECT with no live CODE grant in the block; a later special CODE munmap does not fail the mirror oracle |

### 14.2 FreeBSD-VM end-to-end (the review's stage-4 venue)

- `fixtures/ext_user_compaction_writer.c`:
  - remove the "PFN unchanged" assertion (`:144-146`, exit 26);
  - after every round, require every sampled quartet to be present, aligned and contiguous (`:86-109`), with bytes intact (`:147+`);
  - report `moved=` and require `moved > 0` after 32 `/proc/sys/vm/compact_memory` rounds with `compact_unevictable_allowed=1`. The Linux-host LKL-only harness separately covers debugfs order 3..9; the VM profile does not enable the selftest-only Kconfig, and no test hook can reach a console build.
- Run `probe-ext-user-compaction` (`Makefile:1816-1840`) with `LKL_FATAL_CPU_FAULT=1 LKL_RESUME_ORACLE=1 LKL_MIXED_CENSUS=1`. Add `LKL_NATIVE_MAP_INVARIANT=1` only in a `PS5_UBUNTU_DIAGNOSTIC` build where that gate exists (`worker.c:3882-3885`).
- Any `CPU_FAULT` on a managed page, or any resume with accessible MIXED blocks, fails the run.
- Also: a host Ubuntu boot in the FreeBSD VM reaching `multi-user.target` with these gates on (review §5 row 5, off-console part).

### 14.3 Static

`tests/lkl_compaction_native_host.py` is rewritten for the new structure (§13, step 4.2). `tests/lkl_oom_ghost_host.py` gains the 4.5 condition.

---

## 15. Risks and open points

1. **Resume trigger for kernel-thread tickets** (§7.3) [INFERENCE]. If today's 0231 holds from kcompactd already depend on an unrelated later dispatch to resume, that is a latent stall. T2 checks it.
2. **Host DESCRIPTOR republish** on a `CONTENT_PRESERVED` MAP [INFERENCE]. If `native_direct_publish` republishes unchanged descriptors, that is one extra round trip per mm per batch. It is acceptable, but should be measured.
3. **FreeBSD vm_map entry behaviour** for `MAP_FIXED` over part of a merged shm mapping [INFERENCE]. T2 and the VM run record per-runner entry counts.
4. **Mapping-rule coverage** (§5.2 rule 3). ext4 mapped text with buffer heads is skipped (immovable). If stage-4 counters show many such quartets in `ZONE_MOVABLE`, extend the group commit to `buffer_migrate_folio` under the same all-or-nothing rule (lock the buffers of all four before C3).
5. **`ZONE_NORMAL` sizing.** Kernel OOM with free user memory is the D failure mode. T1 counts watermark hits; stage 5 sizes the zone.
6. **External-task harness feasibility** (§14.1) is confirmed in step 4.0.
7. The review's **open question 1** (why `compact_unevictable_allowed=0` did not protect the `200709` quartets) no longer affects correctness (review §5). T2 at value 0 can still answer it as a side measurement.

---

## 16. Alternatives considered and not chosen

| Alternative | Why not |
|---|---|
| Keep 0233/0234 and add only D | Keeps the rmap walk per isolated folio, the trylock heuristic ("contended counts as DIRECT", 0234), the ghost hole, and 4 native cycles per moved quartet under order −1/proactive compaction. It does not cover longterm pins |
| Reverse-migrate after a partial group move | A migrated-out source is not a valid fresh destination (mapping cleared, flags moved). Freeze-all-then-switch (C3) makes partial success impossible instead |
| Pin-transfer to make ghost quartets movable | Linux refuses to migrate pinned folios under A too. Ghosts are 1.4–4 MB. No consumer needs high-order movable memory |
| Option C as the main mechanism | It needs an order-2 unit exactly when order-2 memory is scarce, and costs today's per-slot cycles plus a rehome (review §4 C). It is kept only as the §6.4 backstop |
| Revoking (RESERVE) at migration start, as today | Unnecessary while the mm is parked (I3), and it costs a private-mapping replacement and a translation retire per slot. Park-only keeps the old mapping valid, so rollback is free (I4) |
| Turning compaction, proactive compaction or migration off | Contradicts the user's direction. Correctness here does not depend on any of them being off |
