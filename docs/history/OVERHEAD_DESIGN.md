# Native overhead design: under 250 MB for an Ubuntu boot

**Status:** approval-free slices O0–O9 landed in atomic runtime commit `ead30cb9` (2026-10-28); the LKL O9 patch series landed separately as `1458284d`. Both PS5 SDK translation modes, full normal and `--hotpath-ubuntu` stage builds, C2 image closure, all 31 `probe-*-host` targets and all 54 `tests/*.py` host fixtures passed. **No integrated PS5 Ubuntu boot or overhead threshold is qualified:** F requires a separately user-approved console run; this integration performed no console action.

**Requirement (user):** the native memory our layer adds is summed over every process in the payload's tree for the whole Ubuntu boot. That layer is the supervisor, the zygote and all runners. The sum must stay below **250 MB** on top of what Linux and its apps would normally take. No process may carry a large duplicated block.

**Rules obeyed** (`REPO_RULES.md`):
- The zygote route is fixed (`:91-121`).
- Nothing forks while any shm or JIT object is mapped (`:429`).
- No new native operation runs on the console without the user's explicit approval. Each one is listed in §6 (`:430`).
- The supervisor may ptrace runners (`:175-181`, `PTRACE_FAULT_PLAN.md`).
- There are no software guards and no emulation (`:870-878`).
- Translation covers only syscalls and the 16 KiB to 4 KiB page mismatch (`:123-147`).
- The guest gets most of the ~6 GB. Guest RAM is never shrunk to make room for runtime (`:427`).

**Inputs:**
- `MEMORY_ACCOUNTING.md`: the 074948Z census, accounted to the byte.
- `PTRACE_FAULT_PLAN.md`, `FOOTPRINT_DESIGN.md`, `NATIVE_OWNERSHIP_DESIGN.md` and `MEMORY_ARCHITECTURE_REVIEW.md`.
- The InheritDrop, SupervisorFootprint, IslandFootprint and HeapFootprint results.
- Integrated source at `ead30cb9`, plus the artifacts cited inline.

All byte figures are exact integers. **MB = 10^6 B** and **MiB = 2^20 B**.

---

## 1. Metric

### 1.1 Definition

The PS5 charges every native mapping its full mapped length, once per view. This is measured (N2, N2b, N2c; `MEMORY_ACCOUNTING.md:7-18`). The census `bytes` field (Σ `kve_end − kve_start` over every vmmap entry) therefore **is** the charge.

For one census `c` of the tree (supervisor `s`, zygote `z`, runners `r`):

```
T   = Σ_p bytes_p                         native charge of the whole tree
G   = bytes of the supervisor's single guest-RAM view (PAGE_ALIGN(mem=))
P_r = runner r's DIRECT guest-projection view bytes
U_r = runner r's DIRECT blocks that this runner has natively touched
      since they were mapped, in 16 KiB units (see below)

baseline B = G + Σ_r min(U_r, P_r)
overhead O = T − B
           = (bytes_s − G) + bytes_z + Σ_r (bytes_r − P_r) + Σ_r (P_r − U_r)
```

- **What counts as "what Linux and apps normally take":**
  - **Guest RAM, counted once (`G`).** The Linux kernel, page cache, slab and every frame of every process live inside it.
  - **For each runner, the native views of the guest blocks it actually uses (`U_r`).**
  - A native process cannot touch memory it has not mapped. Under the per-view charge, one view per used block per process is the native counterpart of Linux's per-process page-table entries. No layer can do with less.
  - The UML prior art pays the same cost: one physmem view per present page in every process (§4).
- **Everything else is overhead:**
  - every supervisor byte except `G`;
  - the whole zygote;
  - every non-projection runner byte: image, libc, stacks, channels, descriptors, islands, heap, dispatch and decoder tables;
  - projection views that were mapped but never natively touched (eager population, prefetch, LKL-initiated maps);
  - PROT_NONE projection holes;
  - any per-process duplication of runtime state.
- **Touched (`U_r`) is defined at the host's 16 KiB block granularity:**
  - A DIRECT block counts as touched when its current mapping was created in response to a native access by this runner. That access is either:
    - a fault stop (M9); or
    - a translator source read that requested the block before reading it (M9, "translator reads").
  - Blocks mapped for any other reason count as **not** touched, for example:
    - eager population, VM_LOCKED population or early COW;
    - fork-child population;
    - ghost pinning;
    - bootstrap projection.
  - The 4 KiB-strict variant is reported as an extra figure: decision D1, §6.2.
- **Eager population cannot earn a baseline.** The historical 074948Z eager build had no native-touch evidence, so `U_r = 0` and every eager projection byte was overhead. At census 7 that gives 10,757,013,504 − 2,147,483,648 = **8,609,529,856 B** (`MEMORY_ACCOUNTING.md:37-53`). The figure is exact as `T − G`, independent of runner metadata. Census 7 is nonetheless **invalid** under §1.2, because pid 6051 has `metadata_complete:false` (`tests/census_overhead_metric_host.py`). The target requires fault-driven projection (M9); it is not yet measured on a complete Ubuntu boot.

### 1.2 Census fields

**Emitted fields** (`host/freebsd/control_page.c`, `host/freebsd/worker.c`, `host/freebsd/memory_attribution.h`; slice O0):

| quantity | emitted source |
|---|---|
| `T` | `native_memory_census_total.bytes`, summed from the per-pid `native_memory_census.bytes` records |
| `G` | supervisor `native_memory_attribution.guest_ram`; never the runner `guest_projection` source |
| `P_r` | runner `native_memory_attribution.guest_projection`, checked against the DIRECT-block mirror |
| `U_r` | `native_memory_runner.projection_touched_bytes`, cleared on native UNMAP |
| `O`, `O4k` | `native_memory_census_total.overhead_bytes` and `overhead_4k_bytes` (`O` plus DIRECT quartet-fill bytes) |

The per-runner mirror also publishes untouched projection bytes by cause (`eager`, `prefetch`, `lkl_initiated`, `ghost`) and the 4 KiB quartet fill. A native fault or translator source read marks its 16 KiB DIRECT block touched; other mapping causes do not earn baseline. The numbered `native_memory_census_begin`/record/total envelope carries expected record and vmmap-entry counts so a dropped collector line invalidates the census.

The census reports emitted island bytes, RX and RW mapped bytes **from vmmap classification**, heap, private dispatch table, descriptor capacity, decoder leases, control bulk, translator/service/signal/main stack high-water, and island alias/patch activity. Private link-slot pages are a distinct `island_link_slots` source, not RX or JIT aliases. It also reports live supervisor channels, bulk and VM-table bytes, supervisor native-thread census, runner counts and slot high-water. `native_memory_entry` dumps every vmmap entry at the overhead peak and runtime stop; all censuses retain the top-entry summary. Other triggers include 10 s periodic and each new runner high-water multiple of eight.

**Census validity.** A census is valid only if:
- `processes == 2 + expected_workers` and every expected pid has a record. The member list is the union of the ppid walk and the supervisor worker list, because tracing may reparent a runner;
- no `native_memory_census_failed` record was emitted and the numbered envelope and vmmap-entry counts are complete;
- every runner has `metadata_complete:true` and DIRECT projection bytes agree with the mirror;
- `guest_ram_bytes == PAGE_ALIGN(mem=)`.

**Acceptance:** `max(overhead_bytes) < 250,000,000` over **every valid census** of the run. Require a valid runner-highwater census and a valid `runtime_stop` census, with no invalid census inside the measurement window. `runtime_stop` closes the window even on a failed runtime; **it does not establish Ubuntu boot completion**. The separate `scripts/run-ubuntu-pid1-acceptance.py` boot milestones must pass before this overhead result can qualify an Ubuntu boot.

---

## 2. Budget

### 2.1 Assumptions

**Process counts.**
- **Conservative (headline):** 50 active runners at 3.5 guest-thread slot high-water each. Measured: 153 slots / 46 runners = 3.33. On top of that, the idle pool sits at its ceiling of 8 (`src/lkl/worker_pool_policy.h:7-9`). That is 60 processes.
- **Observed boot-peak shape:** 44 active + 2 idle + supervisor + zygote = 48 processes (census 7).

