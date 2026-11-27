# Guest memory architecture review: where the 9.38 GB goes, and how to stay correct while Linux moves pages

Review only. Nothing here was built, implemented or run on the console. Base: `ps5-launch` at `f950f9b5` (patches 0235/0236) and `3cd33f05` (gate). Unless noted, run data comes from the 1024M Ubuntu run `artifacts/ps5/20261027T230717Z-ubuntu-init/04-payload-log.stdout`, cited below as `230717:<line>`. Other runs are cited the same way by their timestamp. Claims I did not observe directly are marked **[INFERENCE]**.

User direction this review follows: compaction and fragmentation cannot be avoided, and trying to avoid them is misguided. The design has to account for both the BSD memory manager and Linux's view of memory.

---

## 0. Exact accounting: what maps 9.38 GB to boot Ubuntu

### 0.1 Headline

At the 90 s census (`230717:5579-5613`) the payload's fork tree maps **9,379,905,536 B (8.736 GiB) across 34 processes**. Only **164,536 × 16 KiB = 2.70 GB** of that is resident, and resident pages are double counted across processes that share objects.

The Linux guest is a small part of this. Linux owns 1 GiB of RAM (`mem=1024M`). Its projected user memory is at most about 0.35 GB of anonymous/private blocks (ghost census: 21,840 owner blocks, 86,389 mapped slots, 971 ghost slots = 4.0 MB; `230717:5292`) plus the file-backed text and rodata of each process. **Most of the mapped size is per-runner translator and runner-image overhead.** It grows with the number of processes and threads, not with guest memory.

| Bucket (90 s) | GiB | Share | Pure reservation? | Scales with |
|---|---|---|---|---|
| **A. Translator code islands + translator heap regions** in 23 active runners | **≈ 4.9–5.3** [INFERENCE: residual, see 0.4] | ≈ 57–60 % | Mostly. Untouched island space, abandoned heap tails, and a second view of every JIT object | threads (islands), processes (heap), forks (island clone) |
| **B. Fixed runner baseline**: 47.1 MiB × (23 active + 8 idle) runners, plus 2 × 128.5 MiB zygote images | **1.68** | 19 % | Mostly (alias arena, inherited PROT_NONE, idle pool) | processes |
| **C. Supervisor guest RAM view** (1 GiB `SHM_ANON` at 0x50000000) | **1.00** | 11 % | No: this is the guest's RAM | `mem=` |
| **D. Guest projections in runners** (`MAP_SHARED` views of C) | **≈ 0.55–0.85** [INFERENCE] | 6–10 % | No, but these are the *same pages* as C | guest working set |
| **E. Supervisor non-RAM** (control channels, heaps, image) | **0.22** | 2.5 % | Partly | runners + threads |
| PROT_NONE inside all of the above | 0.30 | (included) | yes | processes |
| **Total** | **8.736** | | | |

The exact per-process rows are in 0.2. A–E add up to the census total. A is the remainder after subtracting the exactly attributable B, C and E and the estimated D.

### 0.2 Census facts (verbatim numbers, `230717:5579-5613`)

| Group | Processes | Mapped | Notes |
|---|---|---|---|
| Supervisor 592 | 1 | 1,306,279,936 | largest entry 1,073,741,824 at 0x50000000 (guest RAM), 720 entries, 42,475 resident pages |
| Zygote 593 + pre-forked idle zygote child 853 | 2 | 2 × 134,725,632 | largest entry 109,248,512 at 0x2017B0000 (payload `.data/.bss`) |
| Idle pool runners 595–601, 852 | 8 | 8 × 49,414,144 | 7 were never claimed (LIFO claim, `src/lkl/worker_process.c:942`; pool of 8, `:90`) |
| Active runners | 23 | 7,408,861,184 (6.90 GiB) | only 1.78 GiB resident between them; avg 307 MiB, median ~155 MiB |

Largest active runners (MiB = 2^20):

| Runner | Linux process | Mapped MiB | Entries | Resident MiB | Linux threads at 90 s | Supervisor-private ranges (`private_ranges`) |
|---|---|---|---|---|---|---|
| 797 | snapd | 914.0 | 1136 | 191.9 | 6, plus 3 `CLONE_VM` vfork children by the census (6 by 102 s) | 39 (`230717:6062`) |
| 796 | snap | 714.5 | 416 | 79.0 | 5 | — |
| 819 | (fork child) | 525.7 | 2555 | 392.2 | 1 | — |
| 835 | polkitd | 523.9 | 364 | 218.4 | ~10 | — |
| 801 | udisksd | 480.9 | 1081 | 86.1 | 5 | — |
| 787 | apport | 432.2 | 666 | 150.4 | 1 | 15 (`230717:5955`) |
| 788 | — | 408.1 | 752 | 117.7 | — | — |
| 594 | systemd (PID 1) | 406.1 | 683 | 71.3 | 1 | 12 (`230717:5439`) |
| 849/850/851/848 | short-lived children | 97–116 | 65–107 | 20–30 | 1 | 3–4 (`230717:5815-5892`) |

Thread counts come from `linux_process_ext_user_child` records with `thread:true` for that `native_worker` before line 5613. `private_ranges` counts the translator islands, heap regions and table relocations the supervisor reserved in Linux for that vm (`host/freebsd/worker.c:6344-6357`). It is printed only at worker teardown (`worker.c:2754-2765`).

**The census types `swap` and `default` are not object classes.** The same 1 GiB guest-RAM object is type 1 (default) at 30 s and type 3 (swap) at 90 s. The zygote's resident pages fall from 7,219 to 552 between the two samples. Idle-runner default+swap stays constant while pages move from one to the other. So the PS5 kernel is paging these objects out, which converts DEFAULT objects to SWAP (`agent://RunnerInventory` report; `230717:2856-2888` vs `:5579-5612`). Neither type tells you what the memory is used for.

### 0.3 Constants that set the size (all cited)

**Per runner process, always** (exact; the arithmetic closes to the byte, see 0.4):

| Item | Bytes | Source | Reservation only? |
|---|---|---|---|
| Payload image RW `.data/.bss` inherited from zygote, after slot release | 11,288,576 + 9,879,552 | `runner_trampoline.c:345-367`; census `largest_bytes` 11,288,576 | data; partly resident |
| ↳ disabled alias arena | 8,388,608 | `runner_trampoline.c:354-360` ("Native alias operations are disabled") | **yes** |
| ↳ direct descriptor table, 16384 × 64 B | 1,048,576 | `runner_trampoline.c:366-367`; `translation.h:138,142` | sparse |
| Slot 0 + projection-LWP slot, each 1,179,648 control + 98,304 service stack + 98,304 signal stack | 2 × 1,376,256 | `control_page.h:35-49`; `runner_trampoline.c:345-353,44-46` | control bulk buffers (1 MiB of each slot) are touched lazily |
| Inherited PROT_NONE | 8,388,608 (+131,072 guards) | origin not found in repo code [INFERENCE: libthr/main stack gap] | **yes** |
| `other` (system library segments) | 2,719,744 | identical in every process | — |
| Time page | 16,384 | `runner.c:125` | no |
| Other inherited image/heap | ~14.4 MB | — | — |
| **Idle runner total** | **49,414,144** | `230717:5605` | ~29.7 MB resident at 30 s, 8.5 MB at 90 s |

