# Prior art: 4 KiB-page software on 16 KiB / 64 KiB-page hosts

Read-only study, 2026-10-22. Nothing was built or run; no console or VM was used. Upstream sources were read on their current default branches (QEMU master, box64 main, FEX main, AOSP mirrors, XNU main), and line numbers are as observed on that date. Anything not seen directly in source or primary documentation is marked [INFERENCE]. Local abbreviations: W = host/freebsd/worker.c, PM = host/freebsd/projection_model.h, TH = host/freebsd/translation.h.

Our design, for reference (IMPLEMENTATION_PLAN.md §3; INTEGRATION_16K.md "Native MIXED"; FUNDAMENTAL_REVIEW.md; CACHE_AUDIT.md):
- The LKL Linux mm with 4 KiB PTEs is authoritative. Each native FreeBSD/PS5 address space is a projection of it, built from 16 KiB blocks.
- A block is DIRECT when it has four present slots, a 16 KiB-aligned contiguous backing and identical R/W (PM runner_projection_classify; X is metadata only). DIRECT is one native MAP_SHARED mapping of the LKL backing.
- Every other non-empty block is MIXED. Natively it is PROT_NONE, with an open-addressed descriptor per block in TH:137-149 holding per-subpage R/W bits and a per-subpage delta into a 16 KiB alias window of the backing granule (c25857e). The arena is 8 MiB, i.e. 512 windows (2dfa5f6). Two-operand, REP, implicit-stack and cross-window operands keep the SHARED_PRE/POST scratch path.
- Installs are lazy. Removal, replacement and downgrade are synchronous per-mm revocations under a barrier. Translated code retires per stale slot (runner_projection_block_stale_slots, f40b2e0).
- Guest code never executes natively untranslated; source pages are never mapped executable.

## 1. QEMU linux-user (host page > target page)

### Mechanism
- **Linear mapping.** g2h = guest_base + addr.
- **Authoritative flags.** Guest page flags are a precise per-target-page interval tree: PageFlagsNode in pageflags_root, accel/tcg/user-exec.c. Writes are under mmap_lock; reads are lockless via RCU, with a locked retry in page_get_flags (~L240).
- **Host protection.** Derived by target_to_host_prot (linux-user/mmap.c ~L169): EXEC maps to READ, "Pages that are executable by the guest will never be executed by the host". The same "never map source executable" choice as ours.
- **mmap dispatch.** target_mmap (~L970) → target_mmap__locked (~L920) → mmap_h_eq_g / mmap_h_lt_g / mmap_h_gt_g (~L798).
  - mmap_h_gt_g handles "address and file offsets that are valid for the guest that cannot be directly represented by the host".
  - Partial head and tail host pages go to mmap_frag (~L346, "Here be dragons"). It reuses the existing host page, memsets or preads only the new target pages, and mprotects the host page to prot | prot_old.
  - A misaligned file offset, (start ^ offset) & (host_page_size-1), becomes anonymous memory plus mmap_pread (~L308) for MAP_PRIVATE, and EINVAL for anything else. Shared writable file frags also get EINVAL ("msync() won't work with the partial page").
- **Placement.** mmap_find_vma (~L453) always aligns non-fixed placements to the host page.
- **History.** Richard Henderson's series "linux-user: Improve host and guest page size handling" (v2 Aug 2023, v4 Feb 2024, 36 patches) includes "Fix sub-host-page mmap", "Split out mmap_h_gt_g" (eb5027ac618 per the later Fixes: tag), "Deprecate and disable -p pagesize" and "Allow TARGET_PAGE_BITS_VARY". The follow-up "Handle short reads in mmap_h_gt_g" (Aug 2024) resolved gitlab #2504.
- **Cover letter.** "For case of host > guest page size, the issues could be solved with softmmu, allowing a non-linear mapping between host and guest addresses and also disconnecting host and guest page permissions… the best behaviour is obtained when the host and guest page sizes match". x86 guests cannot vary their page size, so they stay 4K-on-16K/64K.

### Holes
- Generated loads and stores are not checked. cpu_mmu_lookup (user-exec.c ~L936) and the aarch64 user-only prepare_host_addr (tcg/aarch64/tcg-target.c.inc ~L1764-1787) only test alignment, then address guest_base+addr. The host MMU is the only data check, at host granularity.
- A load or store to an unmapped 4K page inside a live host page therefore silently succeeds. Holes arise when mmap_reserve_or_unmap (~L1031) keeps edge host pages ("retain those guest pages"), when non-fixed mmap_h_gt_g records only [start,last], and when mmap_frag maps a whole anonymous host page for a sub-range.
- Precise checks exist only in three places:
  - syscall buffers: access_ok → page_check_range, linux-user/qemu.h ~L187;
  - instruction fetch: probe_access_internal on PAGE_EXEC;
  - signal classification: host_sigsegv_handler rewrites ACCERR to MAPERR when !PAGE_VALID.

