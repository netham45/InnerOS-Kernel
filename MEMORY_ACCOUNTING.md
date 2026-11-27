# PS5 native memory accounting: Ubuntu boot

This document is measurement only. It contains no plan or recommendation.

## 0. Ground rules

### Charge model (measured)
Every native mapping is charged its full mapped length. This holds for private and shared mappings, at any protection, touched or untouched. Each view of the same object is charged separately. An unmapped object costs nothing. A fork duplicates the parent's private charge.

Evidence:
- `artifacts/ps5/20261028T084152Z-flexible-charge`
- `artifacts/ps5/20261028T152800Z-native-budget-scope/04-payload-log.stdout:3-5,12-13,20-25`
- `artifacts/ps5/20261028T153413Z-native-charge-model/04-payload-log.stdout:3-19`
  - One 1 GiB shm mapped 1×, 2× and 4× charged 1, 2 and 4 GiB.
  - Four 64 MiB views of it charged 256 MiB.
  - A JIT object charged 0 / 1 / 2 GiB with no view / an RX view / RX plus an RW view.

The census `bytes` field (sum of `kve_end - kve_start` over every vmmap entry) therefore equals the charge.

### Run analysed
- Run: `artifacts/ps5/20261028T074948Z-ubuntu-init` (log `04-payload-log.stdout`, abbreviated **L:** below).
- Payload: `artifacts/ps5/20261028T074939880690Z-ubuntu-ssh/lklfb-ubuntuRun20261028T074939880690Z.elf` (manifest sha256 `a9e85a72…`).
- That payload was built 07:49:39Z. The source in it is commit `7d573a02` (07:47:53Z). All `file:line` references below are `git show 7d573a02:<path>` unless they say HEAD.

### Attribution semantics at 7d573a02
These semantics explain why the `unknown` bucket exists.

- **Ranges.** `host/freebsd/control_page.c:431-441` adds three ranges for each of the 64 runner slots in every process: control, service stack and signal stack. All three are labelled `control_slot_stacks`. There is no `shared_control` category in `memory_attribution.h:13-26`.
- **Range addresses.** The ranges are the supervisor's own static `.bss` arrays (`runner_trampoline.c:382-389`). Every process in the tree shares the image base, so the same ranges apply to the zygote and the runners.
- **Image classification is disabled.** `runner_trampoline_memory_layout` sets `image_end = _end` (`runner_trampoline.c:1120-1146`). `_end` is a weak symbol that is NULL in this PS5 link (`nm`: `w _end`). With no image range, `native_memory_uncovered` (`memory_attribution.h:51-77`) sends every image byte to **`unknown`**. `inherited_image` is 0 everywhere.
- **Uncovered bytes.** Any uncovered byte that is `PROT_NONE` goes to `prot_none_reserve`; anything else goes to `unknown`. Inside a slot range, `PROT_NONE` guard pages stay `control_slot_stacks`. Only island sources are re-mapped by protection (`memory_attribution.h:105-124`).
- **Worker ranges.** Island, heap, dispatch and projection ranges come from `freebsd_worker_memory_ranges` (`worker.c:884-996`).
  - It returns `SIZE_MAX` whenever a `trylock` fails (`:890-956`). The record then has `metadata_complete:false`, and all that runner's worker-owned bytes fall into `unknown`.
  - For the supervisor's own pid it reports the guest RAM and every worker control-channel view as `control_slot_stacks` (`:895-936`).
- **Top entries.** Only 5 per-entry records are emitted per process (`CENSUS_TOP_ENTRIES 5`, `control_page.c:306`).

## 1. Latest full census: L:18329-18667, 48 processes, 10,757,013,504 B (10,258.7 MiB)

Process roles: 5698 is the supervisor (has the 2 GiB guest RAM). 5699 is the zygote. The other 46 are runners: 43 active, 2 idle pool (6059, 6060), and 1 with `metadata_complete:false` (6051, L:18407-18413).

