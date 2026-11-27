# Cache and invalidation audit (branch `ps5-launch`, working tree incl. uncommitted 0179)

Read-only audit. Nothing was built or run, and no console was used. Abbreviations:
- W = `host/freebsd/worker.c`
- TW = `host/freebsd/translation_worker.c`
- DS = `host/freebsd/translation_dispatch.S`
- XD = `host/freebsd/x86_decoder.c`
- PM = `host/freebsd/projection_model.h`
- WP = `src/lkl/worker_process.c`
- MM = `vendor/lkl/arch/lkl/kernel/ext_user/mm.c`
- L = `artifacts/ps5/20261022T074358Z-ubuntu-init/04-payload-log.stdout`; guest seconds ≈ wall_ms/1000 − 7318.97, from L:111.

Anything not observed directly is marked [INFERENCE]. Line numbers in W drift from `__LINE__` in the logs because W contains `#line` directives (W:8963, 16639, 17446, and others).

## 0. Headline

The caches that hold content (the decode record cache, the shared decode cache, the content and identity caches) are keyed and invalidated correctly, and they hit: 88% globally. The failures are in the caches that hold **emitted code and native projection state**:
1. Each is scoped to one thread or one process.
2. Each is invalidated by whole-range events that don't change content.
3. Each is rebuilt from scratch on fork, vfork, thread creation and exec.
4. None reclaims space.

QEMU, DynamoRIO and FEX avoid all four:
- one cache per address space;
- page-indexed invalidation that only fires when code bytes or mappings actually change;
- the cache is inherited across fork;
- the cache is flushed when full.

## 1. Inventory

