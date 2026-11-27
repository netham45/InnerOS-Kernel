# Native address-space ownership on PS5

Status: design. Revision 2 replaces Model C (closure), which probe N1
rejected, with **Model D: native allocation discipline**. Revision 2.1
adds the N2 charge results and the N3 freestanding results (§0.3, §0.4,
§2.4, §6), and native death containment (§4.1). References are to HEAD
`3c1186f0` unless stated. Tags: **[OBS]** = observed in an artifact or in
source; **[INFERENCE]** = not yet measured.

## 0. Facts

### 0.1 `MAP_EXCL` gives no protection

**[OBS]** `artifacts/ps5/20261028T070734Z-map-excl-overlap/`:
`mmap(addr, 32 MiB, PROT_NONE, MAP_PRIVATE|MAP_ANON|MAP_FIXED|MAP_EXCL)`
over a live 32 MiB anonymous mapping returned `addr` with errno 0. Every
"fixed+EXCL succeeded, so the range was vacant" assumption is false. A real
crash came from this: a CODE range overlapped a live native island (the
supervisor bug fixed in `52149082`), and the fixed+EXCL map silently
overwrote live JIT code.

### 0.2 N1 (`artifacts/ps5/20261028T081841Z-native-closure-restructured/`, firmware `0x10600006`)

| Finding | Evidence (`04-payload-log.stdout`) |
|---|---|
| `MAP_FIXED|MAP_GUARD` fails with `EBADF`. **PS5 has no guard primitive** | `case=guard_install … errno=9 outcome=UNAVAILABLE` |
| A private anonymous `PROT_NONE` closure fails. The first gap (1.46 GiB at `0x4000`) mapped; the next single 7.13 GiB `mmap` returned `ENOMEM`; 1 of 10 gaps installed | `case=none_anon_install installed=1 … errno=12` |
| The untouched `PROT_NONE` mapping shows in vmmap as `type=0 prot=0 flags=0`, exactly like the inherited guard entry | `case=guard_entry start=0x4000 end=0x572b0000 type=0` |
| The probe process has no grows-down stack inside W | `stack_gaps=0`, `case=stack_gap_limit … count=0` |
| All 2000 non-fixed `mmap(NULL)` calls returned **the same address, `0x200dc4000`**, the first fit just above the payload image at `0x2_0000_0000`. The non-fixed map of the JIT object also returned `0x200dc4000` | `foreign_storm … lowest=0x200dc4000 highest=0x200dc4000`; `jit_nonfixed_map returned=200dc4000` |
| The 64 `malloc` calls (1–8 MiB) returned `0x880678020…0x8822e8020`. That is the libc heap region near 34 GiB, next to the inherited 8 MiB `PROT_NONE` at `0x8ff800000` (`MEMORY_ARCHITECTURE_REVIEW.md:66`). These are a **second** cluster, not part of the `0x200dc4000` cluster | `op=malloc phase=after result=…` |
| `inside_window=2065` = 2000 mmaps + 64 mallocs + 1 JIT map. **Every foreign allocation landed inside W** | `case=foreign_storm … inside_window=2065` |
| `flexible_memory bytes=0` came from a probe bug: the probe declared `size_t (*)(void)` (`ps5/probes/native-closure.c:46`), but the API is `int sceKernelAvailableFlexibleMemorySize(size_t *out)`. With the correct signature, N2 shows the API is useless anyway (§0.3) | §8 |
| The fork result is invalid (`receipt=-1`; census fields zeroed) | §8 |
| The hint and slot-reuse cases **never ran** (no `hint` line in the log) | — |

### 0.3 Memory charge: N2 (`artifacts/ps5/20261028T084152Z-flexible-charge/`, EXIT 0)

**[OBS]** All of the following were measured in a single process with no
page touched:

- **Private anonymous virtual size is charged**, whether it is
  `PROT_NONE` or untouched RW.
  - Holding 1 GiB chunks, the 7th chunk failed with `ENOMEM` at 6 GiB
    held. The result is the same for `PROT_NONE` (`total_none`) and
    untouched RW (`total_rw_untouched`).
  - A single `PROT_NONE` mapping succeeded at 0.5–6 GiB. The probe's safety
    margin skipped 8 GiB.
  - So the cap is a **total**, about 6–7 GiB, not a per-mapping limit. N1's
    1.46 GiB success followed by a 7.13 GiB `ENOMEM` (8.59 GiB in total)
    fits it.
- `munmap` returns the charge immediately: release one chunk, then remap
  succeeds (`return_none`).
- `mprotect` RW↔`PROT_NONE` does not change it.
- `fork` while holding 2 GiB `PROT_NONE` succeeds.
- `sceKernelAvailableFlexibleMemorySize` returned rc 0 and the constant
  **8,555,331,584** in every phase, whatever was mapped. **Never use it as
  a budget signal.**
- Two `MAP_SHARED` views of 1 GiB `SHM_ANON` and a 256 MiB JIT object with
  RX + RW views all mapped. Their charge against the cap was **not
  measured**.

**Scope of the cap: unknown.**
- [INFERENCE] The Ubuntu run `20261028T074948Z-ubuntu-init` (README
  FS-cache section) points to a **system-wide** or tree-wide budget, not a
  per-process one.
  - At about 246 s, three small island/table `PROT_NONE` pre-reservations
    (16, 8 and 8 MiB) failed in processes far below 6 GiB (Main: 6056 held
    about 83 MB).
  - This happened with 10.7 GB mapped across 48 native processes.
- The census total includes shared views, so it is not directly comparable
  with N2's private 6 GiB.
- [INFERENCE] P1 fits the same picture: fork failed while the parent held
  29 × 64 MiB = 1.8 GiB of private `PROT_NONE` and was creating its third
  child (`FOOTPRINT_DESIGN.md:43-44`). If each fork child duplicates the
  charge into one shared budget, that is about 4 × 1.8 ≈ 7.3 GiB, above
  the cap. N2's single fork at 2 GiB (about 4 GiB in total) stayed below
  it.
- N2b (§6.2) settles the scope.

### 0.4 Allocation sources: N3 (`artifacts/ps5/20261028T084210Z-runner-freestanding/`, no exit status)

**[OBS]** Each step diffs the vmmap before and after:

- **No new entry** from: JIT create and alias; `sigaltstack`/`sigaction`/
  `sigprocmask` through the libkernel_sys pointers; signal delivery by
  `thr_kill2(self)` on a fixed altstack; `thr_new` plus `thr_exit` on a
  fixed stack; `shm_open`, `ftruncate`, `fstat`, `pwrite`, `pread` and
  `sysctl`.
- The `birth_loader` step showed no change, because the libraries were
  already loaded in the payload.
- The fixed JIT RX/RW maps produced exactly their own entries (type 3,
  prot 5 and 3).
- The one `FAIL vmmap_foreign step=thr_kill2_signal` is a **probe false
  positive**. The owned altstack entry at `0x200000000–0x200010000` changed
  in place from type 0 to type 1 when signal delivery first touched it,
  with the same range and protection. The diff must treat an in-place
  type 0→1 change on an expected range as "touched", not "foreign".

**The console was lost.** The log ends mid-line inside
`RESULT case=syscalls ftruncate=0 s…`, after the last complete step
`sysctl`. The code that follows (`ps5/probes/runner-freestanding.c:439-508`)
is:
1. the `syscalls` CHECK;
2. `close(shm fd)` and a vmmap step;
3. `fork_case`: a native `fork()` while the JIT RX/RW views are mapped,
   followed by a vmmap snapshot in the child.

`hint_case` never ran. Because the log was cut mid-line, the failing step
cannot be pinned more precisely than "at or after the `syscalls` summary".
The new operation, never exercised by a standalone probe before, is
**fork with live JIT views**. That step is marked console-dangerous; every
replay excludes `fork_case` and `hint_case` until each runs as an isolated
probe.

