# PS5 user memory: the quartet mechanism (WP-M1..M3) — design of record

Status 2026-12-06: the first independent-frame console bundle exposed a Sony `pmap_enter(prot=0)` no-op and killed guest init with SIGBUS. The repaired, accounted-but-non-present scaffold and exact-slot projection require a new matched mainline console gate before release.
Plan: `docs/PS5_PORT_PLAN.md` section 5. Facts about the Sony kernel: `docs/PS5_RESEARCH_ANSWERS.md` 2, `docs/PS5_FIRST_CORE_RUN.md` (Q1-Q6), and the
disassembly notes in `core/target/ps5/ps5_mm_adapt.h`.

## 1. Why

Sony's `pmap_enter` installs ONE 16 KiB descriptor as four contiguous 4 KiB PTEs at `va & ~0x3fff`; `pmap_remove` / `pmap_protect` work on whole 16 KiB groups. Linux keeps 4 KiB pages. The common native unit is therefore a 16 KiB **granule** mapped to a contiguous, aligned physical **owner**. For the exceptional granule whose Linux PTEs name unrelated frames, the core enters a dark native descriptor and rewrites its four PTE frames separately. The core, not `pmap_enter`, also sets each slot's hardware access.

## 2. Invariants

* **Q1 (native mapping).** The contiguous-owner fast path requires every present Linux PTE in the granule to name frame `owner + slot`, with `owner & 3 == 0`. Otherwise `MAP_SLOTS` supplies the exact four independent frames; a shared page is never copied, recoloured or migrated to make its neighbour fit. Slots without a present PTE are holes.
* **Q2 (safety).** The hardware access of a slot never exceeds what Linux's PTE grants (write only for a writable AND dirty PTE, as today) and a slot's
  hardware PA is always the PA of the frame Linux's PTE names.
* **Q3 (revocation).** As today (`mm_pte_notifier.inc`): the notifier START and the PTE hooks revoke natively, synchronously, before Linux frees, replaces or
  shares a frame; upgrades stay lazy (the core never upgrades on PROTECT; a MAP installs what the PTEs grant).

## 3. Projection contract (kernel ⇄ core)

`struct lkl_ext_user_projection` is the original 48-byte header. The complete `MAP_SLOTS` transaction appends four 8-byte physical offsets (80 bytes total); it is never used on the 4 KiB FreeBSD target.

| op | address / length | meaning |
|---|---|---|
| attach | | the core reports the granule: 4096 (FreeBSD) or 16384 (PS5). The kernel accepts 16384 **only** with `CONFIG_LKL_EXT_USER_QUARTET`. |
| MAP | 16 KiB aligned / 16384; `physical_offset` = byte offset of the owner's slot 0 in LKL RAM (16 KiB aligned) | `reserved` encodes each slot's R/W/X access nibble (`LKL_MM_SLOT_NIBBLE()`); zero nibble means a hole. `prot` is the union. The MAP describes the complete native state of a contiguous-owner granule. |
| MAP_SLOTS | 16 KiB aligned / 16384; four appended page-aligned guest physical offsets, with `~0ULL` for holes | the same access nibbles describe four independently framed Linux PTEs, including mixed shared/private or RAM/hostshm granules. Sony `pmap_enter` with firmware-backed dark protection creates an accounted group with four non-present PTEs; an outer pmap lock spans that enter and the core's exact-frame rewrite. The rewrite clears Sony's dark marker, sets the hardware Accessed bit and correct per-slot access, then invalidates the group. Replacing an existing frame first removes the old group; no accessible intermediate mapping exposes another frame. |
| UNMAP | any 4 KiB-aligned range | turns the covered slots into holes; whole granules are removed (`pmap_remove`); a granule left with no accessible slot is removed |
| PROTECT | any 4 KiB-aligned range, `prot` = what remains allowed | per slot `access &= prot` (no READ → hole); never an upgrade |

The core side is `core/mm/mm_proj.c` + `core/target/ps5/mm_proj_target.inc` (included inside it; the ordinary 4 KiB projector is unchanged), `ps5_mm_adapt.[ch]` (pmap entries) and `mm_pte.[ch]` (per-slot PTE editor). The hole encoding is V=1, U=0, RW=0, NX=1: Sony's `pmap_remove` one-group fast path tests PTE0 & (V|b52|b54), so a V=0 hole in slot 0 would leak slots 1–3 (reproduced by `tests/core_mm_ps5_host.inc`). Endpoint vmspaces have only an objectless, VM_PROT_NONE/maxNONE placeholder in Sony's vm_map; Linux owns the actual PTE backing and faults.