**Mean executed-code emission per process (`E̅`).** `E̅` = 409,600 B, and translator heap metadata is ≤ 1 byte per emitted byte (`k ≤ 1`). These are targets of mechanism M5, not measurements.
- The only measured **Ubuntu** points are four processes in `artifacts/ps5/20261028T060730Z-ubuntu-init`: they emitted 5,127,713 / 5,180,913 B live island code each, with 28,966,912 / 30,031,872 B heap. That is ~4.4 heap bytes per code byte under the historical whole-page eager translation. O5 host fixture measurements (§M5) are not a substitute for a fresh Ubuntu `E̅`.
- Sensitivity:
  - every +102,400 B of `E̅` adds 10,240,000 B at 50 runners;
  - under the conservative **hotpath** linked-image model below, the largest integer `E̅` leaving `O < 250,000,000 B` at `k = 1` is **509,180 B**: 409,600 + ⌊(9,958,016 − 1)/100⌋;
  - `k = 2` alone exceeds the budget.

### 2.2 Per active runner

"Current" is the census-7 mean (`MEMORY_ACCOUNTING.md` §1a-§3; the row sum is 180,673,844, against a measured mean of 180,673,848). "Target" is the conservative **hotpath linked-image** model per runner; the ×50 column is the headline case. The normal production stage is 32,768 B less per mapped process view (§2.3).

| # | category | current B | target B | ×50 target | mechanism | owner files |
|---|---|---:|---:|---:|---|---|
| R1 | runner image: C2-closed runner-only 376,832 B + shared decoder code/data 114,688 B + raw-syscall page 16,384 B | 20,627,456 | 507,904 | 25,395,200 | M1 | `ps5/payload.ld`, `ps5/build-console-stages.sh`, `scripts/check-runner-image-closure.py`, `runner_zygote.c` |
| R2 | main-thread stack | 2,097,152 | 65,536 | 3,276,800 | M1 | `runner_zygote.c` |
| R3 | system modules (file-backed) + kernel shared page | 2,719,744 | 16,384 | 819,200 | M1 (A2, A3) | `runner_zygote.c`, `runner_trampoline.c:250-312` |
| R4 | module .bss, libc chunk, `0x8ff800000` RW head, RO top page | 2,342,912 | 16,384 | 819,200 | M1 | `runner_zygote.c` |
| R5 | inherited PROT_NONE tail + main-stack guard | 8,388,608 | 0 | 0 | M1 | `runner_zygote.c` |
| R6 | Linux time page | 16,384 | 16,384 | 819,200 | unchanged | `runner.c:125-127` |
| R7 | fault-rendezvous stack (new) | 0 | 16,384 | 819,200 | M9 | `runner_trampoline.c` |
| R8 | process channel (projection ring/mirror/code ranges + 64 KiB bulk) + projection-LWP stacks | 327,680 | 245,760 | 12,288,000 | M2 | `control_page.h:31-47,726-824`, `control_page.c:935-982,1744-1774`, `runner_trampoline.c` |
| R9 | guest-thread slots: 16 KiB channel + 16 KiB service + 32 KiB signal (O1 final, SliceO1O2), 3.5 high-water | 4,577,547 | 229,376 | 11,468,800 | M2 | same + `runner_trampoline.c:44-46,379-397` (map_thread_stack, slot activation) |
| R10 | descriptor table | 1,002,982 | 98,304 | 4,915,200 | M3 | `runner_trampoline.c` (descriptor_reservation, DESCRIPTOR/REIMAGE), `translation.h:142` |
| R11 | JIT islands and private link-slot pages | 63,174,567 | 802,816 | 40,140,800 | M4 (console-qualified 256 KiB JIT) | `translation_worker.c`, `runner_trampoline.c` (local_code_map), `translation_emit.c`, `translation_dispatch.S` |
| R12 | dispatch table | 3,272,882 | 131,072 | 6,553,600 | M4 | `translation_worker.c` (grow_dispatch_table, resize_dispatch_storage), `runner_translator.c` (rt_preflight_table) |
| R13 | translator heap | 38,322,176 | 974,848 | 48,742,400 | M5 | `translation_worker.c:60,79,325-342,5899-6080`, `runner_translator.c` (RT_STACK_BYTES, caches), `runner_heap_window.h` |
| R14 | PROT_NONE projection extras | 544,590 | 0 | 0 | landed (RESERVE→munmap) | `runner_trampoline.c` RESERVE path |
| R15 | projection mapped but not natively touched | 32,156,093 | 65,536 | 3,276,800 | M9 | `worker.c` projection paths, `patches/lkl/0187,0188a-c,0189,0226` |
| R16 | unlabelled worker bytes (pid 6051 share) | 1,103,071 | 0 | 0 | O0 census fix | `control_page.c`, `worker.c` |
| | **per active runner** | **180,673,844** | **3,186,688** | **159,334,400** | | |

How the targets are derived:
- **R1** = exact C2 mode-1 retained runner groups 491,520 B (runner-only 376,832 B + shared decoder code/data 114,688 B) plus the measured raw-syscall page 16,384 B; the 2,195,456 B Capstone decoder tables are leased separately (M6).
- **R9 / R13** use a 48 KiB packed per-thread translator extent.
- **R11** = `E̅` + 262,144 chunk rounding (two reach clusters, half a 256 KiB chunk each) + 2 × 16 KiB dispatchers + a mean 65,536 tail RW alias + two 16 KiB **private** link-slot pages. The extra 32,768 B is charged per active runner, not to the image or idle pool.
- **R13** = 393,216 fixed + 3.5 × 49,152 per thread + `k·E̅`.

### 2.3 Tree totals

| component | current B (census 7 or fit at 50 runners) | target B, headline (50 active + 8 idle) | target B, observed shape (44 + 2) | mechanism |
|---|---:|---:|---:|---|
| active runners | 9,033,692,400 (50 × 180,673,848) | 159,334,400 | 140,214,272 | §2.2 |
| idle pool runners (each: R1-R8 + one slot = 950,272; now 37,896,192) | 303,169,536 (8 idle) | 7,602,176 | 1,900,544 | M1, M2, M8 |
| zygote (retained image + raw-syscall page + 64 KiB stack + kernel/shared/RO pages + service text + 131,072 reap array; now 37,355,520) | 37,355,520 | 753,664 | 753,664 | M1 |
| supervisor non-guest (rows S1-S10 below) | 290,900,795 (fit) / 261,177,344 (measured at 46) | 62,521,344 | 59,719,680 | M7 |
| decoder-table leases (≤ 4 concurrent × 2,195,456, the measured read-only table) | — (inside R1) | 8,781,824 | 8,781,824 | M6 |
| census transient buffers | — | 1,048,576 | 1,048,576 | O0 |
| **total overhead `O`** | **9,665,118,251** projected (8,609,529,856 at invalid census 7; exact `T − G`) | **240,041,984** | **212,418,560** | |
| **headroom to 250,000,000** | | **9,958,016 (4.0 %)** | **37,581,440 (15.0 %)** | |

The headline retains the larger `--hotpath-ubuntu` C2-closed linked-image charge (runner group 491,520 B). The **normal production Ubuntu stage** built from the same runtime commit has a smaller exact C2 runner group, **458,752 B = 344,064 runner-only + 114,688 shared decoder code/data**. Subtracting 32,768 B from each of the 60 modeled runner/zygote/supervisor views yields **238,075,904 B** and **11,924,096 B headroom** for 50 active + 8 idle; the 48-process observed shape yields **210,845,696 B** and **39,154,304 B headroom**. Normal-stage active/idle/zygote/supervisor modeled charges are **3,153,920 / 917,504 / 720,896 / 62,488,576 B**, respectively. These are off-console modeled budgets, **not measured PS5 runtime charges**; `E̅` and actual worker counts remain subject to F. The normal-stage `k=1` integer `E̅` upper bound is **528,840 B**.

### 2.4 Supervisor