[INFERENCE] Production runners already `fork` with live islands
(`RUNNER_REQUEST_FORK`; the Ubuntu runs logged hundreds of forks), but they
do so with the zygote-assigned runner credentials. So this is not evidence
that runner fork is unsafe.

## 1. Every native allocation source in a runner (question 1)

**Birth** ends when the supervisor takes the birth census:
`ext_reserve_native` → `guest_worker_native_ranges`
(`src/lkl/worker_process.c:1514-1546`, `host/freebsd/worker.c:9979-10197`).
This happens after the runner has reported ready
(`runner.c:147-151`) and jumped into `runner_trampoline_external_enter`,
from which it never returns to libc. Everything mapped before the census
is a **birth-native** mapping, and Linux reserves it as today. Model D is
only about what happens **after** the census.

| # | Source | Phase | Placed by | Where | Under D |
|---|---|---|---|---|---|
| 1 | Payload image, rtld, system modules, shared page, main stack | before zygote | kernel at exec | image at `0x2_0000_0000` (inside W) | birth-native |
| 2 | Zygote libc heap (jemalloc region around `0x88xxxxxxx`) and the inherited 8 MiB `PROT_NONE` at `0x8ff800000` | before zygote | libc | inside W | birth-native |
| 3 | Zygote child `receive_start` `malloc`/`calloc` (`runner_zygote.c:508,564`) | birth | libc | libc heap (row 2); a new chunk would land at the `0x200dc4000` first fit | birth-native (before census) |
| 4 | `dlopen("libkernel_web.sprx")` fallback (`runner_trampoline.c:281`), `dlopen(libkernel_sys.sprx)` (`:309`, from `runner_trampoline_prepare` → `runner_native_signal_prepare`, `:1419`), all `dlsym` | birth | kernel dynlib loader (non-fixed) | first fit (`0x200dc4000` cluster) | birth-native **only if** it finishes before the census. It does today: `prepare` runs before `report_external_ready`. Make it explicit (§3.1) |
| 5 | Root control, root stacks, time page (`runner_trampoline.c:1422,1458,1464`; `runner.c:125`) | birth | us, fixed | runner-private range / time page | owned |
| 6 | `fork_child_enter` parent-control alias: `mmap(0, RUNNER_CONTROL_MAPPING_BYTES, …, MAP_SHARED, RUNNER_CONTROL_FD)` (`runner_trampoline.c:3663`) | **post-birth, every native fork** | us, **non-fixed** | first fit | **violation**: becomes fixed (§3.2) |
| 7 | `map_private_code_island` staging view: `mmap(0, length, PROT_READ, MAP_SHARED, code_fd, offset)` (`:1638`) | post-birth (supervisor code path; fork re-map `:3708`) | us, **non-fixed** | first fit | **violation**: replace with raw `pread` (§3.2) |
| 8 | `RUNNER_REQUEST_MMAP` with address 0 (`memory_slot_valid` `:2858-2864`; `execute_memory` `:2903-2913`), sent by `worker.c` `native_memory` non-fixed callers (`:17387`, `:17842`) | post-birth | us, **non-fixed** | first fit | **violation**: request rejected; the legacy callers are deleted (§3.5) |
| 9 | `sceKernelJitCreateSharedMemory` / `…AliasOfSharedMemory` (`runner_trampoline.c:1595,1604,2120,2131`) | post-birth, every island | libkernel → syscall | **[OBS]** N3: descriptors only, no vmmap change | proven (P2) |
| 10 | `runner_native_sigaltstack`/`sigaction`/`sigprocmask` (libkernel_sys) per slot (`:3418`); `fstat` (`:3497`) | post-birth | libkernel/libc stubs | **[OBS]** N3: no vmmap change | proven (P2) |
| 11 | `thr_new` with our fixed stack and TLS (`:3607`), and `thr_exit` | post-birth | kernel | **[OBS]** N3: no vmmap change | proven (P2) |
| 12 | Signal delivery (pause/profile/fault) on our fixed `sigaltstack` | post-birth | kernel | **[OBS]** N3: no new entry. The owned altstack entry changed in place from type 0 (objectless) to 1 (`DEFAULT`) on first touch, with the same range and protection | proven (P2) |
| 13 | `sysctl KERN_PROC_VMMAP` into our buffer (`runner_translator.c:1131-1137`) | post-birth | kernel copies out | our buffer | none |
| 14 | Native `fork` (`:4162`) | post-birth | kernel | copies existing entries. **Unmeasured:** N3 lost the console at or after this step (§0.4) | the child is a new runner; §4 |
| 15 | Grows-down stack growth | post-birth | kernel | **[OBS]** N1: no grows-down entry in W | none (re-checked per runner by the census, §3.5) |
| 16 | Translator heap, islands, tables, descriptors, slot channels and stacks, projections | post-birth | us, fixed | Linux grants / runner-private range | owned |

**Answer.** After birth, the runner's own code (trampoline, translator,
islands) uses raw syscalls (`runner_trampoline_syscall6`, `rt_syscall`),
its own heap (`rt_heap`) and no libc allocator (`runner.c:137-138`).
It is **freestanding except for**:

- three non-fixed sites of our own (rows 6–8), which are fixed in §3.

N3 proved that the libkernel calls (rows 9–10), `thr_new`/`thr_exit`
(row 11), signal delivery (row 12), `shm_open`/`ftruncate`/`pwrite`/`pread`
and `sysctl` add no mapping.

Remaining proof:

- **(P1) static:** no post-birth text references any symbol outside an
  allowlist (§6.1);
- **(P3) in situ:** the opt-in native-map census reports `unknown=0` in one
  diagnostic Ubuntu run (§6.4);
- **row 14:** fork with live JIT views, to be measured only by an isolated
  probe after the console incident is understood.

## 2. Model D (question 2)

### 2.1 Invariant D

From the birth census until exit:

- **D1.** Every native `mmap` the runner issues has `MAP_FIXED`. Its target
  lies entirely inside one owned range:
  - the runner-private range `[private_start, +private_length)`;
  - the time page;
  - a Linux grant to the translator (CODE/METADATA);
  - or a Linux VMA being projected.
- **D2.** No code in the runner process issues a non-fixed `mmap` or loads a
  module, directly or through a library.
- **D3.** Native occupancy of W at any time is fully described by:
  - the birth-native set, which Linux reserves;
  - the projection of Linux VMAs;
  - the translator ledger (CODE/HEAP claims plus `rt_ranges`);
  - the static runner-private layout with its slot and descriptor flags.

These are pairwise disjoint because Linux allocates them all from one mm,
and the runner-private range is a Linux reservation.

**Consequence.** A fixed map into an owned range can replace only our own
mapping. No vacancy proof, vmmap walk, `MAP_EXCL` or reserve-before-map is
needed. Holes are harmless again, because nobody places non-fixed mappings
after birth. So `munmap` is allowed again, and Model C's "re-reserve instead
of munmap" rule is **withdrawn**. Under D it would only add charge (§0.3).

D needs two things to hold:

- **Rule O (ownership):** every fixed native map runs only after its owner
  check. Same kind table as revision 1; no new structure. The checks are
  (§3):
  - CODE/HEAP claims under the guest-map lock;
  - projection barred from private and claimed ranges
    (`projection_overlaps_runner_private`, `runner_trampoline.c:2925-2943`;
    `projection_native_range_prepare` `:3005-3021`);
  - slot state plus `thr_kill2 == ESRCH` for slots.
- **Rule G (grant before map):** a Linux grant of VA to the translator must
  not race a queued projection operation on the VMA that previously used that
  VA.
  - Island and metadata replies carry the mm projection generation current
    at grant time.
  - Under the guest-map lock, the runner requires
    `projection_applied ≥ grant_generation` before it records the claim.
  - This is one atomic load.
- **Rule R (release order):** native `munmap`, then ledger release, then
  Linux release. Unchanged from revision 1 and already the order in
  `worker.c:11316-11351`.