## 4. Linux side (`CONFIG_LKL_EXT_USER_QUARTET`)

Hosted kernel `vmalloc` aliases obey the same 16 KiB physical-contiguity
constraint as projected user pages. In SMP builds the generic dynamic per-CPU
allocator normally maps individual 4 KiB pages, which the PS5 alias mapper
cannot represent. The LKL PS5 quartet build instead starts with 16 KiB-aligned
per-CPU units and populates/reclaims whole 16 KiB, order-2 backed granules
(`kernel/arch/lkl/kernel/smp.c`, `kernel/mm/percpu-vm.c`). The FreeBSD build
retains 4 KiB units and pages; UP uses the direct-map per-CPU allocator.

The FreeBSD 16 KiB quartet shim must also align RAM byte zero to 16 KiB.
`ARCH_PFN_OFFSET` is derived from that address, so an order-2 allocation
appears misaligned to `shmem_mmap` when `kva_alloc` returns a merely 4 KiB
aligned arena. The shim over-reserves one granule, aligns the mapped RAM base,
and frees the original full reservation. A 512 MiB, four-vCPU VM boot exercises
the dynamic per-CPU vmalloc path that exposed this invariant.

The kernel and core projectors implement the following paths:

1. **Projection (K1).** With quartets on, `LKL_EXT_USER_PROJECT_GRANULE` is 16 KiB. A fault holds `mmap_lock` read and `projection_lock`, samples four PTEs under one PTL, computes access from each PTE/VMA and pins present RAM pages through the native call. A contiguous, aligned group emits the 48-byte MAP fast path; any other layout emits MAP_SLOTS with four offsets and exact per-slot access. The core's native editor cannot expose a stale PA because PTE/notifier revocations run synchronously before Linux replaces or frees its frame. No shared folio moves to repair a granule. Fault-around and sequential prefault are disabled for quartets.
2. **Anonymous placement (K2).** Before an ordinary anonymous fault allocates a page, a managed private-anonymous, non-uffd VMA whose whole granule is `pte_none` gets one zeroed order-2 buddy allocation. It is split into four independent base folios; each slot of that same VMA is charged and mapped, and unused slots are freed immediately. A failed group allocation or a racing neighbour uses Linux's ordinary one-page path, then MAP_SLOTS if needed. Managed quartet mms never install the shared zero page.
3. **Special mappings (K6).** The canonical vvar page occupies slot 0 of a split aligned order-2 allocation. Initial vvar/vDSO VMAs use 16 KiB-congruent addresses and physically aligned image storage. Relocated normal RAM pages can use MAP_SLOTS; unowned special PFNs without managed lifetime remain unsupported.
4. **Diagnostics.** `/proc/lkl_quartet` records classification and projection counters. `shared_mixed` counts projections that actually encounter both shared and private Linux PTEs in a granule; it is not a SIGBUS count. `quartet_shared_rehome` exercises 13 address spaces and 26 fault workers on a growing shared cache file. Its fragmented mode punches/refills a mapped sibling and checks both data visibility and, with `QUARTET_ASSERT_PFN=1`, frame identity. `QUARTET_FILE_CACHE=1` covers ordinary file-cache readahead; `QUARTET_SHARED_SWAP=1` covers partial and whole-group shmem swap-in; the mixed shared/private fixed-address fixture covers the Wine KUSER_SHARED_DATA layout. `projection_lock` serializes native installs/revokes, and detach drains checked installs before native vmspace teardown.
5. **Shared mappings (tier 2).** The page-cache, regular-file readahead and shmem/tmpfs/memfd paths allocate four ordinary order-0 folios from
   one aligned physical order-2 block, keyed by the quartet-aligned file offset. A group holds up to three physical holes outside the file or
   removed by truncate, punch-hole, reclaim or swap-out while any sibling remains in the cache. Each reserved page retains its memcg charge;
   the last cached member releases the group. Refill and partial swap-in reuse the reserved frame. If the whole group swapped out, the first
   swap-in allocates a fresh aligned owner and copies the swap-cache content before any page is mapped. No live shared folio migrates.
   Linux reclaim first freezes a cache folio's reference count at zero; the
   removal hook records its slot as pending without calling `folio_get()`.
   Reclaim then unfreezes a reservation reference, skips the physical free,
   and publishes the slot for reuse. The last member releases all held frames.
   Those are independent base folios, never compound shmem folios: `CONFIG_TRANSPARENT_HUGEPAGE=n` cannot split compound shmem folios on partial
   truncation. Failed group allocation returns its real error instead of inserting a single unaligned fallback that native 16 KiB projection cannot
   represent. This applies before a managed process maps the file because `write(2)` or readahead may instantiate its cache first.
   Under compaction pressure, Linux's retry of already-split folios has no second split list; a further split attempt must fail cleanly rather than
   using the absent list as its destination.
   Generic compaction refuses to migrate a marked cache folio: moving one
   member to an arbitrary PFN would break every mapper's shared owner.