| # | Cache | Location | Key | Invalidation trigger and granularity | fork / exec / clone / exit | Sharing | Capacity and eviction | Cost per op |
|---|---|---|---|---|---|---|---|---|
| 1 | Dispatch table | TW:308-310, hash `translation.h:353-356` | guest PC | per block, tombstone `generation=0` (TW:6637); tombstones purged only on growth (TW:3262-3264) | fresh on every clone (W:10632-10645, `table_mode:"fresh"`); memset on exec (TW:2244-2257); freed on exit | per thread | 8192 slots, doubling at 75% live; each old table keeps one of 32 protected ranges (TW:3222-3235) | 1 probe on hit; dispatcher saves and restores all GPRs plus flags (DS:112-166, 1286-1317) |
| 2 | Block metadata `blocks[]`, `recovery_blocks[]` | TW:103-115, 4400-4503 | block index | `valid=false` only; records retained | per translator | per thread | MAX_BLOCKS 1M **cumulative** (TW:4091) | invalidate makes ~5 passes over all records (TW:6427-6600) |
| 3 | Islands / code storage | TW:19-36, 1895-2062; W:72; memfd per endpoint `control_page.c:2890-2922` | proximity to guest PC | every block on a hit 16 KiB island page retires; page made PROT_READ for good, cursor skips it (TW:6705, 6715) | fork child starts at parent's high-water (W:10619-10621); exec keeps offset (TW:2263); relocation advances it (W:12983-12994) | per thread | 16 × 16 MiB, 256 MiB **cumulative** `code_bytes` (TW:4375, 4511); **no reclaim, no flush** | bump allocation + COPY_IN install |
| 4 | Direct links | TW:2431-2868 | exit → target | restore passes exist | n/a | per thread | **disabled**: `direct_link_safe=false` (TW:2453; `translation_emit.c:334,1528,1596`), `direct_links:0` (L:148) | every block exit goes through the dispatcher |
| 5 | Return prediction | none | — | — | — | — | — | each RET runs `check_memory` on [rsp] (DS:622-661, 890-893) |
| 6 | Record cache (decoded and emitted records) | TW:64-66, 175-187, 607-1250 | SHA-256 of 8 KiB source + decode_flags + page_offset (TW:666-680) | none (content-keyed) | supervisor lifetime | global, one mutex | LRU 65,536 records / 64 MiB (TW:697-708) | mutex + bucket walk + copy + relocate |
| 7 | Persistent record file | TW:72 (version 10), 159-171, 810-1006 | same as 6 | bad record truncates the file (TW:993) | across boots | global | append-only, no compaction; **off on PS5** (env TW:913, `persistent_loaded:0`) | loaded records are untrusted and re-emitted (TW:981, 4235-4263) |
| 8 | Page-image cache | TW:124-140, 2609-2763 | digest + flags + root offset; world-readable files only | none | supervisor lifetime | global | 64 MiB, **refuses inserts when full, no eviction** (TW:2751) | rebase on hit |
| 9 | Source identity / content caches | TW:3796-3964 | (dev, ino, gen, offset). For ext-user that is LKL **physical offset** (W:9516-9521) | none; every hit memcmps 8 KiB (TW:3939) | supervisor lifetime | global, one mutex | 1024 slots each | 8 KiB fetch from LKL per resolved block (TW:3983-4007, 4106-4129) |
| 10 | Local decoder cache | XD:1440-1580 | PC + byte compare | memset per stop decode (W:4542) and on reimage/recycle | per translator / shared decoder | per thread | 2^12 (2^15 native); **stops inserting when full** (XD:1545) | hash + ≤15 B compare |
| 11 | Shared decode cache | XD:1459-1482, 1700-1780 | bytes (FNV) + length, position-normalized | none | supervisor lifetime; first-use calloc (bc8ed7f, complete) | global, one mutex | 64K sets × 4, round-robin | miss probes 15 lengths × 4 ways under the mutex |
| 12 | `vm->fetch_pages` | W:69-70, 411-415, 2585-2596, 9016-9045 | guest VA | by range, 8 call sites | fork NULL (W:10381) | per vm | 16 × 4 KiB | **dead for ext-user**: only filled on the non-external path (W:9019) |
| 13 | `resume_fetch_cache` | W:650-658, 7006-7016, 8850-8945 | (address, capacity) | event_sequence / resume_generation change; **not** on projection | copied by `*child=*parent` (W:10290) | per worker | 16 × 8 KiB; **17th fetch → EIO** (W:6863-6890) | memcpy |
| 14 | `resume_reserve/release_cache` | W:9852-9905 | PC | single use (W:9861-9867, 9892-9897), **fixed** | — | per worker | 1 | — |
| 15 | `shortcut_fault_pc`, `descriptor_retry_pc` | W:574-576, 16655-16687 | PC | one-shot, no generation | copied at clone | per worker | 1 | — |
| 16 | LKL pending projection queue | MM:28, 46, 307-379, 409-425 | mm | flushed at update_mmu_cache, flush_tlb_*, notifier start (×2) and end; PROTECT forced to UNMAP (MM:357); **overflow → one [min,max) UNMAP, flags=0** (MM:325-347) | new on mm_init | per mm | 128 ops | merges only with the last entry |
| 17 | Supervisor projection mirror `vm->projection_blocks` | W:13079-13107, 14347-14511 | 16 KiB granule, 4 slots | per slot by op | freed on exec (W:12795) | per vm | sorted array; EMPTY entries never removed (W:14802-14806) | malloc + memcpy of the **whole mirror** + full diff per call |
| 18 | Native projection | PM:193-216; W:14706; `control_page.c:2643-2657` | granule | DIRECT → MAP; anything else → RESERVE (PROT_NONE). A W downgrade becomes RESERVE, never mprotect | — | per native process | — | **one round trip per block** (count=1, so the ring merge never fires) |
| 19 | Native MIXED descriptors | `translation.h:137-155`; W:11099-11423; TW:5794-5883 | block>>14 hash | per block in the barrier (W:14752) | fork: empty (pool worker); thread: own runner copy; exec: freed | VM shadow + **1 MiB per thread** in the runner | 16384, insert stops at 75% **silently** (W:11320) | hash probe; delta publish (good) |
| 20 | Alias arena | `runner_trampoline.c:322-343`; W:11245-11336 | backing granule | refcount per slot | **windows left mapped on exec** (W:12798-12800) | per vm | 512 windows, no eviction; never RW→RO; high-water 104–107, exhausted 0 (L:973, 1006) | queued mmap in batches of 128 |
| 21 | Resident ranges | W:10951-11040, 11534-11685; DS:791-848 | [start, end) + R/W | **whole table cleared on every member at each barrier** (W:11636); full republish when `resident_generation` moves, and it moves on every projection (W:14855) | per member | per thread | 1006 cap, **truncates the highest addresses silently** (W:10970) | linear scan, restarts per piece |
| 22 | Shared ranges | W:9394-9405; TW:1647-1706 | constant whole user domain (ext-user) | generation bumped on every projection (W:14855) | per member | per thread | 1024 | linear scan on every RET/CALL (DS:648-661) |
| 23 | Control-page MIXED mirror | W:14808-14843; `control_page.c:2404-2460` | block | full seqlock copy to every member's page on every projection with native ops | — | per member | ≤1024, else bypass (count 0) | only consumer is the time fastcall, which is off on PS5 |
| 24 | VMA registry | W:12388-12500 | range | per op: malloc, copy, qsort | — | per vm | — | O(ops × M log M) |
| 25 | Deferred invalidations | W:10073-10115, drained W:10120-10132 | exact range | 16 sorted, nearest pair merged (e70d6cb) | per member | — | 16 | — |
| 26 | Time page / vDSO | `src/lkl/time_page.c`; W:232-260, 9955-9962; 0100:5322-5610 | — | refreshed **once** (W:247) | — | global memfd | — | PS5: `vdso=0` and fastcall compiled out, so **every clock read is a syscall** |
| 27 | Mixed-access pin | 0141; WP:2887-3117 | operand pages | per instruction | — | per process | ≤16 pages | kzalloc + 2 walks + `get_page`; `committed=true` on every unpin path (WP:2982, 3021, 3043, 3075, 3112) |
| 28 | Private-file snapshot quartets | `0147:159-300` (hooked at do_read_fault and do_cow_fault, :477 and :491) | (vma, addr) | Linux COW | **shared COW across fork; anon_vma on every text VMA** | per mm | — | 4 × `__do_fault` + 16 KiB copy per group |
| 29 | Shared alias cache | W:12072-12205 | (mapping_id, offset) | revoked on truncate, mprotect, sync, close (0002:4520-4525) | — | per vm | 1024, -ENOMEM (W:12130), realloc per insert | linear |
| 30 | procfs snapshot | 0014:466-522, 720-741; `src/lkl/procfs.c` | task | never refreshed (`lkl_procfs_replace` has no callers) | — | — | — | — |
| 31 | Disk blocks | `lkl_image_file.c:103,124` | — | — | — | — | cached twice (LKL page cache + FreeBSD buffer cache) | — |
| 32 | Worker pool | WP:52, 497-640 | — | a worker never reused after guest code | — | global | 4 | — |