The `20261028T070734Z` overwrite was a breach of rule O by the supervisor
(a CODE grant over a live island), not of D2.

### 2.2 The foreign arena: second line of defence

**[OBS]** PS5 non-fixed placement is first fit upward from the address just
above the payload image (`0x200dc4000` in N1). A stray post-birth non-fixed
allocation (a D2 breach) therefore lands in the lowest hole above the image.

- **Rule A.** Before the first external exec, the host configures one
  16 KiB-aligned, 256 MiB Linux-only arena at the runner image's stable
  native first-fit landing point. LKL installs `[lkl-foreign]` in the
  calling managed mm immediately (PID 1 for Ubuntu, potentially PID 2 for
  other stages), even without a bound vmspace; if no managed mm exists,
  only the global layout is recorded. Every fresh exec mm receives the VMA
  before switching mms or placing ELF mappings. Fork inherits the VMA; later
  per-birth reservations of the identical range succeed. Linux mmap,
  PIE and brk placement therefore avoid the arena, and an overlapping
  fixed-address ELF fails exec without replacing an existing process.
  The native landing point is computed from the runner's image layout;
  computing it separately from each birth vmmap was too late for PID 1
  and could find a range already occupied by the guest (`EEXIST` at
  `0x203100000–0x213100000` in F7).
  The original first-fit scan begins at the linked image's ELF header,
  then advances past overlapping native birth vmmap entries. The PS5
  ELF has a **local** `_end` but the C weak reference is undefined (zero);
  using `runner_trampoline_memory_layout.image_end` instead rejected PID 1's
  first birth with `-EIO` in `20261028T153130Z-ubuntu-init`. Arena alignment
  must use a 64-bit mask: `RUNNER_LAYOUT_BYTES` is an unsigned 32-bit
  constant, whose uncast `~(RUNNER_LAYOUT_BYTES - 1)` truncates addresses
  above 4 GiB. `tests/worker_birth_census_host.py` replays the N1 image
  boundary `0x200dc4000`, inherited guard and libc cluster.
  - It is a Linux-only reservation. Natively the arena stays a hole, so it
    costs no charge.
  - No guest VMA, CODE or METADATA grant can land there. A stray allocation
    of 256 MiB or less lands in the arena instead of on top of something we
    own, and it is visible.
- **Detection.**
  - The opt-in census (`projection_native_map_census`,
    `worker.c:15901-15966`) reports any native entry in the arena as
    `native_foreign_arena_entry` with type, prot and path.
  - The runner death snapshot does the same once per death; it already walks
    the vmmap in `worker.c:6565-6741`.
  - There is no hot-path cost.
- The arena gives no protection for strays larger than its free space or
  for allocations made with a hint. D2 remains the rule. The arena only turns
  an unproven D2 assumption into an observable one.
- The libc heap cluster near `0x880000000` is birth-native. Post-birth libc
  `malloc` is a D2 breach (row 3 is the only libc allocator, and it runs
  before the census).

### 2.3 Hint primitive (question 3)

The proposal: `mmap(target)` without `MAP_FIXED`, accepted only if it
returns `target`.

**Not needed for D. Not adopted.**

- D makes no vacant-acquisition decision that a hint could check. Every
  target is owned by construction; vacancy is a consequence of D2 plus
  rule O.
- N1 shows that PS5 non-fixed placement returned the first-fit address
  (`0x200dc4000`) for 2000 requests. [INFERENCE] The kernel may ignore hints
  below the data-segment base, which would make every hinted claim fail. The
  hint case never ran.
- A "safe claim" layer would add an `munmap` on every refused hint and
  could not replace a mapping, which projection, slot reuse and heap commits
  all need.
- The verification value of the hint primitive is fully covered by the
  foreign arena plus the census, at zero hot-path cost.

The hint case never ran: N3 lost the console before reaching it (§0.4). No
further hint probe is planned; the question is closed by design, not by
measurement.

### 2.4 Charge implications (N2c: every mapped view is charged)

**[OBS]** N2c (`artifacts/ps5/20261028T153413Z-native-charge-model/`)
found that creating an unmapped SHM/JIT object costs no native charge.
Every mapped view costs its complete length, independently of protection
or backing type. RX plus RW views of one JIT object cost twice its length;
four 64 MiB views of a 1 GiB object cost 256 MiB. The approximately
6–7 GiB budget is shared across the process tree. The metric is therefore
**total mapped bytes across all runners and the supervisor**, not just
private-anonymous bytes. N2c's console then died; no new standalone
console probe is authorized.

Two rules follow:

- **Rule B (budget).** Count all native mapped bytes across the tree,
  including shared aliases, private anonymous mappings, untouched RW,
  and `PROT_NONE`. Treat every mapped placeholder or ahead-of-need
  commit as real cost.
- **Holes cost nothing.** Under D, holes are safe (§2.1), so every
  placeholder whose only job is to "reserve" or "guard" becomes a hole.

These are **footprint** changes. They ship separately from the D safety
change, in this order:

| Item | Today | Change | Saved [INFERENCE] |
|---|---|---|---|
| Island native pre-reservation (`rt_reserve_native_island` `PROT_NONE` R, then trims) | transient R (2–32 MiB) per island; the failing call in the 246 s ENOMEM | delete: map RX/RW views fixed straight into the claimed CODE grant; +0 guard and tails stay holes (already in the D slice) | R per in-flight island; removes the failing allocation class |
| Island JIT backing | full RX + RW alias (about 29.5 MiB each per runner in `20261028T074948Z-ubuntu-init`) | preserve each full Linux CODE grant but native-map 256 KiB chunks for the first MiB of an island and 1 MiB thereafter, on first write; map only those RX and RW views fixed inside the claim. Do not map unfilled hot or cold spans. Release all mapped chunks before dropping the claim (rule R). `FOOTPRINT_DESIGN.md` §D2.5 documents layout and off-console proof | proportional to unfilled island VA, twice the unmapped RX bytes |
| Projection `RESERVE` (empty/mixed 16 KiB blocks; producer `projection_model.h:262-272`) | previously one private `PROT_NONE` 16 KiB native reservation per non-direct block, including guest `PROT_NONE` VMAs | now `munmap` makes an exact native hole; Linux VMA remains authoritative and Linux-mm fault handling classifies `PROT_NONE` as `SEGV_ACCERR` and absent guest VMA as `SEGV_MAPERR`; worker mirror retains the EMPTY logical block independently of native vmmap. `tests/runner_projection_reserve_host.py` exercises production RESERVE, Linux-mm fault and mirror commit code on the host; PS5 guest fault delivery remains unverified | proportional to guest `PROT_NONE` VA |
| Runner stacks: service and signal stacks per slot (`map_guarded_stack`, `map_thread_stack`) | Model D already maps only the writable 64 KiB interiors; the surrounding 16 KiB guards are native holes, not private `PROT_NONE` allocations. The last census attributed about 342 MB across runners to native stacks/channels (Main), without separate service/signal high-water | Both interiors are canary-filled at slot activation and scanned only at normal LWP retirement/process exit; process maxima are published in `translation_footprint`. Leave 64 KiB sizes unchanged until the next Ubuntu run measures both; then right-size each to twice its measured process maximum, rounded to 16 KiB and no smaller than 16 KiB, in a separate commit. The control channel remains shared memfd (N2b case I prices it) | unmeasured until the authorized census |
| Translator heap commit | small arena grows by a step that doubles from 64 KiB to 2 MiB (`runner_heap_window.h:92-113`) | just-in-time: commit `max(need, 64 KiB)` rounded to 16 KiB; no doubling beyond need. Large extents are already exact | up to 2 MiB per window |
| Inherited 8 MiB `PROT_NONE` at `0x8ff800000` | 8 MiB × each runner (≈8.5 MB `prot_none` per process in the Ubuntu census) | identify (README:2319-2321 gate). If it is a libc heap reserve, release it in the zygote child after the last `malloc` and before the census | up to 8 MiB per runner |
| Zygote guard reservation mode (`runner_zygote_guard_reserve` with `PROT_NONE` + `MAP_EXCL`) | per ET_DYN reservation (non-external mode only) | deleted with the guard code (§3.1) | — |
| Translator heap windows (256 MiB) | **Linux-only** reservation; natively only committed steps are mapped (`rt_heap_reserve` `runner_translator.c:319-349`, `runner_heap_window.h:89-115`) | unchanged | none: windows are not a native charge |