The idle runner is the zygote image (134,725,632) minus the 63 released idle slots (63 × 1,376,256 = 86,704,128; `runner_trampoline.c:1190-1206`), plus the projection-LWP slot and the time page. This closes exactly (`agent://MemArchReviewOpus.BaselineAccounting`). The zygote's 109 MB RW entry contains the 97,517,568 B of runner NOBITS reservations, which are budgeted at ≤ 96 MiB (`runner_trampoline.c:374-379`). At 30 s that entry was ~94 % resident in the zygote. [INFERENCE] The loader writes the whole `memsz`.

**Per translated thread (translator worker)** (`host/freebsd/translation_worker.c:17-61`; `runner_translator.c:33-50`):

| Item | Mapped | Source | Reservation only? |
|---|---|---|---|
| Code island: a 32 MiB PROT_NONE reservation holding one 16 MiB JIT object mapped twice, RX at +112 KiB and RW alias at +16 MiB+112 KiB | 32 MiB per island | `ISLAND_BYTES` 16 MiB, `ISLAND_RESERVATION_BYTES` 32 MiB (`translation_worker.c:18-19`); double map `runner_trampoline.c:1772-1780` (PS5 `sceKernelJitCreateSharedMemory` + alias), `:1805-1815` | The RW view is a second mapping of the same bytes. Hot space beyond the emit cursor and the 4 MiB cold quarter (`:17`) stay untouched until used |
| Island 0 dispatch table prefix: 8 MiB reserved, 256 KiB live (8192 × 32 B) | 8 MiB in each view | `TABLE_ISLAND_BYTES` (`:40`), `TABLE_INITIAL_SLOTS` (`:39`) | ~7.75 MiB × 2 views |
| Up to 16 islands per worker | ≤ 512 MiB | `MAX_ISLANDS` (`:32`); cap check `:2313-2316` | — |
| Native slot (control + stacks) | 1,376,256 | above | bulk area lazily touched |
| Supervisor-side control channel memfd | 1,179,648 in the supervisor | `control_page.c:733-743` | — |
| Translator heap per thread: 256 KiB stack carved as 512 KiB, entries 256→512 KiB, publication buffer 128→256 KiB, 1 MiB metadata arena, … | ≈ 3 MiB+ of heap | `runner_translator.c:37,1179`; `translation_worker.c:58-61,2680-2682,3593` | power-of-two classes with a 16 B header double every exact power-of-two request (`runner_translator.c:252-357`) |

**Per process, translator heap** (`runner_translator.c:425-520`, `runner_heap_policy.h:6-7`):

- Regions are `MAP_PRIVATE|MAP_ANON` RW, **16 MiB each**, placed top-down below `0xF000000000`.
- A new region is mapped whenever fewer than 8 MiB remain (`RT_HEAP_HEADROOM`, `:34,516-519`). The **previous region's tail is abandoned** (`:494-496`), so each region can strand up to 8 MiB.
- The 64 MiB growth cap is dead code: the caller passes `reserved=0` (`runner_heap_policy.h:11-20`).
- Freed memory goes back to size-class free lists and is **never unmapped before exec** (`runner_translator.c:362-383`). Thread exit unmaps that slot's islands but keeps its heap (`:1433-1490`).

**Per fork**: the child clones the forking thread's islands **byte for byte** into new JIT objects (`runner_trampoline.c:1882-1919`), so every island page becomes resident in the child, and [INFERENCE] in the parent too, because reading an untouched shm page allocates it. The child also inherits all heap regions as copy-on-write. It keeps all of this until exec reimages it (`runner_translator.c:1347-1430`). This explains runner 819: 2,555 entries and 392 MiB resident with a single thread.

**Not a cost:** `code_storage_usage logical_bytes=268,435,456` is a logical cap. In `RUNNER_LOCAL_TRANSLATION=1` builds the supervisor never sizes or maps that memfd (`worker.c:248-252`; `control_page.c:3135-3155`; log `mapped_bytes:0,backing_bytes:0`, `230717:211`).

### 0.4 Attribution per runner

For an active runner:

```
mapped ≈ 49.4 MB idle baseline
       + 1.31 MiB × (threads − 1)                          slots
       + 32 MiB × I                                        islands
       + 16 MiB × H                                        heap regions (×2^k for oversized requests)
       + 4·b per dispatch-table relocation                 (translation_worker.c:3830-3870)
       + guest projection ≈ Linux RSS of the process, rounded up to 16 KiB blocks, plus ghosts
private_ranges ≈ I + H + relocations (+ a small constant)
```

The Linux RSS figures below come from the 512M run's OOM task dump (`20261027T225013Z:5568-5587`), which has the same boot at a similar time (73 s). They are an [INFERENCE] stand-in, because the 1024M run had no OOM dump. Values are in 4 KiB pages: snapd 30,521 (119 MiB), snap 26,078 (102 MiB), udisksd 15,341 (60 MiB), apport 11,872 (46 MiB), journald 9,027 (35 MiB), polkitd 3,733 (15 MiB), cron 2,292 (9 MiB). Across the 19 listed tasks the sum is 619 MiB: 330 MiB anonymous, 289 MiB file. Shared file pages are counted once per process, as runners also do.

Solving the two equations with I + H ≈ `private_ranges` − 1 [INFERENCE]. The small runners 848–851 show that 1 island + 1 heap region correspond to 3 ranges. The guest RSS is borrowed from the other run, so treat these as ±2 islands. Use the last `private_ranges` value printed **before** the census line (5613):

| Runner | Mapped | Baseline + slots | Guest (est.) | Translator remainder | `private_ranges` near 90 s | Solution |
|---|---|---|---|---|---|---|
| snapd 797 | 914 MiB | 47 + 7 | ~119 | ~741 MiB | 29–30 (`230717:5235`); 39 by 102 s (`:6062`) | **I ≈ 16–18 islands (≈ 0.5–0.56 GiB), H ≈ 11–13 heap regions (≈ 0.17–0.2 GiB)** |
| apport 787 | 432 MiB | 47 | ~46 | ~339 MiB | ≤ 15 (`:5955`, after the census) | I ≥ 7, H ≤ 7 |
| systemd 594 | 406 MiB | 47 | ~20 | ~339 MiB | 12 (`:5439`) | I ≈ 10, H ≈ 1 |
| 848–851 | 97–116 MiB | 47 | 2–20 | 48–64 MiB | 3–4 | I = 1, H = 1–2 |

What this shows:

- **A process that runs a single translated instruction costs at least 47 + 32 + 16 ≈ 95 MiB** of mapped space.
- **Every thread adds at least 32 MiB.** Single-threaded systemd and apport still accumulate 7–10 islands. [INFERENCE] The cause is island capacity: island 0 has only ≈ 3.9 MiB of hot space after the 8 MiB table, an island has to lie within 1.75 GiB of the guest code it serves (`ISLAND_REACH`, `:31`), and islands are append-only. `flush_code_storage` keeps them (`translation_worker.c:6323-6420`), and 0230 deliberately over-invalidates translations on every notifier range (`0230` header), which forces retranslation into fresh space.
- **snapd's islands come from its threads and vfork children.** [INFERENCE] snapd has 6 threads, and each one needs its own islands. Each vfork-style `CLONE_VM` child also gets a new slot with its own worker, islands and heap allocations. snapd had 3 such children by the census (pids 271, 284, 308; `230717:4880,5079,5564`) and 6 by 102 s (adding 320, 324, 326). On exec a child's islands are unmapped but its heap stays, and every heap growth strands a tail. `private_ranges` grows 27 → 30 → 39 across these children (`230717:5056,5235,6062`). Islands outweigh heap about 3:1 here.

