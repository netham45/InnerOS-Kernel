# Where the PS5's 16 GiB goes, and how our title's budget is set (kernel_1060 appmgr, offline)

Source: `~/ps5_kernel/kernel_1060.bin` (raw offsets; rip-relative data resolves the same way as in `docs/PS5_DIRECT_MEMORY_NOTE.md`), the SceShellCore log lines captured inside that image, and
the console surveys already in `docs/PS5_GUEST_RAM_SOURCE_NOTE.md` (3c).  Nothing here ran on the console.  **V** = read from instructions/data or measured before; **I** = inference.

## 1. Our title's budget (V, `appmgr` 0xa02880 and 0x9fb180)

* The direct-memory (DMEM) size of a title is chosen by `applicationCategoryType` (the kernel's `appinfo +0x118`): category 0 and 0x10300 (PS5 titles, what `hbldr.c` registers) = **12,288 MiB**
  (12,096 MiB when the option read through `0x565630(...,0x4f)` is set); PS4 BC 0xf000/0xf100/0x1f000/0x2f000 = 4,800 MiB (+640 MiB hwMode 2, + the title's flexible size, + SISR); 0x10000/0x10100 = 2,304;
  0x10200 = 2,560; 0x20000-0x20200 = 3,584; 0x20f00 = 12,096; mini apps 0x1f100-0x1f500 = 768 MiB + 256 MiB x miniAppDmemSize (< 5).  No category has more than 12 GiB.
* The size the app gets is `extended DMEM (global 0x3a1c0b8) + category size - diverted` (0xa02c9a-0xa02cd0).  **Diverted (`[app+0x40]`) is the sum of every param.json kernel value above its default**
  (`0xa03f30`, 0xa04023: `diverted += value - default`; defaults: flexibleMemorySize 448 MiB, textMemorySize, cpuPageTableSize, gpuPageTableSize).  With `flexibleMemorySize` = 1 GiB (up to frontend v0.1.67-pf360) +576 MiB were diverted, so
  **12,288 - 576 = 11,712 MiB, exactly the pool `sceKernelGetDirectMemorySize` reported.  The 576 MiB was not lost: it was our flexible memory, taken from the direct pool 1:1.**
  Now it is 640 MiB (the frontend's `compositor/src/runtime.h`): 12,288 - 192 = a 12,096 MiB pool.  Flexible 448 MiB would give the pool back
  (12,288) and cost the host heap 576 MiB of its cap; values below the default (minimum 2 MiB) would make `diverted` negative and add direct memory instead.
* Flexible limit (0x9fbedd): range 2 MiB..1 GiB for category 0 (2 GiB when the kit predicate `0xaca8b0` is true), checked at launch; out of range fails app creation.  We are at the retail maximum.
* SISR (V): "DMEM size is increased to %#lx for SISR DMEM" (0xa02c50) adds **512 MiB** (0x20000000) and only for the PS4 BC categories 0xf000/0xf100 (flag `app+0x141 & 0x20` is set at 0x9fbdfe) that are not replay
  processes (`AI_FLAGS_REPLAYPROC`).  The 0xa0000000 (2.5 GiB) and 0x30000000 (768 MiB) constants at 0xa02c0d are not additions: they REPLACE the category size when the development-environment bits
  `[cfg+0x6f]&0x20` with `[cfg+0x82]&0x80` (resp. `&0x40`) are set (0x628220/0x628260).  Our title cannot qualify for either.
* Extended DMEM (V): param.json `kernel.extendedDirectMemorySizeInMiB` (0x9fb06c) must be a multiple of 2 MiB and at most **`kern.app.max_ext_dmem_size`** (global 0x3a1d418, set at boot from the memconf table
  at 0xe871b0, field +0x28), else the launch fails with EINVAL (0x9fb0f0).  It is added to the title's direct memory for any category (it is stored in the global the size formula uses, 0x9fb261).  Memconf table, 4 entries,
  stride 0x60: entries 1 and 3 are 16 GiB parts (field +0x08 = 0x400000000) with max_ext **0** (entry 1) and **0xdc00000 = 220 MiB** (entry 3); entries 2 and 4 are 32 GiB dev kits (max_ext 12 GiB).  Which entry this
  console has is not in the image; the beacon line `beacon-budget max_ext=` reads it.  [I] A value equal to the maximum skips the area setup at 0x9fb276; use max - 2 MiB.
* sysctl names (V, from the OID structs at 0x243d5e0..0x243d858): `kern.app.memconf` (struct application_memory_configuration), `kern.app.max_ext_dmem_size`, `kern.app.ext_dmem_size`,
  `kern.app.dmem_size_pid.<pid>`, `kern.app.fmem_size_pid.<pid>`, `kern.app.fmem_avail_pid.<pid>`, `debug.systemfmem` (same struct type, "System fmem usage").  `compositor/src/fe_beacon.c` reads them once a minute
  (`beacon-budget`).

## 2. The 16 GiB (MiB)

| Part | MiB | |
|---|---|---|
| Total RAM (memconf +0x08 = 0x400000000, entries 1 and 3) | 16,384 | V |
| DMEM region (memconf +0x10 = 0x32d600000) | 13,046 | V |
| of which our title's unit (dmem#1, category 0) | 12,288 | V code; we see 11,712 after the 576 MiB flexible increment (V) |
| of which system dmem#0 (the rest) | 758 | derived; surveyed as "720 MiB, 54 MiB free at idle" (V, docs 3c) |
| VM domain 0 = all OS-visible RAM (ranges 1280 + 433 + 372 + ~60) | 2,145 | V (survey) |
| system DMEM areas, VM domains 8 and 9 | 64 + 76 = 140 | V (survey) |
| not visible in DMEM or in a VM domain | 1,053 | derived (16,384 - 13,046 - 2,145 - 140) |

The 1,053 MiB and the system dmem#0 hold the boot-time carve-outs, named in the kernel's boot print table (V, 28 names at 0x18aa19e): Application memory, Application FS cache memory, Direct memory (system), Workspace
Metadata, Flexible memory (system), Flexible memory (systemDDR5), NDA Text memory, Vision memory, Remote Viewer DMEM, BIOS memory size (+DDR5), AP VM page, Kernel ELF, kstack0, DPCPU, AP bootstrap, dcons, Message buf,
CPU PT, GPU PT, UMA, mini dump, vm page (+DDR5), vm reserve (+DDR5), unused (+DDR5).  Sizes the builder 0xa0f..0xa0ff30 fixes in code: VSH & workspace metadata DMEM = memconf +0x18 (688 MiB entry 1, 712 MiB entry 3;
+192 MiB with a flag) + field +0x50; VSH text; file cache 140 MiB (64 MiB on entries below 2); vision memory 0 or 32 MiB; app pagetable DDR5 192 MiB (DDR5 parts); the dev-kit-only vm_page array / remote viewer DMEM /
dynlib extended PFI (32 / 280 / 500 MiB on entries 2 and 4, 0 on 1 and 3).  The kernel names no VideoOut, audio or SAMU carve-out: [I] those sit in the BIOS/hardware ranges outside the OS memory map or inside "BIOS memory
size"; their sizes are not in this image.  The vm_page array is 16 KiB / 0x78 B per page: [I] about 120 MiB for 16 GiB.

## 3. What the system side really holds (V: kernel-image SceShellCore log lines, raw 0x3862e71-0x3877ac2)

FMEM used/limit per system process, MiB: SceShellUI 355-573 / 2,524-3,666; SceJSCd 48 / 755; SceShellCore 75 / 708; NKWebProcess 85-93 / 282; NKUIProcess 59 / 129; NKNetworkProcess 54 / 129; ScePartyDaemon 43 / 149;
SceVoiceAndAgent 21 / 86; orbis_audiod 28 / 56; SceSysCore 15 / 104; payload/elfldr/pldmgr 3-8.  The "2.5 GB" is ShellUI's flexible LIMIT (budgets are soft and swap-backed: SWAPSSD).  Used FMEM is about 1.1-1.3 GB.
System processes run in vm#0/dmem#0 (kernel EXEC lines: `category=shell_ui [system], vm#0, dmem#0`); a title takes a free unit number (0x9fb580: lowest set bit of the free-unit mask).

## 4. Idle or reclaimable

* Our own: the 192 MiB flexible increment (trade 1:1 against what the process heap keeps out of guest pages), `max_ext` (0 or 220 MiB, free if entry 3), nothing else in our unit.
* System dmem#0: about 54 MiB free at idle (survey).  VM domain 0: about 250 MiB free at idle (survey), growing as the page daemon evicts.
* ShellUI's resident 0.35-0.57 GB and JSCd/Web/NK processes' ~0.3 GB are pageable (SWAPSSD): reclaimable by pressure from a system-budget process (`sys_budget_set(0)`, 8.56 GiB of pageable flexible), at the cost
  of a frozen home screen; it is pageable, not wired, so it cannot be guest RAM or GPU memory, and mapping it into the title is charged to the title's flexible budget again.
* Dev-kit-only regions (remote viewer, PFI, extra vm_page) are 0 on retail.
* Not reclaimable: kernel image/stacks/UMA/page tables, GPU/CPU page tables, BIOS, vision memory (32 MiB, [I] camera/VR).