| # | category | current B | target B | mechanism | owner files |
|---|---|---:|---:|---|---|
| S1 | linked PT_LOAD image excluding separately counted retained decoder (S10) | 21,807,104 (historical census-7 mapped image; normal linked pretrim 21,807,104, hotpath linked pretrim 21,872,640) | 16,564,224 hotpath; 16,531,456 normal | M7: release `zygote_only` 1,179,648 + whole `.rela.dyn` pages 1,425,408 + C2-proven runner-only 376,832 hotpath / 344,064 normal + service text 16,384 = **2,998,272 / 2,965,504 B** after zygote birth; retain shared decoder 2,310,144 B in S10 (off-console linked-ELF projection, A1 PS5 qualification pending) | `host/freebsd/zygote_client.c`, `ps5/payload.ld` |
| S2 | system modules + shared page | 3,211,264 | 3,211,264 | kept: the supervisor uses libc/libkernel | — |
| S3 | main stack + module .bss + small pieces | 4,440,064 | 4,440,064 | kept | — |
| S4 | libc PROT_NONE reserve (live malloc arena, carved from the bottom, `MEMORY_ACCOUNTING.md:146`) | 8,388,608 | 8,388,608 | kept | — |
| S5 | libc base heap, LKL host-thread stacks, other fixed | ≈ 0 beyond S1-S4 by fit intercept | 4,194,304 allowance | O0 per-entry dump pins it | `posix-host.c:375,676`, `fiber.c` |
| S6 | per runner (fit 1,391,904 ≈ 131,072 control view + 1,114,112 descriptor cache (`worker.c:12899-12920`) + 65,536 `kernel_driver` stack + ~1 KiB [INFERENCE]) × 50 | 69,595,200 | 17,203,200 (344,064 each: 131,072 view + 131,072 descriptor cache + 65,536 stack + 16,384 VM/tracer state) | M3, M7 | `worker.c`, `src/lkl/worker_process.c:3955`, `control_page.c` |
| S7 | per thread slot (fit 1,056,453 ≈ 1 MiB bulk view, now lazy after a0867f02) × 175 | 184,879,275 | 2,867,200 (16,384 each) | M2 | `control_page.c:935-982` |
| S8 | bulk views in flight (64 KiB per concurrently copying runner, worst case all 50) | in S7 | 3,276,800 | M2 | `control_page.c:1744-1885` |
| S9 | ptrace tracer thread | 0 | 65,536 | M9 | new supervisor tracer |
| S10 | retained shared decoder code/data 114,688 B + Capstone tables 2,195,456 B; supervisor `elf_loader` and `procfs` still decode | in S1 | 2,310,144 | M7 | `x86_decoder.c`, `elf_loader.c`, `payload.ld` |
| | **supervisor non-guest** | **290,900,795** | **62,521,344** | | |

**Fallback costs.** With the conservative hotpath 9,958,016 B headroom, reverting to 512 KiB JIT chunks or 64 KiB service/signal stacks exceeds the budget alone. The 100 KiB higher-emission case also exceeds it (by 281,984 B), so off-console block-install fixture emission is not evidence of an Ubuntu `E̅`.

| fallback | extra cost |
|---|---:|
| service/signal stacks both stay 64 KiB (+81,920 per slot × 183 slots: 175 active + 8 idle) | 14,991,360 |
| 512 KiB JIT chunks | 13,107,200 |
| supervisor runner-only C2 release fails (shared decoder retained regardless) | 376,832 |
| `E̅` 100 KiB above target | 10,240,000 |

**Reserve levers** if O0 numbers come in high:
- 64 KiB JIT chunks (A4b): −9,830,400;
- decoder lease cap 2: −4,390,912;
- runner-side lazy bulk: −3,801,088;
- record/page-image caches 0: −3,276,800.

---

## 3. Mechanisms

Proven native operations are those of `REPO_RULES.md:430`:
- private anonymous mmap, munmap and mprotect (N2; NOBITS releases at `runtime_stage.c:728` and `runner_zygote.c:785-791`);
- MAP_FIXED into owned ranges (slot activation, JIT views, projection);
- shm and JIT create and map without fork (N3, G-JIT 496 KiB-16 MiB, N2c);
- native threads (N3; 186 creates and 185 exits in 074948Z);
- the pre-init zygote fork.

Also routine in production: raw syscalls through `runner_trampoline_syscall6` for munmap, close, pread, thr_exit, exit, clock_gettime, getrusage and sysarch (`runner_trampoline.c:54,93,456-475,555-562,679-687,1693-1768`), and SCM_RIGHTS fd passing to runners (backing, control, code and time fds, `runner_zygote.h:25-30`). Anything else is an approval item (§6).

### M1. Compact zygote and runner: no inherited supervisor image, libc or 8 MiB tail

**What the child keeps.** The zygote trims itself **once**, single-threaded, before its first fork and before any shm or JIT object exists. Children inherit only what survives the trim, so fork duplicates only those private charges:

| kept | bytes |
|---|---:|
| the exact C2 runner groups: runner-only 376,832 B + shared decoder code/data 114,688 B | 491,520 |
| the shared raw-syscall page (measured, SliceO7O8) | 16,384 |
| the top 64 KiB window of the main stack | 65,536 |
| the kernel shared page (sigcode/timekeeping, type 5 RX) | 16,384 |
| the read-only page near the top of user VA (origin unknown, kept rather than released blind) | 16,384 |
| zygote service text, retained only until child handoff | 16,384 |
| zygote only: the 131,072 B reap array | 131,072 |

The retained **hotpath** zygote image is **753,664 B** including the reap array; inherited runner-only image and adjacent fixed pages total **606,208 B**. The 44-entry historical template replay and **45-entry split-tail replay** remove 48,447,488 B of 49,201,152 B while preserving the actual split native main-stack top. The later standalone `qual-trim` PS5 vmmap shows `0x8ff800000–0x900000000` as **two 16 KiB RW entries plus a PROT_NONE remainder** (`artifacts/ps5/20261028T195817Z-qual-trim/04-payload-log.stdout`); the source-executing host fixture proves all three unkept entries are released, 32,768 B RW plus 8,355,840 B PROT_NONE reservation. The standalone probe confirms removal of its executable page, libc heap and 23 high module mappings while raw sigaction/getpid/sysctl/write still work; it does **not** qualify the integrated zygote or its modeled 753,664 B.

The zygote unmaps everything else:
- released image ranges (LKL, supervisor, launcher, Capstone tables, `.rela.dyn`);
- every system-module mapping (text, data and `.bss`);
- the libc heap chunk;
- the 16 KiB RW head and the 8 MiB PROT_NONE tail of `0x8ff800000`;
- the stack below the window;
- the 1 MiB vmmap buffer, after use.

The predicate is exact: release every entry not in the KEEP set. The KEEP set is proven sufficient by the closure gate below. This is release by proof, not blind release: no user-mode code outside KEEP can run after the trim.

This is `FOOTPRINT_DESIGN.md` §D7c (S8) with two changes:
- it also releases the system libraries and the 8 MiB tail, which §D7c and §D8 deliberately kept;
- it makes the post-trim code freestanding, which removes the reason they were kept.

InheritDrop kept the libc heap and the tail only because the SDK libkernel stubs are opaque: nothing could show that libkernel calls made after birth avoid those regions (`ps5/README.md:2763-2765`). After this change, no libkernel or libc code runs in the zygote or the runner after the trim, so no such call exists.

**How runner code and data get there.** By fork inheritance of the retained linker groups:
- The payload keeps its 3 PT_LOADs and the elfldr layout; groups are 16 KiB-aligned input-section ranges inside them.
- A child-local JIT copy of the runner image was considered and rejected. Its RX view costs the same per-view charge as inherited private pages, plus an alias view while it is filled. It also needs a JIT create in every child.
- PS5 forbids anonymous W→X (`runner_zygote.c:414-419`), so there is no third option.

**How libkernel calls are avoided.** Every zygote and runner call after the trim goes through `runner_trampoline_syscall6`:
- fork in the zygote;
- socketpair, sendmsg, recvmsg, poll, wait4, kill, sysctl, getpid and fstat;
- sigaction, sigaltstack and sigprocmask;
- thr_new;
- the two JIT entry points that are resolved by `dlsym` today (`runner_trampoline.c:270-312`).

The kernel operations themselves are proven through libkernel; the raw path is approval item **A2**. Supporting changes:
- `receive_start` and the serve loop stop using malloc/calloc and use static buffers.
- Pure helpers (`memcpy`, `memset` …) come from the runner group, not libc PLT imports.
- `tests/runner_freestanding_symbols_host.py` already rejects malloc/dlsym/mmap imports in the post-birth objects (`:45-50`). It is extended to the zygote objects, to **zero** PLT/GOT imports, and to no `__error`/TLS use.
- Signal return uses the kernel sigcode in the kept shared page [INFERENCE: FreeBSD `sv_shared_page` sigcode; the PS5 shared page is present in every runner, `MEMORY_ACCOUNTING.md:73`].

**Native operations used:**
- munmap of private anonymous ranges (proven);
- munmap of the RWX image text and loader-only ranges (**A1**: same class, never run on executable pages);
- munmap of module mappings above 4 GiB (**A3**). There is a precedent: `release_low_inherited_mappings` already unmaps every inherited entry below 4 GiB in every Ubuntu run (`runner_zygote.c:746-773`), including 491,520 B of type-"other" entries (`MEMORY_ACCOUNTING.md:139`).

**Prior art.** UML's userspace trampoline (§4) does the same thing: it clones from the kernel process and then unmaps `[0, TASK_SIZE)`, keeping only the stub pages.

