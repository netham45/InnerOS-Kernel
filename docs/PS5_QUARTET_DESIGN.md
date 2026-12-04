# PS5 user memory: the quartet mechanism (WP-M1..M3) — design of record

Owner: Ps5Mem. Status 2026-11-19: native side (M3 + projector) written and host-tested; Linux side in progress. Nothing here has run on a console.
Plan: `docs/PS5_PORT_PLAN.md` section 5. Facts about the Sony kernel: `docs/PS5_RESEARCH_ANSWERS.md` 2, `docs/PS5_FIRST_CORE_RUN.md` (Q1-Q6), and the
disassembly notes in `core/target/ps5/ps5_mm_adapt.h`.

## 1. Why

Sony's `pmap_enter` maps ONE 16 KiB descriptor as four 4 KiB PTEs at `va & ~0x3fff`; `pmap_remove` / `pmap_protect` work on whole 16 KiB groups. Linux
keeps 4 KiB pages. The native unit is therefore a 16 KiB **granule** (a 16 KiB-aligned user VA range) mapped to one physically contiguous, 16 KiB-aligned
**owner** (four LKL RAM frames of one descriptor), and the core, not the pmap API, sets the hardware protection of each of the four 4 KiB slots.

## 2. Invariants

* **Q1 (quartet invariant).** A granule can be mapped natively only if every *present* Linux PTE of its four slots maps frame `owner + slot`, where `owner` is
  a 16 KiB-aligned frame index (`pfn & 3 == 0`). Slots without a present PTE are *holes*.
* **Q2 (safety).** The hardware access of a slot never exceeds what Linux's PTE grants (write only for a writable AND dirty PTE, as today) and a slot's
  hardware PA is always the PA of the frame Linux's PTE names.
* **Q3 (revocation).** As today (`mm_pte_notifier.inc`): the notifier START and the PTE hooks revoke natively, synchronously, before Linux frees, replaces or
  shares a frame; upgrades stay lazy (the core never upgrades on PROTECT; a MAP installs what the PTEs grant).

## 3. Projection contract (kernel ⇄ core, `struct lkl_ext_user_projection`, 48 bytes, unchanged layout)

| op | address / length | meaning |
|---|---|---|
| attach | | the core reports the granule: 4096 (FreeBSD) or 16384 (PS5). The kernel accepts 16384 **only** with `CONFIG_LKL_EXT_USER_QUARTET`. |
| MAP | 16 KiB aligned / 16384; `physical_offset` = byte offset of the owner's slot 0 in LKL RAM (16 KiB aligned) | `reserved` = slot accesses, nibble *i* = slot *i* (R 1, W 2, X 4; 0 = hole), `LKL_MM_SLOT_NIBBLE()` in `core/mm/lkl_mm.h`; `reserved == 0` = every slot gets `prot`. `prot` = union (informational). The MAP describes the COMPLETE desired native state of the granule. A granule with no accessible slot is never sent. |
| UNMAP | any 4 KiB-aligned range | turns the covered slots into holes; whole granules are removed (`pmap_remove`); a granule left with no accessible slot is removed |
| PROTECT | any 4 KiB-aligned range, `prot` = what remains allowed | per slot `access &= prot` (no READ → hole); never an upgrade |

The core side is `core/mm/mm_proj.c` + `core/target/ps5/mm_proj_target.inc` (included inside it, the 4 KiB path is unchanged: object code of `mm_proj.o` for
FreeBSD is identical before and after), `ps5_mm_adapt.[ch]` (pmap entries) and `mm_pte.[ch]` (PTE editor). The hole encoding is V=1, U=0, RW=0, NX=1:
Sony's `pmap_remove` one-group fast path tests PTE0 & (V|b52|b54), so a V=0 hole in slot 0 would leak slots 1-3 (reproduced by the model, `tests/core_mm_ps5_host.inc`).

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

Phases 1 and 2 are implemented as a default-off clean cutover:

1. **Projection (K1).** `LKL_EXT_USER_PROJECT_GRANULE` is 16 KiB with the option and 4 KiB otherwise; attach accepts exactly that value.  A quartet fault
   holds `mmap_lock` read and `projection_lock`, samples all four PTEs under one PTL, computes each slot's access from its own VMA/PTE (the faulting slot uses
   the real access and neighbours use their maximum PTE-granted access), and pins every present RAM page across the host call.  A DIRECT granule emits one
   complete MAP with an aligned owner offset and four access nibbles. hostshm/non-RAM is `-ERANGE`. MIXED drops `projection_lock`, claims just that
   granule for repair, and reclassifies. A conflicting repair waits for that granule's owner; if a still-mixed granule has no waitable owner or folio,
   two unsuccessful repairs defer it to a later fault after a short interruptible sleep. Fault-around and sequential prefault are disabled in quartet builds. PTE/notifier revocations remain exact 4 KiB
   UNMAP/PROTECT operations.