### Permission splits
- target_mprotect (~L183) builds up to three ranges. Each edge host page gets the OR of its neighbours' guest flags ("Host page contains more than one guest page: sum the prot"), and page_set_flags records the exact guest view.
- PROT_NONE or RO on one 4K page next to an RW page is not enforced for data accesses; syscalls get EFAULT and fetch faults.
- zero_bss (linux-user/elfload.c ~L454) briefly makes the bss host page writable.

### SMC / code invalidation
- **Protecting.** translate-all.c ~L315 calls tb_lock_page0(phys_pc); translator.c ~L377 calls tb_lock_page1 when a TB crosses a page.
- **tb_lock_page0** (user-exec.c ~L623) works on the whole host page. If any PageFlagsNode in it has PAGE_WRITE, it clears PAGE_WRITE across the host page (keeping PAGE_WRITE_ORG) and mprotects the host page RO. Pure-data neighbours lose host write too. tb_record asserts that TB pages are !PAGE_WRITE.
- **Fault path.** host_sigsegv_handler (linux-user/signal.c ~L967) sends write+valid+SEGV_ACCERR to handle_sigsegv_accerr_write (user-exec.c ~L134), which switches on page_unprotect (~L668) with three outcomes:
  - 0: a genuine guest fault, because !PAGE_WRITE_ORG;
  - 1: TBs were invalidated; retry the access;
  - 2: the current TB was modified; cpu_loop_exit_noexc.
- **page_unprotect** loops over every target page in the host page. It restores PAGE_WRITE where PAGE_WRITE_ORG is set and calls tb_invalidate_phys_page_unwind for each, so the false-sharing amplification is ×(host/target). Precise SMC re-executes with cflags_next_tb = 1 (a one-instruction TB).
- **Other writers.**
  - Syscall writes into protected code: page_check_range calls page_unprotect page by page.
  - mmap/mprotect over code: page_set_flags → tb_invalidate_phys_range whenever an exec region loses X, gains W or is replaced (pageflags_set_clear ~L322).
- In user mode, TBs live in a single interval tree (tb_root); tb_page_add is now system-mode only.

### Fork and COW
- do_fork (linux-user/syscall.c ~L6990): plain fork() wrapped in fork_start/fork_end. CLONE_VM becomes a host pthread; vfork becomes fork.
- The flag tree and TB cache are inherited in the copied address space. COW happens at host-page granularity.
- [INFERENCE from mmap_frag] An anonymous MAP_SHARED fragment placed into an existing private host page is in fact private, and is not shared after fork.

### ELF loading
- load_elf_image (elfload.c ~L937) reserves the image PROT_NONE and adds alignment padding only when p_align > host page. Each PT_LOAD is mapped with target_mmap at target-page granularity (~L1208, via imgsrc_mmap in linuxload.c ~L221).
- A 4K-aligned x86 binary therefore goes through mmap_h_gt_g:
  - shared head and tail host pages become mmap_frag pread copies with union permissions;
  - non-congruent segments become anonymous memory plus pread of the whole segment, losing page-cache sharing.
- probe_guest_base (common-user/probe-guest-base.c ~L328) aligns guest_base to MAX(SHMLBA, TARGET_PAGE_SIZE).

### Deliberately accepted imprecision
1. No data-permission check below host granularity: holes and splits are permissive.
2. Union permissions in target_mprotect, mmap_frag, tb_lock_page0 and page_unprotect.
3. Misaligned MAP_PRIVATE files become a pread snapshot with no coherence; MAP_SHARED gets EINVAL.
4. The mmap_frag SIGBUS FIXME (file page beyond EOF).
5. madvise(DONTNEED) on non-passthrough ranges "(wrongly!) return[s] success" (target_madvise ~L1265).
6. shmat: "TODO: Could be fixed with softmmu".
7. mremap is passed straight to the host [INFERENCE: host-rounded behaviour].
8. SMC invalidates every target page in the host page.

## 2. Android 15–17 16 KiB backward compatibility