6. **Shared layout and faults.** Non-fixed file mappings and shared
   anonymous mappings in managed mms prefer `(VA/PAGE_SIZE - pgoff) & 3 == 0`
   (anonymous shared mappings use offset zero). Fixed page-aligned shared
   `mmap` and `mremap` may be incongruent, as the Linux ABI requires;
   MAP_SLOTS projects their real PTE frames without moving shared pages.
   `arch_get_unmapped_area` and its top-down variant choose that preferred
   colour with `lkl_quartet_file_pgoff`: regular files use the page-cache
   offset, while device mmap keys such as DRM GEM offsets use object-relative
   colour zero. Generic `do_mmap` and `mremap` do not enforce that preference:
   rejecting an incongruent mapping would break valid fixed Wine layouts.
   Congruent private read-only mappings use their cache owner directly;
   mixed shared/private granules, including Wine's fixed memfd
   KUSER_SHARED_DATA next to an anonymous page, retain both original
   frames and project them as independent MAP_SLOTS.
   Shared write faults still run Linux `page_mkwrite`, dirty the folio and
   install a dirty writable PTE before projection; `lkl_kernel_pte_prot()`
   grants native write only for that dirty writable PTE.  Writeback
   write-protection is synchronously revoked by the existing PTE/notifier
   path, so the next native write faults through Linux again.
7. **Tier-2 diagnostics.** `/proc/lkl_quartet` exposes `shared_mixed`,
   `quartet_cache_orphans` and `cache_alloc_fallback`. A removed quartet
   member retains its frame and memcg charge while any sibling remains;
   a nonzero orphan count means a marked cache page could not be matched
   to its owner registry rather than a normal reclaim or hole punch.


The generic mutation paths need no quartet-specific reconciliation.  `move_page_tables()` starts an old-range notifier before clearing/moving PTEs;
unmap/zap starts its notifier before clear and defers page reuse through `mmu_gather`; mprotect starts a protection notifier and the PTE hooks synchronously
queue per-slot downgrades; fork starts `MMU_NOTIFY_PROTECTION_PAGE` before write-protecting COW PTEs; COW starts `MMU_NOTIFY_CLEAR` before replacement; and
the rmap migration path starts `MMU_NOTIFY_CLEAR` before installing migration entries.  Thus each path revokes the old native slot before its frame or access
changes. A destination PTE is not projected eagerly; its next native fault selects contiguous-owner MAP or exact-frame MAP_SLOTS. No reviewed Linux mutation path leaves a native mapping spanning a changed PTE.

## 5. Verification

The private build recipe is `build/ps5mem-s/build_kernel_mode.sh`, using a
hardlink copy of the materialized upstream tree and the established podman
image.  Phase-2 build and object-identity evidence is recorded with the
implementation hand-off.

Native projector tests remain `python3 tests/core_mm_host.py --ps5`.
Behavioural Linux proof remains the FreeBSD-VM tier with
`-DLKL_QUARTET_SHIM=1`; no host liblkl capable of running this
kernel-resident configuration exists.

**Historical phase-1+2 FreeBSD-VM result (HostOps, 14.4, 4 GiB guest, ledger `artifacts/hostops-quartet/q14-q2.jsonl`):** `quartet_probe` 9/9 plus `--shared`, `cow_stress`, `fork_race`, `fault_loop`, `guard_grow`, `file_map` and `futex_mmap_race` passed. That older build still used compound shmem folios and its cache/orphan counters do not describe the current implementation.

**Initial 8-CPU FreeBSD-VM gate (quartet shim, trace disabled):** The fragmented 13-process, 26-worker shared-fsync fixture completed 512 cycles in 413 ms (native Linux: 407 ms), with zero stale bytes, PFN mismatches, recolours or cache orphans. The same 512-cycle regular-file/readahead case passed in 607 ms. The bidirectional 128-round cross-process futex case passed in 8 ms; a 4-byte PID file's same-size truncate freed three unused 4 KiB folios; partial and whole-group shmem swap-out/in preserved bytes and the partial group's original PFN. These tests run on ordinary order-0 cache folios.

