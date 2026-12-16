# PS5 direct memory (DMEM) as guest RAM: static findings from kernel_1060.bin

Owner: Ps5Mem, requested by Main 2026-11-19. Offline only (capstone/objdump over `~/ps5_kernel/kernel_1060.bin`, raw image offsets as in `docs/PS5_RESEARCH_ANSWERS.md` 0;
helpers `build/ps5mem/dm/{xref.py,kd.py,all.py}`). **Proven** = read from instructions; **[INFERENCE]** = stated. Nothing here ran on the console.

## 1. Answer in one paragraph

The "direct memory" behind `sceKernelAllocateDirectMemory` is NOT drawn from the VM free-page pool that `vm_page_alloc_contig` uses. It is a boot-time **physical carve-out** (the
dmem units, boot sizing function `0xa02880`: SKU-dependent sizes such as `0xa0000000`, `0x128000000`, `0x2f4000000 + 0xc000000` = 12 GiB) that the kernel registers as physical
areas of a few `dmem` unit structures and manages in 16 KiB units with its own segment allocator. A kernel-side caller can claim a range of it with the internal allocator, turn the
returned dmem offset into a physical address with a plain table lookup, and map it into ANY pmap with a **physical-range mapper that needs no `vm_page`** (`0x8f2d80`). Everything is
16 KiB-granular, so the native 16 KiB model fits; the core's frame table would hold physical addresses and synthetic descriptors, not Sony `vm_page`s. What decides feasibility is
(a) how much of unit 0 is free while the console idles (MEMSURVEY must read it, section 6) and (b) whether the DMAP covers the carve-out for the core's own kernel-side access (open).

## 2. Units and units' physical areas (proven)

* Unit array: raw DATA/image offset `0x3395140` (`lea r13,[rip+0x2f8c143]` at `0x408ff6`), stride **0x138**, indexed by dmem number (`imul r12,r8,0x138`, `0x409006`). Unit +0x18 = its mutex word
  (locked through the usual `0x4eec40`/`0x4ef1d0`), +0x48 = root of the segment tree (splay lookup `0x4041e0(offset, root)`), +0x8c/+0x8d = lock-sleep helper bytes, +0x8e = area count (s8),
  areas from +0x98, stride 0x20: **+0x98 dmem offset, +0xa0 physical address, +0xa8 length** (`0x403880`: for an offset inside an area, `PA = offset - area.offset + area.pa`; an offset outside every area panics).
* Areas are added by `0x408320(unit, offset, pa, size)` (`mov rdi,r14; xor esi,esi; mov rdx,[rip+…]; mov rcx,r13` at `0xa02dfa-0xa02e0c`; it mallocs a per-128 KiB bookkeeping array
  `((size+0xfffff)>>17)*8` and inserts the area sorted by offset). The boot function calls it with the physical base/size it computed for the SKU, then reserves system ranges with `0x408fd0`
  (e.g. `rsi = 0x2000000000` start offset, `edx = 0xa0000000-0x20000000` size, `0xa02e2f-0xa02e47`), then `0x409d10`, `0x40f0e0` (vision memory), `0x312e50`.
* Devices: `/dev/dmem%d`, `/dev/dmem/cnt%d` (`0x410cf0`, strings `dmem%d`, `dmem/cnt%d`, `dmem_acl`, `dmem_handle_process_exit`); "failed to initialized DMEM (error: %d)" on init failure.

## 3. Allocation (proven signatures, [INFERENCE] names)

* Range check `0x405000(dmem, proc, start, size, flags)`: size > 0 and not negative, **start and size must be multiples of 0x4000 (16 KiB)** (`0x40501f-0x40503c`), `start >> 36 <= 4`
  (offsets below `0x5000000000`, clamped `0x4fffffffff`, `0x40504b-0x405064`). dmem offsets are a per-unit virtual space; physical placement comes from the areas.