2. **Anonymous placement (K2).** Before the ordinary anonymous fault allocates a page, a managed private-anonymous, non-uffd VMA whose whole granule is
   `pte_none` gets one zeroed order-2 buddy allocation.  It is split into four independent base folios; every slot inside that same VMA is charged, rmap/LRU
   installed and mapped, and the unused slots are freed immediately.  Allocation or a racing neighbour falls back to Linux's ordinary one-page path.  Managed
   quartet mms never install the shared zero page.
3. **Repair (K3).** `lkl_quartet_rehome()` requires `mmap_lock` read and no `projection_lock`. The per-mm `quartet.lock` only adds or removes a
   stack-owned claim; a colliding fault drops mmap/projection locks, waits killably for that claim's release, and revalidates the VMA and PTEs.
   The waiter is queued before checking the claim, and release wakes only waiters for that granule. The owner reclassifies under
   one PTL, rejects special/DMA-pinned pages, and pins the sources. Order-2 allocation, anon-vma setup, memcg charge, swap throttling and shared
   folio split/migration run with neither lock held. The private path starts a whole-granule `MMU_NOTIFY_CLEAR` invalidation before copying. A second PTL pass requires every PTE to be `pte_same` and repeats
   the DMA-pin check before any mutation.  Commit clears each old PTE, transfers rmap/accounting to a new exclusive anonymous folio, preserves young, dirty,
   soft-dirty and uffd-wp, and makes the copy writable+dirty when the old PTE was writable or the VMA is writable private.  Old PTE/source references are
   released after the PTL; notifier END runs on every post-START exit.  A COW-shared anonymous source is therefore eagerly privately copied.
4. **Special mappings (K6).** The canonical vvar page is slot 0 of a split aligned order-2 allocation.  Each vDSO image is retained in a granule-rounded,
   physically aligned allocation, and initial vvar/vDSO VMAs are placed at 16 KiB-aligned addresses, so their special PTEs are DIRECT without repair.
5. **Diagnostics and progress.** `/proc/lkl_quartet` exposes counters for unrepresentable RAM ranges, terminal rehome refusals, and repair attempts deferred
   to a later fault. A busy/writeback shared folio uses asynchronous migration: its transient `-EAGAIN` must not share the native allocator's
   bounded-shortage retry count. When a source page is still in another CPU's pending LRU batch, the fault flushes all CPUs' LRU additions once per
   granule-fault sequence, then retries isolation. For locked/writeback folios it retains a page reference and releases mmap/projection locks before
   sleeping interruptibly on the actual lock or writeback completion. The Linux scheduler temporarily releases the vCPU lease while it sleeps;
   a new fault revalidates the page and mappings. Other PTE and migration races retain a short interruptible retry nap. Counters distinguish
   each retry reason, LRU flush, folio wait and contended claim wait.
   `qstage_*` counts, total and peak TSC cover lock acquisition/hold and each repair stage. `locked` and `locked_reclaim` record elapsed cycles and
   allocator direct-reclaim entries while the quartet lock was held; `reclaim` does not include memcg-only reclaim or kswapd. The oldest active repair
   and projection owner include their Linux PID, mm ID, stage and elapsed cycles. `projection_lock` still serializes native installs/revokes, and its
   detach path drains checked installs before revocation. That drain and the native projector/pmap locks can wait for concurrency, not storage:
   registry allocation and final native vmspace destruction run outside the lock.
6. **Shared mappings (tier 2).** With the option enabled, order-0 regular-file
   page-cache, readahead and regular shmem/tmpfs/memfd allocations use base
   folios split from aligned order-2 owners.  Every valid member of an empty
   four-index run is inserted before publication; pages outside the current
   file size, shmem write extent, or readahead window are freed.  This policy
   applies to all regular files and regular shmem in quartet kernels because
   an address space can be populated by `write(2)` or readahead before a
   managed mm maps it.  It increases allocation pressure and can instantiate
   up to three extra base folios per cache miss.  Order-2 failure or a
   pre-existing member falls back to ordinary allocation and is counted.
7. **Shared layout and faults.** Non-fixed file mappings and anonymous
   shared mappings in managed mms are placed with
   `(VA/PAGE_SIZE - pgoff) & 3 == 0` (anonymous shared mappings use offset
   zero); unaligned fixed shared mappings and fixed shared `mremap`
   destinations fail `-EINVAL`.  A non-fixed `MREMAP_MAYMOVE` uses the same
   coloured allocator.  Congruent
   private read-only mappings use cache owners directly; incongruent fixed
   private mappings retain phase-1 rehome semantics.  A shared MIXED
   granule is never copied and fails through counted `-EOPNOTSUPP`/SIGBUS.
   Shared write faults still run Linux `page_mkwrite`, dirty the folio and
   install a dirty writable PTE before projection; `lkl_kernel_pte_prot()`
   grants native write only for that dirty writable PTE.  Writeback
   write-protection is synchronously revoked by the existing PTE/notifier
   path, so the next native write faults through Linux again.
8. **Tier-2 diagnostics.** `/proc/lkl_quartet` additionally exposes
   `shared_unaligned_mmap`, `shared_mixed`, `quartet_cache_orphans`, and
   `cache_alloc_fallback`.  The orphan counter counts marked cache folios
   removed by reclaim, truncate, hole punch, or invalidation; removal of one
   member may leave a partial owner and a later shared fault then fails
   safely if the refilled member is not DIRECT.