| category | supervisor 5698 | zygote 5699 | 46 runners sum | runner mean | all 48 |
|---|---:|---:|---:|---:|---:|
| island_rx | 0 | 0 | 1,453,015,040 | 31,587,283 | 1,453,015,040 |
| island_rw_alias | 0 | 0 | 1,453,015,040 | 31,587,283 | 1,453,015,040 |
| heap_region | 0 | 0 | 1,762,820,096 | 38,322,176 | 1,762,820,096 |
| dispatch_relocation | 0 | 0 | 150,552,576 | 3,272,882 | 150,552,576 |
| control_slot_stacks | 117,030,912 | 0 | 225,640,448 | 4,905,227 | 342,671,360 |
| inherited_image | 0 | 0 | 0 | 0 | 0 |
| prot_none_reserve | 8,388,608 | 8,388,608 | 410,927,104 | 8,933,198 | 427,704,320 |
| guest_projection | 2,147,483,648 | 0 | 1,479,180,288 | 32,156,093 | 3,626,663,936 |
| jit_object | 0 | 0 | 0 | 0 | 0 |
| unknown | 135,757,824 | 28,966,912 | 1,375,846,400 | 29,909,704 | 1,540,571,136 |
| **total** | **2,408,660,992** | **37,355,520** | **8,310,996,992** | **180,673,848** | **10,757,013,504** |

- All figures are measured: `native_memory_attribution` records L:18330 (supervisor), L:18337 (zygote), and the runner records between L:18344 and L:18661. The totals reproduce `native_memory_census_total` at L:18667 exactly.
- The `unknown` total is 1,540,571,136 B (1,469.2 MiB). It splits as 135,757,824 (supervisor) + 28,966,912 (zygote) + 1,375,846,400 (runners).
- Runner `unknown` takes only three values: 43 × 28,852,224 (active), 2 × 27,803,648 (idle), and 1 × 79,593,472 (pid 6051, metadata incomplete).
- Every one of the 8 censuses in this run has the same property (§5).

### 1a. Runner `unknown` = 28,852,224 B (active), every byte placed

Image base is `0x200e8c000` (RWX entry, L:18346). The image regions are found by mapping ELF vaddrs (`readelf -lSW`, `nm -S -n` on the payload) onto that base.