**Frozen-reference reclaim gate (8 CPUs, 256 MiB, `CONFIG_DEBUG_VM=y`, `CONFIG_DEBUG_LIST=y`):** The 7,200-group no-punch and 8,192-group fragmented OOM cases both killed only their test processes and left the core running without a BUG or allocator-list corruption. From a fresh boot, 512 fragmented fsync rounds with 13 processes and 26 workers completed in 392 ms with no stale bytes or mismatched frames; the writable-ext4 regular-file case took 472 ms. The 4-byte PID-file same-size truncate and the 128-round cross-process futex case passed. With a dedicated 128 MiB swap disk, both partial and whole-group shmem swap-out/in passed, retaining the partial group's original PFN and assigning a fresh aligned owner after a full swap-out.

**Final ABI3 8-CPU FreeBSD-VM gate (trace disabled, release configuration):**
The 13-process, 26-worker fixture passed 512 fragmented rounds in 515 ms
for shared fsync memory (native Linux: 407 ms) and 339 ms for ext4, with zero
stale bytes or frame mismatches. A two-process fixture passed Wine's exact
`0x7ffe0000` shared memfd plus private-neighbour layout, fixed noncongruent
shared mappings and `MREMAP_FIXED`, preserving alias visibility and COW.
The 4-byte PID-file same-size truncate passed. With real swap, partial
shmem swap-in retained its original PFN and whole-group swap-in received a
fresh aligned owner. With 256 MiB and 8,192 sparse groups, the OOM killer
killed only the fixture; the core remained healthy. The PS5 host projector
model previously reported 35 checks on a stub that incorrectly modeled
Sony's `prot=0` enter as allocating; that false assumption was exposed by
the first fwdisc.9 console run (guest init SIGBUS at 0.177 s). The revised
host model must pass with Sony's real no-op and accounted dark protection.
VM gates alone do not establish Sony pmap behavior; the corrected console
gate remains necessary.

## 6. Risks and current limits

* Sony `pmap_enter` has no shortage path: page-table pages come from a preallocated per-domain pool and exhaustion panics. The pool size is unknown. MAP_SLOTS claims the same pool capacity as contiguous MAP.
* Sony's 10.60 `pmap_enter(prot=0)` returns success without walking or allocating a PT, writing a PTE or charging resident accounting. The initial fwdisc.9 console run on 2026-12-06 hit an init SIGBUS before Steam. Its deferred fault log did not flush before PID 1 panicked, so the exact fault VA is not observed; the nonexistent scaffold is a proven PS5 projector defect, while its direct responsibility for this particular SIGBUS remains an inference. Firmware-backed dark protection creates a genuine V=0 accounted group. The core holds Sony's recursive pmap lock across enter and all four rewrites, clears the software marker, sets Accessed and publishes V=1 on all slots. Sony removal uses V even without the dark marker and balances resident/PT accounting. The corrected path still needs a console gate. Sony `pmap_extract` computes a PA from slot 0 plus the VA's 16 KiB offset, not the independent hardware PTE PA; no Sony VM fault, extraction or physical pinning may operate on a Linux-owned endpoint address. The endpoint's Sony vm_map has only an objectless VM_PROT_NONE/maxNONE placeholder; its trap callback handles Linux faults and the core drives native PTEs and revocations.
* Quartet cache allocation is attempted for every regular file and regular
  shmem inode, even before a managed mm maps the file. One partially resident
  group can reserve three extra charged physical frames. Under tight memory,
  this costs up to four times the base-page cache footprint per sparse group;
  reclaiming its last cached member releases all its reservations. There is
  no unaligned one-page fallback for cache pages that could later be shared.
* Truncate, hole punch, swap-out and reclaim may remove individual members,
  but they retain their physical slots while siblings remain. Refill and
  partial swap-in reuse those slots; after the entire group is gone, swap-in
  first allocates a fresh owner. Generic compaction declines to move a marked
  member. `quartet_cache_orphans` indicates an owner-registry mismatch.
  `shared_mixed` counts independently projected shared/private granules;
  `cache_alloc_fallback` counts allocation failure or a concurrent builder.
* Special unowned PFNs without managed lifetime (for example an unrelated
  `VM_MIXEDMAP` insertion) remain unsupported. Ordinary RAM and managed
  hostshm slots can coexist in MAP_SLOTS.
* Resident accounting remains native-granule based (`lkl_mm_vmproj_resident` multiplies PS5 groups by four), including a mixed granule entered through the dark scaffold.

## 7. Console evidence (first quartet-path milestone, 2026-11-20)