**Tree-wide**: active runners hold 6.90 GiB. Subtract 23 × 49.4 MB of baseline (1.06 GiB), ≈ 0.04 GiB of extra thread slots, and 0.55–0.85 GiB of guest projections, which leaves **≈ 4.95–5.25 GiB of translator islands and heap**. The solved rows put islands well ahead of heap, roughly 3–4 GiB of islands and 1–2 GiB of heap [INFERENCE]. Active runners have only 1.78 GiB resident, and that figure double counts guest pages that are also resident in the supervisor and island pages copied by fork. So **at least ~5 GiB of what the census counts has never been touched.** The exact split between islands and heap needs the per-entry instrument in §5 stage 0.

### 0.5 Waste ranked, and what can shrink without changing behaviour

| Rank | Item | Est. GiB at 90 s | Shrinks without behaviour change? | Rule status |
|---|---|---|---|---|
| 1 | Island over-reservation: 32 MiB per island per thread, RX+RW views, untouched hot/cold space, 8 MiB table prefix per thread, island growth from retranslation churn, byte-copy of islands into fork children | ≈ 3–4 [INFERENCE] | Island sizing is a pure reservation choice. Cloning islands into a child that will exec is avoidable work | Shrinking island constants is one of the console-crashing commits banned by name (`REPO_RULES.md:406-414`). A *design* change verified off-console is required work (`REPO_RULES.md:416-422`). User decision needed (§5) |
| 2 | Translator heap: 16 MiB regions, abandoned tails, memory never unmapped, power-of-two doubling, inherited on fork | ≈ 1–2 [INFERENCE] | Yes. Not abandoning tails and returning freed regions are policy changes, not size changes | Heap shrinking is also in the banned set; same note |
| 3 | Fixed runner baseline 47.1 MiB × 31 + 2 zygotes | 1.68 | Partly: 8 MiB disabled alias arena, ~11 MB image data, inherited 8 MiB PROT_NONE | Alias guard and pool shrinking are in the banned set |
| 4 | Idle pool: 7 never-claimed runners + duplicate idle zygote child | 0.37 + 0.13 | Yes | Pool shrinking is in the banned set |
| 5 | Guest projections (D) | 0.55–0.85 | No. Eager population is required (D4). They map the *same* pages as C | — |
| 6 | Guest RAM (C) | 1.00 | Only by changing `mem=` | — |

**What does not explain the growth:** ghost slots (4 MB), PROT_NONE projection reserves (only ~28 MiB above the per-runner baseline across all active runners: 0.210 GiB active PROT_NONE minus 23 × 8.13 MiB), and code storage (0 bytes).

**Distance to the requirement:** `REPO_RULES.md:419-422` asks for ~250 processes at about 1 MB of native overhead each, plus proportional guest memory. Today an idle runner is 47 MiB, an active one 95–900 MiB. That is the "100–1000×" gap `PLAN_60S.md:56-58` already records.

### 0.6 Which budget is actually binding (the census is not it)

- **The census sum is not the PS5 budget.**
  - The 12 × 512 MiB PROT_NONE probe failed on the 13th mapping, at 6 GiB (`ps5/README.md:1101-1107`).
  - Yet trees have mapped 7.37 GB (`INTEGRATION_16K.md:1194-1200`) and 9.38 GB (`230717:5613`) without ENOMEM.
  - The 2048M run hit fork ENOMEM at a *lower* census total, 8.508 GB (`20261027T193500Z:4387,5066`), than the 1024M run survived.
  - `sceKernelAvailableFlexibleMemorySize` stays at 8.56 GB in every sample, so it does not track this either (`INTEGRATION_16K.md:1197-1198`).
- **Hypothesis H-budget** [INFERENCE]. The PS5 charges each backing object once, roughly like FreeBSD's swap-reservation accounting:
  - private anonymous or writable mappings, including PROT_NONE `MAP_ANON` reservations, are charged per process and charged again on fork;
  - `MAP_SHARED` views of an existing shm object (guest projections, the JIT RW alias) are not charged again.
  - This explains all four observations above. Under it, raising `mem=` from 1 GiB to 2 GiB spends 1 GiB of budget once, which matches the 2048M run failing earlier.
  - It also means guest projections are close to free, and the budget goes to per-process private memory: heap regions, the image COW, PROT_NONE, and one JIT object per island.
  - Unknowns F2/F3 (`INTEGRATION_16K.md:1476-1487`) and probe U1/P1 (`GUARD_FREE_PLAN_V2.md:113`) exist to settle this. **P1 has never been run, and every sizing decision depends on it.**
- **Common thread across today's failures** [INFERENCE, consistent with H-budget]:
  - 512M fails on the Linux side first: OOM with 455 MB mlocked (`225013:5557`).
  - 1024M passes Linux but the supervisor dies at guest 102.5 s with a near-NULL fault (addr 0xe0020, `230717:6072`). That fits an unchecked native allocation failure; symbolization is pending.
  - 2048M fails native first: two status-9 runner deaths, then zygote fork ENOMEM, and the tree collapses (`193500:5051-5068`).
  - `mem=` only moves which side runs out first. The translator overhead in 0.5 rows 1–4 is what consumes the shared budget.

---

## 1. The model as built (Linux side)

### 1.1 Backing

- **Guest RAM is one POSIX shm object.**
  - `shmem_init`: `shm_open` + `shm_unlink` + `ftruncate(mem=)` (`vendor/lkl/tools/lkl/lib/posix-host.c:909-923`). On PS5, `shm_open` is wrapped to `SHM_ANON` (`ps5/compat/fd_compat.c:117-126`).
  - It is mapped once `MAP_SHARED` at `0x50000000` in the supervisor (`vendor/lkl/arch/lkl/mm/bootmem.c:21-25`; `posix-host.c:1015-1016`; `arch/lkl/Kconfig:89-91`).
  - It is handed to runners as fd 4 (`posix-host.c:926-942`; `zygote_client.c:694-697`; `runner_zygote.c:518-541`).
- **Hosted kernel aliases** (vmalloc) map more 16 KiB granules of the same object in the supervisor (`arch/lkl/mm/mmu_mem.c:69-110`).
- **Linux layout:** 4 KiB pages, FLATMEM, `!SMP`, one zone. `free_area_init` gets only `ZONE_NORMAL` (`bootmem.c:58-59`). Linux 6.12.0, lkl/linux `d0f76a77` (`sources.lock.json:3-4`).
- **The zygote is forked before LKL initialises** (`zygote_client.c:107-143`; `runtime_stage.c:702`), so runners never inherit the RAM mapping. A runner's only RAM mappings are its projections.