* `0x408fd0(dmem, start, size, type)`: fixed-range claim "allocate_direct_memory2" (error strings `allocate_direct_memory2: error %d dmem_num %d start %#lx size %#lx`
  at `0x409330-0x409392`): locks the unit, `0x405000` check, `0x403b10(dmem, 0, -1, 0, start, start+size, size, 0, -2, 0, &seg)` = the general segment allocator (search range, size,
  alignment, direction -1/-2, result segment; callers `0x404e40 0x404e80 0x407d50 0x408940 0x409e40 0x40a7b0 0x40f0e0 0x412000 0x666810 0x9ae900`), then stores the memory type in `seg+0x70`.
  The ioctl/syscall path (searchStart/searchEnd/len/align/type) is a caller of `0x403b10`; free is the paired function (`free_direct_memory2` string at `0x1105ed8` → `0x408fd0`'s neighbour).
* Segment node (tree at unit+0x48): +0x28 successor/parent link, +0x48 start, +0x50 end (exclusive), +0x69 type byte (bit 7 set = not CPU-mappable: `dmem_pmap_enter` panics on it,
  `0x40c7d3-0x40c7d6`; type 0xa seen in `0x40c950`), +0x70 memory type.
* Boot callers of the claim: `0xa01110`, `0xa02880` only (5 call sites). A payload is a late caller; whether claiming from the game unit while the system is idle collides with anything is
  a question for the console (section 6).

## 4. Mapping (proven)

* `dmem_pmap_enter` `0x40c6c0(obj, sva, eva, offset, …)` (string "unmappable dmem offset 0x%lx is given to dmem_pmap_enter"): per segment, `pa = 0x403880(unit, offset)`, `memattr = table[type]`
  (`0x40c620`, 0x15 entries at `0x10f4aae`+, panics on type >= 0x15), then **`0x8f2d80(pmap, sva, eva, pa, prot, memattr)`** = a pmap function that maps a **physical range** with the
  same PTE construction as `pmap_enter` (V|U, RW from prot&2, NX unless prot&4, bit 58 for X-only, bits 52-55 from prot bits `0x300`/`0xc0`), uses 2 MiB leaves when
  `sva - pa` alignment allows (`blsi … cmp 0x200000`, `0x8f2ee7-0x8f2ef2`), and walks/creates the page-table path itself. No `vm_page` is read.
  Consequence: the core can map dmem-backed guest RAM into endpoint pmaps WITHOUT descriptors, and (for the free-PA alternative in the retired `docs/history/PS5_QUARTET_DESIGN.md` 6) map single 4 KiB or larger PA ranges to arbitrary PAs.
* Kernel-side CPU access (`dmem_kmap`, strings at `0x103e65f`/`0x1161e6a` have no direct xrefs; `dmem_no_cpu_access_area_*` lock string at `0x1085017`) is **not resolved here**: some areas are NOT
  CPU-accessible, and it is unknown whether the DMAP covers the carve-out. If it does, guest RAM can use `DMAP_BASE + pa` as its kernel VA and needs no `kva_alloc` arena; if it does not,
  map it with the kernel pmap through `0x8f2d80(kernel_pmap, kva, kva+len, pa, 3, WB)` into a `kva_alloc`ed window (the arena size question, Q8, remains).

## 5. Fit with the 16 KiB native page model, and CFI

* Granule: every dmem operation is 16 KiB aligned/sized (section 3); `0x8f2d80` maps whole groups like `pmap_enter` (and uses the same PTE writer, so `mm_pte.c`'s per-slot protection edits apply
  unchanged). The core's `struct lkl_ram_frame` already carries `pa`; for dmem RAM `.page` would point at one synthetic 0x78-byte descriptor per 16 KiB group (only `+0x30 = pa` matters for `pmap_enter`,
  plus the bytes it tests: `+0x6b` through `0x6359f0`, `+0x65` bit 2, `+0x4c`, `+0x5c`, and unmanaged-ness: `docs/PS5_PORT_PLAN.md` 4.2) or the projector would call `0x8f2d80` directly with `pa`.
  `PHYS_TO_VM_PAGE(pa)` for a dmem PA probably does not return a descriptor [INFERENCE] (it is not in the VM page array): `host_mem.c` must stop calling it for dmem RAM.