### M2. Right-sized channels, stacks and bulk per slot

**Split `runner_control_page`** (`control_page.h:726-824`) into two parts.

The **per-process** part lives once in the process channel, the existing projection channel's memfd:
- `code_ranges` and `code_writable_aliases`: 2 × 512 × 8 B;
- the projection ring (128 × 40 B) and the mirror (1024 entries);
- the projection sequence fields;
- **one** 64 KiB bulk bounce region.

Process-channel sizes:

| | bytes |
|---|---:|
| runner view | 196,608 |
| supervisor view: fixed prefix only (bulk mapped per transaction, as a0867f02 does now) | 131,072 |

The **per-thread** channel is one 16 KiB page holding:
- state, cpu, event, fault, reply, latency, profile;
- the 16 copy-slot descriptors with their 64 B inline data;
- xstate.

That requires `RUNNER_CONTROL_XSAVE_MAX_SIZE` (16,384 today, `control_page.h:518`) to be the CPUID-reported XSAVE size, capped at 4,096. A static assert keeps `sizeof(per-thread) ≤ 16,384`. The per-thread bulk tail of 16 × 65,536 (`control_page.h:39-47`) is deleted. Copies that use bulk are serialized per runner on the single region. The O0 counter `bulk_mapped_bytes` and the copy counts justify this; the fallback is a 2-region bulk.

**Stacks.** Main's 2026-10-28 decision (option a) replaces the `NATIVE_OWNERSHIP_DESIGN.md:315` gate ("keep 64 KiB interiors until an on-console census"). Each stack is sized now from off-console evidence:
- the static `-fstack-usage` call-chain bound of its entry paths. For the service stack that is the trampoline service loop and the translator calls made on it. For the signal stack it is the handler chain, including the kernel signal frame and xsave area;
- the existing host canary high-water fixtures (f3b4ec44);
- the larger of the two, × 2, rounded up to 16 KiB.

Both numbers are recorded in the O1 evidence. The live canary high-water census stays, so run F verifies the margin.

| stack | interior before O1 | budgeted target | final size (O1 source, SliceO1O2) | evidence |
|---|---:|---:|---:|---|
| service | 64 KiB | 32 KiB | **16,384** | SDK `-fstack-usage` (mode 1) longest chain 2,696 B; (2,696 + 256 ABI) × 2 = 5,904, rounded up to 16 KiB |
| signal | 64 KiB | 16 KiB | **32,768** | longest handler chain 2,304 B, plus two native signal frames of 976 + 48 + 4,096 (xsave) each, plus 160 B assembly and 256 B ABI = 12,960 B; × 2 = 25,920, rounded up to 32 KiB |
| main | 2 MiB | 64 KiB | zygote's retained window (O7) | the same call-chain bound plus canary |

Each stack keeps two native 16 KiB guard holes; guards stay holes (Model D, `NATIVE_OWNERSHIP_DESIGN.md:315`). With the 16,384 B thread channel, a slot charges **65,536 B**, exactly the budgeted figure, against 147,456 B before O1 (−81,920 per live slot). The totals in §2 are therefore unchanged. The combined integration gate has not yet been run on these sources (O0).

**Slots keep high-water semantics.** Thread exit unmaps nothing (`NATIVE_OWNERSHIP_DESIGN.md:474-505`), so the rejected per-thread map/unmap churn of M1 (`FOOTPRINT_DESIGN.md:812`) is not revived. Only the per-slot size changes: 1,376,256 → 65,536.

**Native operations:** proven. These are fixed MAP_SHARED maps of memfd offsets, which slot activation already does, and fixed private stack maps.

### M3. Descriptor tables sized to occupancy (runner and supervisor)

**Evidence.** 17,021 `direct_descriptor_capacity` records from the 2026-10-27/28 `ubuntu-init` runs give peak occupancy p50 545, p90 912, p99 977, max 1,231, against a 16,384-slot (1 MiB) table on each side.

**Change.**
- The table capacity becomes a power of two ≥ 1,024, at load factor ≤ 0.75. It is carried in the DESCRIPTOR operation, which already validates against `capacity` (`control_page.h:496-516`).
- The runner keeps the 1 MiB owned reservation. It fixed-maps only `capacity × 64` bytes, and grows by mapping the next granules and rehashing under the guest-map lock.
- The supervisor's `native_direct_descriptors` (`worker.c:12899-12920`) uses the same capacity in one private mmap, not `calloc`, and munmaps it at VM teardown.
- Replaying the recorded peaks gives a mean of **88,811 B** (10,976 runners need 1,024 slots, 6,045 need 2,048, none more). The budget uses 98,304 per runner and 131,072 on the supervisor side, including the dirty bitmap.

**Native operations:** proven (fixed private maps inside an owned range, private mmap/munmap). This differs from rejected M1's "size the descriptor table on demand" in three ways: it is grow-only, it unmaps nothing at thread exit, and the capacity comes from measured occupancy. See D7.

### M4. Islands and dispatch: RX-only steady state, no doubled tables

1. **RX views stay; the RW alias is mapped only for the tail chunk receiving code, or briefly for one patch batch.** The alias is retired at the end of a publication burst, not after a timer; there is no permanent idle RW view. `FOOTPRINT_DESIGN.md:351-360` rejected alias-only-while-writing because direct-link patching, invalidation and the shared table write into arbitrary old chunks. Changes 2 and 3 move those writers out of old code.
2. **Links go through data slots first, then are patched to direct jumps once (user ruling D5, 2026-10-28).**
   - A newly installed exit jumps through an 8-byte target slot in a private RW link table (`jmp [rip+slot]`). Prior art: QEMU's `goto_tb` without direct-jump patching (`tb_jmp_target_addr`).
   - Linking, unlinking and invalidation write data slots only.
   - Once a block is loaded and its exit target is resolved, the exit is patched to a direct `jmp rel32` under the rules in 2a. This keeps the dispatcher-lookup saving that motivated direct linking (`REPO_RULES.md:866-868`).
   - The data slot stays as the unlink path: invalidation re-points the patched jump back to the slot stub through the same patch rules.
2a. **Patch rules.** These bound alias charge and map/unmap churn.
   - **One extra alias per process.** At most one alias chunk besides the tail chunk is mapped in a process at any time.
   - **Batched per chunk, unmapped at once.** Pending direct-jump patches are queued per target chunk. A batch maps that chunk's RW alias fixed, applies every queued patch for the chunk, and unmaps the alias before the next batch starts. No alias outlives its batch.
   - **Patch once after load.** Each exit is patched at most once per link. Re-linking that exit to a different target goes through the data slot until the next batch. Invalidation is the only reason to patch a patched exit again. There is no per-execution patching.
   - **Tree-wide cap.** At most 8 patch windows are open across the tree at once, granted by the same control-request lease as M6. Patching is only an optimization: a deferred batch leaves the exits on their working data slots, so deferral is always safe.
   - **Burst budget.** A patch window costs 262,144 B, or 1,048,576 B for chunks beyond a process's first MiB. At the cap of 8, the worst burst is 2,097,152 B, or 8,388,608 B if all eight are 1 MiB chunks. The steady state is 0. The worst burst leaves **1,569,408 B** of the **9,958,016 B** headline headroom.
   - **Counters.** `island_alias_maps`, `island_alias_unmaps`, `island_patch_batches` and `island_patches` are published per runner, and the O0 census emits them.
3. **The dispatch table moves out of JIT memory.** It becomes private anonymous RW, fixed-mapped inside the CODE grant within rel32 reach, and charged 1×. Today it costs 2×: in the island prefix (256 KiB physical for 1,024 live slots) and as relocated RX+RW tables (`runner_translator.c` rt_preflight_table: 2 × bytes). Initial size is 4,096 × 32 B = 131,072, doubling through the existing grow_dispatch_table. The 256 KiB physical prefix is deleted.
4. **Chunk objects.** A 256 KiB JIT object for a chunk in the first MiB is now independently PS5-qualified: `artifacts/ps5/20261028T185659Z-qual-jit256k/` records create, SCM_RIGHTS transfer, RX/RW map, execution, unmap and clean exit (`artifacts/ps5/QUALIFICATION_RESULTS.md`). The integrated zygote/runner runtime remains unqualified until F. Four 256 KiB RX chunks cover the host fixture's 816 KiB emitted case. Cold code below the first MiB uses the same tail stream, so a small process wastes at most one partly filled chunk per reach cluster.
5. **Per-process code cap.** 4 MiB RX. Exceeding it flushes all translations at a safepoint, using the existing pause/invalidate path. Prior art: QEMU `tb_flush`. The cap bounds the worst case only; the mean is M5's job.
6. **Sharing translated code across processes is not proposed.** Each process's RX view of a shared object is charged its full length, exactly like a private one, so sharing saves no charge. The fixed spec also requires worker-private RX (`REPO_RULES.md:335`). The shared persistent cache saves translation time, not views.