## 2. Hit and miss behaviour (artifact counters)

| Cache | Hits / misses or churn | Why it misses | Source |
|---|---|---|---|
| Emitted code, PID1 | 433,817 blocks for 80,285 unique PCs, 3,425 live at failure: **5.4× retranslation, 99.2% of emitted blocks retired** | 73 mass invalidations summing **404,628 (94%)**, each just before a non-CLONE_VM fork (L:116-120, 3836-3839) | L:5649; jq over `translation_mass_invalidation` |
| Emitted code, across processes | 63 workers: 913,499 blocks / 782,960 unique-per-worker; every executor re-emits ~26k blocks (e.g. worker 1037: 26,204 blocks, 51,356 COPY_IN) | no inheritance or sharing (fresh table on every clone) | L:2669, L:2969 |
| Record cache (decode) | global 2,671,503 / 357,899 = **88.2%**; per worker 94% (858,494 / 52,030) | first sight + LRU at 65,536 vs 357,899 inserts | L:5598 |
| Dispatch table | worker 993: 1,636 / 103 | — | L:148 |
| Code fetch (ext-user) | PID1 262,144 fetches, 1,717 unique addresses, **hash_changed 0** → 99.3% would hit; **actual cached: 0** | no cache on the ext-user path | `artifacts/ps5/20261021T165240Z-ubuntu-init/04-payload-log.stdout` `ubuntu_fetch_summary` |
| Guard range scan | 98,008,845 guarded instructions → 442,534,293 range iterations (**4.5 per guard**) | linear resident/shared scans | sum of `translation_counts` in L |
| Alias windows | high-water 104–107 / 512, exhausted 0 | not the bottleneck | L:973, 1006 |
| Invalidation call cost | 4 PID1 calls at 102,785 blocks logged 190, 100 and 98 ms apart | O(all blocks) passes | L:3836-3839 |
| PID1 control traffic | 1,186,817 requests; COPY_IN 903,020 (code install), COPY_OUT 284,539, RESUME 40,480 | retranslation volume | L:5854 |