* CFI: all of the above are direct calls from our blob into kernel text through raw function pointers (the same way the BOOT adapters call `vm_page_alloc_contig`/`pmap_qenter`). The forward-edge CFI
  checks proven so far are on kernel→callback sites (`thread_create` initialize, sendsig, global pre-hook; RA 4/6), not on our outgoing calls. The dmem entries do take function pointers nowhere on this path.
* Lifetime: a claimed segment is released only by the paired free; process-exit hooks (`dmem_handle_process_exit`, `dmem_control_release` with its container counts, string `0x1123c6b`) act on
  the owning process's container: a payload that claims on behalf of the loader's runtime process may be reclaimed when that process exits (keep the claim under an owner that survives, or release explicitly in FINI) [INFERENCE].

## 6. What to read on the console (for Ps5Core's MEMSURVEY; read-only)

0. **The kernel's own read-only availability query (proven, `0x407400`, the dmem ioctl's AVAILABLE handler, call site `0x41269f`):**
   `int dmem_available(int unit, u64 *inout_start, u64 search_end, u64 alignment, u64 *out_size)`; alignment must be a power of two (else 22), < 0x4000 raised to 0x4000, start/end clamped to
   `[0, 0x5000000000]`; returns 0 with `*out_size` = the LARGEST free run in `[start, end)` at that alignment and `*inout_start` = its dmem offset, or 12 when none. It takes the unit mutex and walks the
   splay tree by per-node gap fields (node +0x58 = free bytes after the node, +0x60 = subtree maximum, children +0x38/+0x40, link +0x28, start +0x48, end +0x50); it claims nothing. Repeat with
   `start = offset + size` for the total. `0x403b10` (the search allocator) ALWAYS claims, so it is not a query.

1. For `n` in 0..3: unit `0x3395140 + n*0x138` (image offsets, TEXT-based like the other survey words): +0x8e area count, areas `{offset, pa, length}` at +0x98+0x20*i, and the root pointer +0x48.
2. Free space = area totals minus the sum of segment lengths: walk the tree from the root (node +0x48 start, +0x50 end, +0x28 link, +0x69 type; a free gap is a node with the free type, `0x40c950` tests 0xa)
   — or simpler and safer: call the internal search allocator with `size = 16 KiB` probes? NO (it claims). Prefer the walk; if the node layout cannot be trusted, read the DMEM LIST debug
   printer `0x7e4990`'s operands first. Report per unit: total, claimed, largest free run.
3. DMAP coverage: read `DMAP_BASE` (two dwords, ps5_mm_adapt.h) and test one read at `DMAP_BASE + area.pa` ONLY after the walk shows the area CPU-accessible (type bit 7 clear): a fault there is a kernel panic.

## 7. Recommendation

Keep `vm_page_alloc_contig` for stacks and small blocks (already adapted), and plan guest RAM above ~100 MiB as **dmem-backed 16 KiB groups**: (1) MEMSURVEY (section 6) gives free sizes per unit;
(2) if unit 0 has GiBs free while idle, add an adapter `dmem_claim(size)` (`0x408fd0` with a free offset found by walking the tree, or `0x403b10` for a search) returning `{offset, pa}` and have
`host_mem.c` fill `lkl_ram_frame[]` from physical addresses with synthetic descriptors; the user-pmap projector needs no change (it passes `.page` to `pmap_enter`, or switch to `0x8f2d80`);
(3) Linux's kernel mapping of that RAM is the open point (DMAP vs a `kva_alloc` window through `0x8f2d80(kernel_pmap, …)`). The quartet design is unaffected: owners are 16 KiB groups of physical memory either way.