**Native operations:** private fixed maps for dispatch and link slots and 256 KiB JIT RX/RW create/map/unmap (standalone PS5-qualified); integrated runtime qualification is still F.

### M5. Translator heap and emitted volume proportional to executed code

1. **Install executed blocks only.** Before O5, the first execution in a 4 KiB page translated and installed the whole page eagerly. The integrated dispatch miss installs just the block or trace at that PC; whole-page images may still be produced for the shared persistent store but are not installed in a process's islands. Prior art: QEMU and DynamoRIO translate on first execution.
2. **Compact block metadata.** The historical `cached_block` was 232 B, with per-instruction PC records and relocation arrays. The integrated representation:
   - instruction maps become delta-encoded byte streams (QEMU insn-start search data);
   - relocation arrays are dropped after install, since they are needed only to rebase records for publication;
   - the exits array is sized per block.

   The source-extracted host fixture emits 1,920 B in whole-page mode versus 896 B for executed blocks only. For 196,608 B emitted it measures +147,456 B of heap (`k = 0.75`); a conservative base adds 311,296 B measured + 32,768 B lazy record-cache buckets + 1,024 B first patch queue = **345,088 B**, below the **442,368 B** one-thread fixed target. Bucket and queue are separately exercised host components; neither fixture point measures Ubuntu's `E̅`.
3. **Fixed parts sized from evidence.**

   | item | now | target | evidence |
   |---|---:|---:|---|
   | translator stack | 256 KiB | 128 KiB | published high-water 60,032 / 60,080 B in 060730Z, 2× margin |
   | record cache | 512 KiB | 32 KiB | the shared store is the cache |
   | page-image cache | 512 KiB | 32 KiB | the shared store is the cache |
   | per-thread state: 16 KiB context + 16 KiB private stack + 16,896 B fastpath | 64 KiB | 48 KiB | packed into one 48 KiB extent |

   These are measured sizes with off-console proofs, not the banned blind constant shrinking (`REPO_RULES.md:408-414`; see D7).

**Native operations:** proven (just-in-time fixed heap commits and munmap, `runner_heap_window.h`).

**F62 Ubuntu heap diagnosis (2026-10-29).** The runner-highwater census
(`artifacts/ps5/20261029T170119Z-ubuntu-init/04-payload-log.stdout`,
sequence 6, incomplete: one expected worker has no record) attributes
99,516,416 B of the observed 20 runner views to `heap_region`. The heap
is the 256 MiB Linux METADATA VA claim, not a 256 MiB native commit:
`runner_heap_window.h` maps small allocations in 64 KiB steps and unmaps
large extents on free. For example, worker 109 has 1,507,328 B mapped
at `0xeff000c000` (small allocations) and a 5,308,416 B large extent
at `0xefff47c000`. The latter is the decoded-value array at the old
32,768-slot ceiling: 24,576 × 216 B; its separate sparse index is
524,288 B. Eleven other runners have the 16,384-slot pair
(2,654,208 + 262,144 B), and one has an 8,192-slot pair
(1,327,104 + 131,072 B). These buffers are live, not merely untouched
VA: `freebsd_x86_decoder_reset` previously zeroed the index but retained
both arrays across flush and exec reimage. The one-thread
`heap_class_live[9]` of 1,048,576 B in the `translation_footprint`
records is consistent with the 32 identity plus 32 content snapshots:
each 8 KiB source image rounds to a 16 KiB small-class allocation.
The 64 KiB metadata arenas and record cache already allocate on demand;
the worker releases metadata on flush and reimage.

The runner decoder ceiling is now 4,096 entries and flush/reimage frees
its arrays (misses still decode normally); the source cache is eight
identity plus eight content slots, also with ordinary misses. At the
same saturation levels, each old 16,384-slot decoded pair falls from
2,916,352 to 729,088 B (**2,187,264 B saved**); a 32,768-slot pair
falls from 5,832,704 to 729,088 B (**5,103,616 B saved**); the
8,192-slot pair saves **729,088 B**. The 32-to-eight source cache
ceiling saves up to **786,432 B** of small allocations per saturated
runner. For the recorded sequence-6 sample, the model is
99,516,416 − 40,099,840 decoder − up to 11,796,480 source =
**at least 47,620,096 B** runner heap, assuming the same workload,
allocation packing and saturation. This is a prediction, not a
post-change console census, and the remaining 2.38 MB per observed
runner is above R13's 974,848 B target. The next console census must
compare `heap_region`, `heap_committed_bytes`, `heap_class_live[9]`,
RX/code volume and source-authentication miss counts, and verify no
decoder values extent exceeds 663,552 B or index extent exceeds
65,536 B. The F62 idle runners carry no translator heap; their
819,200 B `unknown` includes deliberately retained shared JIT
wrapper-module views, counted once *per view* by the overhead metric
(not deduplicated across processes).

### M6. Decoder-table lease (Capstone tables are not inherited)

The runner's x86 decoder uses `cs_disasm_iter` with detail (`x86_decoder.c:1770,1847-1852`), so it needs the Capstone tables. These are about 2.17 MB of rodata (`libcapstone.a`: text 57,415 / rodata 2,170,150 / data 19,464), with `insns` alone 1,211,120 B. If inherited by every runner they would cost 2,195,456 B each, 127,336,448 B at 58 runners.

**Mechanism.**
1. The tables are linked into one 16 KiB-aligned read-only group of 2,195,456 B (134 × 16 KiB). That figure is measured: SliceO7O8's host test passes 5 decode fixtures against the read-only linked table.
2. After the zygote's birth, the supervisor creates one shm object, fills it from its own image, and unmaps its fill view. The pointer values are valid because every process in the tree shares the image base (`MEMORY_ACCOUNTING.md:29`).
3. The fd is passed to each runner with the spawn fds.
4. A runner that must decode (a dispatch miss without a cached record) acquires a lease through a control request; the cap is 4 tree-wide. It then maps the object `PROT_READ`, `MAP_SHARED|MAP_FIXED`, at the group's VA, inside its owned static layout.
5. The view is unmapped at the end of the translation burst, or when the supervisor requests it over the existing control channel. No timer thread and no extra native stack are added (Main, 2026-10-28).
**Proof that the tables are never written:** the host decoder fixtures pass with the group `mprotect(PROT_READ)`.

**Native operations:** proven. Supervisor shm create and map without fork; SCM_RIGHTS fd passing; fixed `MAP_SHARED` read-only view of a supervisor shm fd, exactly as projection maps read-only guest blocks; munmap of the view.

This is not FOOTPRINT_DESIGN S9. S9 created the shm **before** the zygote fork, which `REPO_RULES.md:429` now forbids. Here the object never exists before the last pre-init fork.

### M7. Supervisor per-runner and per-slot costs

- **Views:** 131,072 process-channel prefix per runner, 16,384 per thread channel, and 64 KiB bulk only during a copy (M2).
- **Descriptor cache:** per M3, off the libc heap.
- **`kernel_driver`:** one thread per guest process at the PS5 default 65,536 B stack (`artifacts/ps5/20261023T000855Z-w0-busybox-init/04-payload-log.stdout:144`), unchanged.
- **Image ranges released after zygote birth:**
  - `zygote_only` (1,179,648);
  - whole 16 KiB pages in `.rela.dyn` (1,425,408 B), needed by the loader only;
  - C2-proven **runner-only** code/data 376,832 B, plus the zygote service text page 16,384 B. The supervisor keeps shared decoder code/data 114,688 B and Capstone tables 2,195,456 B (S10); runners retain shared decoder code/data and lease only the tables (M6). The exact linked-ELF PT_LOAD page union minus four reserved symbols is 21,872,640 B before release and 18,874,368 B afterward, a 2,998,272 B reduction; historical census-7 S1 = 21,807,104 B was 65,536 B lower than the new linked pretrim image.

  All of these are munmaps of private image ranges (A1).
- **Per-VM allocations ≥ 16 KiB** move from libc `calloc` to private mmap, so that memory is returned at VM teardown instead of fragmenting the libc heap across about 480 spawned processes.
- The supervisor's own libc, modules, main stack and 8 MiB malloc reserve stay (S2-S4).