### Mechanism: bionic, 4K ELFs on a real 16K arm64 kernel
- **Commit.** ce1c3cf77b8b08d402818dad10b804013f46722f, "linker: LoadSegments: Load 4KiB ELFs on 16KiB page-sized systems" (Kalesh Singh, authored 2024-09-30, committed 2024-10-11). It adds linker/linker_phdr_16kib_compat.cpp and kCompatPageSize = 0x1000 in linker_phdr.h.
- **Decision.** ElfReader::Read (linker_phdr.cpp ~L191-198) enables compat when kPageSize == 16K and min_align_ == 4096, and the property bionic.linker.16kb.app_compat.enabled or get_16kb_appcompat_mode() is set.
- **Reservation.** ReserveAddressSpace (~L666-712) adds kPageSize and mprotects the reservation RW.
- **Loading.** LoadSegments (~L977-1060) uses seg_align = 4K, and CompatMapSegment preads each PT_LOAD, aligned down to 4K, into that one anonymous region: "loading it by directly mmapping the ELF file is not feasible".
- **Layout.** Setup16KiBAppCompat moves load_bias by up to 12K so that the single RX|RW boundary (the RELRO end, or the first RW segment) falls on a 16K page boundary. It names the VMA "<path> (compat loaded)" with PR_SET_VMA_ANON_NAME, and phdr_table_protect_gnu_relro_16kib_compat mprotects RX.
- **Newer code** (seen on GrapheneOS 17, [INFERENCE] that it matches AOSP):
  - IsEligibleForRXRWAppCompat;
  - SetupRWXAppCompat fallback: the whole image RWX, then protect_16kib_app_compat_middle_pages restores exact permissions only on 16K pages lying entirely inside one segment;
  - FixMinAlignFor16KiB forces compat when the RELRO end is not 16K-aligned or LOAD segments overlap after rounding;
  - the "fatal" property value.
- **Framework.**
  - NativeLibraryHelper.cpp sets PAGE_SIZE_APP_COMPAT_FLAG_ELF_NOT_ALIGNED (1<<2) when any PT_LOAD has p_align == 0x1000 (~L646-656), and extracts libraries that are 4K- but not 16K-zip-aligned.
  - ApplicationInfo.java ~L1456-1515 defines the flags, and PackageSetting.isPageSizeCompatEnabled resolves them, including android:pageSizeCompat.
  - ProcessList sets Zygote.ENABLE_PAGE_SIZE_APP_COMPAT, which leads to android_set_16kb_appcompat_mode.

### Kernel side
- **page_size_compat** (android15-6.6 mm/page_size_compat.c, include/linux/page_size_compat.h) is the reverse direction: a 4K x86_64 kernel emulates a 16K userspace ABI when booted with page_shift=14.
  - ELF_EXEC_PAGESIZE is __PAGE_SIZE.
  - mmap, mprotect, munmap and brk enforce 16K alignment.
  - ___filemap_fixup fills the file-EOF tail of the last emulated page with a MAP_FIXED anonymous mapping, tagged __VM_NO_COMPAT and folded out of /proc/maps.
  - Commit ed212f01bfe3 removes /dev/userfaultfd because UFFD "necessarily needs to operate on PTEs (4096)".
- **pgsize_migration** (mm/pgsize_migration.c) handles 16K-aligned ELFs on 4K kernels: padding counts live in vm_flags, and /proc/maps shows fake "[page size compat]" VMAs. Commits 084d22016cca, 37ea0e848513 and 579335f6f57f.
- Neither runs 4K code on a 16K kernel.

### Holes, splits, SMC, fork, ELF
- **Holes.** None. The whole image is one anonymous mapping, so inter-segment gaps and the bias-shift slack are readable zero pages, and file-EOF SIGBUS disappears.
- **Splits.** Avoided by merging. In RX|RW mode, RO data and RELRO become RX. In the RWX fallback, straddling pages stay RWX, i.e. the union.
- **SMC.** Not applicable: no translation. unprotect_16kib_app_compat_code reopens code RW for ifunc resolution.
- **Fork.** Ordinary 16K COW. Compat libraries are private anonymous memory, so they lose page-cache sharing and cost RSS per process [INFERENCE].
- **ELF.** pread copies as above.

### Deliberately accepted imprecision
- Over-broad permissions: RO data executable, boundary pages RWX, gaps readable.
- No file backing, with anonymous VMA names papering over /proc/maps.
- Unsupported layouts fail outright in the first version.
- getpagesize() is still 16384; only the loader is fixed.
- The kernel emulation disables UFFD and needed per-driver fixes (ublk 309759bcbe6d, statm 772e4465d7db).
- The LPC 2023 slides record that "realign the ELF" was tried and abandoned, because cross-references change.