## 3. Per-site rules (question 4 and slices)

Notation:

- **fixed(R)** = `mmap(R, …, MAP_FIXED)` **without `MAP_EXCL`** after the
  rule O check.
- A result ≠ `R` from a `MAP_FIXED` call is a kernel-contract violation: abort
  the runner. Never `munmap` the returned address.
- Release = `munmap(R)` in rule R order.

### 3.1 Birth: `runner_zygote.c`, `runner.c`, `runner_trampoline.c` prepare

| Site | Rule |
|---|---|
| `prepare_guest_guards` / `install_guest_guards` / `runner_zygote_guard_reserve` / `runner_zygote_guarded_range` / `runner_zygote_full_guards` / `runner_zygote_reservations` (`runner_zygote.c:111-319,764-783`) and the `GUARD_PREP` spawn step | **Delete on PS5.** `MAP_GUARD` is unavailable (N1), and closure is withdrawn. Consumers to delete as well: `elf_loader.c:44-54` `fixed_new_mapping_flag` (always plain `MAP_FIXED`), `:1713-1715` (Prospero ET_DYN placement belongs to the non-external legacy path, §3.5), `runner_translator.c:1068,1179` |
| `release_low_inherited_mappings` (`:979-1007`) | unchanged (zygote-side, pre-birth) |
| `release_child_statics` (`:1010-1014`), `release_idle_thread_slots` (`runner_trampoline.c:1328-1344`), `release_zygote_reservations` (`:1349-1365`) | **Keep `munmap`.** Holes inside the Linux-reserved private range are safe under D |
| `runner_trampoline_private_code_prepare` and `runner_native_signal_prepare` (`dlopen`/`dlsym`) | Keep. Add a runner-local `birth_closed` flag that is set immediately before `report_external_ready` (`runner.c:148`). Any `dlopen`/`dlsym` wrapper, and the three D-violation sites, abort if it is set (cold-path assert) |
| Census ordering | The supervisor's `ext_reserve_native` must run **after** the ready report (already the case). Assert it in `worker_process.c` |

### 3.2 Runner-private range and runner requests: `runner_trampoline.c`

| Site | Rule |
|---|---|
| Root control `:1422-1427`, root stacks `:1250-1271`, lazy descriptor table `apply_descriptor` `:2974-2982`, slot channel `:3516-3519`, slot stacks `:3369-3389,3553-3573`, reimage descriptor `:4130-4138` | fixed; drop `MAP_EXCL` (`:1261,1425,2978,3519,3557,3564`). Stacks: map only the RW interior; guard pages stay holes (§2.4) |
| Slot reuse `:3503-3515` | Replace the old channel directly with one `MAP_SHARED|MAP_FIXED` after the `ESRCH` proof; delete the preceding `munmap`. The current gap between the munmap and the new map is safe under D, but replacing directly removes a failure window and a syscall |
| Slot failure cleanups `:3383,3559-3570,3617` | `munmap` (unchanged) |
| **Row 6** `fork_child_enter` parent-control alias `:3663` | Add `fork_alias_reservation[RUNNER_CONTROL_MAPPING_BYTES]` to the runner-private NOBITS layout, page-aligned and released in the zygote like the slot arrays. The fork child maps the alias there with `MAP_SHARED|MAP_FIXED` and `munmap`s it after the handshake (`:3794`) |
| **Row 7** `map_private_code_island` staging `:1638-1663` | Replace the staging `mmap(0)` + copy loop + `munmap` with raw `SYS_pread(code_fd, writable, length, offset)` looped to completion |
| **Row 8** `RUNNER_REQUEST_MMAP` (`memory_slot_valid` `:2801-2868`, `execute_memory` `:2870-2923`) | Require `MAP_FIXED` and reject address 0 and `MAP_EXCL`. Delete the non-fixed out-of-range unmap path `:2903-2913`. Fixed anonymous requests are allowed only inside a translator claim registered for RLT0 (§3.4), checked under the guest-map lock |
| `RUNNER_REQUEST_RELEASE_TRANSLATION` (control ABI 39) | RLT0 unmaps precise CODE support and JIT views, then sends an exact CODE-claim release under the runner guest-map lock before Linux frees the grant (rule R). REIMAGE releases remaining CODE claims only after those views are gone. |
| Projection MAP/UNMAP/PROTECT `:3085-3152` | Unchanged syscalls. Delete the guard-taint calls (`:3019,3124-3126,3161-3163`). A displaced result aborts the runner |
| Projection RESERVE (`runner_trampoline.c:RUNNER_PROJECT_RESERVE`) | Model D initially retained native `PROT_NONE`. The separate footprint cutover now issues exact native `munmap` under the same ownership lock (§2.4), preserving the logical Linux-mm EMPTY mirror and guest `SEGV_ACCERR` semantics. |
| `projection_native_range_prepare` `:3005-3021` | Check CODE **and HEAP** claims. Delete `guest_guard_taint` |
| JIT map failure `:2213-2252` | Delete the displaced-address `munmap`s and the `PROT_NONE` restores `:2239-2244`. On a failed fixed map: `munmap` both requested ranges, then return the error |
| Guard-taint list, `guest_guard_untouched`, orphan-witness state (`:208-216,1953-2031`) | Delete. Ownership comes from grants, not history |
| **Row 9/10 allowlist** | JIT create/alias, `runner_native_sigaltstack`, `fstat` stay, pending N3 |

### 3.3 Translator (RLT1): `runner_translator.c`, `runner_heap_window.h`

| Site | Rule |
|---|---|
| `rt_heap_reserve` `:321-349` | After the Linux METADATA grant and `rt_range_add`, take the guest-map lock, check rule G and register a **HEAP** claim. No native syscall |
| `rt_heap_map` `:304-310` | fixed RW; drop `MAP_EXCL`. No lock (the HEAP claim excludes projection) |
| `rt_heap_unmap` `:312-317` | `munmap` (unchanged) |
| `runner_heap_window.h:107-113,235-246` | A result ≠ requested address from `MAP_FIXED` → `__builtin_trap()`; delete `unmap(mapped)`. A failed commit (negative result) → mark the window unusable (as today) |
| `rt_reserve_native_island` `:1080-1278` | Lock → claim/`rt_ranges` overlap check (keep) → rule G → `guest_code_claim` → unlock. **No vmmap snapshot, no `PROT_NONE` pre-map, no EEXIST/guard fallback.** Delete `rt_preflight_vmmap_*` (`:991-1072`), `rt_preflight_vmmap_buffer`, the guard-fallback traces, `native_preflight_orphaned`, the `runner_zygote_guarded_range` use and the island-stage RESERVE breadcrumb, or turn it into "CLAIM" |
| Island trims `:1424-1440` | Delete (no pre-map, so nothing to trim) |
| `rt_code_map` / JIT RX+RW fixed maps (`runner_trampoline.c:2161-2186`) | fixed, under the guest-map lock as today |
| `rt_unmap_code_claim` `:1280-1289`, failure paths `:1403-1423`, `runner_translator_reimage` `:1900-1936` | `munmap` the mapped views, release the claim, release Linux (rule R). Unmap the views only, not the whole reservation, because there is no pre-map |
| `rt_memory` `:822-908` | `SYS_mmap`: no `MAP_EXCL`; a displaced result → abort; delete the displaced `munmap`/taint/orphan path `:841-861`. `SYS_munmap` unchanged |
| §3.6 overlap invalidation (below) | "natively re-reserves each entire CODE range" becomes "`munmap`s each CODE range's mapped views" |