## 3. Defects ranked by expected Ubuntu-boot impact

Each defect gives the evidence, the standard solution and which system uses it, and the fix shape within the rules: native guest execution, layout/allocation/MIXED guards, no PS5 kernel writes, exact Linux semantics, Linux mm authoritative.

### D1 (P0). Fork write-protect is a native revocation; root cause is the 0147 text snapshot
- **Evidence.**
  - `lkl_ext_user_private_file_group` (`0147:159-300`) calls `vmf_anon_prepare` on every full-group private-file read fault. So every text VMA gets an `anon_vma`.
  - Stock Linux skips text VMAs at fork: `vma_needs_copy` returns false without an `anon_vma` (`vendor/lkl/mm/memory.c:1362-1371`).
  - Here they are copied, and `copy_page_range` opens `MMU_NOTIFY_PROTECTION_PAGE` over each one (`memory.c:1411`). `lkl_ext_user_invalidate_notifier` turns that into a whole-VMA OPEN UNMAP (MM:633-645).
  - The 24 PID1 fork groups retired the same text VMAs: `0x101000`+172K, `0x188000`+1.07M, `0x3ba000`+2.3M, `0x718000`+1.6M (L:116-119).
  - Uncommitted 0179 skips translation retirement only (W:14625-14634). The UNMAP still:
    - stops every member;
    - clears every present slot (W:14425-14444), so DIRECT → RESERVE;
    - rebuilds residents.
  - PID1 therefore still re-faults all of its text and writable data natively after every fork. Each re-fault of an exec or MIXED granule costs a barrier (PM:118-131).
  - The per-PTE wrprotect UNMAPs also retire translations on writable pages, because a revocation invalidates its whole op range (W:14617-14653).
- **Standard.** KVM/HMM treat PROTECTION_PAGE as a downgrade (`mmu_notifier_range_update_to_read_only`) [INFERENCE on internals]. QEMU linux-user and DynamoRIO leave the code cache alone across fork. Linux shares page-cache text frames read-only.
- **Fix.**
  - (a) A CONTENT_PRESERVED range is a no-op at range start: no stop, no slot change.
  - (b) Carry PROTECT through `append` instead of forcing UNMAP (MM:357). A W-only downgrade keeps DIRECT, is a native `mprotect(PROT_READ)`, clears descriptor W bits, and is not translation-stale. Stale means only a changed backing or lost R/X (PM:150-165).
  - (c) In 0147, when `filemap_group` already yields a contiguous, aligned page-cache quartet, map those frames read-only as file PTEs. Otherwise leave the granule MIXED (native MIXED). This removes the `anon_vma` from text, restores exact MAP_PRIVATE semantics (file writes visible until COW, truncate SIGBUS, smaps file accounting), shares text frames across processes, and turns the physical-offset identity key (row 9) into a cross-process key.