### 1.2 From 4 KiB pages to 16 KiB native blocks

- **Quartet.** A quartet is the 16 KiB-aligned VA block with four 4 KiB slots (`arch/lkl/include/asm/ext_user_mm.h:22-23`).
  - Physically, every user allocation is `alloc_pages(GFP_HIGHUSER_MOVABLE|__GFP_ZERO, 2)` followed by `split_page` into four order-0 folios. Each folio has its own rmap, LRU entry and memcg charge.
  - This is done for anonymous memory (`0143`, `0144`, `vendor/lkl/mm/memory.c:3406`), owner blocks (`ext_user/mm.c:930-975`), regular-file page cache and readahead (`0147`/`0216`), and shmem (`0147`).
  - THP is unavailable: the LKL arch does not select `HAVE_ARCH_TRANSPARENT_HUGEPAGE` (`arch/lkl/Kconfig:1-20`).
- **Host classification** (`host/freebsd/projection_model.h:14-51`):
  - DIRECT: all four slots present, slot 0's offset 16 KiB-aligned, offsets contiguous.
  - MIXED: some slot present but not DIRECT.
  - EMPTY: no slot present.
  - A DIRECT block becomes one `MAP` with the union of the slots' R/W, X implying R (`:55-69,250-271`). Anything else becomes `RESERVE`: a PROT_NONE anonymous `MAP_FIXED` (`runner_trampoline.c:2700-2706`).
  - **MIXED is therefore natively inaccessible, and touching it kills the runner.**
- **The kernel's own "direct" check**, used only by 0233, requires four *present PTEs* with `pfn = first+slot` (`ext_user/mm.c:575-622`).
- **Keeping blocks DIRECT** (policies D1–D4, `REPO_RULES.md:313-321`; `GUARD_FREE_PLAN_V2.md:63-77`):
  - **Eager population.** 0187 sets `mm->def_flags |= VM_LOCKED` (`ext_user/mm.c:533`), runs `mlockall(MCL_CURRENT|MCL_FUTURE)` at attach, and populates, rehomes and projects every VMA after mmap, brk, mprotect, mremap, madvise, attach and fork (`0187`; `ext_user/mm.c:1944-1961`).
  - **Main stack.** The main stack VMA is pre-expanded to `RLIMIT_STACK` (`ext_user/mm.c:1893-1938`) but populated lazily through the runner's stack-window call, 2 MiB below RSP at a time (`:2450-2507`). PID 1's stack VMA is 8 MiB (`230717:166`).
  - **Owner blocks and ghosts** (0188a/b, `ext_user/mm.c:94-105`). Each block owner holds one extra reference on all four pages. A slot whose PTE disappears while a sibling stays mapped becomes a **ghost**: still pinned, still projected using the owner's page (`ext_user/mm.c:1464-1475`). The pins are released only when the block has no mapped slot (`:2716-2733`), at `block_retire` (`:1006-1012`) or at `mm_destroy` (`:538-563`). Measured ghost cost is 1.4–4.0 MB tree-wide (`230717:3711,5292`).
  - **Rehome** (`memory.c:5428-5527`). Rehome copies foreign or COW-shared pages into the owner quartet under an `MMU_NOTIFY_CLEAR` range.
  - **Early COW at fork** (0189/0220). Writable private pages are copied into fresh quartets at fork, so no native write ever needs a COW fault.
  - **Shared file quartets.** Writable `MAP_SHARED` file quartets are pinned contiguous page cache (`ext_user/mm.c:735-884`). Writeback keeps them writable (`rmap.c:1039-1043`; `REPO_RULES.md:321`).

### 1.3 Every mm path that changes PTEs, and how it is projected

Every PTE write goes through `__set_ptes → lkl_ext_user_pte_update`, and every clear through `pte_clear → lkl_ext_user_pte_clear` (`arch/lkl/include/asm/pgtable-mmu-3level.h:199-206,394`; `ext_user/mm.c:1512-1630`).

- A frame change or removal queues a 4 KiB UNMAP.
- A raw R/W/X change queues a PROTECT. Since 0204, aging does not revoke.
- **A new present PTE queues nothing.** MAPs are emitted only by `project_mm_range`, `project_fault_page`, reconcile, and populate.
- The Linux queue holds 128 ops and is flushed synchronously (`ext_user/mm.c:42,1303-1393`).
- On the host, `guest_worker_vm_project` diffs the ops against its mirror and emits one native op per changed block (`worker.c:15250-15885`).

**Stopping runners.** The mm's runners are stopped when any of the following holds (`projection_model.h:164-195`; `worker.c:15288-15289,15500`):

- the block is MIXED before or after;
- any slot has X;
- the block goes from DIRECT to non-DIRECT;
- a permission is lost;
- a physical offset changes;
- the batch contains UNMAP or PROTECT.

The stop sets a `pause_pending` flag that translated code and the dispatcher poll. No signal is involved (`control_page.c:1235-1281`; `worker.c:12606-12712`). The stop is per mm: every thread of that process stops, and other processes keep running.

| Linux path | Hook | Native effect | Runners stopped? |
|---|---|---|---|
| Anonymous fault (only for the exec stack setup and rare cases, since population is eager) | `fault_block` → `rebuild_anon_group` → `alloc_anon_quartet` (`memory.c:5229-5241`) | `project_fault_page` MAPs the quartet | no, for an install |
| Eager populate (mmap/brk/mremap/mprotect-upgrade/madvise refill/attach/fork child) | 0187/0188c/0219/0226 | 16 KiB `MAP_SHARED\|MAP_FIXED` per contiguous run | no (install only) |
| COW write fault | `wp_page_copy` → `rebuild_anon_group` (`memory.c:3745-3748`), reuse → `reuse_anon_group` (`:4131`) | CLEAR notifier: OPEN UNMAP, then reconcile MAP | yes |
| Fork | early copy (`memory.c:1026,1133-1135,1262`); page tables always copied (`:1419`); PROTECTION_PAGE notifier only flushes (0179); child populated at attach (0226) | parent unchanged; child gets a full populate | parent no; child not yet running |
| Exec | new mm; 0140 bootstrap; populate at attach | full projection of the new image; runner REIMAGE | n/a |
| munmap / MAP_FIXED over existing | `prepare_unmap` adopts edge blocks (`vma.c:1188-1191`); CLEAR notifier; reconcile | the block either stays DIRECT with ghost slots (re-MAP) or is retired (`RESERVE`); **native UNMAP is never emitted by vm_project** (`worker.c:15729-15736`) | yes |
| mprotect | per-PTE PROTECT; afterwards populate, rehome, project (`mprotect.c:779,892`) | re-MAP with the new union, or `RESERVE` | yes on downgrade |
| madvise DONTNEED/FREE | zap, refill, project (`madvise.c:862,888-940`) | re-MAP of zeroed frames | yes |
| mremap | `mremap_place` copies into destination quartets; shared moves that break colour are rejected (`mremap.c:878-1320`) | old range `RESERVE`, new range MAP | yes |
| Buffered write into a mapped executable file | `invalidate_file_write` (`filemap.c:4161-4168`, 0218) | translation retire, re-MAP | yes |
| Writeback | writable shared PTEs stay writable (`rmap.c:1039-1043`) | none | no |
| Truncate | rmap unmap → notifier (no `find_vma`, 0230) | `RESERVE` | yes |
| **Reclaim (vmscan)** | not hooked; mapped user pages are mlocked, and anonymous memory has no swap device (`Total swap = 0kB`, `225013:5563`) | n/a: user pages cannot be reclaimed | — |
| **Compaction** | 0233 skips folios in a DIRECT quartet (`compaction.c:1134-1155`), detected by an rmap walk using trylock; contention counts as DIRECT (0234); `COMPACT_UNEVICTABLE_DEFAULT=0` (0215; `compaction.c:1942,2110`) | after 0231: per-4K migration PTE → barrier held → `migration_restore` → reconcile | yes, for each migrated PTE |
| **Migration (other sources)** | 0233 makes `migrate_folio_unmap` return -EBUSY for DIRECT (`migrate.c:1268-1272`) | as above | yes |
| **OOM reaper** | skipped for managed mms (0235, `oom_kill.c:520-527`); teardown goes through blockable `exit_mmap` | none until exit | — |
| KSM, THP, khugepaged, userfaultfd, NUMA balancing | off: THP cannot be built; the others are absent from the config fragment (`config/lkl-systemd.config`) | — | — |
| Ghost census | 0236; every 30 s and at first OOM (`ext_user/mm.c:228-300`) | none | no |