| # | region | address range | bytes | vmmap type | evidence |
|---|---|---|---:|---|---|
| 1 | payload LOAD0 `.text`+`.plt`, RWX | 0x200e8c000-0x201810000 | 9,977,856 | swap | **measured** L:18346. readelf LOAD0 memsz 0x981a00, rounded to 16 KiB = 0x984000 |
| 2 | payload LOAD1 (`.eh_frame`…`.rela.plt`, 6,897,664) + LOAD2 `.data`…`.notes` + `.bss` up to `zygote_only` | 0x201810000-0x202198000 | 9,994,240 | swap | **measured** L:18345. The entry ends at vaddr 0x130c000 = `zygote_only` (`nm`) |
| 3 | `.bss` between `zygote_only` and `control_reservation`: `record_cache` 32,896, `rt_slots` 37,888, `runtimes` 53,760, … | 0x2022b8000-0x2022e0000 | 163,840 | — | **derived** `nm`: 0x142c000-0x1454000. Zygote RW entry 11,337,728 (L:18338) − runner 9,994,240 = 1,343,488 = `zygote_only` 1,179,648 + 163,840 |
| 4 | `.bss` tail after `descriptor_reservation`: `runner_guest_guard_taint` 65,536, `irqs`, `__log_buf` 131,072, `stack_pools`, LKL `.bss`, … | 0x2077e0000-0x207858000 | 491,520 | — | **derived** `nm`: 0x6954000 to the rounded `.bss` end 0x69cc000 (`.bss` 0x12a8000+0x5723791) |
| 5 | `descriptor_reservation` (16,384 × 64 B), re-mapped on first descriptor/REIMAGE | 0x2076e0000-0x2077e0000 | 1,048,576 | — | **derived** `runner_trampoline.c:2974-2981`, `:4149-4157`; `nm` size 1,048,576. Equals active − idle (28,852,224 − 27,803,648) |
| 6 | Linux time page, MAP_SHARED of `RUNNER_TIME_FD` | `LINUX_TIME_PAGE_ADDRESS` | 16,384 | — | **derived** `runner.c:125-127`. Idle runner − (zygote − `zygote_only`) = 16,384 (§1c) |
| 7 | main-thread stack (RW, grows down) | top entry 0x7ef624000, 2,048,000; remaining 49,152 in adjacent entries | 2,097,152 | default | 2,048,000 **measured** L:18348. Remaining 49,152 **derived**: template vmmap (below) has stack entries of 2,080,768 + 16,384 = 2,097,152 |
| 8 | system modules (file-backed, `kve_type` 9, empty path) + 16 KiB shared page (type 5, RX) | 0x81…, 0x82…, 0x83…, 0x7ef9… | 2,719,744 | other | **measured** census field `other`, L:18343. Template split: modules 2,703,360 + shared page 16,384 |
| 9 | anonymous RW directly after module A's data (module `.bss`) | 0x8148e8000-0x814a88000 | 1,703,936 | swap | **measured** L:18349. Template L:96 has the same 1,703,936 B entry adjacent to module A data |
| 10 | module C `.bss` | 0x82d5a0000 (template) | 212,992 | — | **derived** template L:105 |
| 11 | module D `.bss` | 0x832a94000 (template) | 65,536 | — | **derived** template L:110 |
| 12 | libc heap chunk (receive_start `malloc`/`calloc`, rtld TLS, libc state) | 0x8801cc000 (template) | 327,680 | — | **derived** template L:111 |
| 13 | RW head of the inherited `0x8ff800000` region | 0x8ff800000-0x8ff804000 | 16,384 | — | **derived** template L:112 |
| 14 | read-only anonymous page near the top of user VA | 0xdfff7f8000 (template) | 16,384 | — | **derived** template L:114 |
| | **sum** | | **28,852,224** | | equals measured `unknown`, L:18344 / L:18443 |

- **Template.** The full vmmap of process 3130 in `artifacts/ps5/20261022T132827Z-xl2diag2-dyn/04-payload-log.stdout:71-114` (`xl2_vmmap`, 44 entries). It comes from an older payload, but the system-library layout is the same:
  - its `other` total (type 9 + type 5) is exactly 2,719,744;
  - its module-A `.bss` is 1,703,936, the same as the measured L:18349 entry;
  - its stack is 2 MiB plus a guard.
- **Rows 10-14** (638,976 B) are the template's remaining non-image anonymous entries. Rows 1-9 are measured or derived independently. After them exactly 638,976 B remain, both for the active runner and for the zygote (§1c). The match is exact to the byte.
- **Module names.** On PS5 `kve_path` is empty for these entries, so the names of modules A, C and D are not in any log.
- **Type check (zygote L:18336).**
  - `default` 2,113,536 = stack 2,097,152 + one 16 KiB piece.
  - `swap` 24,133,632 = rows 1, 2, 9 and the zygote tail 491,520, plus the other 622,592 small-piece bytes.

### 1b. Runner `control_slot_stacks` and `prot_none_reserve`

| region | bytes | evidence |
|---|---:|---|
| slot 0 control view: MAP_SHARED of the worker memfd = 131,072 fixed + 16 × 65,536 bulk | 1,179,648 | **derived** `control_page.h:35-47`, `runner_trampoline.c:3515-3518` |
| slot 0 service stack: 65,536 RW + 2 × 16,384 PROT_NONE guards | 98,304 | **derived** `runner_trampoline.c:385-386` (6 × 16 KiB) |
| slot 0 signal stack: 65,536 RW + 2 guards | 98,304 | **derived** `runner_trampoline.c:44-46,388-389` |
| slot 1 (projection LWP): 131,072 fixed-only channel + 98,304 + 98,304 | 327,680 | **derived** `runner_trampoline.c:3497-3501`; `control_page.c:925-926` |
| **base per runner** | **1,703,936** | **measured** on every runner, e.g. L:18344 |
| each further guest-thread slot: 1,179,648 + 98,304 + 98,304 | 1,376,256 | **measured**: every runner satisfies `cs = 327,680 + n_slots × 1,376,256` exactly (pid 5700, L:18661: n = 63) |