`--session core:2:memself=1` with Ps5Core blob m3e (09f0c891), run `artifacts/ps5/20261120T034117590622Z-loader-core5-m`, exit 0, console clean, status 0x5035030202000000, result word `00150000` (21 checks, 0 failures). Facts the run settles, on the real 10.60 kernel, in the runtime process's own user pmap at VA 0x3f0000000000:

* `pmap+0x20` is a kernel-VA PML4 (`fffff3ef0770e000`), the DMAP formula resolves the page-table path (`dmap(0) = fffff3ef00000000`), and `resident_count` at `pmap+0x50` counts GROUPS (4310 before, +1 after one `pmap_enter`, restored after the removal).
* `pmap_enter(R|W)` of one 16 KiB descriptor wrote `800000002ac78067 800000002ac79067 800000002ac7a067 800000002ac7b067`: four consecutive frames with V|W|U|A|D (0x67) and NX; `flags=0` request gave a pre-set dirty bit because the access prot included write.
* The pmap lock word at `pmap+0x18` is `4` unowned and the owning thread pointer (`fffff3ef712fb480`) while held; Sony's mutex word semantics match the survey.
* Per-slot edit by direct PTE rewrite worked: `...65 ...67 2ac7a065 ...61` = R, RW, RX (NX cleared), hole (V|A|D with U and RW clear, NX set); only V/U/RW/NX moved.
* A group whose slot 0 was a V=1/U=0 hole and whose other slots were mapped was removed completely by one `pmap_remove` of the group (the leak a V=0 encoding would cause did not occur), `resident_count` returned to its start, the PTEs read zero, no panic.

Not yet exercised on the console: TLB invalidation visibility from user mode (`pmap_invalidate_4k` was called, no user thread ran), `pmap_enter` under page-table-pool pressure, and everything the Linux side does (needs a user process: P3).

### 7b. Second console milestone: the real projector (`memproj`, 2026-11-20)

`--session core:3:mib=64:memproj=1` (Ps5Core blob m3h c1f45c70, run `artifacts/ps5/20261120T035717707683Z-loader-core8-b`, console clean, result word `00180000` = 24 checks, 0 failures): after a successful BOOT of the core (Linux up on 64 MiB) the REAL projector (`core/mm/mm_proj.c` through `lkl_mm_ops`, with `mm_proj_target.inc`/`ps5_mm_adapt.c`/`mm_pte.c`) attached to the runtime process's own vmspace, reported the 16 KiB granule, mapped one granule with slot accesses R/RW/RX/hole onto LKL RAM frames, mapped a second uniform granule, narrowed one slot, unmapped one slot, refused the three malformed operations, unmapped both, and released. Ring: `granule0 PTEs: 8000000438400025 8000000438401027 438402025 8000000438403021` (R+NX, RW+NX, RX with NX clear, hole V|A with U and RW clear; frames are the LKL frames 0x438400.. consecutive and group-aligned), resident pages +4 per group and back to the starting 0x17244... value after the unmap/release, no panic. This proves on 10.60 hardware: the projector's `vmspace_acquire_ref`/`vmspace_free` and host-mutex use under a booted core, the descriptor-to-PTE path with the guest's own RAM frames, per-slot narrowing/unmapping inside one native group, and removal of a group whose slot 0 is a hole. Still not exercised: user-mode execution on these mappings (needs a user process, P3).

### 7c. memself extended: the scratch descriptor (F1; host-tested, not yet run on the console)

`ps5_mm_selftest` (stage flag MEMSELF) now has 30 checks (result word `001e0000` on success; the console run of section 7 was the 21-check version, `00150000`). The added checks enter the SAME physical group a second time through the scratch descriptor (`ps5_ram_enter_pa`: a copy of one real, unmanaged domain-0 `vm_page` descriptor with `+0x30` replaced by the group's PA, on the caller's stack) and require: the four PTE words identical to the ones the real descriptor produced (ring line `ps5: memself scratch-descriptor PTEs: ...` must equal the `enter(R|W)` line), `resident_count` +1, removal restoring it and the PTEs reading zero. This is what lets donated guest RAM and hostshm window frames (no `vm_page` exists for them) be entered into user pmaps; the premise (an unmanaged mapping keeps no pointer to the descriptor) is what the removal and the unchanged page-table accounting verify. Host evidence: `python3 tests/core_mm_host.py --ps5` (scratch enters counted, descriptor never retained by the Sony model). Related console milestones and their expected rings: `docs/PS5_FULL_SYSTEM_RAM_DESIGN.md` sections 8 and 9 (RAMTEST, RAMMAP exports, F5 audit).