---

## 2. The PS5/FreeBSD side

### 2.1 What each path costs natively

**Projection ops** (`runner_trampoline.c:2616-2777`):

| Op | Native call |
|---|---|
| MAP | `mmap(MAP_SHARED\|MAP_FIXED, fd 4, off)`, merged over contiguous runs (`:2652-2689`) |
| RESERVE | `mmap(PROT_NONE, MAP_PRIVATE\|MAP_ANON\|MAP_FIXED)` (`:2700-2706`) |
| UNMAP | `munmap`, only on release or reimage (`worker.c:13557-13630`) |
| PROTECT | `mprotect`; never emitted by `vm_project` |

**Batching and round trips.** Batches hold up to 128 ops and travel through a shared ring with an `_umtx` request/park handshake (`control_page.c:2659-2832`).

- One round trip is ~9 µs (`GUARD_FREE_PLAN_V2.md:138`, citing `INTEGRATION_16K.md:557-558`).
- A revoke batch also needs one pause/acquire per endpoint, one `TRANSLATION_INVALIDATE` round trip per executable range, and a DESCRIPTOR round trip (`worker.c:15530-15675`).

**Volume per event** [INFERENCE from code]:

| Event | Native cost |
|---|---|
| attach / exec / fork child | ≈ 64 block ops per MiB of populated VSZ, in ⌈ops/128⌉ round trips |
| munmap / mprotect / madvise | one stop, then one op per touched block |
| Per-page migration (0231 path) | each of a quartet's four slots runs its own barrier cycle (the trace shows a restore per 4 KiB slot: `20261027T200709Z:4369-4388`), and each cycle re-MAPs or RESERVEs the block. Thousands of compaction migrations therefore become thousands of stop/`MAP_FIXED` cycles on `MAP_SHARED` backing |
| vmmap census | ~9.2 ms per call (`INTEGRATION_16K.md:701-702`) |

### 2.2 Mapped-size accounting

- **Rule.** The fork tree shares a budget of about 6 GiB, charged by mapped size including PROT_NONE (`REPO_RULES.md:419`; probe `ps5/README.md:1101-1107`).
- **Census.** The census sums `KERN_PROC_VMMAP` entries for each process in the tree (`control_page.c:249-346`).
- **Per-runner duplicates.** Every runner is a fork of the payload process (`runner_zygote.c:765`), so each one re-pays:
  - the image's private RW pages: 11.3 MB plus 9.9 MB of arena and descriptor table;
  - the inherited 8 MiB PROT_NONE;
  - its own slots, islands (its own JIT objects) and heap regions.