- Of these bytes, 8 × 16,384 = 131,072 are PROT_NONE guards, still counted as `control_slot_stacks`. **Measured:** idle-runner census `prot_none` 8,519,680 (L:18343) − `prot_none_reserve` 8,388,608 (L:18344).
- Slots are high-water marks, not live threads. A slot's channel view is unmapped only when the slot is re-used (`runner_trampoline.c:3503-3514`).
- In this census 153 slots are mapped across 46 runners.
- **Thread events.** Up to L:18329 there are 186 `native_thread_slot_create` and 185 `native_thread_slot_exit` events.

`prot_none_reserve` per runner:

| part | bytes | evidence |
|---|---:|---|
| inherited `0x8ff804000-0x900000000` tail | 8,372,224 | **measured** L:18347 |
| main-stack guard (template L:88, type 0) | 16,384 | **derived** |
| **base** | **8,388,608** | |
| PROT_NONE island halves and non-DIRECT projection blocks | runner mean 544,590 (0 to 13,975,552) | **measured** (`worker.c:976-990`; `memory_attribution.h:105-124`) |

### 1c. Zygote, idle runner, pid 6051

- **Zygote 5699** = 37,355,520 B (L:18336). Parts:
  - payload RWX 9,977,856;
  - payload RW 11,337,728, which still contains `zygote_only` (1,048,576 vmmap buffer + 8,192 × 16 reap array = 1,179,648, `runner_zygote.c:113-134`);
  - `.bss` tail 491,520;
  - rows 7-14 (2,097,152 + 2,719,744 + 1,703,936 + 638,976);
  - `prot_none_reserve` 8,388,608.

  The `unknown` part is 28,966,912 (L:18337). The zygote has unmapped all four runner arrays: 89,128,960 B, `runner_trampoline.c:1349-1364`, `runner_zygote.c:1013`, so `control_slot_stacks` = 0.
- **Idle runner** = zygote − `zygote_only` 1,179,648 + time page 16,384 + slot base 1,703,936 = 37,896,192 B. This is exact (L:18343).
- **Active runner baseline** = idle + `descriptor_reservation` 1,048,576 = 38,944,768 B.
- **pid 6051**: its `unknown` 79,593,472 = 28,852,224 + 50,741,248. The extra 50,741,248 B is its worker-owned islands, heap, dispatch and projection, unlabelled because `metadata_complete:false` (L:18408).

### 1d. Supervisor 5698 = 2,408,660,992 B (L:18329-18335; 882 vmmap entries)

| part | bytes | status / evidence |
|---|---:|---|
| guest RAM: shm `/lkl_phys_mem_<pid>`, `mem=2048M`, one MAP_SHARED view at 0x50000000 | 2,147,483,648 | **measured** L:18331. `posix-host.c:909-923,1012-1016`; `bootmem.c:19-24`; `runtime_stage.c:881` |
| payload RWX | 9,977,856 | **measured** L:18334 |
| payload RW, including `zygote_only` (kept in the supervisor) | 11,337,728 | **measured** L:18332 |
| `.bss` tail (the supervisor unmaps only the four arrays, `runtime_stage.c:728`) | 491,520 | **derived** (`nm`) |
| system modules + shared page | 3,211,264 | **measured** census `other` L:18329. That is 491,520 more than the zygote; the zygote drops every inherited entry below 4 GiB (`runner_zygote.c:965-1003`). Template supervisor-type process 3128 also has exactly 3,211,264 |
| main stack 2,097,152 + module `.bss` 1,703,936 + small pieces 638,976 | 4,440,064 | **derived**: the zygote is a fork of the supervisor (`runtime_stage.c:701`) |
| libc heap entry 0x884a38000 | 10,027,008 | **measured** L:18333 |
| libc heap entry 0x8853c8000 | 9,371,648 | **measured** L:18335 |
| **subtotal of `unknown` identified above** | **48,857,088** | |
| `unknown` not attributable from the logs | **86,900,736** | see below |
| `control_slot_stacks` | 117,030,912 | see below |
| `prot_none_reserve` (0x8ff8… tail, carved from the bottom: 7,143,424 at L:4739 → 6,356,992 at 0x8ff9f0000 at L:16944; plus guards) | 8,388,608 | **measured** L:18330. The split at this census is not in the top 5 |
| **total** | **2,408,660,992** | |

