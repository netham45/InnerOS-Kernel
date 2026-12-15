# RAMMAP windows and Sony's pmap_enter (offline analysis, kernel_1060.bin, no console)

> Historical analysis: the 16 KiB group mapping it analyses has been replaced by core-owned 4 KiB page tables (`docs/PS5_OWNED_PAGE_TABLES.md`).  Kept for the facts about Sony's pmap (walk, bit layout, demote, managed bit).

Disassembly of `pmap_enter` 0x8e78f0..0x8e81c0 and its callees (objdump on the raw image; addresses = raw offsets, see docs/PS5_FULL_SYSTEM_RAM_DESIGN.md / ~/ps5_kernel/research/B1_pmap.md).

## (a) What pmap_enter does over what is already there
Walk: PML4 entry (present mask V|b52|b54 = 0x50000000000001), PDP entry, PD entry. At the PD entry (0x8e7c1e) `test al,al; jns` splits on bit 7:
* **2 MiB leaf PDE (PS set)** -> `call 0x8e52d0` (0x8e7c46): a DEMOTE. 0x8e52d0 takes a page-table page from the pool (`call 0x8f7460`, the allocator that PANICS when the pool is empty), rebuilds the 512 entries as 4 KiB PTEs, invalidates (`0x8e2a40`) and the walk restarts. So entering under a leaf is not an error: it silently consumes a pool page that Ps5Core's guard (`ps5_pt_need`: "a 2 MiB leaf takes no PT page") does NOT count.
* **PD entry absent / not present** -> `0x8e8240` allocates a page-table page (counted by the guard) and the walk restarts.
* **PT level, group already present** (PTE0 & 0x50000000000001): REPLACE path (0x8e7d78..0x8e7f99): adjusts the wired count only if the wired bit changes, does NOT increment `resident_count` (the increment at 0x8e7e1a is on the not-present path only), compares old and new PA (0x8e7dc8): equal PA = flags/bits update only; different PA = `xchg` of the four PTEs (0x8e7efe..) with the new values, then `pmap_invalidate_page` (0x8e2ba0) when the old PTE had accessed/modified bits (0x8e80e0..). If the old PTE was MANAGED (0x400) it also does the pv/vm_page bookkeeping on the OLD page (0x8e8006, `call 0xb81200`) = a dereference of whatever vm_page the old PA maps to. Direct-memory PTEs are probably unmanaged, but that is NOT proven here.
* **PT level, group absent** (0x8e7e09): `resident_count++` (and wired++ if requested), PTEs stored plain (0x8e7f33..). The cleanest path; no old page, no leaf.
Panic sources: only the pool pop (0x8f7460) when the pool is empty (and a 0x8e81ba KASSERT-like path when a kernel VA lacks its PML4 slot). Nothing panics on "already mapped" itself.

## (b) How type-12 direct memory is mapped in the app's pmap
NOT determinable offline: nothing in the banked rings records the donor walk's level (`walk_one` accepts both 4 KiB groups and 2 MiB/1 GiB leaves and only logs the level in the DMAP-walk step). Console-proven facts: a 64 MiB type-12 mapping in the donor pmap is accepted as ONE physically contiguous run (g-series donation), writable, write-back. The physical-range mapper 0x8f2d80 (the likely mapper for direct memory) uses 2 MiB leaves where VA and PA are 2 MiB congruent, so 2 MiB leaves must be ASSUMED. Consequence: any "swap the pages of a direct-memory window" (the old F_REPLACE) would demote leaves with an uncounted pool page and replace PTEs of unknown managed state: removed.

## Superseded: fixture by construction, `va_busy`, VM-map reservation
Sections (a) and (b) above remain the analysis of **Sony's** `pmap_enter`, which RAMMAP no longer calls.  `LKL_RAMMAP_F_DONATED`, F_REPLACE, `va_busy`, `group_ok`, `donated_group_pa` and the "one 16 KiB owner per segment" rule are deleted: RAMMAP now installs a core-owned page directory at the PDPE of a 1 GiB window and edits 4 KiB PTEs in it (`docs/PS5_OWNED_PAGE_TABLES.md`; `LKL_RAMMAP_WINDOW_OPEN` / `WINDOW_CLOSE`).  The core owns the window's VM entry (its own object-less NONE/NONE entry inserted at OPEN over a GiB the client gave back; parked across HALT, dropped at CLOSE / process exit / FINI); it refuses the window unless the range is free, the PDPE is empty and another foreign PDP entry keeps the PDP page alive; at UNMAP, window CLOSE, HALT, process exit and DEAD the PDPE goes back to Sony's empty entry and every CPU is invalidated before the tables are freed into the core's own reserve and before Sony can tear the vm_map down.  Residual hazards (the process munmapping the window, the SDK reservation release) are listed in section 7 of that document.

## Capacity: slots are per RAMMAP call, the table is 32768 and O(1)

Superposition (g44) holds ~4000 live backed resources of ~77 KB (309 MB): the 4001st attach was refused by the library's live-call cap (4000 = the core's 4096 slots), never by bytes (1 GiB) or page-table pages (floor never reached).  One RAMMAP call is one slot whatever its size.

* `PS5_RAM_MAX_EXPORTS` = 32768 (2x `GPU_RES_MAX`, which is 32768 too now: one resource = one call in the common case).  A slot is 40 bytes of static blob bss (1.3 MiB) + a 16384-bucket hash (64 KiB).
* Every slot operation is O(1): `(pmap, va)` -> slot through the hash, a free list, and live byte / call counters (the byte cap is one compare; `ps5_ram_export_totals` reads the counters without the lock).  Nothing scans the table except the HALT barrier's per-pmap count and the full revoke.
* MAP/UNMAP ABI, strict EEXIST and unmap-by-start-va are unchanged; the byte cap now counts **real** mapped bytes (4 KiB granularity) and the page-table cost is the reserve's (`PS5_PTRES_SLACK` pages stay free), not Sony's pool floor; `GPU_RES_HASH` is 65536 (the id hash uses the top 16 bits of the product).
* Test: `test_rammap_slots` (tests/core_mm_ps5_host.inc): 32768 one-page calls live, the 32769th is ENOMEM with nothing mapped, scattered UNMAP, the freed slots reused, everything released -> counters 0; `test_rammap_budget`: 1 GiB of scattered 4 KiB pages is accepted, one page more is refused.