### 3.4 Supervisor-driven native memory: `worker.c`, `translation_worker.c`

| Site | Rule |
|---|---|
| `translation_worker.c:2358-2374` (RLT0, `host.reserve` set) | After the Linux CODE grant, send `RUNNER_REQUEST_CLAIM_TRANSLATION` instead of a `PROT_NONE` fixed+EXCL map. Map only real support pages fixed inside the claim. Reclaim unmaps those views, sends `RUNNER_REQUEST_RELEASE_TRANSLATION`, then frees the Linux grant; same-VA reuse must succeed |
| `translation_worker.c:2377-2418` (no `host.reserve`): blind fixed+EXCL probing over guest VA | **Delete.** It breaks rule O. A build without the Linux reservation hook must not create islands |
| `worker.c:12078-12121` `translation_memory` | Strip `MAP_EXCL`; `SYS_mmap` must be `MAP_FIXED` inside a registered claim; the detached cleanup `munmap` `:12103` is unchanged |
| `worker.c:145-149` `WORKER_MAP_EXCLUSIVE`; `guest_worker_map`, `_map_shared`, `_remap`, `_unmap`, `_protect`, `runtime_claim_holes` `:14031-14071`, the vfork mirror `:17461-17490` and restore `:13092-13145`, and the declarations in `include/guest_worker.h:307-347` | **[OBS]** No caller outside `worker.c` and the header. These are the legacy hand-built runtime paths, and they contain the non-fixed native maps of row 8. **Delete**, after a link check confirms no other reference |
| Birth census `guest_worker_native_ranges` `:9979-10197` | Also (1) reserve the foreign arena (rule A); (2) fail birth with `native_birth_growsdown_in_window` if any `KVME_FLAG_GROWS_DOWN` entry lies in W (N1 saw none) |
| Death snapshot `worker.c:6565-6741` and opt-in census `:15901-15966` | Report entries in the foreign arena and native entries not covered by Linux (`unknown`) |
| Rule G | Island and metadata replies carry `projection_generation` |

### 3.5 Non-external runner mode

`runner_child_main` non-external branch (`runner.c:153-181`) loads ELF in the
runner with libc `malloc`/`realloc` and Prospero guard reservations
(`elf_loader.c:297-2234`). It runs before the ready report, so it is birth,
but it depends on the deleted guard code. On PS5 the production path is
external (Ubuntu stage). Either delete the non-external PS5 path together with
the legacy family above, or keep it for fixtures with plain `MAP_FIXED`
and no `guard_reserve`. Owner: RunnerImpl decides with Main. Not a D
blocker.

### 3.6 CODE overlap without exec (RLT1)

Contributed by TranslatorImpl; adapted to D.

Guest `MAP_FIXED` can overlap a live Linux translation VMA. A METADATA
(HEAP) overlap returns `-ENOMEM` **before** changing any VMA: the heap
contains live translator contexts and stacks and cannot be displaced by
this CODE-only protocol. A CODE overlap keeps the existing whole-translator
invalidation, not surgical island retirement.

**Supervisor parking and checks:**

- The supervisor parks **every** LWP of the native process at a guest-event
  boundary and issues one `RUNNER_REQUEST_TRANSLATION_INVALIDATE` on a
  parked service LWP.
- Before mutation, it rejects an outstanding island round trip, a
  maintenance lease, or any LWP without a saved guest CPU state.

**Runner side** (`runner_translator_invalidate_for_overlap`):

- It first validates and collects **all** CODE grants from the typed
  `rt_ranges` ledger, not just the intersecting grant.
- It destroys the shared code translator, the lookup and indirect caches
  and the JIT views. It natively `munmap`s each CODE range's mapped views
  and releases its matching CODE claim under the guest-map lock.
- It returns each `{address, length}` through a preallocated control-page
  bulk buffer.
  - The maximum is 80 live ranges (`TRANSLATION_MAX_PROTECTED_RANGES` 82
    minus two reserved entries).
  - An insufficient output capacity is rejected **before** mutation.
- Failure after mutation aborts the runner.
- Repeating the same invalidation identifier returns the same completed
  range list without releasing any range twice.

**What it keeps and what it clears:**

- It leaves intact every HEAP claim and Linux METADATA grant, the live
  translator heap, each per-LWP context and native stack, and the guest CPU
  and FS/GS state.
- It clears each slot's worker alias, stale continuation/table/island
  metadata, code authentication entries and indirect-branch fastpath. It
  keeps the allocated context, stack and fastpath storage.
- Each parked LWP discards its old translated resume target and next
  resolves freshly from its saved guest RIP.
- No request uses `RUNNER_REQUEST_REIMAGE`, which changes the cookie and
  descriptors.

**Linux release:**

- After the runner's atomic request succeeds, the supervisor only queues
  **every** returned CODE grant with
  `lkl_ext_user_defer_translation_release(mm_id, address, length)` under the
  Linux mmap lock.
- LKL independently pre-enqueues the original intersecting CODE special
  VMA before the callback. Exact dedup marks the host's confirmation of
  that grant; a host list omitting a touched grant emits one warning per mm,
  but neither suppresses the guest syscall nor leaves that VMA behind. The
  host must still report **all other** grants retired with the translator.
- CODE and METADATA use different special mappings. Guest fixed mmap,
  munmap and mremap destinations touching METADATA return `-ENOMEM`
  without mutation. A CODE or METADATA **mremap source** returns `-EFAULT`
  before any move; explicit host release still removes either kind.
- LKL drains those Linux releases after unlocking and before any guest LWP
  resumes (rule R).
- Overflow of the bounded deferred list fails closed.
- **[OBS, Linux host only]** The 0250 fixture reproduces a residual CODE
  VMA after a 4 KiB `MAP_FIXED` and accepted METADATA overwrite against the
  previous liblkl. With 0250, both `MAP_FIXED` and partial `munmap` leave no
  CODE remnants across two grants, preserve the newly mapped guest page,
  refuse three METADATA operations unchanged, and log a deliberately omitted
  host grant exactly once across two callbacks. This does **not** exercise
  native two-LWP invalidation; the RLT1 host proof below remains required.

The host proof parks two LWPs, invalidates their shared code space, and
verifies that both resume from their own guest RIP without executing an old
island address.

## 4. Lifecycles

- **Birth.**
  1. zygote `fork`;
  2. `receive_start` (libc);
  3. `runner_child_main` → `prepare` (`dlopen`; fixed root control and
     stacks; time page);
  4. `birth_closed = true` → ready report → external loop;
  5. the supervisor census reserves birth-native ranges and the foreign
     arena in Linux.
  On a shared `CLONE_VM` vmspace the birth vmmap exclusion walk holds the
  per-VM projection scratch lock while reading the logical mapping registry
  and projection mirror. Projection commit publishes mapping pointer and
  count together under the same lock, then retires the old allocation after
  unlocking. Other readers either complete their registry scan under this
  lock or copy one mapping to the stack before a backing transfer or native
  control-channel request; no native control-channel wait holds the lock.
  Without the paired critical sections, a concurrent projection could unmap
  the registry allocation while a child enumerated it for native reservation
  (F152 supervisor SIGSEGV in `guest_worker_native_ranges`).

  No guard installation.
- **Native fork** (`RUNNER_REQUEST_FORK`, `runner_trampoline.c:4147-4183`).
  - The child inherits the parent's entries and ledger.
    [INFERENCE] PS5 may drop JIT entries; N3 measures this. The local
    translation path already discards and reimages translator state
    (`:3683-3685`).
  - The child's Linux mm is the fork copy, so the inherited birth-native
    and arena reservations carry over. The child's first native allocation
    is the fixed fork alias (row 6), so D holds from the child's first
    instruction.
  - Sibling slots' channels and stacks are inherited as owned mappings and
    are replaced directly on reuse.