## 3. box64 (16K/64K hosts: Asahi, LoongArch, some ARM64)

### Mechanism
- **Page sizes.** box64_pagesize = sysconf(_SC_PAGESIZE) at runtime (src/core.c ~L854). ALIGN and ALIGN_DOWN round to the host page (src/include/debug.h). The guest always sees X86_PAGE_SIZE = 4096 (my_getpagesize and my_sysconf, wrappedlibc.c ~L5275).
- **Three rbtrees** (src/custommem.c ~L78-82):
  - memprot: host-page protection plus dynarec state;
  - memprot_guest: exact 4K guest permissions, used only when the page size is above 4K;
  - memprot_guest_dyn: 4K guest pages that contain translated code.
- **Flags** (src/include/custommem.h): PROT_DYNAREC 0x80 (write removed by box64), PROT_DYNAREC_R 0x40 (the guest page was already RO), PROT_NEVERCLEAN 0x100 (blocks must self-check) and PROT_NEVERCLEAN_MIXED 0x200 ("caused by mixed 4 KiB pages inside a larger host page and may later be removed").
- **Key commits.**
  - 499d038 "[MEM] Reduced autocrc overhead by merging guest page protections (#4270)", 2026-08-20.
  - e5afb47 "[WRAPPER] Fixed SMC handling with host pages larger than 4k (#4527)", 2026-10-04.
  - b5108ce "[NON4K] Disabled the 64KiB aligned check (#4237)".
  - The runtime page size dates from issue #384, 2024-01-31.

### Holes
- my_munmap (wrappedlibc.c ~L3992-4048): "HACK: we have to leave partial edge pages mapped". Only the fully covered host pages are unmapped; the edges are recorded as guest prot 0, and their dynablocks are freed.
- MAP_FIXED|ANON over a partial host page (~L3727-3822) temporarily makes the edge union|RW, maps the full pages, memsets the new guest bytes and restores the union.
- Unaligned file MAP_FIXED is emulated only for Wine PE images, as memset plus pread_mmap. Everything else falls through to host mmap [INFERENCE: EINVAL].
- Accesses to holes do not fault [INFERENCE: the SIGSEGV path never consults memprot_guest].

### Permission splits
- my_mprotect (~L4050-4113) gives each partial edge host page prot | existing, recording the exact 4K value in memprot_guest. The only enforcement observed is check_getrlimit_buffer's EFAULT check (~L4362).
- ELF pages take the OR of the overlapping PT_LOADs (elfloader.c getElfPageProtection64 ~L1021). The RELRO tail host page stays writable (applyElfRelro64).

### SMC / code invalidation
- **Mode choice at block build.** FillBlock64 (src/dynarec/dynarec_native.c ~L924) calls protectDB, which reaches applyDBHostPageProtection_locked (custommem.c ~L2296-2340). hostPageHasExternalWrite_locked (~L2231) asks whether any writable 4K page in the host page lacks translated code.
  - If none does, box64 write-protects the whole host page (PROT_DYNAREC).
  - Otherwise it marks the page NEVERCLEAN|NEVERCLEAN_MIXED, and blocks verify themselves: an inline CRC at block entry on ARM64/LA64 (ARCH_CRC_INLINE, dynarec_arch.h), or a hash check in DBGetBlock (dynablock.c ~L492-540).
  - A mode change in either direction rebuilds blocks via cleanDBFromAddressRange(..., 2).
- **Fault path.** signals.c ~L1001-1116 treats SEGV_ACCERR on a PROT_DYNAREC page as SMC: it calls unprotectDB on the whole host page. liftWriteProtection_locked (~L2254) demotes the other code subpages to NEVERCLEAN and CRC-invalidates them, and the write is retried. PROT_DYNAREC_R unprotects, then delivers the guest signal.
- **Hot pages.** Indexed per 4K (~L2502-2618). BOX64_DYNAREC_DIRTY=2 makes hot pages permanently checksum-tested ("some SMC case might not be trapped").
- **Shared files.** MAP_SHARED of an O_RDWR fd is always NEVERCLEAN.

### Fork
- x64emu_fork (src/emu/x64int3.c ~L48-84) is a plain host fork with no page-size handling. The rbtrees, dynablocks and protections are inherited, and COW is at host granularity.