**`control_slot_stacks` 117,030,912** is the union of two sets:

- **(a) The released-array hole.** These are bytes mapped into the address range the supervisor released at `runtime_stage.c:728`: the 64-slot control/service/signal arrays, [0x2022e0000, 0x2076e0000) = 88,080,384 B. Non-fixed `mmap(NULL)` is first-fit just above the image (`NATIVE_OWNERSHIP_DESIGN.md:30`). Anything mapped there therefore inherits this label: control views (`control_page.c:956`), pthread stacks, LKL host maps.
- **(b) Worker-list control views.** These are control views reported by the worker list (`worker.c:910-932`):
  - 1,179,648 per live `guest_worker` (16 × 65,536 = 1,048,576 of that is bulk);
  - 131,072 per VM projection channel.

At least 117,030,912 − 88,080,384 = 28,950,528 B lies outside the hole (**derived** bound).

Not logged:
- the count of live `guest_worker` channels at census time;
- how full the hole is;
- the pthread count.

So this bucket cannot be split into control-view, bulk and pthread-stack bytes from existing records. (Measured elsewhere: the PS5 default `pthread_attr_getstacksize` is 65,536, from `artifacts/ps5/20261023T000855Z-w0-busybox-init/04-payload-log.stdout:144`, `"kernel_driver":65536`. Each `kernel_driver` thread, one per guest process at `worker_process.c:3879`, uses default attrs.)

**`unknown` residual 86,900,736** is the part of the 882 entries not covered by the rows above. Candidates, all present in the code:
- further libc heap chunks (e.g. 0x880598000, 7,077,888, seen at L:4740…L:16943 and below the top-5 cut at L:18335);
- pthread stacks outside the hole: `kernel_driver` per process, LKL host threads `posix-host.c:375`, timers `:676`, `worker_process.c:920,6051`;
- the LKL init fiber, 65,536 + 2 pages (`fiber.c:15,155-163`);
- control views outside the hole that the worker list no longer reports;
- low mappings below 4 GiB.

Their individual sizes are not in any log (§6).

**Empirical fit** over the 8 censuses (no mechanism implied): supervisor non-guest ≈ 36,426,320 + 1,391,904 × runners + 1,056,453 × runner slots. The largest residual is 7.8 MB. Neither count alone fits: runners only gives a 40 MB residual, cumulative spawned processes alone gives 42 MB.

## 2. Growth over time (all 8 censuses of 20261028T074948Z)