### D2 (P0). Translation domains are per thread and per process, rebuilt fresh on every clone, fork and exec
- **Evidence.**
  - Every clone path creates a translator with `table_mode:"fresh"` (W:10619-10645).
  - vfork / CLONE_VM goes to `spawn_external_thread` (WP:4117-4121). Fork claims a pool worker.
  - Content caches hit (88–94%), but every process re-relocates and re-installs. Executors emit ~26k blocks, 15 MiB of code and 33 MiB of metadata each, with about 2 COPY_IN per block (L:2669, 2969).
  - Each thread or vfork child also reserves its own island (32 MiB) in the parent mm. The vm-wide `private[32]` limit (W:9913) caps translated threads at about 29 per mm.
  - Thread creation builds a translator, then destroys and rebuilds it (W:10632 → 12602-12609).
- **Standard.**
  - QEMU: one TB cache per process; only `tb_jmp_cache` is per vCPU.
  - DynamoRIO: `-shared_bbs`, and fork inherits the cache.
  - FEX: code cache shared by threads; AOT/persistent cache keyed by file+offset.
  - Rosetta 2: AOT keyed by file hash.
- **Fix** (`FORKEXEC_DESIGN.md:386-510`).
  - (a) One translator, islands and descriptor/resident tables per `worker_vm`. A thread gets only a context and a stack.
  - (b) At fork, the child re-reserves the parent's island VA ranges in its own mm (they are free there because of VM_DONTCOPY), bulk-copies the code object and the table (`copy_code` TW:2375-2403 exists), and diverges through exact UNMAPs. Content and VA are identical at fork.
  - (c) Afterwards: read-only emitted images keyed by (file identity, offset, load VA), mapped RX. This depends on D1(c) for the identity.

### D3 (P1). No code-storage reclamation; cumulative limits; high-water inherited
- **Evidence.** Table rows 2 and 3. PID1 hit -ENOMEM at 312 s (L:5649).
- **Standard.** QEMU `tb_flush` under `start_exclusive`; Valgrind sector LRU; DynamoRIO FIFO with lazy deletion; FEX clear on full.
- **Fix.**
  - Flush when full: stop the vm members and reimage. Members stop only at dispatcher boundaries, and no native return address points into islands (there is no return cache or linking) [INFERENCE: verify pause and recovery records].
  - Reset `storage_used` to 0 on exec and on flush.
  - Count live bytes and blocks, not cumulative.
  - Fork children start at 0 unless they inherit (D2b).

### D4 (P1). Invalidation is O(all blocks ever), with island-page collateral
- **Evidence.**
  - TW:6427-6600 makes ~5 passes over `blocks[]` per call. It runs per op × per member × up to 16 deferred ranges.
  - Calls were logged ~0.1–0.19 s apart at 102k blocks (L:3836-3839).
  - Collateral: 14,324 of 33,473 blocks retired in one call (L:118). The comment at TW:4291-4292 accepts this.
- **Standard.** QEMU PageDesc TB lists and `tb_invalidate_phys_range`; Valgrind `discard_translations`; box64 per-page dynablocks.
- **Fix.** A guest-4K-page → block-list index. Retire only intersecting blocks, by tombstone. Don't make shared island pages NX; reclaim them through D3. Prune dead blocks from the passes and from the `incoming[]` chains.

### D5 (P1). Barriers stop all members even when nothing can be invalidated, and MIXED state is republished O(N) × members
- **Evidence.**
  - `barrier_required |= revocation` (W:14508).
  - Any install touching an exec slot or a MIXED block stops all members, upgrades included (PM:118-131).
  - Whole resident tables are cleared and rebuilt (W:11636, 11011-11040, 11568-11617).
  - Generations are bumped on every projection (W:14855), even though ext-user shared ranges are constant (W:9394-9405).
  - The MIXED mirror is copied to every member (W:14808-14843).
  - The working mirror is memcpy'd and diffed per call (W:14347-14511).
  - There is one native round trip per block (W:14706).
  - Stop waits run while holding the LKL CPU, polling at 1 ms (W:14517-14527).
- **Standard.** Linux and KVM: no shootdown on upgrade, range-limited invalidation. DynamoRIO: lazy per-thread flush. QEMU: invalidate only pages that hold code.
- **Fix.**
  - Skip the stop when the mirror and page index show no overlap.
  - Publish upgrades as delta → masks → key with release ordering, without a stop.
  - Use resident deltas, and bump generations only on a real change.
  - Enqueue `native[]` in chunks and flush once.