### M8. Idle pool

The policy is unchanged: floor 2, ceiling 8, 10 s decay, FIFO (`src/lkl/worker_pool_policy.h:7-9`; `src/lkl/worker_process.c:95,880-885,6196-6199`). Pool constants are on the banned constant-shrink list (`REPO_RULES.md:409`). After M1 and M2 an idle runner costs **950,272 B** (R1-R8 + one slot), so the ceiling costs **7,602,176 B**. No JIT link-slot page is mapped until translation starts.

### M9. Fault-driven guest projection (ptrace) and reclaim of cold blocks

**Mechanism.** `PTRACE_FAULT_PLAN.md` §2, unchanged:
1. One tracer thread in the supervisor attaches only to zygote-born runner pids.
2. A native SIGSEGV/SIGBUS stop is validated with `PT_LWPINFO`/`PT_GETREGS`, and the faulting LWP is redirected to a fault-rendezvous entry. That entry and its 16 KiB stack (R7) are private and prepared before tracing.
3. LKL resolves the Linux fault (`lkl_ext_user_page_fault`).
4. The runner's own projection LWP maps the 16 KiB block with the existing `MAP_SHARED|MAP_FIXED` of the guest-RAM fd.
5. The access retries.

The supervisor never forks and never injects a remote mmap.

**Removed:**
- eager population and `VM_LOCKED`/`mlockall` (patches `0187`, `0188a-c`);
- early COW at fork (`0189`);
- full population of a fork child at attach (`0226`).

A fresh pool runner claimed for a Linux fork maps nothing until it faults, as a UML process does.

**Quartets.** A fault in page `p` of block `b` makes Linux populate `p`, plus its own fault-around for file pages. Completion of the other three pages for DIRECT is counted in `projection_fill_bytes` (D1). Blocks that cannot become DIRECT remain native holes, as today (RESERVE→munmap).

**Translator reads.** Before the translator reads guest code it asks for the block to be projected, through the existing `project_fault_page` path. Such blocks count as touched. The translator therefore never takes a native fault in runtime code.

**Reclaim of cold blocks is Linux-driven.**
- With `VM_LOCKED` removed, Linux's own LRU reclaim, `munmap`, `MADV_DONTNEED`, COW breaks and exit clear PTEs.
- The existing revoke-before-drop protocol issues UNMAP with a generation ack. That is the existing `RUNNER_PROJECT_UNMAP` path (`worker.c:14092-14110`), extended from release/reimage to every PTE drop.
- `munmap` returns the charge at once (N2).
- Native aging of idle processes (unmap-to-sample) is not enabled. Touched blocks are baseline, so aging would trade faults for budget, not for overhead.

**Per-view duplication of guest pages is checked in every census:**
- the supervisor maps guest RAM exactly once, so `guest_ram_bytes == PAGE_ALIGN(mem=)`;
- each runner's `guest_projection` equals 16,384 × (DIRECT blocks in its mirror). A mismatch flags a stray view;
- no runtime copy of guest pages exists outside the heap caches already counted in R13;
- a physical page mapped at two Linux VAs gets two views, which matches Linux RSS accounting.

**Native operations:** A5's standalone PS5 attach/detach and one-LWP private fault retry passed (`artifacts/ps5/QUALIFICATION_RESULTS.md`); tracing a multithreaded Ubuntu runner with projection while stopped is still unqualified. P4 matches the prior stuck-unkillable-runner profile (`PTRACE_FAULT_PLAN.md:51`).

### M10. Census (O0)

This is §1.2. Census-only code paths use operations the census already performs: sysctl vmmap and private mmap of buffers.

---

## 4. UML comparison (`vendor/lkl/arch/um`)

In UML:
- The kernel process maps physmem once.
- A user process is `clone(CLONE_FILES|SIGCHLD)` (`os-Linux/skas/process.c:289-292`). It maps one STUB_CODE page and two STUB_DATA pages (`:207-241`; `include/shared/as-layout.h:23-27`).
- `init_new_context` then unmaps `[0, TASK_SIZE)` of the new mm (`kernel/skas/mmu.c:65`).
- Pages are mapped per present PTE (`kernel/tlb.c:89`).
- The inherited kernel image is never unmapped. On a Linux host COW makes it nearly free; under the PS5 charge model it would be charged per process, which is why M1 trims in the zygote.

| per process | UML (Linux host) | ours now | ours, target |
|---|---|---:|---:|
| inherited image/libs | COW, ≈ 0 until written | 36,175,872 | 606,208 (R1-R4) |
| stub / control | 3 pages (48 KiB at 16 KiB pages) | 1,703,936 + 1,376,256 per extra slot | 245,760 + 65,536 per slot |
| guest pages | one physmem view per present page, mapped on fault | eager, VM_LOCKED, mean 32,156,093 | fault-driven; touched blocks are baseline |
| translated code + metadata + tables | 0 (native execution, syscalls trapped by ptrace) | 105,772,607 (R10-R13) | 1,974,272 |

The remaining difference from UML, about 2.5 MB per process, is the cost of the rule against forwarding syscalls to BSD natively. It is the per-process translation (islands, heap, dispatch, descriptors) plus per-thread service state. It is bounded by M3-M5.

---

## 5. Slices and acceptance

**Landing.** Main ruled (2026-10-28) that the slices are coupled, so the runtime lands as **one atomic integration commit**. SliceO0 is its sole integration owner; the commit names every slice owner and uses an explicit pathspec.
- Slices remain the unit of design, byte proof and status (rows below).
- The combined tree must pass, before that commit:
  - SDK `-Werror` in both `RUNNER_LOCAL_TRANSLATION` modes for every runtime source;
  - the full `RUNNER_LOCAL_TRANSLATION=1 ./ps5/build-console-stages.sh` build, with no console launch;
  - the O6 closure gate (C2);
  - every owner's host tests, plus the regression gate below.
- An incomplete slice is left out by reverting it to `/tmp`, but only if the rest still compiles. Otherwise the commit waits.
- Cross-file signature changes always land together; HEAD is never broken.
- `OVERHEAD_DESIGN.md` lands in a separate documentation commit after the runtime SHA, by the integration owner SliceO0. Slice owners supplied byte proofs; none individually commits a coupled runtime file.

**Regression gate**, for every slice:
- `make probe-memory-attribution-host probe-control-page-layout-host probe-supervisor-control-mapping-host probe-runner-freestanding-symbols-host probe-runner-projection-reserve-host probe-runner-stack-watermark-host probe-projection-model-host probe-runner-heap-window-host`;
- `tests/translation_island_chunks_host.py`, `tests/translation_heap_footprint_host.py`, `tests/translation_island_geometry_host.py`, `tests/runner_footprint_static_host.py`, `tests/runner_zygote_fixed_host.py`, `tests/worker_birth_census_host.py`;
- SDK `-fsyntax-only -Werror` in `RUNNER_LOCAL_TRANSLATION` modes 0 and 1.

No FreeBSD VM runs (`REPO_RULES.md:896-900`). No console action until slice F.

**Integrated gate recorded for `ead30cb9`:** PS5 SDK `-fsyntax-only -Wall -Wextra -Werror` on all 35 stage runtime C sources and four native assembler inputs in both `RUNNER_LOCAL_TRANSLATION=0` and `=1` (**78 source-mode checks passed**); full mode-1 `./ps5/build-console-stages.sh` and `./ps5/build-console-stages.sh --hotpath-ubuntu` (**both passed**, including C2 closure and three PT_LOADs); the C2-linked supervisor-image proof in both modes; **31/31** declared `make probe-*-host` targets and **54/54** `tests/*.py` tests (the dispatch-order test received its compiled object argument via its make target). An obsolete unresolved `freebsd_translation_repeat_count` assertion in the preexisting native REP fault fixture was removed; its fault, direction, RCX, source/destination, flags and single-step checks passed. This is host/build evidence, not a console measurement.