| # | total line | procs | runners | total bytes | sup non-guest | sup cs | sup unknown | runner sum | runner mean | slots | islands | runner island rx+rw | heap | dispatch | runner cs | runner pn | runner proj | runner unknown |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---:|
| 0 | 4808 | 10 | 8 | 3,228,712,960 | 86,671,360 | 20,234,240 | 57,786,368 | 957,202,432 | 119,650,304 | 35 | 20 | 240,517,120 | 162,414,592 | 13,680,640 | 50,790,400 | 83,722,240 | 90,652,672 | 315,424,768 |
| 1 | 7557 | 24 | 22 | 5,883,723,776 | 127,926,272 | 37,306,368 | 82,116,608 | 3,570,958,336 | 162,316,288 | 56 | 80 | 1,037,565,952 | 533,774,336 | 43,253,760 | 84,279,296 | 204,357,632 | 439,779,328 | 1,227,948,032 |
| 2 | 9025 | 10 | 8 | 3,419,308,032 | 89,194,496 | 20,168,704 | 60,293,120 | 1,145,274,368 | 143,159,296 | 43 | 20 | 259,391,488 | 165,920,768 | 12,648,448 | 61,800,448 | 83,263,488 | 118,177,792 | 444,071,936 |
| 3 | 10997 | 25 | 23 | 5,874,597,888 | 157,122,560 | 62,226,432 | 86,458,368 | 3,532,636,160 | 153,592,877 | 81 | 72 | 914,096,128 | 595,984,384 | 46,366,720 | 119,013,376 | 212,320,256 | 468,058,112 | 1,176,797,184 |
| 4 | 13884 | 26 | 24 | 6,607,880,192 | 177,160,192 | 75,350,016 | 93,388,800 | 4,245,880,832 | 176,911,701 | 109 | 97 | 1,374,650,368 | 902,004,736 | 79,986,688 | 157,876,224 | 221,528,064 | 661,241,856 | 848,592,896 |
| 5 | 16026 | 27 | 25 | 7,501,889,536 | 217,726,976 | 103,956,480 | 105,381,888 | 5,099,323,392 | 203,972,936 | 136 | 88 | 1,244,921,856 | 794,886,144 | 74,711,040 | 195,362,816 | 230,899,712 | 576,487,424 | 1,982,054,400 |
| 6 | 17116 | 25 | 23 | 7,583,809,536 | 205,357,056 | 91,734,016 | 105,037,824 | 5,008,506,880 | 227,659,404 | 127 | 95 | 1,418,756,096 | 930,283,520 | 87,293,952 | 181,993,472 | 205,242,368 | 721,174,528 | 1,463,762,944 |
| 7 | 18667 | 48 | 46 | 10,757,013,504 | 261,177,344 | 117,030,912 | 135,757,824 | 8,310,996,992 | 180,673,848 | 153 | 211 | 2,906,030,080 | 1,762,820,096 | 150,552,576 | 225,640,448 | 410,927,104 | 1,479,180,288 | 1,375,846,400 |

- **Columns.** Everything is measured from the census records. `slots` = Σ (cs − 327,680)/1,376,256. `islands` is decoded from `island_rx` (§3).
- **Census 6.** The census and attribution lines for pid 5959 are missing from the log. Its 185,106,432 B is in the census total but not in "runner sum".
- **Runner `unknown` in every census** = 28,852,224 × active + 27,803,648 × idle + the worker bytes of runners with incomplete metadata. That last term per census: 86,704,128 / 595,296,256 / 215,351,296 / 515,293,184 / 158,236,672 / 1,262,845,952 / 831,111,168 / 50,741,248, from 1/4/1/6/3/6/2/1 runners.
- **Zygote** is constant at 37,355,520 in all 8.

**Cross-run peaks (measured).** Runner `unknown` differs between payloads only through image size.

| run | total line | procs | total bytes | mean runner |
|---|---|---|---:|---:|
| 035645Z | L:10626 | 34 | 8,550,858,752 | 191,761,920 |
| 045400Z | L:10012 | 27 | 7,794,540,544 | 215,988,306 |
| 054031Z | L:12049 | 30 | 7,895,449,600 | 196,061,477 |
| 060730Z | L:12192 | 26 | 7,685,439,488 | 220,683,605 |
| 070924Z | L:18620 | 50 | 10,943,365,120 | 176,945,493 |
| 074948Z | L:18667 | 48 | 10,757,013,504 | 180,673,848 |

| payload | active-runner `unknown` | idle-runner `unknown` |
|---|---:|---:|
| 035645Z | 28,770,304 | 27,721,728 |
| 045400Z / 054031Z / 060730Z | 28,786,688 | 27,738,112 |
| 070924Z | 28,868,608 | 27,820,032 |
| 074948Z | 28,852,224 | 27,803,648 |