The generic mutation paths need no quartet-specific reconciliation.  `move_page_tables()` starts an old-range notifier before clearing/moving PTEs;
unmap/zap starts its notifier before clear and defers page reuse through `mmu_gather`; mprotect starts a protection notifier and the PTE hooks synchronously
queue per-slot downgrades; fork starts `MMU_NOTIFY_PROTECTION_PAGE` before write-protecting COW PTEs; COW starts `MMU_NOTIFY_CLEAR` before replacement; and
the rmap migration path starts `MMU_NOTIFY_CLEAR` before installing migration entries.  Thus each path revokes the old native slot before its frame or access
changes.  The destination/new PTE is not projected eagerly; its next native fault either finds DIRECT or rehomes MIXED.  No reviewed path leaves a native
mapping spanning a changed PTE.

## 5. Verification

The private build recipe is `build/ps5mem-s/build_kernel_mode.sh`, using a
hardlink copy of the materialized upstream tree and the established podman
image.  Phase-2 build and object-identity evidence is recorded with the
implementation hand-off.

Native projector tests remain `python3 tests/core_mm_host.py --ps5`.
Behavioural Linux proof remains the FreeBSD-VM tier with
`-DLKL_QUARTET_SHIM=1`; no host liblkl capable of running this
kernel-resident configuration exists.

**FreeBSD-VM tier result (HostOps, 14.4, 4 GiB guest, TEST blob with the 4 KiB quartet shim built from the phase-1+2 tree, ledger `artifacts/hostops-quartet/q14-q2.jsonl`):** `quartet_probe` 9/9 plus `--shared` (also after populating /tmp with `dd`), `cow_stress`, `fork_race`, `fault_loop`, `guard_grow`, `file_map`, `futex_mmap_race` all exit 0 with no signals/SIGBUS/-ERANGE; `/proc/lkl_quartet` `range`, `rehome_failed`, `retry_exhausted`, `shared_unaligned_mmap`, `shared_mixed` stay 0; timings are within noise of the plain blob (no measurable rehome cost). An earlier blob that predated the shared-mapping work hung `--shared` (tmpfs page not part of a quartet, rehome `-EOPNOTSUPP`); the current tree answers such a fault with SIGBUS and keeps tmpfs/page-cache pages in order-2 quartets. Counter meaning: `quartet_cache_orphans` counts cache pages that left the page cache while still marked quartet pages (normal churn: unlink/truncate/eviction of one slot; pages are freed individually, nothing leaks); `cache_alloc_fallback` counts times the quartet allocator declined (sibling already cached with another owner, order-2 allocation failed) and the ordinary page was used; both grow with use and are diagnostics, not errors. A non-zero `shared_mixed` is the one number that means a shared granule could not be projected.

## 6. Risks and current limits

* Sony `pmap_enter` has no shortage path: page-table pages come from a preallocated per-domain pool and exhaustion panics.  The pool size is unknown.
* Between the initial read-only `pmap_enter` and per-slot PTE edits, a sibling native thread can read an owner hole briefly.
* Every private file MIXED granule becomes an anonymous per-mm copy.  This deliberately loses page-cache sharing while preserving private mapping semantics.
* Order-2 allocation is below `PAGE_ALLOC_COSTLY_ORDER`; failure falls back to one-page allocation, and a later projection retries repair.  Rehome allocation
  failure is `-ENOMEM`/SIGBUS rather than a silent mapping.
* Quartet cache allocation is attempted for every regular file and regular
  shmem inode in an enabled kernel, not only mappings already known to a
  managed mm.  This is necessary because cache population commonly precedes
  `mmap`, but costs order-2 allocation attempts and may create three
  additional resident folios per miss.
* Truncate, hole punch, swap-out, or reclaim may remove one base folio
  independently; migration may replace it.  Such events are expected under
  memory pressure or explicit file-range mutation, not on an intact resident
  run.  Cache removals increment `quartet_cache_orphans`; replacement is
  observed by `shared_mixed`.  A subsequent shared fault is SIGBUS rather
  than copying or exposing the wrong page.  Extending a regular file after
  its old EOF can similarly refill a previously freed tail with an unrelated
  base page; `cache_alloc_fallback` records that construction failure.
* Phase 1 does not represent hostshm windows, io_uring/aio rings or DRM/special inserted-page mappings; they fail through counted `-ERANGE` or
  `-EOPNOTSUPP` and SIGBUS.  A time-namespace vvar replacement page is likewise not quartet-placed and is unsupported; the canonical vvar is supported.
* Moving a vDSO special mapping to a non-16-KiB-congruent address makes it non-repairable and its next native fault fails rather than mis-mapping.
* Resident accounting remains native-granule based (`lkl_mm_vmproj_resident` multiplies PS5 groups by four).
* The alternative arbitrary-frame PTE-edit design remains unimplemented; Q1 and repair are the approved mechanism.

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