- **Exec** (`RUNNER_REQUEST_REIMAGE`, `:4087-4146`). Islands, heap and
  private code are `munmap`ped. RLT0 removes each remaining exact CODE claim
  after the supervisor tears down CODE support and JIT views, before Linux
  tears down the old mm; RLT1 unmaps its own views and releases CODE/HEAP
  claims. The descriptor table is re-established with `MAP_FIXED`.
  Projection of the new image starts from Linux teardown of the old one.
- **CLONE_VM children (vfork/`posix_spawn`).** A slot of the parent runner,
  possibly reused (**[OBS]** `20261028T070924Z`: slot 2, `reuse:true`).
  Slot activation follows §3.2.
- **Thread exit.** Nothing is unmapped. Reuse requires `thr_kill2 == ESRCH`.
- **Runner exit.** The process dies.

### 4.1 Native death containment

Contributed by GovernorAudit and implemented in `0418d3e8`
(`src/lkl/worker_process.c`, `host/freebsd/worker.c`, host proof
`tests/worker_native_containment_host.py`). Patch 0251 (`6f8a0140`) exports
`lkl_external_task_group_exit_commit` for a **bound, non-PID1** external
task, using Linux `do_group_exit` to mark the entire thread group fatal.
The ordinary `lkl_external_task_exit_commit` protocol remains unchanged.
Host proof T12 fails on 0250 (leader exits first, first sibling dies
with `SIGSEGV|0x80`, final sibling exits 0, parent `wait4` reports 0);
0251 makes the same three-thread parent `wait4` report 139.

**Scope.** A native endpoint failure kills one **VM**: the set of
live Linux tasks whose workers share one
`guest_worker_projection_vmspace`. That set covers threads, CLONE_VM
children in reused or fresh slots, and detached vfork workers in other
native PIDs. Tasks in other VMs keep running.

**Trigger.** Any one of:
- native `NOTE_EXIT` of a VM member;
- control-page poison;
- `worker_vm_mark_failed` (`mm.failed`).

**Order.** Steps 3–5 follow rule R: Linux only tears down the mm, and with
it the translator CODE/METADATA grants, the birth-native reservations and
the foreign arena, once no native mapping in that VM can still be live.
1. **Mark.** The owner marks every live task that shares the vmspace as
   contained. Marking happens once per VM; later triggers for the same VM
   find the mark and stop.
2. **Kill.** It sends `SIGKILL` once to each distinct native PID among the
   members, skipping a PID whose `NOTE_EXIT` has already been observed.
3. **Quiesce.** It waits until two conditions hold:
   - every direct and task-bound driver of every member is quiescent;
   - every endpoint has reached `NOTE_EXIT` or its terminal state.
4. **Retire threads.** Native thread endpoints are retired before
   thread-group leaders.
5. **Linux exit.**
   - Group-fatal exit is committed once per thread group with 0251
     `lkl_external_task_group_exit_commit`.
   - Each remaining handle then goes through the ordinary
     `lkl_external_task_exit_commit`.
   - If the dead VM holds PID 1, the root's fatal outcome is recorded as the
     runtime result without calling `do_exit` on PID 1.

**Wait status.**
- A native `SIGSEGV` or `SIGBUS` recorded in the poison record becomes the
  Linux status `signal | 0x80`, the core-dump flag of
  `LKL_EXT_USER_EXIT_CORE_DUMP`.
- Anything else, including a status-9 death with no recorded failure such
  as `20261028T070924Z`, becomes `SIGKILL`.

**Runtime stop.** Containment never stops the whole runtime. The one
exception is a broken containment integrity check, such as a member that
cannot be quiesced or an exit commit that fails. In that case the runtime
stops fail-closed.

**Relation to Model D.**
- Containment needs no native unmapping. The native process takes its
  mappings with it, so rule R reduces to "native death before Linux mm
  teardown".
- §6.5's discriminators remain the way to find **why** a VM died.
  Containment only stops the death from taking down unrelated VMs.

## 5. Hot-path cost

| Operation | Revision 1 (C) / today | D |
|---|---|---|
| Projection MAP/PROTECT/UNMAP | 1 syscall under lock | same |
| Heap commit / free | 1 syscall | same |
| Island reserve | Linux round trip + vmmap `sysctl` + `PROT_NONE` map + trims | Linux round trip + claim (no syscall) |
| Slot reuse | `munmap` + map | 1 map |
| Native fork | + non-fixed alias | + fixed alias (same) |
| Birth | vmmap + ≤1024 guard maps in child | none in child; supervisor census unchanged plus one Linux reservation |

## 6. Verification

### 6.1 Host and static (no console)

1. **Static freestanding check (P1)**, added to the host test target:
   - Link the runner objects; collect every undefined or PLT symbol
     referenced from `.text.runner_trampoline` and the translator objects
     (`runner_translator.o`, `translation_worker.o` compiled for the runner).
   - `tests/runner_freestanding_symbols_host.py` inspects relocation sections
     in freshly built PS5 runner objects; stale SDK objects fail the gate.
     Allowlist: the JIT create/alias function pointers (resolved at birth),
     `runner_native_sig*` pointers, `fstat`, and pure functions (`memcpy`,
     `memset`, `memmove`, `memcmp`, `strcmp`, `strlen`).
   - Fail on `malloc`, `calloc`, `realloc`, `free`, `dlopen`, `dlsym`,
     `mmap` (libc), `pthread_*` or stdio.
   - Static flag check: `MAP_EXCL` must never appear in flags passed to a
     native `mmap` or syscall. `tests/runner_footprint_static_host.py`
     allowlists only its definitions and explicit rejection checks; it fails
     on any additional occurrence in runner/worker/loader native sources.
     Check post-birth runner `SYS_mmap`/`mmap` calls for `MAP_FIXED` (no
     exceptions). The PS5 runner rejects the host-only non-external loader
     before it can enter its libc non-fixed ET_DYN path.
2. Host D-invariant test: run the slot-reuse, island, heap and fork tests
   with the opt-in census enabled after each native operation. Require
   `unknown=0` and no foreign-arena entries
   (`tests/runner_slot_reuse_host.py`,
   `translation_native_island_placement_host.py`,
   `translation_island_geometry_host.py`,
   `worker_island_thread_retire_host.py`, `worker_island_ledger_host.c`,
   `runner_heap_window_host.c`).
3. `tests/runner_guest_claim_host.py` extracts the real CODE/HEAP claim
   ledger and projection overlap gate: a stamped grant ahead of
   `projection_applied` is refused until applied; CODE and HEAP conflicts
   remain distinct. It exercises claim → fixed native support page →
   precise native unmap → exact release → same-VA regrant.
4. `tests/control_page_layout_host.c` for the fork-alias layout and the new
   request kind.
5. Replace `worker_guard_decision_host.py` with a foreign-arena census test,
   since the guard decision is deleted.

### 6.2 Console probe N2: `flexible-charge` (standalone, no LKL)

**Purpose.** Measure the charge rule:

- per-mapping cap versus total cap;
- `PROT_NONE` versus untouched RW;
- whether `sceKernelAvailableFlexibleMemorySize` drops;
- whether `munmap` returns the charge;
- whether a fork duplicates it.

**Bounds.**

- Touches at most one 16 KiB page.
- Each ladder stops at the first `ENOMEM`, at 16 GiB, or when the flexible
  memory reading would fall below **1 GiB** (a console safety margin), and
  releases everything before the next case.
- Wall time is under 2 s.
- One process plus one fork child.

**API.** `int (*avail)(size_t *)`. Log `rc` and bytes. If the symbol is
missing from `RTLD_DEFAULT`, retry with `libkernel_web.sprx`. Every case
also records `ENOMEM` thresholds, so the verdict does not depend on the API.