- **064856Z** has only one supervisor-only census.
- **Late single-process censuses.** 070924Z L:21130-24745 reports `processes:1`, yet `external_user_runner_ready` events continue there (406 → 483). The tree walk (`census_tree_members`, `control_page.c:256-289`) follows `ppid` only and has lost the runners. The tail single-process censuses of 045400Z (L:10786+) and 035645Z (L:11996+) have the same shape. None of these are used here.

### What scales with what (from the data above)

| driver | coefficient (bytes) | evidence |
|---|---|---|
| per runner, fixed birth (idle) | 37,896,192 | exact, §1c |
| per runner, first projection/exec | +1,048,576 (descriptor table) | exact, §1a row 5 |
| per extra guest-thread slot (high-water, not released at thread exit) | 1,376,256 | exact, §1b |
| per island i (RX view + RW alias, sizes 1, 2, 4, 8, then 16 MiB each, each minus a 16,384 runtime page) | 2 × (S_i − 16,384): 2,064,384; 4,161,536; 8,355,840; 16,744,448; then 33,521,664 each | every `island_rx` value fits Σ(S_i − 16,384) exactly, e.g. 4 islands = 15,663,104, 6 = 49,184,768 |
| dispatch relocation (one table, size doubling) | 2^k MiB + 16,384 (1,064,960 … 16,793,600) | measured values, `worker.c:867-871` |
| translator heap (`heap_region`) | empirical ≈ −16.3 MB + 11.8 MB × islands (rms 12.7 MB); mean 38,322,176 | regression over the 43 complete runners at census 7 |
| guest projection (DIRECT 16 KiB views of guest RAM) | per guest working set: median 14,548,992, mean 32,870,673, max 435,027,968 (pid 6001) | measured |
| PROT_NONE projection/island extras | mean 544,590 | measured |
| supervisor | ≈ 36.4 MB + 1.39 MB × runners + 1.06 MB × slots (fit, §1d) | measured fit |
| fixed, independent of runners | guest RAM = PAGE_ALIGN(mem); zygote 37,355,520 | `bootmem.c:19-24`; measured |

## 3. Per-runner cost formula (measured coefficients)

```
runner_bytes = 37,896,192                              birth: image 20,627,456 + stack/modules/libc 7,159,808
                                                       + time page 16,384 + reserve 8,388,608 + slot base 1,703,936
             + 1,048,576 × [has projected/exec'd]
             + 1,376,256 × (slots_highwater − 1)
             + Σ_islands 2 × (S_i − 16,384)            S = 1, 2, 4, 8, 16, 16, … MiB
             + dispatch (2^k MiB + 16,384, or 0)
             + heap_region
             + guest_projection (16 KiB DIRECT views)
             + prot_none extras
```

The birth parts are: image (§1a rows 1-4) 20,627,456; stack, modules and libc (rows 7-14) 7,159,808; time page 16,384; reserve 8,388,608; slot base 1,703,936.

Census-7 means per runner (46 runners), all measured:

| term | mean bytes |
|---|---:|
| birth | 37,896,192 |
| descriptor (44 of 46) | ≈ 1,002,982 |
| extra slots (107 / 46 × 1,376,256) | 3,201,291 |
| islands RX + RW | 63,174,567 |
| dispatch | 3,272,882 |
| heap | 38,322,176 |
| projection | 32,156,093 |
| PROT_NONE extras | 544,590 |
| pid 6051 unlabelled share | 1,103,071 |
| **total** | **180,673,848** |

**50 live runners.** These are projections from the census-7 coefficients. They are not measurements.

| mem | guest RAM | supervisor non-guest | zygote | 50 × 180,673,848 | total |
|---|---:|---:|---:|---:|---:|
| 2048M | 2,147,483,648 | 261,177,344 (measured at 46) to 281,714,247 (fit at 50) | 37,355,520 | 9,033,692,400 | **11,479,708,912 to 11,500,245,815 B (10.69-10.71 GiB)** |
| 4096M | 4,294,967,296 | same | 37,355,520 | 9,033,692,400 | **13,627,192,560 to 13,647,729,463 B (12.69-12.71 GiB)** |