| slice | change | native ops | off-console byte proof (exact expected) |
|---|---|---|---|
| **O0** census and metric | implemented §1.2: distinct supervisor guest RAM, native touch/untouched causes/quartet fill, full vmmap source split incl. private link-slot pages, worker-list membership, numbered loss-detecting census envelopes, every-entry peak/stop dump, periodic 10 s and runner-highwater×8, thread and stack census | existing vmmap/anonymous mapping only | `tests/census_overhead_metric_host.py`: historical census 7 `T` 10,757,013,504, `G` 2,147,483,648, `U` 0, `O` **8,609,529,856 B**; census 6 invalid (pid 5959 missing), census 7 invalid (`metadata_complete:false` for pid 6051); synthetic valid peak+stop `O` 10,485,760 B. `tests/link_slot_census_host.py` executes the source classifier on two 16 KiB private link pages, with RX/RW separation, overlap and odd-sequence rejection. No PS5 integrated overhead measurement. |
| **O1** channels, stacks, bulk (M2) | 16 KiB per-thread channel, process channel 196,608 B including one 64 KiB bulk, service stack 16 KiB and signal stack 32 KiB; live high-water retained for F | proven native private/shared mapping | Static PS5 SDK `-fstack-usage` bound: service longest chain 2,696 B (+256 ABI, ×2 rounded = 16 KiB); signal 2,304 B + two native frames and XSAVE + ABI = 12,960 B (×2 rounded = 32 KiB). Charged guest-thread slot **147,456 → 65,536 B** (−81,920). 47 supervisor channel views **6,160,384 → 2,490,368 B** (−3,670,016). Host watermark tests exercise guard and canary publication, not console stack qualification. |
| **O2** descriptors (M3) | measured occupancy, grow-only fixed runner map and mmap-backed supervisor table, rehash with projection barrier | proven private mmap/MAP_FIXED | `tests/descriptor_capacity_host.py` replays **17,021** Ubuntu peak records: mean mapped **1,048,576 → 88,811 B** (−959,765 B), max 131,072 B; `translation_native_memory_host` rehash loses **0** descriptors. |
| **O3** supervisor trim (M7) | after preinit zygote birth release zygote-only, whole `.rela.dyn` pages, C2-closed runner-only and zygote-service text; retain shared decoder code/data and tables; reclaim ≥16 KiB VM allocations and lazy fetch cache | A1 integrated PS5 qualification pending | C2-linked **normal** PS5 ELF: `tests/supervisor_image_release_host.py` measures **21,807,104 → 18,841,600 B** linked PT_LOAD charge (−2,965,504 = 1,179,648 zygote + 1,425,408 relocation + 344,064 runner-only + 16,384 service); **hotpath** ELF: **21,872,640 → 18,874,368 B** (−2,998,272; runner-only 376,832). Both retain decoder **2,310,144 B**. Historical census-7 S1 is 21,807,104 B, equal to normal linked pretrim but 65,536 B less than hotpath pretrim. VM allocation fixture **147,456 → 0 B** mapped across 480 retirements; projection registry fixture `registry_merge=128`. Relink changes require rerunning both image proofs. |
| **O4** islands and dispatch (M4) | tail-only RW alias; private 16 KiB link-slot page per reach cluster, data-slot fallback and batched direct-jump patching; private dispatch table 131,072 B; 4 MiB RX cap and patch lease cap 8 | private mmap and standalone PS5-qualified 256 KiB JIT object | Executable `tests/translation_data_slot_link_host.py`: four exits in two chunks map **16,384 B** private slots and **524,288 B** idle RX, **0** idle RW, peak **262,144 B** RW; cap-8 EAGAIN defers without losing an exit, two batches install four E9 jumps, mandatory unlink restores indirect jumps, failed alias unmap retains a lease. At 48 KiB emitted: old 524,288 → new 262,144 RX + 16,384 slots = **278,528 B** (−245,760). At 816 KiB: old 4,161,536 → new 1,048,576 RX + 16,384 slots = **1,064,960 B** (−3,096,576). Two-cluster budget charges 32,768 slots per active runner. |
| **O5** heap and executed-block install (M5) | install only executed blocks; compact metadata; lazy 32 KiB record-cache bucket heap released at reimage; 16 B deferred-patch tokens | existing private mmap/munmap | `tests/translation_block_install_host.py`: emitted code **1,920 → 896 B** on a fixed page set. `tests/translation_heap_footprint_host.py`: fixed-workload mapped heap **4,915,200 → 458,752 B**; measured base 311,296 B + lazy buckets 32,768 B + first 64-entry patch queue 1,024 B ≤ **345,088 B** conservative (one-thread target 442,368 B); +147,456 B heap for 196,608 B emitted, `k=0.75` versus budget `k≤1`. Cache-clear fixture proves bucket pages returned on reimage. |
| **O6** linker groups and freestanding closure (M1, build only) | aligned linker groups, `scripts/check-runner-image-closure.py`, freestanding post-trim runner/zygote symbols, supervisor-created JIT fds via A2b | none newly introduced by linker layout | C2 **normal** PS5 ELF group **458,752 B = 344,064 runner-only + 114,688 shared decoder**, **hotpath** group **491,520 B = 376,832 + 114,688**; no post-trim PLT/GOT imports, 3 PT_LOADs preserved. Normal Ubuntu ELF SHA-256 `97fa0ce211fe689d4d8f33e569557016342c14b76328a88c58758ab5254c2f2a`; hotpath Ubuntu ELF SHA-256 `0931f5591ea10fddbaa2b7d86e37a47b107ba81a4825051a453ca8e927661a14`. Both stage builds, C2 and 78 two-mode SDK source syntax checks passed; not a PS5 boot. |
| **O7** zygote trim (M1) | one release by KEEP predicate while single-threaded, before fork/shm/JIT; split native stack top coverage verified | A1/A2/A3 integrated PS5 qualification pending | `tests/zygote_trim_host.py` replays both the 44-entry historical template and its 45-entry `qual-trim` PS5 split tail: **49,201,152 → 753,664 B** modeled hotpath zygote (−48,447,488), **606,208 B** inherited hotpath runner image/fixed pages; normal modeled zygote **720,896 B**. C source fixture proves both 16 KiB RW tail records plus the 8,355,840 B PROT_NONE remainder are all released. Standalone `qual-trim` confirms removal of an executable page, heap and 23 high modules while raw syscalls work, but not the integrated Ubuntu trim charge. |
| **O8** decoder lease (M6) | shared read-only Capstone tables created by supervisor after fork; fd transport, cap four leases; supervisor retains decoder | proven shm/SCM_RIGHTS/MAP_FIXED, integrated PS5 pending | `probe-runner-decoder-lease-host`, readonly/role/object-transport fixtures: table **2,195,456 B** per lease, peak **4 × 2,195,456 = 8,781,824 B**, idle **0 B** after a burst; supervisor S10 retains 2,310,144 B and runners retain the shared 114,688 B decoder code/data. |
| **O9** fault-driven projection (M9) | tracer/rendezvous, lazy map, eager and VM_LOCKED removal, Linux-driven revoke, quartet-fill provenance | A5 standalone ptrace attach/private retry qualified; multithreaded integrated P4 pending | Pinned 116-patch LKL series (`1458284d`), Normal/Movable host quartet: fork attach **0 native blocks/0 MAPs**, anonymous mmap **0**, first fault **16,384 B** native block with three sibling 4 KiB PTEs, munmap **0**; stop fixture **7 authentic/8 rejected**, CODE registry race **5 ms** odd generation waits and persistent odd times out **20 ms**. Standalone PS5 attach and private fault retry passed (`artifacts/ps5/QUALIFICATION_RESULTS.md`), not the integrated 50-runner Ubuntu boot. |
| **F** single console acceptance (not yet run) | user-approved integrated Ubuntu `ubuntu-init` stage with every slice; no console action as part of this commit | remaining integrated PS5 runtime qualification | Require (1) `scripts/run-ubuntu-pid1-acceptance.py` Ubuntu boot milestones; (2) complete valid runner-highwater and `runtime_stop` censuses, no invalid census inside the measurement window; (3) `max(overhead_bytes) < 250,000,000 B` against §2 rows; (4) `EXIT` and no leftover payload pid. A `runtime_stop` marker alone **does not** prove boot. |

**Order.** Design dependencies:
- O6 provides the groups that O3's release, O7 and O8 use.
- O9 is independent of O1-O8.
- All runtime slices land together in the integration commit (above).
- F is last.

If the user requires the staged ptrace console gates P1-P4 (`PTRACE_FAULT_PLAN.md` §3), they run before F, one approved run each.

---

## 6. Risks and user-decision items

### 6.1 Approval items (new native operations)

**Status (user, 2026-10-28):** A1-A5 were approved with crash-risk minimization, but this integration commit runs **no console action**. The user must receive a concrete plan before any further probe or Ubuntu run. O6 selected A2b: supervisor creates JIT objects and sends fds to runners. Standalone PS5 qualification passed for 256 KiB JIT fd transfer/map/execute, 512 KiB cross-process JIT fd transfer, ptrace attach/detach and single-LWP private fault retry (`artifacts/ps5/QUALIFICATION_RESULTS.md`); neither a 50-runner Ubuntu boot nor multithreaded traced projection has qualified.

