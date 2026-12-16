# Page tables the core owns (4 KiB, no Sony `pmap_enter`)

Status: implemented and host-tested (`tests/core_mm_host.py --ps5`, `--ps5 --smp`, `--ps5 --rammap`, ...); **not run on a console**.  Files: `core/target/ps5/ps5_ownpt.{h,c}` (the user-pmap engine), `ps5_kmap.{h,c}` (the kernel-pmap writer, section 8), `ps5_ptpool.{h,c}` (the page source), `ps5_ram.{h,c}` (RAMMAP windows, the guest-RAM kernel arena), `mm_proj_target.inc` (the endpoint projector), `ps5_sig_scratch.c`, `ps5/app/ps5wl_rammap.{h,c}` and `~/ps5_wayland/compositor/src/session_ps5_rammap.c` (the gpud client).  The Linux guest kernel is a stock 4 KiB-page kernel: the quartet layer and the 16 KiB projection granule are gone (docs/history/PS5_QUARTET_DESIGN.md).

## 1. Why

Sony's `pmap_enter` maps 16 KiB groups (four PTEs at `va & ~0x3fff`, one resident page per group, one `vm_page` descriptor, page-table pages from Sony's fixed pool, which panics when empty).  Everything built on it inherited the 16 KiB rule: RAMMAP rounded every 4 KiB run to a 16 KiB segment and demanded one owner per group (scattered resources were charged about 4x against the 1 GiB budget: a 33 MB buffer was charged 132 MB, `response 0x1201` on ATTACH_BACKING), and the endpoint projector needed a scratch descriptor, a dark scaffold, group-owner contiguity and domain-0 upper tables.  Now the core edits its own tables at 4 KiB granularity and Sony's `pmap_enter` / `pmap_remove` / `pmap_protect` are never involved for guest memory.

## 2. The mechanism

A `struct ps5_own` describes one *anchor*: an entry of Sony's page tables that is empty when we start, and the subtree below it that is ours.

| anchor level | entry | span | used by |
|---|---|---|---|
| 3 | one PDPE of an existing PDP page | 1 GiB (1 GiB aligned) | RAMMAP windows in gpud's real process |
| 4 | one PML4E | 512 GiB | endpoint (guest) address spaces |

Below the anchor everything (PD / PT pages, or PDP / PD / PT for level 4) is taken from the page-table reserve (`ps5_ptres_page_get`, the hosted reserve carved from the donation: `docs/PS5_PT_CAPACITY_DESIGN.md`; >= 96 MiB in production, about 24.5k pages).  **Never Sony's pool.**  A page handed out is zeroed and tagged (`PS5_PTRES_OWN_TAG` at node +0x10; the entry count of the table lives in node +8), so `ps5_ptres_page_owned()` tells our pages from Sony's by physical address.

### 2.1 Install (PDPE / PML4E edit)