### D6 (P2). The resident list is truncated by address, and dispatcher range scans are linear
- **Evidence.**
  - The cap is 1006 and the highest addresses are dropped silently (W:10970).
  - Scans are linear (DS:791-848, 622-661): 4.5 iterations per guard.
- **Standard.** Page-indexed tables: QEMU and box64.
- **Fix.** Put DIRECT blocks into the descriptor hash with delta 0 (`translation.h:139-141` already describes this). Delete the resident list. Use a sorted search for the protected ranges.

### D7 (P2). Ext-user code fetch is uncached; up to 3 fetches and decodes per shared access
- **Evidence.**
  - The external branch always enters LKL (W:8908-8968).
  - `fetch_pages` is dead (W:9019).
  - Decodes happen at W:6243, W:16585→16513 and W:17484→16513.
  - `shared_code` is written but never read (W:4640).
  - 262,144 fetches over 1,717 addresses, with 0 changed.
  - Each block resolve fetches 8 KiB and memcmps it (TW:3983-4007).
  - The private-code mirror is copied twice on writes and ignored on reads (TW:1397/1417, W:9621-9637, TW:5115/5124).
- **Standard.** QEMU recovers guest state from TB metadata (`restore_state_to_opc`) and reads code from host mappings. DynamoRIO and Valgrind read code from guest memory directly.
- **Fix.**
  - Emit per-guard operand descriptors into the exit/memory record.
  - Read code through `projection_backing_transfer` for registry-present X mappings; the existing notifier invalidations keep it exact.
  - Delete `fetch_pages` and `shared_code`.
  - Serve immutable record reads from the mirror.

### D8 (P2). The LKL queue overflow collapses to one span and drops flags
- **Evidence.** MM:325-347. This is the same shape as the bug e70d6cb fixed. It is reachable when a sparse fork wrprotect or a zap queues more than 128 non-adjacent PTE ops between flushes.
- **Fix.** Nearest-pair merge that keeps the flags (CONTENT_PRESERVED only if both inputs have it), or flush on full (the notifier context is blockable).

### D9 (P2). PROTECTION_VMA and SOFT_DIRTY ranges retire translations and unmap natively
- **Evidence.** Only PROTECTION_PAGE is told apart (MM:638-639). Exact per-PTE downgrades already arrive through `ptep_modify_prot_commit` (`pgtable-mmu-3level.h:441-447`).
- **Fix.** Flag both as content-preserved.

### D10 (P2). Clock reads are syscalls on PS5; `time_page` is a stale second clock
- **Evidence.**
  - `vdso=0` (`INTEGRATION_16K.md:451-461`).
  - The fastcall is disabled under `__PROSPERO__` (W:9955-9962).
  - The time page is refreshed only once (W:247) and uses its own TSC calibration (`time_page.c:45-53`).
- **Standard.** Linux vDSO / vvar read natively. FEX and box64 pass host vDSO time through.
- **Fix.** Alias the present vvar data frame read-only via native MIXED, with absent neighbours still SIGBUS through the guard. Re-enable the vDSO. Delete `time_page.c` and `RUNNER_TIME_FD`. [INFERENCE: syscall volume not counted.]

### D11 (P3). Direct linking is off and there is no return cache
- **Evidence.** Row 4; every exit costs a full GPR and flags save/restore plus a shared indirect jump.
- **Standard.** QEMU `goto_tb` + `lookup_tb_ptr`; DynamoRIO IBL; FEX linking; box64 jmptable.
- **Fix** (`PERFORMANCE_PLAN.md:912-916`). Linkable Jcc/JMP, with the supervisor unlinking on pause, and a per-thread return cache. Do this only after D1–D5, because linking makes invalidation more expensive.

### D12 (P3). Global caches lack eviction or trust
- **Evidence.**
  - The page-image cache stops accepting inserts at its cap (TW:2751).
  - The record LRU (65,536 entries) faces 357,899 inserts.
  - The persistent cache is off, and its records are re-emitted on load (TW:981, 4196, 4235-4263).
  - The content cache scans all 1024 slots under the lock (TW:3858-3872).
  - The decode-cache mutex is held for up to 60 probes (XD:1705-1732).