| id | operation | why needed / precedent | if refused |
|---|---|---|---|
| **A1** | munmap of inherited **executable or loader-only** payload ranges: RWX `.text` groups and `.rela.dyn` in the zygote (before its first fork) and in the supervisor (after zygote birth) | Same class as the proven private munmap (N2; the NOBITS releases). Never run on executable pages | zygote/runner inherit about 10 MB of text each; target unreachable |
| **A2** | freestanding zygote/runner raw syscalls for lifecycle, signal, thread and fd transport; JIT objects use **A2b supervisor creation + SCM_RIGHTS transfer**, not opaque runner-side JIT syscall numbers | Production raw path already handles munmap/close/pread/thr_exit/exit/clock_gettime/getrusage/sysarch. Cross-process 256 KiB and 512 KiB JIT fd mapping/execution passed standalone PS5 qualification (`artifacts/ps5/QUALIFICATION_RESULTS.md`); the integrated freestanding runner is still pending F | retaining libkernel/libc and heap in each runner costs about 0.6–4.7 MB per runner [INFERENCE: module names absent, `MEMORY_ACCOUNTING.md:87`]; target unreachable |
| **A3** | munmap of inherited system-module mappings (type 9 text/data and their `.bss`) above 4 GiB in the pre-fork zygote | Precedent: the zygote unmaps every inherited entry below 4 GiB in every Ubuntu run (`runner_zygote.c:746-773`), including 491,520 B of type-"other" entries. New: removing the process's own libkernel/libc. Kernel-side reliance (dynlib bookkeeping at exit, sigcode) is unknown | 4,685,824 B per runner (R3 + module `.bss`); 272 MB at 58 runners; target unreachable |
| **A4** | 256 KiB JIT chunks in the first MiB, with optional 64 KiB chunks not selected | The 256 KiB object plus SCM_RIGHTS, child RX/RW map and execute **passed standalone PS5** (`artifacts/ps5/20261028T185659Z-qual-jit256k/`); integrated runtime is pending F. Do not infer qualification for 64 KiB chunks | 512 KiB chunks add 13,107,200 B, exceeding current 9,958,016 B headroom by 3,149,184 B |
| **A5** | ptrace fault-driven projection and multithreaded fault rendezvous (P1–P4) | Standalone PS5 `qual-ptrace-attach` and single-LWP private retry `qual-ptrace-fault` **passed** (`artifacts/ps5/QUALIFICATION_RESULTS.md`); projection while traced, concurrent LWP stops and integrated Ubuntu P4 remain unqualified | eager projection stays, `U_r = 0`, and historical overhead is multiple GB |

### 6.2 Decisions

- **D1 — projection baseline granularity.** Choose between:
  - (a) touched **16 KiB** blocks count as baseline (adopted: the host page is the minimum mappable unit);
  - (b) only Linux-demanded **4 KiB** pages count; then `overhead_4k_bytes` is the acceptance figure and quartet fill is overhead.
- **D2 — lazy projection replaces eager population (decided by the user, 2026-10-28: yes).** M9 removes eager population, VM_LOCKED and early COW, replacing GUARD_FREE D4 "commit at map time" (`REPO_RULES.md:313-320`) and the approved demand-paging route (`:157,165`).
- **D3 — units and window.** 250 MB = 250,000,000 B, applied as the maximum over every valid census, not only the last.
- **D4 — ptrace console staging.** Standalone native attach and single-LWP private retry passed; multithreaded P4 and integrated Ubuntu remain user-controlled future console qualifications, not results of this commit.
- **D5 — linking (decided 2026-10-28).** Data-slot links are allowed, but once loaded they must be patched to direct jumps. M4.2/2a implement this: one batch per chunk, an immediate unmap, at most one extra alias per process, and at most 8 tree-wide.
- **D6 — the 250-process figure.** `REPO_RULES.md:420` asks for about 1 MB per runner at about 250 processes. The modeled target is **3,186,688 B** per active runner, or **796,672,000 B** for 250 before the zygote/supervisor. Achieving 250 MB at that process count needs more than this 50-active/8-idle model; no 250-process compliance is claimed.
- **D7 — relation to banned designs.** Confirm that the following are not revivals of the banned constant shrinks (`REPO_RULES.md:408-414`) or of rejected M1/M3/M4 (`FOOTPRINT_DESIGN.md:812-815`):
  - M3's occupancy-sized descriptor tables;
  - M2's measured stack sizes;
  - M5's translator stack and cache sizes.

  The differences: each has measured off-console byte evidence and high-water/capacity coverage, with no thread-exit unmaps or reservation extension. The coupled runtime lands together, not one shrink per commit.

### 6.3 Risks

1. **Ubuntu `E̅` and `k` are unmeasured for block-granular install.** Off-console fixtures prove one emitted-code reduction and `k = 0.75`, not a boot mean; the modeled maximum integer `E̅` at `k = 1` is **509,180 B** for conservative hotpath or **528,840 B** for normal production. O0 emits `island_emitted_bytes` for F. The 4 MiB RX code cap bounds a process, not the 50-runner mean.
2. **The freestanding zygote without libkernel (A2/A3) could fail at birth.** A failure prevents every runner and is visible at once. Whether a process without its modules can still be killed or exit cleanly is unknown, which risks the stuck-unkillable console profile.
3. **ptrace P4 matches the recorded stuck-unkillable profile.** In `20261027T054849Z`, `PT_ATTACH` returned 0 with no stop, and `PT_KILL` returned EBUSY.
4. **vm_map churn near the budget.** Write windows, patch batches, leases, fault maps and revokes add map/unmap traffic (crash suspect `20261027T200709Z`). Each is bounded: one tail alias plus one patch alias per process; 8 patch windows and 4 decoder leases tree-wide; one 16 KiB op per fault; revoke only on a Linux PTE drop. The O4 counters measure alias map/unmap operations per batch.
5. **Boot speed.** Faults (50-300 µs planning range, unmeasured), the decoder lease cap and data-slot linking slow a cold boot. The user accepts a slower first run for faster warm runs (`REPO_RULES.md:221-225`), but this has not been measured.
6. **Census accuracy.** A lost runner record understates `T`. The validity rule (§1.2) turns that into a failed census, not a false pass.
7. **The supervisor fixed allowance S5 (4 MiB) is inferred from the historical fit.** O0 now emits every vmmap entry at peak and runtime stop; the integrated PS5 entries have not yet been measured.

---

## 7. Summary

- **Metric.** `O = T − (G + Σ_r min(U_r, P_r))`, where `G` is one supervisor guest-RAM view and `U_r` is runner `r`'s natively touched DIRECT projection. O0 emits the source-separated and numbered census fields. The historical eager census 7 has `T − G = 8,609,529,856 B` but is **invalid** for pid 6051's incomplete metadata. Require `max O < 250,000,000 B` on a complete Ubuntu boot window; a `runtime_stop` record alone is not a boot milestone.
- **Off-console budget, not a PS5 measured result:**

  | case | modeled total `O` | headroom | per active runner | supervisor non-guest |
  |---|---:|---:|---:|---:|
  | 50 active + 8 idle, conservative hotpath | 240,041,984 B | 9,958,016 B | 3,186,688 B (historical row sum 180,673,844) | 62,521,344 B (historical fit 290,900,795) |
  | 50 active + 8 idle, normal production | 238,075,904 B | 11,924,096 B | 3,153,920 B | 62,488,576 B |
  | 44 active + 2 idle, hotpath (48 processes) | 212,418,560 B | 37,581,440 B | 3,186,688 B | 59,719,680 B |
  | 44 active + 2 idle, normal production | 210,845,696 B | 39,154,304 B | 3,153,920 B | 59,686,912 B |

  The modeled zygote is 753,664 B hotpath or 720,896 B normal. Retained decoder bytes are counted once in S10 and per-runner R1 only where those process views exist; leased Capstone tables are a separate maximum of 8,781,824 B.
- **Landing.** Atomic runtime commit `ead30cb9` implements O0–O9 (the LKL patch series already landed separately as `1458284d`); this separate documentation commit records runtime SHA and build/host evidence. F is a **separate future** integrated PS5 Ubuntu boot/overhead qualification: no F pass or console measurement is claimed here.
- **Native-op qualification.** A1–A5 user-approved, A2b selected. Standalone PS5 256 KiB/512 KiB cross-process JIT and single-LWP ptrace operations passed; executable-image and module unmaps, multi-LWP traced faults and the integrated runtime still require the agreed console plan.
- **Decisions:** D1–D7.