1. `ps5_ptres_claim` / `ps5_ptres_room(need + 64)` (the SMP / UP reserve guard: at least `PS5_PTRES_SLACK` pages stay free; otherwise ENOMEM, no change).
2. Take Sony's pmap lock (`ps5_pte_group_lock`: the recursive mutex word at `pmap+0x18`).
3. Level 3 only: the PML4E must exist (a PDP page), the PDPE must be **empty**, and at least one *other* PDP entry must be live and not ours.  Sony counts the entries of a PDP page and frees the page when its last entry goes; our window must never be the thing that keeps (or fails to keep) a Sony page alive, so the client keeps an anchor mapping of its own in the same 512 GiB.  Level 4: the PML4E must be empty (a populated one is Sony's: E_EXIST, never written).
4. Pop one reserve page (the top table), then publish it with one `lock cmpxchg` 0 -> `frame | flags of the live Sony entry` into the anchor entry (full fence before; a lost race frees the page and reports EEXIST).
5. Unlock, `ps5_ptres_drop`.

Flag bits are **copied, never invented** (R2): the PML4E / PDPE / PDE of every table we hang in carries the flag bits (frame, PS and dirty cleared, V forced) of a live Sony entry of the same level (a user `V|RW|U`, non-leaf, NX-clear entry that is not ours), learned by `ps5_own_learn` from the controller's own pmap (at the process_exit BIND, at DONATE and at every RAMMAP call; skipped once all three levels are known), from the sibling PDPEs (and the PD below one) of a window being installed, and from the target pmap itself.  Until a level has been seen an install answers EOPNOTSUPP (95) and writes nothing.  The `0x50000000000001` present mask Sony's walkers use is satisfied by whatever bits the live entry carries.

### 2.2 Map / unmap / protect

All under Sony's pmap lock, all verifying first that the anchor still points at our top table (`verify()`: frame and V only; the CPU sets the accessed/dirty bits itself).  If it does not (a *lost anchor*) nothing is ever written through the old pointer (E_NODEV), and release still frees our pages.

* PTEs: `V|U|A`, `+RW|D` when writable, `NX` unless executable, write-back (no PWT/PCD/PAT), unmanaged (no software bits, no `vm_page`, no PV entry).  `PS5_ACC_R` is required (x86 has no write-only / execute-only).
* `ps5_own_map`: all-or-nothing, EEXIST on any present PTE (RAMMAP is strict).  `ps5_own_set`: per page access 0 = no mapping (clears), else replace-in-place (the projector's MAP).  `ps5_own_set_2m`: one 2 MiB leaf PDE.  `ps5_own_unmap`, `ps5_own_protect` (exact), `ps5_own_restrict` (`access &= allowed`, no READ left = entry cleared, never an upgrade).  A partial operation on a 2 MiB leaf drops the leaf whole (the guest refaults what Linux has then).
* A table that becomes empty (its node count reaches 0) is unlinked from its parent first, **invalidated on every CPU**, and only then pushed back into the reserve (`freelist` batches; the top table is released only with the anchor).

### 2.3 Invalidation

`raw->invalidate_range(pmap, sva, eva)` (Sony's `0x8e2d20`) under the pmap lock, after any change that removes or replaces a translation a CPU may have cached; a first install of a PTE needs none (x86 caches no not-present entries; a freed table is invalidated before it is reused).  **All-CPU semantics (R3), read from `kernel_1060.bin`:** below 16 MiB `0x8e2d20` runs `invlpg` over the range on this CPU when the pmap is current here (`gs:0x788 == pmap`), resets this and (with PCID, `[0x24272c8]`) every other CPU's per-CPU generation word (`pmap+0x80+cpu*8 = 0`: a CPU that is not running the pmap flushes on its next activation), and then calls `0x829fd0` with `rdi = [pmap+0x40]` (`pm_active`); `0x829fd0` is `smp_masked_invlpg_range`: when SMP is up (`[0x3b73cd0]`) it jumps to `0x829de0`, which stores the range in the globals `0x38e3a98` / `0x38e3aa0`, sends IPI vector `0xf9` to every CPU of the mask except itself (the `shlx`/`bsf` loop at `0x829e90`) and **spins (`pause`, `0x829f40`) until the acknowledgement counter `0x38e42f0` equals the number of CPUs it IPI'd**.  From 16 MiB up it tail-calls `0x8e2ef0` (`pmap_invalidate_all`: `cr3` reload / `invpcid` here, the same generation reset, then `0x829db0` -> `0x829de0` for `pm_active`).  So both paths are synchronous shootdowns of every CPU that has the pmap active and lazy flushes of the others; no change of code was needed.

### 2.4 Teardown ordering (the safety argument)

Sony's `pmap_remove` / `vmspace` teardown walks the placeholder / reserved range.  It must find **Sony's empty entry, never our page directory**, and must never free our pages into its pool.  Therefore at every end of life the anchor goes back to empty and every CPU is invalidated *before* the tables are freed and *before* Sony can walk:

`ps5_own_release`: lock -> `verify` -> `xchg 0` into the anchor (only when still ours) -> `invalidate_range(base, base+span)` -> free the whole tree into the reserve -> unlock.

| event | who restores | ordering guarantee |
|---|---|---|
| RAMMAP UNMAP / window CLOSE | `ps5_ram_export_unmap`, `ps5_ram_window_close` | the vmspace reference taken at OPEN is dropped *after* the restore (`window_drop`), so Sony's vm_map teardown (deferred to the last reference) cannot run first |
| detach / HALT (BOOT teardown) | `ps5_ram_revoke_exports` is the first step of `ps5_ram_ptres_release` and `lkl_target_ram_revoke`, before the reserve is removed (`ps5_ptres_remove` refuses while any owned page is out) | gpud is first asked to quiesce (`LKL_RAMMAP_QUIESCE_*`), then every window is released |
| gpud process exit / crash / kill | `ps5_exit.c` process_exit handler (registered only for the bound controller): HALT -> reserve release loop -> `ps5_ram_exit_cleanup`, which revokes exports first | runs before Sony's `vmspace_exit` (the handler is an `EVENTHANDLER(process_exit)`); the window's vmspace reference keeps the vm_map alive until after the restore.  **A window can only be opened by the bound controller** (EPERM otherwise) precisely so that this handler exists |
| core DEAD | the same handler / `lkl_target_ram_revoke` | |
| endpoint (guest) address space | `mm_release` (Linux `mm` release) -> `ps5_own_as_release`; the vmproj holds a vmspace reference until `lkl_mm_vmproj_destroy`, which refuses while ATTACHED | the placeholder range is never walked by Sony while tables of ours hang off the PML4 |
| quiesce (`lkl_mm_ptres_quiesce`) | registry of attached vmprojs releases every owned subtree | guest stopped |
| signal scratch (`ps5_sig_scratch.c`) | `ps5_own_as_unmap` + `ps5_own_as_trim` in `sc_unmap`, in the same call as the map; the slot is verified empty (or ours) before anything is mapped (R6: a Sony-populated slot refuses with EBUSY) | an unattached pmap never keeps an empty subtree of ours |

### 2.6 The window's vm entry (R1)

The core cannot look a vm_map entry up (no kabi / recipe for it), so it does not validate the caller's entry: it **creates its own**.  `WINDOW_OPEN` first calls `vm_map_insert(map, NULL, 0, va, va+1GiB, NONE, NONE, 0)` under `vm_map_lock_` (exactly the endpoint placeholder `core/proc/proc_start.c` makes: object-less, a fault on it fails with KERN_PROTECTION_FAILURE, it is not MAP_NOFAULT).  KERN_NO_SPACE = the caller still holds the range (EEXIST, nothing else happens; the client gives the GiB back first).  Consequences: nobody else can take the range; `mprotect` can never widen NONE / NONE and `madvise` / fork-copy have no object and nothing writable to act on, so Sony's `pmap_protect` / `pmap_remove` are never reached for it; **no page fault inside an untouched gap can call `pmap_enter` into our tables** (the fault fails first); and the entry's removal (`vm_map_remove`, after the PDPE is restored: Sony's `pmap_remove` over it finds its empty entry) is hygiene, not a safety step.  HALT keeps the empty entry and the vmspace reference **parked** in the window slot (the client's range is never free between two boots); `ps5_ram_exit_cleanup` and `ps5_exit_unbind` (FINI) drop them; an explicit `WINDOW_CLOSE` drops them at once.

Under it, every walk checks what it meets: a table that is not one of ours below our PD (a `pmap_enter` walked in) marks the window **lost** (no further write through it; ENODEV), release still restores the PDPE (Sony must find its own empty entry) and frees only pages that are still ours, and a page Sony freed itself is recognised (`PS5_PTRES_OWN_LINK` in node +0: Sony's free rewrites it with the list link) and never put back a second time or read as a table.

### 2.5 Lock order

`vp->lock` (projector) / `xlock` (RAMMAP exports) -> Sony pmap lock (`pmap+0x18`) -> the reserve record's mutex (inside `ps5_ptres_page_get/put`, the same nesting Sony's allocator has under its pmap lock).  `invalidate_range` is called with the pmap lock held (as Sony's `pmap_remove` does).  Eviction under page-table pressure (`ptx_reclaim`) takes *other* projectors' locks with `trylock` only (SMP), so no cycle.

## 3. Page source and limits

* Reserve pages only.  Budget: `PS5_PTRES_SLACK` (64) pages always stay free; with the production reserve (>= 96 MiB) that is >= 24.4k table pages: one PT maps 2 MiB, so >= 48 GiB of fully scattered 4 KiB mappings, far above the 1 GiB RAMMAP cap.  The test reserve is ~1011 pages (4 MiB).
* RAMMAP: 4 windows per process (`LKL_RAMMAP_MAX_WINDOWS`), 1 GiB each, `LKL_RAMMAP_MAX_BYTES` = 1 GiB of **real** mapped bytes (a 4 KiB run costs 4 KiB), 32768 export slots.
* Endpoint projector: pressure evicts a whole 1 GiB window (PDPE + tables) of this pmap first (never the one being mapped), then of other attached pmaps (SMP, trylock); a reserve that stays empty answers `-EAGAIN` into Linux's bounded retry and OOM selection, never a Sony pool allocation.

## 4. RAMMAP (gpud)

ABI (`core/include/lkl_core_abi.h`): `LKL_RAMMAP_WINDOW_OPEN` / `WINDOW_CLOSE` new; `MAP` / `UNMAP` / `QUIESCE_*` kept; `F_DONATED` and the 16 KiB segment rule deleted; segments are 4 KiB aligned.  Client protocol (`ps5wl_rammap.c`):

1. reserve a 3 GiB, 1 GiB-aligned arena with the SDK's `sceKernelReserveVirtualRange` (two windows + a 1 GiB anchor reservation);
2. `mmap(MAP_FIXED)` one page inside the anchor region so the PDP page has a live non-window entry;
3. just before a window's FIRST `WINDOW_OPEN`, give that GiB of the reservation back (`ops->release`); the core inserts its own vm entry over it and parks it across HALT (section 2.6), so the next boot re-opens the same range with a plain OPEN and nothing is given back again;
4. `WINDOW_OPEN(va)` lazily per 1 GiB window; a refused window (EEXIST / ENOENT) is marked bad and skipped;
5. `MAP` coalesces 4 KiB runs, never straddles a window, charges real bytes;
6. `UNMAP` / `WINDOW_CLOSE` / HALT's quiesce release in the order of section 2.4.

## 5. Endpoint projector (guest user memory)

`mm_proj_target.inc` is rewritten on `ps5_own_as_*`: every present Linux PTE is one 4 KiB PTE of ours.  The projection ABI is one 4 KiB frame per MAP (`LKL_MM_OP_MAP`: `length == 4096`, `reserved == 0`; the Linux kernel's fault handler, fault-around and prefault send one MAP per page; a hostshm window page resolves through `lkl_win_pa`); MAP2M is one native 2 MiB leaf (CONFIG_LKL_EXT_USER_THP); UNMAP / PROTECT are 4 KiB granular and may span any range.  Attach advertises `granule == 4096` (`| LKL_MM_GRANULE_F_2M`) and the kernel refuses any other value.  Deleted: the dark scaffold, the scratch `vm_page` descriptor (`ps5_ram_enter_pa`), owner contiguity / 16 KiB alignment checks, the MAP_SLOTS nibble ABI, the domain-9 `ptx_set_domain`, upper-table charging and domain-0 reclaim, `ps5_pte_set_if_frames*`, `ps5_pte_restrict`, `ps5_pde_next_*` / `drop_leaves`.  The registry of attached vmprojs stays (quiesce, eviction).

## 6. What is still on Sony's path, and why

Only memory that Sony's own code must see or manage, plus console diagnostics (the full list is section 9):

* SDK direct-memory dumb-scanout views (`compositor/src/session_ps5_dumb.c`, `DUMB_PAGE = 0x4000`) and the virtio-gpu dumb-buffer contiguity that feeds them (`CONFIG_LKL_PS5_SCANOUT_CONTIG`, `kernel/drivers/gpu/drm/virtio/virtgpu_object.c`): the views are `sceKernelMapDirectMemory` mappings that Sony's GPU grant validates against its own vm map; a raw-PTE window is refused by that grant, so they keep the SDK mapping with its 16 KiB rule.  This is the only place the 16 KiB unit survives in the guest kernel, and only for dumb scanout buffers.
* Kernel stacks (`host_stack.c`) and the shmfd object mappings (`ps5_ad_shmmap.c`) map pages that are Sony's own `vm_page`s (wired grabs, an shm object's pages) with `pmap_qenter` / `pmap_qremove`: Sony's accounting must stay consistent with them (`ps5_ki_pmap_qenter` in `ps5_adapt.c`).
* The endpoint placeholder vm entry (`core/proc/proc_start.c`, bounds in `LKL_TARGET_PMAP_GRANULE` = 16 KiB): the process's own `vmspace_free` -> `vm_map_remove` -> `pmap_remove` walks the whole entry, so its bounds must be multiples of Sony's unit; the entry maps nothing.
* The DMAP PDPE attribute switch (`ps5_ram.c` `dmap_wb_switch`): it edits Sony's own page-table entry, not a mapping of ours.
* Console diagnostics that exercise Sony's own mapper (`ps5_epladder.c`, `ps5_mm_selftest.c` MEMSELF / G0 probe, `ps5_ram_selftest.c`) call `ps5_mm_enter` / `ps5_mm_remove` / `ps5_mm_enter_dark` on *their own* pmaps; they exist to measure Sony's behaviour and stay.

## 7. Remaining console-safety risks

Closed in code (host-tested): R2 (flag bits are copied), R3 (proved from the disassembly), R6 (the scratch slot is verified), and R1 except what only the process itself can do.

| id | risk | where |
|---|---|---|
| R1 | The core now owns the window's vm entry (section 2.6): a held range is refused, mprotect / madvise / fork cannot reach Sony's pmap through it, a fault in a gap fails cleanly, any Sony table or free under our tables is detected.  What remains is **the process munmapping / mremapping the window's range while the core holds it**: Sony's `pmap_remove` then walks our tables (page-table pages it frees go back to the reserve's own free list, which `ps5_ptres_page_owned` now notices, but its unwire of a page that has no `vm_page` is not survivable) | `ps5_ram.c` `window_entry`; `ps5wl_rammap.c` (never touches the range after the hand-over) |
| R4 | the client hands a window's GiB back with `munmap` (`sceKernelMunmap` in the session) before the first OPEN, and anchors with `mmap(MAP_FIXED)` inside an SDK reservation; whether `sceKernelMunmap` is the right release for a `sceKernelReserveVirtualRange` entry is not proven (a refusal fails the window closed: EEXIST) | `ps5/app/ps5wl_rammap.c`, `compositor/src/session_ps5_rammap.c` |
| R5 | a pmap with a PTI / PCID user shadow PML4 would need the anchor mirrored (none seen in the 10.60 pmap walk, not proven); `vm_map_insert` / `vm_map_remove` of the window entry run on the console for the first time in the controller's own map (the same calls the endpoint placeholder uses) | `ps5_ownpt.c`, `ps5_ram.c` |
| R7 | the flag templates are learned from the controller's pmap at BIND / DONATE / the first RAMMAP call; a session that does none of them cannot map guest memory at all (the projector answers ENOMEM and writes one ring line `owned page tables refused a mapping, errno 95`) | `ps5_ownpt.c` `ps5_own_learn`, `mm_proj_target.inc` `native_refused` |
| R8 | `ps5_kmap` writes PTEs into the kernel page-table pages that `kva_alloc` / `pmap_growkernel` created behind the core's reservation.  It assumes those pages exist (the writer refuses an absent level), are empty, and are never freed or reused while the reservation lives (the kernel's page-table pages are never freed in 10.60: not proven from the binary beyond the pmap walk).  A Sony path that frees or repurposes them under a live alias would corrupt it; the writer's strict EEXIST / ENOENT checks catch a pre-existing entry, not a later Sony write | `ps5_kmap.c`, `ps5_ram.c` `map_run` |
| R9 | kernel PTEs use PAT index 0 (write-back) and the flag template learned from the kernel pmap; the guest's vmalloc / per-CPU data are ordinary RAM, so WB is intended, but a mismatch with Sony's own attribute choice for the DMAP alias of the same frames (aliasing with different memory types) has not been compared on a console | `ps5_kmap.c` |
| R10 | an all-CPU shootdown of kernel VAs goes through the learned `pmap_invalidate_range(kernel_pmap, ...)` (the 0x8e2d20 IPI path); its all-CPU semantics for `kernel_pmap` are read from the disassembly, not exercised | `ps5_kmap.c` `ps5_kmap_unmap` |
| R11 | KLEAVES (2 MiB kernel leaves): the PDE is replaced, and restored from the saved PDE before `kva_free`; the order against Sony's `pmap_remove_kernel_pde` (which a Sony-side removal of such a leaf would run) is why the core removes them itself.  Untested on a console | `ps5_ram.c` `kleaf_*`, `ps5_kmap_leaf2m` |
| R12 | the stock 4 KiB kernel now fault-arounds and prefaults on the PS5 (more MAPs per fault, one pmap mutex hold each) and maps arbitrary 4 KiB frames for vmalloc and per-CPU data; `CONFIG_LKL_VMALLOC_WINDOW_MB=256` must match `LKL_TARGET_VMALLOC_RESERVE` (`core/build/pack.py` checks it).  Per-page MAP overhead and pmap-lock contention on the real console are unmeasured | `mm_proj_target.inc`, `kernel/arch/lkl/kernel/ext_user/mm_fault.inc` |

## 8. Kernel-pmap aliases of guest RAM (`ps5_kmap`)

Linux's hosted vmalloc, per-CPU and stack-adjacent aliases of RAM frames (`core/host/host_mem.c`), the donated-RAM kernel arena (`ps5_ram.c`) and the KLEAVES leaves live in the *kernel* pmap, in a KVA range the core reserved itself with `kva_alloc`.  They were mapped with Sony's `pmap_qenter` / the physical-range mapper (16 KiB groups, one descriptor per group, Sony's page-table pool and resident accounting) and are now written by the core (`ps5_kmap_map` / `ps5_kmap_unmap`, `LKL_TARGET_KMAP = 1`):

* **No new tables are hung.** `kva_alloc` (through `pmap_growkernel`) already built the page-table pages behind the reservation; `ps5_kmap` writes 4 KiB PTEs into them and clears them.  This differs from the user-pmap engine (section 2), which anchors a subtree of its own at an empty PDPE, because the core has no way to reserve an *empty* PDPE KVA in `kernel_map` (that would need a `kernel_map` entry of its own) and the kernel half has no per-process teardown that could walk our tables.  R8 is the price.
* **Install**: under the kernel pmap's mutex (the word `pmap_enter` takes), all-or-nothing per call (a pre-existing entry anywhere in the range is EEXIST and nothing is written), PTE = flag template | frame | WB, no Sony accounting (`resident_count`, wire counts, pv lists) is touched.
* **Remove**: the PTEs are cleared per 2 MiB chunk under the mutex and the whole range is invalidated on every CPU (`pmap_invalidate_range` on `kernel_pmap`) before the call returns; an absent entry is ENOENT (a double unmap is a bug, not a no-op).
* **KLEAVES**: a 2 MiB leaf replaces the PDE of an empty PT page after saving it; removal restores the saved PDE, invalidates, and only then may the KVA be freed.  The earlier accounting dance around `pmap_remove_kernel_pde` is gone because Sony's removal never sees the leaf.
* **Teardown** follows section 2.4: every alias is unmapped (HALT, `lkl_host_mem_release`, the donor's exit handler) before the frames are freed and before `kva_free`.

## 9. Sony-pmap call-site inventory (core and PS5 target)

Before: every row below mapped through Sony's `pmap_enter` / `pmap_remove` / `pmap_protect` / `pmap_qenter` / `pmap_qremove` / the physical-range mapper `0x8f2d80`.  After: replaced = the core's own 4 KiB page tables (user: `ps5_ownpt`, kernel: `ps5_kmap`); kept = Sony's call remains, with the reason.

| call site | before | after | reason |
|---|---|---|---|
| endpoint user projection, `mm_proj_target.inc` (`ps5_own_as_map/unmap/protect`) | `pmap_enter` 16 KiB groups with a scratch descriptor (quartet) | **replaced** (commit d1a135a63); one 4 KiB frame per MAP | - |
| RAMMAP windows, `ps5_ram.c` `WINDOW_*` / `MAP` / `UNMAP` | Sony pmap at 16 KiB | **replaced** (d1a135a63) | - |
| `core/mm/mm_proj.c` generic `pmap_enter/remove/protect` (`one_op`, release) | used by the PS5 shim blob and FreeBSD | **kept for the FreeBSD targets only**; PS5 builds `MM_PROJ_TARGET_HOOKS` and never reaches them (the PS5 quartet shim is deleted) | the native FreeBSD tiers have no tables of their own and Sony-equivalent pmaps are the right mapper there |
| `host_mem.c` vmalloc / per-CPU / 16 KiB block aliases (`qenter_frames`, `qremove_range`, the resv_raw branch) | `pmap_qenter` / `pmap_qremove` through the PS5 adapter (16 KiB groups, `page_block_alloc` contiguity) | **replaced** on the PS5 (`lkl_target_kmap_frames` / `lkl_target_kmap_unmap`); native FreeBSD tiers keep `pmap_qenter` | - |
| donated-RAM kernel arena, `ps5_ram.c` `lkl_target_ram_map/unmap`, `map_run` | the physical-range mapper `0x8f2d80` (`ps5_mm_map_pa`), pool checks around it | **replaced** (`ps5_kmap`); `ps5_mm_map_pa` and `raw.pmap_map_pa` deleted | - |
| KLEAVES leaf install / removal, `ps5_ram.c` | Sony PDE leaf + `resident_count` accounting + Sony `pmap_remove` of the leaf | **replaced** (`ps5_kmap_leaf2m` / `ps5_kmap_leaf_restore`, saved PDE) | - |
| `host_stack.c` kernel stacks | `pmap_qenter` / `pmap_qremove` of wired pages in a `kva_alloc` window | **kept** | the pages are Sony `vm_page`s that Sony's thread code frees and accounts; the mapping goes through `ps5_ki_pmap_qenter/qremove` (`ps5_adapt.c`) |
| `ps5_ad_shmmap.c` shm object mappings (`ps5_ki_pmap_kextract`, `raw.qremove`) | Sony `pmap_qenter` of an shm object's pages | **kept** | the object's pages belong to Sony's vm object; `vm_object` page grab, wire and unwire stay Sony's |
| `proc_start.c` endpoint placeholder (`LKL_TARGET_PMAP_GRANULE` bounds) | Sony's vmspace teardown `pmap_remove` | **kept** | Sony's own `vmspace_free` walks it; the entry maps nothing |
| `kimports` `pmap_enter` / `pmap_remove` / `pmap_protect` (`ps5_tables.c`, `proc_core.c` init requirement) | resolved on the PS5 | **kept as imports, not called by PS5 core code** | the shared kimports table and the FreeBSD tiers need them; the PS5 projector never reaches them |
| SDK dumb-scanout views, `compositor/src/session_ps5_dumb.c`; virtio-gpu dumb contiguity (`CONFIG_LKL_PS5_SCANOUT_CONTIG`) | `sceKernelMapDirectMemory`, 16 KiB | **kept** | Sony's GPU grant validates the mapping against its own vm map and refuses raw-PTE windows |
| DMAP PDPE attribute switch, `ps5_ram.c` `dmap_wb_switch` | edit of Sony's DMAP entry | **kept** | an attribute of Sony's own entry, not a mapping of ours |
| `ps5_epladder.c`, `ps5_mm_selftest.c` (MEMSELF / G0 probe), `ps5_ram_selftest.c`, `ps5_mm_enter` / `ps5_mm_enter_dark` / `ps5_mm_remove` (`ps5_mm_adapt.c`) | Sony `pmap_enter` / `pmap_remove` on the diagnostic's own pmap | **kept** | diagnostics that measure Sony's pmap behaviour (the 16 KiB rule, resident accounting, the dark scaffold); `ps5_mm_projtest` was rewritten for the 4 KiB ABI |

Not replaced, still reachable from Sony's side: nothing the core maps for guest RAM is entered by `pmap_enter` any more; Sony's own `vm_map_remove` / `vmspace_free` / `kmem_free` of ranges that contain only core-owned user tables is prevented by the ordering in section 2.4 (user) and by never giving Sony a kernel range that still holds aliases (kernel).

## 10. Tests

`tests/core_mm_ps5_host.inc` (MOCK_PS5 model with an independent 4-level walker for user pmaps and a kernel-pmap model that derives the mapped runs from the tables on every kernel-pmap unlock, TLB model with `v_stale`, reserve-ownership checks at Sony teardown, `v_owned_walk` = Sony walked a table of ours): RAMMAP windows / map / unmap / budget / 32768 slots / quiesce / teardown (HALT, no-cooperation HALT, process death with last-reference ordering, failed HALT, DEAD, lost PDP); the kernel arena and KLEAVES through `ps5_kmap`; the projector (scattered 4 KiB frames, MAP2M leaf, eviction, reserve exhaustion, ownership of PML4E, foreign slots, release races, model-based random test with independent 4 KiB frames); `tests/ps5_rammap_host.c` (client against a fake core), `compositor/tests/*rammap*` in `~/ps5_wayland`.

Hardening scenarios (`test_rammap_hardening`): a range that is still held is EEXIST; the window's vm entry exists exactly while the window is open (`v_entry_bad`: object-less NONE/NONE; `v_owned_at_free`: our PDPE / PML4E reachable when the entry is removed); Sony freeing our tables (ENODEV, no double free); a foreign table under our PD (detected, our pages freed, the foreign table untouched); flag templates unknown (95) then learned; the scratch slot state; the double `put` guard.  The model's Sony entries carry level-specific flag bits and the tests assert that the tables we hang in copy them.

Not covered by any host test: the real kernel (R5, R8-R11, the `vm_map_insert` / `vm_map_remove` calls, the real `0x8e2d20` IPI path): a console run is the only evidence.  The FreeBSD-VM tiers (`scripts/core-mm4k.py`, `scripts/core-smoke.py`) exercise the 4 KiB stock kernel and the shared `core/mm/mm_proj.c` against the FreeBSD target; the PS5 projector and `ps5_kmap` in this document are not in that blob.