| Case | Steps | Distinguishes |
|---|---|---|
| A single-size ladder | For s in {0.5, 1, 2, 4, 6, 8, 12, 16} GiB: `mmap(NULL, s, PROT_NONE, MAP_PRIVATE|MAP_ANON)` → flexible before/after → `munmap` → flexible after | per-mapping cap (fails at a fixed s while flexible is high) vs total |
| B `PROT_NONE` total ladder | Hold 1 GiB `PROT_NONE` chunks; log flexible after each; stop at `ENOMEM` or margin | total cap; whether flexible drops about 1 GiB per chunk (charged) |
| C RW-untouched total ladder | Same as B with `PROT_READ|PROT_WRITE` | RW vs `PROT_NONE` |
| D shared/JIT | 1 GiB `shm_open(SHM_ANON)` + `MAP_SHARED` `PROT_NONE` view and second view; 256 MiB JIT object + RX + RW alias views | shared charged once? JIT alias double-charged? |
| E return | After B's last chunk, `munmap` one chunk → flexible; then `mmap` 1 GiB again | immediate charge return |
| F fork | Holding 2 GiB `PROT_NONE`: fork; the child reads flexible and exits; the parent reads flexible after wait | fork duplicates private `PROT_NONE` charge |
| G mprotect | 1 GiB RW untouched → `mprotect(PROT_NONE)` → flexible; then back to RW | whether the charge follows protection |

**[OBS] Outcome** (`artifacts/ps5/20261028T084152Z-flexible-charge/`, EXIT 0):

- B and C hit `ENOMEM` on the 7th GiB, with 6 GiB held.
- A succeeded up to 6 GiB; 8 GiB was skipped by the margin rule.
- E returned the charge immediately.
- F (fork while holding 2 GiB) was OK.
- G: `mprotect` does not move the charge.
- D (shared/JIT) mapped, but its charge was not measured against the cap.
- The flexible API was constant throughout, so the margin rule was inert.

**Decision:** private anonymous virtual size is the budget, and every
§2.4 stage applies.

**N2b (probe `ps5/probes/native-budget-scope.c`, `009eb767`; not yet run, console down)** answers the two questions N2 left open.
It uses the same bounds as N2, with `ENOMEM` thresholds as the only
signal:

| Case | Steps | Distinguishes |
|---|---|---|
| H scope | Parent holds 4 GiB private `PROT_NONE`. A fork child (or a second payload-launched process) runs the 1 GiB ladder | The child reaches about 6 GiB → per-process cap. The child stops at about 2 GiB → a cap shared by the tree or the system |
| I shared | Hold 4 GiB of `shm_open(SHM_ANON)` `MAP_SHARED` `PROT_NONE` views, then run the private 1 GiB ladder | Private still reaches 6 GiB → shared is not charged |
| J JIT | Hold 1 GiB JIT RX + 1 GiB RW alias, then run the private ladder | Charge of JIT objects and of alias views |

### 6.3 Console probe N3: `runner-freestanding` (standalone, no LKL)

**Purpose.** Prove P2: none of the allowlisted calls creates a native
mapping. Measure fork JIT inheritance and hint honouring.

Each step takes a vmmap snapshot before and after and reports any new or
changed entry (start, end, type, prot, flags, path).

1. `dlopen(libkernel_sys.sprx)` + `dlsym` of `sigaction`, `sigaltstack`,
   `sigprocmask`, and of `sceKernelJitCreateSharedMemory`/`AliasOf…`.
   This is the birth phase; changes are expected and recorded as the baseline.
2. JIT create (16 MiB) + alias. Expect no new entry. Then fixed RX/RW maps
   at a chosen hole. Expect exactly those two entries.
3. `sigaltstack` on a fixed 64 KiB stack via the libkernel_sys pointer;
   `sigaction(SIGUSR2)` handler; `thr_kill2(self, SIGUSR2)`; return.
   Expect no new entry.
4. Raw `thr_new` with a fixed stack and TLS; the thread spins once and
   calls `thr_exit`; wait with `thr_kill2(…, 0) == ESRCH`. Expect no new entry.
5. `fstat`, `sysctl KERN_PROC_VMMAP`, `SYS_pread` into a fixed buffer.
   Expect no new entry.
6. **Not run. Console lost; dangerous.** Native `fork` with the JIT RX/RW
   views mapped (`ps5/probes/runner-freestanding.c:453-508`). It is
   excluded from every future replay until it runs as an isolated probe
   (§0.4).
7. **Not run.** Hint placement. Dropped (§2.3).
8. **Not run.** Global diff.

**[OBS] Outcome** (`artifacts/ps5/20261028T084210Z-runner-freestanding/`,
no exit status): steps 1–5 passed, apart from one false positive. Detail
in §0.4.

### 6.4 In-situ (one authorised diagnostic Ubuntu run, after the D slices land)

- Opt-in native-map census for every runner at slot create/reuse, island
  publish/release, fork and exec. Bounded to the PID-1 runner if total time
  matters (about 9 ms each).
- Pass: `unknown=0` and zero foreign-arena entries for the whole run.
- **Budget metric.** Every census reports each process's private anonymous
  virtual bytes (`KVME_TYPE_DEFAULT`/`KVME_TYPE_NONE`, `MAP_PRIVATE`, any
  protection), separately from shared/SWAP-object bytes (memfd/shm, JIT
  type 3) and vnode bytes.
  - It also reports the sum across all runners plus the supervisor.
  - This is the budget signal. Never use `sceKernelAvailableFlexibleMemorySize`
    (§0.3).
- Ownership ring (§6.5 item 2) enabled.

### 6.5 Discriminating the `20261028T070924Z` PID-1 death

**[OBS]** `artifacts/ps5/20261028T070924Z-ubuntu-init/04-payload-log.stdout`:

- Runner 5211 (PID 1, systemd) created CLONE_VM child 487 in **reused**
  slot 2 (`native_thread_slot_create … reuse:true`, ≈31054353 ms).
- Child 487's first event was `PAUSE` (kind 9, sequence 1, no reply).
- About 650 ms later the whole native process died with status 9.
  `native_failure_site`/`pc`/`signal` were zero.
- The owner island stage was idle after a completed 32 MiB publish at
  `0x65E00000`. The last projection operation was MAP `0x171C000`/32 KiB
  (finished).