- **Fix.** CLOCK eviction; HMAC-keyed persisted records; compute the length first, then probe one set.

### D13 (P3). Correctness hazards: latent, not observed
- **D13a.** `resume_fetch_cache` returns EIO at 17 windows (W:6863-6890). It is not tied to projection generation, and it is copied at clone (W:10290) [INFERENCE: no `fetch_cache_full` in any ubuntu-init artifact].
- **D13b.** Alias windows survive exec (W:12798-12800) and are never downgraded from RW (W:11256-11305).
- **D13c.** The mixed-access pin uses `get_page`, not FOLL_PIN, so fork cannot see it as pinned. It also dirties pages on every unpin path (WP:2982-3112). Standard: `pin_user_pages(FOLL_PIN)` + `unpin_user_pages_dirty_lock(committed && write)`.
- **D13d.** Per-PC one-shot caches carry no generation (W:16655-16687).
- **D13e.** The descriptor table silently stops at 75% (W:11320).
- **D13f.** The dead non-thread fork path (W:10359-10510, `runner_trampoline.c:2998-3021`) records `linux_reserved` ranges that VM_DONTCOPY already dropped. Only probes reach it.
- **D13g.** procfs snapshots are frozen (0014; `lkl_procfs_replace` has no callers).
- **D13h.** EMPTY mirror entries are never removed (W:14802-14806).

Known items rechecked:
- **Per-stop reservation cache handed out twice:** fixed (W:9861-9897).
- **Static decode cache:** fixed (XD:1480, 1754-1758).
- **Fork-inherited reservation VMAs:** fixed on the Linux side (0100:3071, 0175:147). Production fork uses a pool worker.

## 4. Open symptoms

- **PID1 code storage full at about 312 s.** Caused by D1 + D3 + D4.
  - 94% of retirements (404,628 / 430,392) are the 73 fork-time text retirements (L:116-119 … 5624).
  - PID1 went from 102,785 to 430,850 blocks between 169 s and 306 s, re-emitting ~328k blocks.
  - 0179 removes most of the retirement. But D1's native unmap/re-fault per fork remains, and D3 means any residual churn eventually ends in -ENOMEM in a long-lived PID1.
  - Expected after D1 + D3: PID1 around 30k live blocks with a flush backstop [INFERENCE].
- **systemd-sysusers and multipathd failing at about 256 s.**
  - sysusers: started 164.87 s (L:3764), failed 256.13 s (L:4974), 91.3 s later. multipathd: 160.20 s (L:3541) → 256.85 s (L:5039), 96.7 s later.
  - Both match systemd's 90 s DefaultTimeoutStartSec. sysusers' pid 111 exited with SIGTERM (L:4926) [INFERENCE: no timeout line on the console].
  - sysusers' executor took 164.2 → 187.0 s to reach exec, and retired 25,338 of its own blocks because of its own fork (D1 in a non-PID1 forker, L:4049-4066).
  - multipathd exec'd only at 207.2 s. It then created 9 threads, each with its own translator (D2), and every exec/MIXED install stopped all of them (D5). There were 20+ `worker_resume_failed -11` (L:4614-4920).
  - The whole window overlaps PID1 re-emitting ~240k blocks (D1) on the same single supervisor owner. Contention is [INFERENCE], not measured.
- **journald's slow start.** Started 83.0 s, first message 141.7 s, Started 165.3 s.
  - pid 73 stayed in systemd-executor from 82.7 to 125.5 s, behind 10 sibling executors that completed 3–5 s apart (L:1977 … 2669).
  - Each executor re-emitted ~26k blocks with 99% record hits and ~51k COPY_IN (D2).
  - The volume is D2. The serialization is the single owner sweep (`FUNDAMENTAL_REVIEW.md`, second mistake) [INFERENCE on the split].
  - Guard traffic is not enough to explain it: journald's whole lifetime is ~100k requests (L:5844), well under 1 s unloaded.