`mem` changes only the supervisor's single guest-RAM view (`bootmem.c:19-24`). Runner projection is per mapped 16 KiB granule (`worker.c:976-990`). This build logs no evidence that the guest working set depends on `mem`.

## 4. UML comparison (per process; `vendor/lkl/arch/um`)

In UML:
- The kernel process maps the whole physmem file once (`arch/um/kernel/physmem.c:93-95`).
- Each user process is created by `clone(CLONE_FILES|SIGCHLD)` of the kernel process (`os-Linux/skas/process.c:289-292`), so it is a fork with no `CLONE_VM`.
- It then maps one STUB_CODE page (`:223-224`) and 2 STUB_DATA pages (`:232-234`, `as-layout.h:26`).
- After that it maps one physmem page per present PTE (`kernel/tlb.c:89`, `os-Linux/skas/mem.c:178`).

| our category (per runner) | our mean bytes | UML counterpart per process | UML bytes |
|---|---:|---|---|
| island_rx + island_rw_alias | 63,174,567 | none: guest code runs natively, syscalls are trapped by ptrace | 0 |
| heap_region (translator) | 38,322,176 | none | 0 |
| dispatch_relocation | 3,272,882 | none | 0 |
| descriptor table | 1,048,576 | none | 0 |
| control_slot_stacks: control view 1,179,648 per slot + service/signal stacks 196,608 per slot | 1,703,936 + 1,376,256 × extra slots | STUB_CODE + STUB_DATA, one set per mm (threads share it) | 3 pages (12 KiB at 4 KiB pages; 48 KiB at 16 KiB) |
| guest_projection | 32,156,093 | physmem page views of the process's present pages | same class: per mapped page |
| time page | 16,384 | none mapped by the stub | 0 |
| payload image + modules + stack + libc (runner `unknown`) | 28,852,224 | inherited from the kernel process by the `clone` without `CLONE_VM` | Linux host: copy-on-write, so ≈ 0 until written. Under the measured PS5 charge model (fork duplicates the private charge): the kernel process's full private mapping |
| inherited 8 MiB PROT_NONE + guards | 8,933,198 | inherited by the clone, if present in the parent | same rule as the row above |
| supervisor control views (1,179,648 per worker) | §1d | stub data pages live inside physmem, which is already mapped | 0 extra |

## 5. Items not determinable from existing logs and code

None of these needs a new native operation. Each is a field that existing code already computes or walks but does not emit.

1. **Supervisor `unknown` residual 86,900,736 and the split of `control_slot_stacks` 117,030,912** into control view / bulk / pthread stack / LKL host map / libc heap.
   - Missing: a per-entry record (`kve_start`, `kve_end`, `kve_type`, `kve_protection`, `kve_flags`, `kve_ref_count`, and the source split) for every vmmap entry, not only the top 5.
   - Where: the census loop already visits every entry (`control_page.c:457-526`). It emits only `CENSUS_TOP_ENTRIES` = 5 (`:306`, `:538-541`).
2. **Live supervisor control-channel count** (ordinary and projection) at census time.
   - Where: `freebsd_worker_memory_ranges` already walks `census_workers` and counts these views (`worker.c:895-933`). The count is not emitted.
3. **Supervisor and runner thread counts and stacks.**
   - Where: `freebsd_native_thread_census` / `freebsd_native_tree_census` exist (`control_page.c:198-304`). This run never calls them: no `native_thread_state` records in L.
4. **Names of system modules A/C/D** behind 2,719,744 + 1,703,936 + 212,992 + 65,536 B.
   - `kve_path` is empty for these entries on PS5, both in the template and in the census. The only identifiers are address, size and protection.
5. **Small runner pieces (rows 10-14) in this exact payload.** They come from the 20261022 template and match to the byte in the residual. A per-entry dump (item 1) for a runner would turn them into measurements.