### ELF loading
- AllocLoadElfMemory (src/elfs/elfloader.c ~L320-470) maps the file directly only when it is host-aligned and p_align ≥ host page.
- Otherwise:
  - when vaddr ≡ offset (mod host page), it partially file-maps, skipping host pages owned by an earlier segment;
  - in other cases it maps anonymous memory, freads the file contents and zeroes the bss.
- Final protections are deferred until all segments are loaded (~L474-487), because a shared host page must not lose W before a later segment is read in.

### Deliberately accepted imprecision
- Edge pages are left mapped; holes and splits are unenforced; protections are unions.
- madvise(DONTNEED) on partial pages becomes memset, or silently succeeds.
- RELRO tails stay writable.
- DYNAREC_DIRTY trades SMC precision for speed.
- ptitSeb in #384: "non 4K pagesize is difficult for x86_64 because all elf and PE files use a 4K granularity as a given".

## 4. FEX-Emu, and Asahi's muvm/libkrun choice

### FEX mechanism
- **The constant.** FEXCore/include/FEXCore/Utils/TypeDefines.h: "FEX assumes an operating page size of 4096", constexpr FEX_PAGE_SIZE = 4096.
- **Pass-through.** GuestMmap, GuestMprotect and GuestMunmap in Source/Tools/LinuxEmulation/LinuxSyscalls/SyscallsSMCTracking.cpp call host ::mmap and ::mprotect directly, then call TrackMmap/TrackMprotect and InvalidateCodeRangeIfNecessary. There is no translation layer, so 16K host EINVAL rules apply to the guest.
- **32-bit allocator.** MemAllocator32Bit (LinuxAllocator.cpp) is a 4K bitmap that rejects addresses not aligned to FEX_PAGE_MASK.
- **Actual failure on 16K.** The bundled jemalloc (FEX-Emu/jemalloc@8436195 src/pages.c:766) prints "Unsupported system page size" and the process segfaults (issue #3496). Sonicadvance1: "FEX only supports 4kb page size systems".
- **Issue #2730** (8K port). Sonicadvance1: implementing x86 emulation on non-4K pages "is always going to be a hack"; points to #1921.
- **Issue #1921 ("4k page emulation").** Closed not planned on 2024-06-02. Alyssa Rosenzweig: "we're pursuing microVMs… it will never work as a general solution".
- **Issue #1221** holds the design debate.
  - marcan proposed 16K-aligned non-fixed file mmaps with an in-page offset, and union permissions for straddling pages.
  - skmp hacked a branch but "some core library had their ELF sections too closely aligned", and suggested "map everything RWE and pray".
  - marcan's kernel checklist: 4K/16K shared memory, per-4K refcounts, the 16K owner unmapping under live 4K subpages, COW, file mappings, and "the kernel needs to track the 4K VM space and its mapping to 16K physical pages".

### FEX SMC (relevant even though it is 4K-only)
- SMCChecks offers none, mtrack (default, "Page tracking based invalidation") and full (Config.json.in).
- MarkGuestExecutableRange mprotects writable code pages PROT_READ at FEX_PAGE_SIZE granularity. For shared mappings it walks Resource->FirstVMA…ResourceNextVMA and write-protects every writable mirror of the same file offset.
- HandleSegfault invalidates one 4K page in every mirror, then unprotects ("If the write spans two pages, they will be flushed one at a time").
- If the store can hit the currently executing block, FEX rewinds and re-executes the store as a single-instruction block (ENTRY_FILL_SRA_SINGLE_INST_REG).
- On a 16K host the 4K mprotect would fail.
- [INFERENCE] Rounding up to 16K would make neighbouring data writes fault spuriously, and the first fault would unprotect the whole host page, silently disarming SMC detection for the code in the other three subpages.

### Asahi: muvm + libkrun
- Runs a separate 4K arm64 guest kernel in a microVM. From the muvm README and the Fedora Asahi x86-support doc: "we are using a microVM to run an entirely separate guest Linux kernel in 4K page size mode".
- The AAA-gaming post (2024-10-10): "While Linux can't mix page sizes between processes, it *can* virtualize another Arm Linux kernel with a different page size".
- Rejected alternatives, with their stated reasons:
  - mixed page sizes in Linux: "an enormous project… not at all clear whether such a change would be accepted upstream";
  - a 4K host kernel: the IOMMU and GPU are 16K-only, and 4K costs performance;
  - in-process hacks: marcan, "we aren't going to be shipping any out-of-tree hacks that have zero chance of being upstreamed".
- 16K leaks only into host-owned shared windows:
  - virtio-gpu blob mmap(MAP_SHARED|MAP_FIXED) (libkrun src/devices/src/virtio/gpu/virtio_gpu.rs resource_map_blob/resource_unmap_blob). It relies on 16K-multiple BOs, and Sergio López's blog reports a keymap blob misalignment bug fixed in sommelier.
  - virtio-fs DAX setupmapping/removemapping, safe by construction because Linux fs/fuse/dax.c uses 2 MiB chunks (FUSE_DAX_SHIFT 21).
  - virtio memory-reclaim MADV_DONTNEED on 64K-multiple ranges.

### Holes, splits, SMC, fork, ELF
- **FEX on 16K:** unsupported. Single-4K munmap and mprotect EINVAL.
- **FEX ELF loading:** ELFCodeLoader.h maps PT_LOADs MAP_FIXED at 4K vaddr and offset, and AT_PAGESZ is 4096. /usr/bin/ls's RW segment at vaddr 0x21000 with offset 0x20000 cannot be MAP_FIXED from the file on a 16K host (skmp, #1221).
- **Fork:** host fork [INFERENCE: not read].
- **muvm:** the guest kernel handles all of these exactly at 4K.

### Deliberately accepted imprecision
- FEX accepts none in paging; it refuses to run.
- Asahi accepts VM overhead instead: RAM, a second page cache, DRM native-context latency.

## 5. Rosetta 2 (contrast only; not available to us)
- **Per-task 4K translation in XNU.** osfmk/vm/pmap.h defines PMAP_CREATE_FORCE_4K_PAGES (0x8) and PMAP_CREATE_ROSETTA (0x20). In osfmk/arm/pmap/pmap.c, pmap_pt_attr_4k carries .pta_tcr_value = TCR_EL1_4KB and is selected when FORCE_4K is set; commpage_pmap_4k is a separate commpage pmap.
- **Loader.** bsd/kern/mach_loader.c load_machfile calls vm_map_set_page_shift(map, FOURK_PAGE_SHIFT) for 4K tasks and has a fourk_align segment path that requires 4K-aligned file offsets.
- [INFERENCE] The pmap's TCR value is switched per task, so the MMU walks 4K tables for that task only, while VM objects stay 16K. Third-party reverse engineering (shalaga44/rosetta-4k-pages) reports x86_64 tasks see sysconf(_SC_PAGESIZE) = 4096, and that a cputype check enforces the 4K requirement.
- Apple's public documentation says only that Rosetta applies to an entire process and that arm64 and x86_64 code cannot mix in one process.
- Holes, splits, COW and SMC are all exact via 4K PTEs; the SMC mechanism itself is undocumented [INFERENCE].
- Rosetta for Linux VMs assumes a 4K guest kernel; it reportedly does not run on 16K Asahi [INFERENCE from a user gist].
- Lesson: the only zero-imprecision in-process solutions (Rosetta, and muvm by virtualization) change the hardware translation granule. PS5 forbids kernel writes, so we must get exactness in software. Our translator's per-operand guard is that substitute.

## 6. Cross-project summary

| | Holes inside host page | Permission split | SMC | Fork/COW | ELF 4K-aligned | Main accepted imprecision |
|---|---|---|---|---|---|---|
| QEMU linux-user | silent access (syscalls/fetch precise) | union | WP whole host page; invalidate all target pages in it; 1-insn re-exec | host fork, host-page COW, TB cache inherited | mmap_frag pread / anon+pread | permissive data access, snapshot files, DONTNEED no-op |
| Android bionic compat | none (one anon region) | RX/RW merge or RWX union | n/a (no JIT layer) | 16K COW, no sharing of text | pread into anon RW, bias shift | broad perms, no file backing |
| box64 | edges left mapped, silent | union | WP host page if all writable subpages are code, else per-block CRC | host fork | file map if congruent, else anon+fread | unenforced subpage perms, DIRTY modes |
| FEX | unsupported | unsupported | 4K WP + mirror lists; 1-insn re-exec | host fork | MAP_FIXED 4K (fails on 16K) | none; refuses |
| Asahi muvm | exact (4K guest kernel) | exact | FEX at 4K | guest kernel | guest binfmt | VM cost; 16K only in host windows |
| Rosetta 2 | exact (4K TCR per task) | exact | undocumented | 4K pmap | fourk_align | none; hardware granule |
| Ours | exact Linux fault via descriptor miss | exact per-subpage descriptor | projection-driven only (see 7.2) | LKL 4K COW + group rebuild (0144); empty native child | LKL binfmt_elf at 4K; 16K-aligned bias (0145) | alias windows expose neighbour frames to software-checked access |

## 7. Comparison with our design

### 7.1 What we do that they don't need
- **Exact hole and split semantics at native speed.** QEMU, box64 and Android accept union permissions because their host MMU is the only data check. Our translator already checks every memory operand (FUNDAMENTAL_REVIEW cutover step 3; the descriptor in TH:137-149), so exactness costs one descriptor probe per operand. QEMU's cover letter names this "softmmu" option; no other project has shipped it for 4K-on-16K. Native MIXED is the softmmu option with hardware-mapped alias windows instead of a software TLB.
- **Split backings inside one host block.** Every other project gives a host page one backing object and copies (mmap_frag pread, box64 memset/fread, bionic pread). We cannot copy, because LKL physical memory is canonical across mms (MAP_SHARED, the page cache, futexes). Alias windows of the backing granule are the price, and so is the neighbour-frame exposure risk (FUNDAMENTAL_REVIEW risk (a)). The prior art shows that exposing neighbouring 4K pages through hardware is universally accepted when software is not the check. Ours is stricter: the guest still cannot name them.
- **Per-mm multi-process synchronous revocation.** Their host kernel does the TLB shootdown. We stop every native projector of an mm because the projection spans processes.
- **Manufacturing DIRECT blocks.** Order-2 anonymous quartets (0143/0144/0173), private-file groups (0147) and 16K-congruent placement (0145) have no counterpart; the others get host-page frames for free. 0145's pgoff-congruent alignment (lkl_ext_user_unmapped_alignment: align_offset = (pgoff << PAGE_SHIFT) & mask) is exactly marcan's FEX #1221 proposal and matches QEMU's mmap_find_vma host alignment. It is already present.
- **Lazy, fault-driven installs.** Their host kernel does this for them.

### 7.2 What they do that we're missing
1. **Write detection for translated code (SMC).**
   - All three translators detect writes:
     - QEMU write-protects TB host pages (tb_lock_page0 / page_unprotect) and catches syscall writes (page_check_range).
     - box64 uses PROT_DYNAREC or per-block CRC.
     - FEX uses mtrack write protection across all mirrors of a backing.
   - Ours has only projection-driven invalidation. PM runner_projection_classify grants DIRECT from R/W only, treating X as metadata. W:14094-14103 projection validation accepts W+X PTEs. W:9497-9503 translation_source translates any present X PTE. runner_projection_block_stale_slots retires only on removal, replacement or permission loss.
   - [INFERENCE from code, no run] Each of these leaves stale translated code running:
     - a store into a translated subpage of an RWX block (DIRECT, or an RW alias window);
     - LKL uaccess writes (read(2) into JIT memory);
     - writes through a second view of the same memfd (dual-mapped W^X JITs: libffi closures, .NET, V8);
     - another process's MAP_SHARED writable view.
   - IMPLEMENTATION_PLAN.md:342-344 says unqualified self-modifying, W+X and shared writable executable aliases are rejected, but external-user mode does not enforce that. runtime_permissions (W:10926) is used only by the runtime map/protect entry points (W:15240, W:15577).
2. **Separating authoritative permission from native authority.** QEMU keeps PAGE_WRITE_ORG beside PAGE_WRITE, and box64 keeps memprot_guest beside memprot. This lets the projection be deliberately stricter than the guest permission and resolve the miss internally, with three outcomes: retry, exit the block and retry, or deliver the fault. Our descriptor has only native R/W bits (TH DESCRIPTOR_READ/WRITE). Every miss goes to the Linux fault path or the scratch path. The 88ff479 raced-publication cancel is a one-off instance of the "internal miss" class.
3. **Code cache inheritance across fork.** QEMU, box64 and FEX get it for free from host fork. Ours starts each child fresh (CACHE_AUDIT D2; W:10619-10645).
4. **Page-indexed TB lookup for invalidation.** QEMU uses the tb_root interval tree; box64 uses per-page dynablocks. Ours makes about five passes over all blocks (CACHE_AUDIT D4).
5. **Lockless reads of the authoritative page map.** QEMU reads PageFlagsNode under RCU. Ours mallocs and copies the whole mirror on every projection (CACHE_AUDIT row 17). PERFORMANCE_PLAN R6 already plans an RCU radix with translated bits.

Already matched, no action:
- flush-when-full (INTEGRATION_16K "Translation churn" item 4, QEMU tb_flush style);
- per-slot retirement (f40b2e0), which is finer than QEMU's or box64's host-page invalidation;
- AT_PAGESZ = 4096 and 16K-congruent file placement.

### 7.3 Ranked changes worth adopting
1. **Per-4K-subpage code-coherence gating** (fixes 7.2.1; correctness).
   - (a) Add a translated bit per subpage, published with the descriptor. Set it before the source fetch (PERFORMANCE_PLAN R6 ordering).
   - (b) Clear native W authority in the descriptor for translated subpages of writable blocks. A DIRECT block keeps its native RW mapping, but the dispatcher's descriptor check sends stores to that subpage to the slow path [INFERENCE: this assumes every DIRECT store consults the descriptor W bits; verify the dispatcher order]. This is strictly finer than QEMU (×4 false sharing) and box64 (host-page WP or CRC).
   - (c) On a gated store:
     - retire translations for that 4 KiB slot by physical offset in every mm, since translations are already content- or physical-keyed, as FEX does with mirrors;
     - re-grant W;
     - run the store natively;
     - end the current block right after it, as QEMU does with cflags_next_tb = 1 and FEX with single-instruction re-execution.
   - (d) LKL-side writers: the ext-user uaccess write walker (our code), the arch flush_dcache_folio/copy_to_user_page used by page-cache writes and ptrace, and process_vm_writev retire translations of frames in a per-frame translated bitmap. This is the Linux mechanism non-coherent-icache architectures already use, implemented by our LKL arch [INFERENCE: hook coverage is to be verified].
   - (e) After N gated stores in a subpage within a window, switch it to box64-style self-checking blocks (compare source bytes or a CRC at block entry), and restore gating when it goes cold (499d038).
   - (f) Replace the plan's unenforced "reject W+X" sentence with this mechanism.
   - Tests: an RWX in-place patch loop; read(2) into code; a memfd RW/RX dual map; a cross-process MAP_SHARED writer; a store into the currently executing block.
2. **Split "Linux permission" from "native authority" in the descriptor and the slow path** (QEMU PAGE_WRITE_ORG, box64 memprot_guest).
   - Add a Linux R/W/X mask beside the native mask.
   - On a guard miss where the Linux mask permits the access, handle it as a projection-internal miss (an SMC gate, a stale or raced descriptor, or a full alias arena) without entering handle_mm_fault or the scratch path.
   - Generalizes 88ff479 and makes 1(b) cheap.
3. **Inherit the translation domain at fork** (CACHE_AUDIT D2 / FORKEXEC_DESIGN.md). Every host-fork translator gets this for free, and it is our largest structural difference after SMC.
4. **Index blocks per guest 4K page** (QEMU tb_root, box64 per-page dynablocks) so that the per-subpage retirement from item 1 is O(affected) (CACHE_AUDIT D4).
5. **RCU/epoch radix for the authoritative mirror** (QEMU PageFlagsNode lockless reads; PERFORMANCE_PLAN R6) instead of copying the whole mirror on every projection (CACHE_AUDIT row 17).
6. **Low priority.** Android's __VM_NO_COMPAT folding hides host-internal VMAs from /proc/maps. Our [lkl-xlate] and [lkl-native] special mappings (0100 ~L2549-2557) are guest-visible in /proc/self/maps. This only matters if guest software parses maps strictly [INFERENCE].

### 7.4 Deliberately not adopting
- **Union permissions or RWX boundary pages** (QEMU, box64, Android fallback). This is unnecessary now that native MIXED makes the exact path native. It would also violate IMPLEMENTATION_PLAN.md:131-134 and the Linux-exact invariant.
- **pread snapshots for misaligned files** (QEMU, box64, Android). They break MAP_PRIVATE coherence and page-cache sharing. Our 0147 private-file snapshot has the same defect (CACHE_AUDIT D1(c)), so prefer mapping page-cache frames.
- **Load-bias shifting to align segment boundaries** (Android). LKL binfmt_elf already loads exactly at 4K, and native MIXED absorbs the straddling pages.

### 7.5 Unverified items
- Whether x86 sets precise_smc in QEMU.
- That the GrapheneOS 17 bionic code matches upstream AOSP.
- FEX fork handling.
- Rosetta's SMC mechanism, and where FORCE_4K is applied to Rosetta tasks.
- Our dispatcher's exact descriptor-versus-resident-list order for DIRECT stores.
- That the 7.2.1 staleness occurs in practice.
All of these are marked [INFERENCE] above.