- **"Banner at about 100 s versus 1.25 s".** The premise is wrong.
  - The systemd banner is at **2.636 s** (L:111), versus 1.254 s on FreeBSD 4 KiB.
  - The ~80–100 s milestone is **"Queued start job"**: 80.23 s (L:1676), versus 6.94 s on FreeBSD (`~/lkl-freebsd-perf-next/artifacts/ubuntu-pid1-acceptance/20261018T003342713025Z/run-1/guest-runtime.log`). Generators SEGV in that reference, so it is not like-for-like.
  - 2.8 → 56 s: every generator fork child re-emits ~7.2k blocks with 100% record hits (e.g. L:148: 6,805 blocks, 6,680 hits). That is D2: no fork inheritance. The forker also retires ~3k blocks per fork (D1).
  - 56 → 80 s: PID1 runs alone, including a 21 s window with no events after an island reservation (L:1675 → 1676). Unexplained [INFERENCE: unlogged translation].

## 5. Ordered fix list, grouped by code touched

1. **LKL notifier and projection semantics** (`patches/lkl/0147`, 0179, 0100 / `MM`; W `guest_worker_vm_project*`; PM). Fixes D1, D8 and D9.
   - Land 0179.
   - Make CONTENT_PRESERVED ranges no-ops.
   - Keep PROTECT distinct, as a W-downgrade → native mprotect RO that is not stale.
   - Flag PROTECTION_VMA and SOFT_DIRTY as preserved.
   - Change the overflow collapse to a flag-preserving nearest-pair merge.
   - Map page-cache quartets read-only in 0147 instead of snapshotting.
   - Gate: fork-threads, file-refault, projection-16k; PID1 `translation_mass_invalidation` count 0 on fork.
2. **Translator storage and invalidation** (TW invalidate, `new_island`, reimage; W:10619, 12983). Fixes D3 and D4.
   - Page → block index.
   - No island-page collateral.
   - Flush-on-full with all members stopped.
   - Reset offsets on exec and flush; live-only limits.
3. **Translation domain sharing** (W `guest_worker_clone`, `translation_host`, `set_translation_reservation`; WP:4117; TW create/copy_code; per-vm descriptor and resident tables). Fixes D2 and D13f.
   - One translator per `worker_vm`.
   - Fork inherits table + code by bulk copy.
   - Delete the dead native fork path.
   - Then add file-keyed read-only code images (needs group 1's page-cache identity).
4. **Barrier and MIXED publication** (W:10951-11685, 14293-14990; DS:694-848; PM:111-141). Fixes D5, D6, D13b, D13e and D13h.
   - Overlap-gated stops; stop-free upgrades.
   - DIRECT entries in the descriptor table; delete residents.
   - Delta publication; batched native ops.
   - Alias reserve at exec; RW→RO.
   - Compact the mirror.
5. **Fetch and decode** (W `translation_fetch`, `shared_decode_fault`, `resume_fetch_cache`; TW `transfer`, `authenticate_source_page`; XD). Fixes D7, D12 (decode part), D13a and D13d.
   - Operand descriptors.
   - Backing reads for X pages.
   - FIFO + generation for `resume_fetch_cache`; zero at clone.
   - Reuse the mirror.
6. **Clock** (0100 vvar, `time_page.c`, W:232-260, 9955-9962, runtime stage cmdline). Fixes D10.
7. **Global caches and hygiene** (TW record/page-image caches, 0141 pin, procfs). Fixes D12, D13c and D13g.
8. **Linking and return cache** (`translation_emit.c`, DS). Fixes D11, after groups 2–4.

Run these checks after the groups land:
- PS5 Ubuntu run with `LKL_PROJECTION_TRACE`, counting revocations per fork.
- `translation_counts` blocks/unique_pcs per worker.
- `ubuntu_fetch_summary` hash_changed vs calls.
- Probes: `probe-ext-user-no-vdso` / vdso, fork-threads, thread-exec-fork, K16 native-mixed.