- **Shared objects mapped more than once:** guest RAM (supervisor plus every runner's projections), and each JIT object (RX plus RW alias). Under H-budget (§0.6) these do not cost budget a second time, but the census counts them every time.
- **Why ~34 processes reach ~8.7 GiB.** Each process costs at least 95 MiB once it translates anything, and each thread adds at least 32 MiB. Long-lived multi-threaded daemons (snapd, snap, polkitd, udisksd) reach 0.5–0.9 GiB each, through per-thread islands, heap that is never returned, and vfork children that get their own workers. Fork children of large processes briefly carry full copies of their parent thread's islands. The supervisor adds `mem=` plus 0.2 GiB. So the total tracks *process and thread count × translator constants*, not guest memory.

### 2.3 Why a native fault is fatal

- PS5 fork children get no signal delivery for synchronous faults: "a native fault is not delivered to any handler, the runner dies, and `wait4` reports status 0" (`INTEGRATION_16K.md:1377-1379`).
- The runner does install SEGV/BUS/ILL/FPE/TRAP handlers that would turn a guest fault into `CPU_FAULT` → `handle_mm_fault` → re-projection (`runner_trampoline.c:1233,4360-4462`; `src/lkl/worker_process.c:3053-3112`; `ext_user/mm.c:3355-3470`). [INFERENCE] That path runs only on non-PS5 FreeBSD hosts.
- **So host tests can pass by silently recovering a fault the console would die on.** Any off-console verification must treat a runner `CPU_FAULT` on a managed page as a test failure.
- The rules forbid relying on BSD faults or signals in any case (`REPO_RULES.md:149-173`; D2).

### 2.4 Known console-hazard patterns

No console loss has an established cause (`agent://MemArchReviewOpus.DocsMemory` report §5). The recorded suspects are:

| Suspect | Source |
|---|---|
| Executable ordinary-SHM alias | `ps5/README.md:1241-1245` |
| ~20 live runners with one stuck unkillable in the kernel; [INFERENCE] kernel memory or mapping exhaustion | `INTEGRATION_16K.md:962-976`; `W0_TRIAGE.md:379` |
| Native runner fork (W1) | `INTEGRATION_16K.md:1914-1946` |
| Foreground fork/kill | `abandoned/FOREGROUND_ZYGOTE_TEST_PLAN.md:3` |
| The banned constant-shrinking and exit-protocol builds | `REPO_RULES.md:406-414` |
| A restored runtime with no log | `PLAN_60S.md:40` |
| Dev guide: ~6 GiB external malloc froze the home screen | `PS5-DEV-GUIDE.md:217-219` |

Today's run `20261027T200709Z` adds one temporal correlation: a per-4 KiB migration reprojection storm began at guest 101.40 s, the log ended at 104.39 s, and the console then refused connections (`200709:4369-…`; `05-processes-after.stderr:1`). [INFERENCE] The common factors in the memory-related losses are operating near the native budget and high-rate churn of `vm_map` entries (`MAP_FIXED` replacement of `MAP_SHARED` backing; runners with 1,000–2,555 entries). The design should minimise both.

---

## 3. Where the two views fundamentally disagree

| # | Mismatch | Linux view | Native view | Failures it explains |
|---|---|---|---|---|
| M1 | **Granularity** | 4 KiB pages, each with its own folio, LRU, rmap, COW and migration | a 16 KiB mapping is all or nothing; a non-contiguous block is PROT_NONE | the MIXED→PROT_NONE→runner death chain; per-4 KiB migration storms |
| M2 | **Physical contiguity** | Linux may migrate any movable page. mlock does not prevent it: since 5.18, "mlock_count … without preventing the migration of mlocked pages", and mlock_count "errs low", so folios still mapped in `VM_LOCKED` VMAs can be munlocked early and become evictable or compactable (`Documentation/mm/unevictable-lru.rst:244-246,327-334,548-549`; `mm/mlock.c:136-143`) | a block is DIRECT only while `pfn[i] = pfn[0]+i` | the compaction migrations of 4 KiB slots into non-contiguous PFNs (`200709:4369-4388`: quartet 0x4ffcc000 went from PFNs 5f9cc–5f9cf to 6d121/6d120/6d10f/6d10e), even with 0215's `compact_unevictable_allowed=0`. Also explains "kcompactd still finds mapped file folios" (`INTEGRATION_16K.md:2273-2296`) |
| M3 | **The quartet is invisible to Linux** | each slot is an independent order-0 MOVABLE page; buddy, pageblock migratetype and compaction scoring do not know four of them belong together | the unit is 16 KiB | order-2 starvation: quartets sit in MOVABLE pageblocks but are de facto unmovable, so anti-fragmentation is defeated. The 512M OOM had `free 7032kB`, all order 0/1 (`225013:5559`), in an order-2 request from fork's early copy (`:5534-5535`). 0233 has to rediscover quartets with an rmap walk per isolated folio |
| M4 | **Residency without faults** | user memory is demand-paged and reclaimable; mlock is advisory and best-effort | every accessible page must be mapped before the guest touches it, and can never be revoked while the guest might touch it | 0187 makes all populated memory mlocked/unevictable: 455 MB of 515 MB at the 512M OOM (`225013:5557`). OOM reaper must be skipped (0235). Reclaim of mapped pages is impossible by construction |
| M5 | **Two budgets** | Linux sees `mem=` RAM and knows nothing about native cost | the fork tree shares one ~6 GiB budget dominated by per-runner private memory | Linux keeps forking, cloning and mmapping until a native `mmap`/fork fails somewhere unrelated: spawn ENOMEM and status-9 deaths at 2048M; [INFERENCE] the supervisor near-NULL SIGSEGV at 1024M |
| M6 | **Shared backing is counted many times** | one page is one page | guest pages are mapped in the supervisor and in every runner; JIT objects are mapped twice | the census overstates true usage; the real charging model (H-budget) is unknown because P1 was never run |
| M7 | **Linux's notion of a stable mapping** | a PTE change is cheap and local | each change can mean stopping a whole process and replacing native entries | migration costs a stop per 4 KiB; the `vm_map` churn is a suspected console hazard |

### Mapping today's failures to the mismatches

| Failure | Cause |
|---|---|
| 512M, ~70–110 s | M3 then M4: order-2 reclaim and compaction start (`225013:4242,4532`), then OOM with mlocked memory (`:5524-5591`) |
| Runner deaths around compaction (`192808:4232-4233`, 512M) | M1 + M2 |
| Console loss after a migration storm (`200709`) | M7 + M2, [INFERENCE] |
| 2048M | M5 (no compaction at all: `agent://MemDiscriminator`) |
| 1024M supervisor SIGSEGV | M5 is plausible, M2/M7 are not excluded: the fault came 23 ms after compaction ended (`230717:6069-6072`) [INFERENCE, pending symbolization] |
| Ghost pins as the OOM cause | refuted at 1024M: ghosts are 1.4–4 MB (`230717:3711,5292`). The 455 MB of mlocked memory is the populated working set (M4), not ghosts |

---

## 4. Design options that accept compaction, migration, reclaim and fragmentation

Common acceptance criterion for every option: **after any Linux mm operation, every block the guest can access is DIRECT before any runner of that mm resumes.** Intermediate states are allowed only while that mm's runners are parked. Linux may migrate, compact and reclaim anything it wants, provided this invariant holds at resume.

### Option A: make the quartet a real order-2 folio (16 KiB anonymous mTHP + page-cache minimum order)

- **Mechanism.** Enable `CONFIG_TRANSPARENT_HUGEPAGE` in LKL by selecting `HAVE_ARCH_TRANSPARENT_HUGEPAGE` and providing the PMD helpers, with PMD-size THP forced off. Enable only `hugepages-16kB` for anonymous memory (`huge_anon_orders_*`, `include/linux/huge_mm.h:169-171,290-310`).
  - Shmem uses order-2 large folios.
  - Regular files use `mapping_set_folio_min_order(mapping, 2)` (`include/linux/pagemap.h:428-432`). This is a no-op without THP (`:412-413,453-454`). ext4 large-folio support is not in 6.12 [INFERENCE], so ext4 keeps the 0147 grouping or needs a backport.
- **Why it is correct under compaction.** Linux treats the 16 KiB unit natively:
  - compaction never isolates a folio whose order is ≥ the target order (`compaction.c:835-851,1067-1074,1244-1248`), so order ≤ 2 compaction leaves quartets alone *by Linux's own rule*;
  - higher-order compaction migrates the folio as a unit into a fresh order-2 folio, so the block goes old-DIRECT → new-DIRECT;
  - on `-ENOMEM`, migration may split a large folio (`migrate.c:1798-1863`). For managed mms that split must be refused (treat it like `nosplit`) or followed by a rehome.
  - Partial munmap leaves a partially mapped large folio for deferred split. Ghost retention must then hold the folio intact; the owner pin does this today.
  - In 6.12, COW of an anonymous large folio copies one page [INFERENCE], so 0144/0189 rebuild and early-copy remain.
- **PS5 ops:** one MAP per migrated quartet, under a single barrier.
- **Memory overhead:** none beyond today.
- **Console risk:** the lowest migration volume (block granularity).
- **Effort: high.** It needs LKL arch THP enablement and an audit of every quartet path (0143/0144/0147/0173/0188/0189/0219/0220) for large-folio semantics (large mapcount, deferred split, memcg). It would replace the hand-made grouped allocators.
- **Supersedes:** 0233/0234 (the generic skip rule replaces the rmap walk), most of 0143/0144/0147/0181, and 0215 (unevictable compaction can be allowed).
- **Risk:** the biggest kernel surface. 0217's unexplained early payload loss shows that changing how order-2 memory is allocated can regress in ways nobody has diagnosed.

### Option B: quartet-atomic migration on today's order-0 quartets (stop–remap–resume per block)

- **Mechanism.**
  1. Mark quartet membership at split time with an O(1) per-page marker, such as an arch page flag (`PG_arch_1` is free on LKL) [INFERENCE: verify the flag is unused] or a per-pageblock tag, instead of 0233's rmap walk.
  2. In `isolate_migratepages_block`:
     - if `cc->order ≤ 2`, skip the whole quartet: moving it cannot create a free order-2 block, which is exactly Linux's large-folio rule;
     - otherwise isolate all four slots together.
  3. Migrate them with a `get_new_folio` that allocates one aligned order-2 run and hands out slot *i* for source slot *i*. If the order-2 destination is unavailable, the quartet stays where it is (`-EAGAIN`). That is correct and costs only compaction progress.
  4. Make the 0231 hold quartet-granular: runners stay parked until all four migration PTEs are restored, then reconcile once and issue one 16 KiB MAP at the new offset.
  5. Treat other migration sources (longterm-pin migration, `migrate_pages`) the same way, or reject them with -EBUSY as 0233 does today.
- **Correctness.** Every live block is either untouched or moved atomically while its mm is parked. Ghost slots move with their quartet, because the owner pin is transferred with it. Read-only file quartets that are not owner-pinned are covered by the membership marker, without depending on mlock state.
- **PS5 ops:** one stop and one `MAP_FIXED` per moved quartet, against four stops and four replacements today. In practice order ≤ 2 compaction moves zero quartets.
- **Memory:** none.
- **Effort: medium**, confined to compaction.c, migrate.c, `ext_user/mm.c` and the 0231 hold.
- **Supersedes:** 0233 and 0234, by revert-and-replace in the same series. Deleting them first would reintroduce the MIXED kills.

### Option C: copy-on-MIXED, i.e. heal after per-page migration

- **Mechanism.** Let Linux migrate single slots. At `migration_restore`, if the block is no longer DIRECT, rehome it (copy the four pages into a new aligned quartet, using the existing `memory.c:5428-5527`) before releasing the barrier.
- **Correct only if the order-2 allocation succeeds.** It is needed exactly when order-2 memory is scarce, and each heal consumes the order-2 block that compaction was trying to create. If it fails, the only correct outcomes are to keep the mm parked or kill it.
- **Use:** as a backstop for rare migration sources only, with a small reserved mempool of order-2 units. Never as the main mechanism.
- **Effort:** low–medium.
- **PS5 ops:** today's four per-slot cycles plus one block MAP.

### Option D: a 16 KiB-only user pool (ZONE_MOVABLE / `movablecore=`), so fragmentation is harmless by construction

- **Mechanism.**
  - Boot LKL with `movablecore=` so that guest user quartets live in `ZONE_MOVABLE`, and kernel order-0 allocations (slab, page tables, bdev buffers, metadata) live in `ZONE_NORMAL`. LKL uses memblock and generic `free_area_init` (`arch/lkl/mm/bootmem.c:49-59`), and `movablecore` parsing is generic (`mm/mm_init.c:226-291,341-447`) [INFERENCE: untested on LKL].
  - Route only quartet allocators to the movable zone, using `GFP_HIGHUSER_MOVABLE` at order 2. Clear `__GFP_MOVABLE` (or use plain `GFP_USER`) for the remaining order-0 movable users that would otherwise land there; audit block-device and non-`S_ISREG` page cache (`0216`).
  - If the user zone receives only order-2 allocations and frees (owner pins release all four slots together, `ext_user/mm.c:2716-2733`), buddy merging keeps every free unit ≥ 16 KiB, and **order-2 allocations succeed whenever the zone has free memory.**
  - Compaction can still run freely in `ZONE_NORMAL`, where there are no projected pages, and in the user zone for higher orders, using B for atomicity.
- **Correctness.** It does not depend on compaction being off. Linux can compact and migrate wherever it wants; B covers the cases where a quartet moves.
  - Longterm pins (`FOLL_LONGTERM`, e.g. io_uring fixed buffers) migrate pages *out* of `ZONE_MOVABLE` with `MR_LONGTERM_PIN`. That path must go through B, or be refused for managed mms. [INFERENCE] The same path is an unexamined hazard today.
- **Memory overhead:** the zone split has to be sized. Too small a kernel zone gives kernel OOM while user memory is free. It needs a `movablecore` value chosen from measured kernel usage, about 15–25 % of `mem=` [INFERENCE].
- **PS5 ops:** near zero migrations.
- **Effort: medium.**
- **Supersedes:** 0233/0234 (combined with B), and the "make order-2 unmovable" idea (0217 stays dead).

### Option E: different backing models (considered and rejected)

| Model | Why rejected |
|---|---|
| Per-object host backing, W1's "host-backed mm" | Rolled back after a console loss. It removed Linux PTE authority (`GUARD_FREE_PLAN_V2.md:18-53`) |
| Changing the guest `PAGE_SHIFT`/`AT_PAGESZ` to 16 KiB | Rejected: the x86-64 ABI and ELFs are 4 KiB-granular (`abandoned/GUARD_FREE_MIXED_PLAN.md:144`; `PAGE_SIZE_PRIOR_ART.md:~160,262`) |
| Android `page_size_compat` | The reverse direction (`PAGE_SIZE_PRIOR_ART.md:93-99`) |
| Native demand faults | Banned and impossible on PS5 fork children (§2.3) |

None of these accepts Linux mm dynamics better than A, B or D within the rules.

### Option F: budget-aware sizing (required with any of A–D)

- **F1. Settle the charging model.** Run P1/U1 (`GUARD_FREE_PLAN_V2.md:113`) once, bounded, stopping at the first ENOMEM. It needs four cases:
  1. N `MAP_SHARED` views of one shm range across 3 runners;
  2. a JIT object with its alias;
  3. private anonymous RW versus PROT_NONE versus `MAP_GUARD`;
  4. a fork of a process holding private anonymous memory.

  P1 ran once (`INTEGRATION_16K.md:1497-1530`): fork failed with 29 × 64 MiB of parent-private `PROT_NONE`, but the failed child and exact charge were not identified; shared and JIT alias cases stopped at their 5 GiB caps without failure. It does **not** establish an exact budget threshold or alias charge.
- **F2. Native budget governor in the supervisor (after the footprint stages).**
  - Calibrate the charged-bytes ledger against the next console census, using stage-0 attribution of private bytes **per runner**, zygote inheritance and observed native failures. Treat shared/JIT/guard charges and the threshold as unknown until measured; do not substitute a hard-coded 6 GiB limit or scan every vmmap on each syscall. Keep explicit supervisor-allocation and in-flight fork headroom.
  - Before Linux commits `fork`, `clone`, `exec`, `mremap` or a growing `mmap`, reserve the charged-byte ticket and pre-claim the required native runner, channels and metadata. Denial returns Linux-visible `-ENOMEM`/`-EAGAIN`; a Linux syscall that fails releases its ticket and pre-claimed resources. The Linux mm remains authoritative for placement and projection.
  - **Fork/clone pre-commit hook (design, not implemented):** At the stopped syscall boundary **before** `lkl_ext_user_stop` (`src/lkl/worker_process.c:3025`), the supervisor would reserve a charge ticket and claim a ready pool runner, or a `CLONE_VM` thread slot/channel, without holding the LKL CPU. An opaque parent ticket checked in `lkl_ext_user_copy_thread` (`0100-ext-user.patch:3661-3695`) would reject unclaimed children before PID publication. A negative Linux result would release the ticket; `lkl_ext_user_lifecycle_started` would transfer it only after native child setup. If setup fails after Linux created a child, its `TASK_NEW` continuation must execute ordinary `do_exit` so the parent observes normal `wait` death, replacing the current signal-based `abort_unpublished_child` (`0100-ext-user.patch:3627-3632`). Neither runner may resume before its mm is fully DIRECT.
  - If native work nevertheless fails **after** Linux commits, never report a successful native resume or force `SIGKILL`. A committed child exits through the normal Linux task-exit path and its parent observes an ordinary child death; for a committed `mremap`, roll back the Linux VMA before returning `-ENOMEM` where possible, otherwise terminate the affected Linux task through that same ordinary exit path. Replace the `force_sig(SIGKILL)` branches in `0187-ext-user-populate-placement.patch:610-650`; every guest-accessible block must be DIRECT before any surviving runner resumes.
  - Audit supervisor allocation NULL returns; the 1024M supervisor fault (`0x2010bd374`) was stale `page->private` in `block_read_full_folio`, fixed by 0237 (`069f7a6e`), not evidence of a NULL allocation. Inject `ENOMEM` at each native fork/mapping/allocation boundary on the host: pre-commit failures must return the ordinary Linux errno, post-commit failures must terminate only the affected Linux task, and neither may crash the supervisor or resume an incomplete mm.
- **F3. `mem=` rule.** `mem ≥ Σ populated accessible VSZ (eager population, D4) + page cache + kernel + compaction headroom`.
  - At 73 s the populated set was ≈ 455 MB mlocked (`225013:5557`), so 512M is structurally too small and 1024M had headroom.
  - Under H-budget each extra GiB of `mem=` costs one GiB of budget, so it has to come out of translator overhead (0.5).
- **F4. Translator and runner footprint.** These are the levers in 0.5 rows 1–4. They are the largest by far and need user rulings (§5), because related constant changes are banned by commit (`REPO_RULES.md:406-414`), while the memory target itself is mandatory (`:416-422`).

### What happens to the existing patches

| Patch | Fate |
|---|---|
| 0187 (`VM_LOCKED` populate) | **Keep.** Residency without faults is fundamental (M4). Stop *relying* on mlock for PFN stability (M2) |
| 0188a/b/c (owners, ghosts) | **Keep.** Ghosts are small. The owner pin must travel with a quartet in B |
| 0215 (`COMPACT_UNEVICTABLE_DEFAULT=0`) | Keep until B lands. Then it can return to 1, because compaction becomes quartet-safe |
| 0217 | Stays removed |
| 0230 | Keep the no-`find_vma` part. Measure the island-growth cost of always-on `EXEC_CONTENT` |
| 0231 | Keep the barrier; make it quartet-granular (B) |
| 0232 | Remove after B is verified (diagnostic only) |
| 0233/0234 | **Replace, do not simply remove.** Their rule ("don't isolate a live DIRECT quartet for order-2 compaction") is correct and is Linux's own large-folio rule, but the rmap-walk and trylock implementation is costly and heuristic (contention counts as DIRECT). Their coverage also has a hole: blocks whose fourth slot is a ghost fail the four-present-PTE test (`ext_user/mm.c:588-619`). Replace them with B's O(1) membership marker plus atomic moves for higher orders. Removing them without a replacement brings back the MIXED kills |
| 0235 (OOM reaper skip) | **Keep.** The reaper cannot stop runners |
| 0236 (ghost census) | Keep |

---

## 5. Recommendation and staged plan

**Direction.**

1. Treat the native budget as the first-order problem (§0). It is consumed by translator and runner overhead and is invisible to Linux.
2. Make quartets first-class 16 KiB units that Linux's own machinery can move or skip correctly: **D (16 KiB user pool) + B (quartet-atomic migration)**, keeping C as a reserved-pool backstop.
3. Treat A (real order-2 folios) as the long-term convergence once LKL can build THP.

This stops fighting compaction. Linux keeps compaction, migration, reclaim of unmapped cache and OOM. The two systems agree on the 16 KiB unit, and every native change happens while the mm is parked.

**User decisions needed.**

- **U-1.** May runner, island and heap *policy* change (not the banned commits) to reach `REPO_RULES.md:420`? The required levers are those in 0.5 rows 1–4. The banned commits shrank the same structures, and their console crashes were never root-caused.
- **U-2.** Does "no translation cache work of any kind" (`PLAN_60S.md:74`) also forbid threads of one process sharing one island set? Per-thread islands are the largest single item.
- **U-3.** Authorise one bounded P1 console probe.

| Stage | Work | Verification (off-console first) | Console |
|---|---|---|---|
| 0. Exact accounting | Extend `freebsd_native_memory_census` to emit per-entry attribution for the top N runners: island RX/RW, heap region, table relocation, slot, image, projection (from the mirror), RESERVE, unknown. The runner already knows its ranges (`runner_translator.c:1502-1504`; `worker.c` private ranges) | Host test boots BusyBox in the FreeBSD VM and asserts attributed bytes = census bytes per process. Re-derive §0.4 from a host Ubuntu boot | none |
| 1. Budget model | P1/U1 probe as in F1 | review against `INTEGRATION_16K.md:1474-1488` | **one bounded probe run** (U-3) |
| 2. Governor + failure handling | F2: charged-bytes ledger, Linux-visible ENOMEM/EAGAIN, supervisor NULL audit; symbolize `0x2010bd374` | host fault-injection test: force native `mmap`/fork ENOMEM at every call site; assert guest-visible ENOMEM and no supervisor crash | none |
| 3. Footprint (after U-1/U-2) | Policy changes for islands, heap, pool and image per 0.5 | host Ubuntu boot in the FreeBSD VM: the stage-0 accounting must show ≤ target per runner; existing translator host tests | none |
| 4. Quartet-correct mm | D (`movablecore`, GFP routing audit) + B (membership marker, atomic quartet migration, quartet-granular 0231 hold); revert 0233/0234 in the same series | (a) LKL-only fragmentation test: interleave order-0 kernel allocations with quartet churn; assert order-2 user allocations never fail while the zone is above watermarks. (b) Extend `probe-ext-user-compaction` (`README.md:681-690`) and `tests/lkl_compaction_native_host.py` with forced high-order compaction and longterm-pin migration; assert 0 MIXED blocks at every resume (the `reconcile_check` oracle, `GUARD_FREE_PLAN_V2.md:89`) and identical bytes. (c) Run with runner fault recovery disabled, so any `CPU_FAULT` on a managed page fails the test (§2.3) | none |
| 5. Sizing | F3: choose `mem=` and `movablecore` from stage-0/4 measurements; LKL `MIXED_CENSUS` on | host Ubuntu run reaches `multi-user.target` with census ≤ budget minus headroom | **one Ubuntu run** with census and mixed census on |
| 6. Convergence (optional) | A: LKL THP for 16 KiB mTHP; retire the hand-made grouped allocators | the stage-4 suite unchanged | one run |

**Open questions, ordered by value.**

1. Why did `compact_unevictable_allowed=0` not protect the migrated quartets in `200709`? Candidate causes [INFERENCE]: mlock_count erring low on shared file folios (`unevictable-lru.rst:327-334`); folios in the mlock batch before drain; an exec stack VMA populated before `VM_LOCKED` applied. A host LKL test that logs folio flags at migration would settle it. Under B/D the answer no longer matters for correctness.
2. The charging model (P1).
3. Symbolization of the 1024M supervisor fault.
4. Island counts per thread: confirm with stage 0 whether retranslation churn (0230) drives island growth.