- Line 198 shows an earlier `runner_island_native_displaced` at `0x60E00000`.
  It is a 16 KiB anonymous `PROT_NONE` (the island's own +0 guard),
  reported through a stale `island_map_result` on a RELEASE of
  `0xC0000000`/2 MiB, followed by a private-range overlap. This is the same
  pattern as ABI35 sequences 407 and 869.

Candidates:

- (a) fixed-op ownership collision (rule O breach);
- (b) a foreign allocation in a hole (D2 breach; on today's code rows 6–8
  are live);
- (c) a kill on the reused-slot PAUSE path unrelated to address-space
  ownership.

Bounded discriminators:

1. Host replay of `posix_spawn` from PID 1 into a reused slot, with
   island release and projection MAPs, census after each native op.
2. Record-only ownership ring: the last 64 fixed native ops
   `{site, address, length, flags, result}` on the owner page. Each entry
   carries an overlap flag against `runner_jit_ranges`, CODE/HEAP claims,
   mapped slot channels and stacks, and the descriptor table. It is dumped
   at native death.
3. Same run: the per-runner opt-in census at slot and island events (§6.4).
4. Both clean → (c). GovernorAudit traces the reused-slot PAUSE path.

## 7. Implementation slices

**Shared contracts:**

- **Fixed-map helper**
  `runner_native_fixed(addr, len, prot, flags, fd, off)` in
  `runner_trampoline.c` (`TRAMPOLINE_ATTR`, exported via `control_page.h`).
  - Always `MAP_FIXED`; asserts no `MAP_EXCL`.
  - Aborts the runner on a result ≠ addr.
  - The caller performs the rule O check.
  - The probe-era `runner_native_reserve()` is **dropped**: D has no
    reserve primitive.
- **Claims:** `runner_trampoline_guest_code_claim/release/overlaps` take a
  kind (`CODE`, `HEAP`).
- **Grant generation (rule G):** `projection_generation` in island and
  metadata replies. GovernorAudit supplies it; the runner checks it.
- **`birth_closed` flag** (RunnerImpl) and a supervisor assertion that the
  census follows the ready report (GovernorAudit).
- **New request kind** `RUNNER_REQUEST_CLAIM_TRANSLATION` (or a flag) for
  RLT0, and the fork-alias reservation in the private layout. These need a
  `RUNNER_CONTROL_VERSION` bump.
- **Foreign arena:** Linux reservation kind `FOREIGN_ARENA`, 256 MiB.
  Patch 0252 (`4e53270a`) provides
  `lkl_ext_user_reserve_foreign_arena(handle, address, length)`;
  GovernorAudit calls it from the birth census.

### TranslatorImpl: `runner_translator.c`, `runner_heap_window.h`, `translation_worker.c`

- **Heap:**
  - `rt_heap_map`: fixed, no EXCL.
  - Window callbacks: trap on a displaced result; delete `unmap(mapped)`.
  - `rt_heap_reserve` registers a HEAP claim (rule G).
- **Island reserve:**
  - `rt_reserve_native_island` becomes claim-only. Delete the vmmap
    preflight, `PROT_NONE` pre-map, EEXIST/guard fallback, orphan state and
    trims.
  - Release paths `munmap` the views and release the claim (rule R).
  - `rt_memory`: no EXCL; abort on displacement.
- **§3.6:** the invalidation `munmap`s the views.
- **`translation_worker.c`:**
  - RLT0 sends a claim request.
  - Delete the no-reservation probe branch `:2377-2418` and the displaced
    `munmap`s.
- **Docs:** rewrite `FOOTPRINT_DESIGN.md:283-327` and `:405,419,439`
  (which claim `MAP_EXCL` makes collisions fail).

### RunnerImpl: `runner_trampoline.c`, `runner_zygote.c`/`.h`, `runner.c`, `control_page.h`/`.c`, `elf_loader.c`, `ps5/probes`

- **Probes first:** apply the N1 fixes (§8) before N1 is ever reused; write
  N2 and N3.
- **Zygote and birth:**
  - Delete the PS5 guard/reservation code and the `GUARD_PREP` step;
    delete `fixed_new_mapping_flag`.
  - Add `birth_closed` and its asserts.
- **Fixed maps:**
  - `runner_native_fixed` everywhere listed in §3.2; drop all `MAP_EXCL`.
  - Stacks map only the interior.
  - Slot reuse replaces directly.
- **Rows 6–8:**
  - fixed fork alias (new private reservation);
  - `pread` instead of staging;
  - `RUNNER_REQUEST_MMAP` fixed-only and claim-checked.
- **Cleanup:**
  - Delete the guard-taint list and orphan witness.
  - `projection_native_range_prepare` checks HEAP claims.
  - JIT failure path without displaced `munmap`s.
- **Docs and tests:**
  - Static freestanding check (§6.1.1).
  - Update `ps5/README.md:2248-2256` (guard install), `:2295-2314`
    (reservations) and the `MAP_EXCL` text near `:2302-2305`.
- **Decision:** non-external path (§3.5), with Main.

### GovernorAudit: `worker.c`, `src/lkl/worker_process.c`, `zygote_client.c`

- **Deletions:** the uncalled legacy family, `WORKER_MAP_EXCLUSIVE` and its
  header declarations (link-checked).
- **`translation_memory`:** fixed and inside a claim; no EXCL.
- **Birth census:**
  - foreign-arena Linux reservation;
  - grows-down-in-W birth failure;
  - assertion that the census follows the ready report.
- **Census and death snapshot:** foreign-arena entries and `unknown`
  ranges with type/path.
- **Rule G:** generation in island and metadata replies.
- **Diagnostics (§6.5):** dump of the ownership ring; per-runner opt-in
  census at slot, island, fork and exec events. Investigate the reused-slot
  PAUSE path.
- **`zygote_client.c`:** remove the `guard_prep` step name.

### Footprint stage (N2 confirmed; separate commits)

The §2.4 rows, in order, with owners:

1. Island pre-map: TranslatorImpl, already in the D slice.
2. Stacks map only their RW interior, sized to measured high-water:
   RunnerImpl.
3. Translator heap commits sized just-in-time: TranslatorImpl
   (`runner_heap_window.h`).
4. Projection RESERVE → `munmap`: RunnerImpl, plus the GovernorAudit
   mirror and fault-code check.
5. The inherited 8 MiB `PROT_NONE`: identification gate first.

**Budget census (GovernorAudit, with step 1; attribution landed in `474a490d`):** report private anonymous
bytes per process and the total across all runners and the supervisor,
separately from shared and JIT bytes (§6.4). Delete or ignore every use of
`sceKernelAvailableFlexibleMemorySize` as a budget signal, including the
`flexible_available` field in `control_page.c:543-555`.

### Checks for Main after the slices land

- §6.1 host tests and the static check;
- `control_page_layout_host`;
- SDK `-Werror` in both modes.

**Console order (the console is currently down; nothing runs until Main
authorises):**
1. N2b (§6.2): the scope of the cap and the shared/JIT charge.
2. One authorised diagnostic Ubuntu run (§6.4/§6.5).

An isolated fork-with-JIT probe (§0.4) runs only once the cause of the N3
console loss is understood. N3 is never replayed with `fork_case` or
`hint_case`.

## 8. N1 probe fixes (for RunnerImpl, `ps5/probes/native-closure.c`)

1. **Flexible-memory signature** (root cause of `bytes=0`, and memory
   corruption).
   - `:46` `static size_t (*flexible_available)(void)` must be
     `static int (*flexible_available)(size_t *)`.
   - Every call (`:463-464`, `:824-826`, `:1052-1053`) becomes
     `size_t b = 0; int rc = flexible_available(&b);`, and both `rc` and `b`
     are logged.
   - Today's zero-argument call makes the callee store 8 bytes through
     whatever `rdi` holds. In the fork grandchild (`fork_closed_child`
     `:822-826`) that happens immediately before
     `full(pipefd[1], &report, …)`. [INFERENCE] The stray store is the
     likeliest cause of `receipt=-1` with exit 0.
2. **Child report.**
   - The child must not ignore `full()`'s result:
     `_exit(full(pipefd[1], &report, sizeof(report), 1) == 0 ? 0 : 3);`
     (`:839-840`, and the same at `:626-627` in `hint_cases`).
   - The parent logs `received`, `errno`, and whether `read` hit EOF (make a
     local `full_count()` that returns bytes transferred).
   - It prints census fields only when `received == 0`, so a zeroed struct
     is never reported as `holes=0`.
3. **Snapshot buffer.** The grandchild's `census()` reuses the static
   `vmmap` buffer and logs through `probe_log_fd`. Keep the census, but
   verify that `snapshot()` errors are carried in `report.census.error`
   rather than only logged.
4. **Isolation.** Run the `hint` and `slot` cases even if
   `jit_and_native_fork` fails, and log `NOT_RUN` explicitly for any skipped
   case. N1 never reached `hint_cases`.
5. **Retire N1's closure cases** (C is withdrawn). The storm, JIT-placement
   and fork-inheritance cases move into N3 (§6.3), which supersedes N1.
6. **Done in `b61971b9`.** N3 (`ps5/probes/runner-freestanding.c`) diff false positive.
   `diff()`/`expected_entry()` must accept an in-place change from
   `kve_type` 0 to 1 on an expected range with an unchanged start, end and
   protection. That change is the first touch of an owned objectless
   mapping. Remove `fork_case` and `hint_case` from `main` (§0.4). An
   isolated fork-with-JIT probe, if ever authorised, must be its own
   payload containing nothing else.
