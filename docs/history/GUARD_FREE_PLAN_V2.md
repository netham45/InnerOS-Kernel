# Guard-free 16 KiB plan, v2 (removing software memory guards, no MIXED pages)

Planning document. Base: HEAD `21be893` on `ps5-launch`. Nothing in this file has been built or run.

## Rules this plan obeys (quoted)

- "A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE" (user, 2026-10-22T19:08Z; `REPO_RULES.md:822-846`).
- "THE ONLY GODDAMN THINGS YOU ARE ALLOWED TO FUCKING DO BE GODDAMN SYSCALLS AND FUCKING PAGE MAPS" (user, 2026-10-22T19:39Z; `REPO_RULES.md:129,145`).
- No ptrace runtime route (`REPO_RULES.md:175-193`). No reliance on BSD faults or signals: "Faults from BSD are not acceptable to rely on. Signals from BSD are not acceptable to rely on." Runner faults cannot be intercepted on the PS5: "it's a fucking fact of the platform" (`REPO_RULES.md:149-173`). A runner that faults dies, and `wait4` reports status 0 (`INTEGRATION_16K.md:1377-1379`).
- Kernel demand paging inside memory objects is the approved first-touch path. The whole-VMA copy fallback is approved (session JSONL line 34112). The user's own question was "Can we do eager population with on-demand zeroed memory objects?" (line 34085). "Instruction cache can maybe just use on demand zero." (line 34085)
- Prior art is mandatory (lines 33990, 33997).
- There is **no** 500 KB per-process limit (`REPO_RULES.md:287`). It is not used as a gate anywhere below. The user's separate rule still applies: do not hand out per-thread or per-process memory thoughtlessly (`REPO_RULES.md:293-311`).
- Zygote/pool route, one LKL instance, Linux `mm` authority and the runner protocol stay unchanged. No native runner fork.
- **SCOPE (user, 2026-10-26, verbatim): "the scope was the translator and updating it to not emit guards, exec and fork are handled by linux as a syscall, they have nothing to do with it."**
  - In scope: the translator stops emitting guards, and the unused guard machinery is deleted. Also in scope, per the user: "if it's emitting guards because of 4->16k code the 4->16k code is in scope". That covers the 4K→16K projection, native mapping and placement/population policy (the mm-side mapping changes in §2, steps 1, 2 and 5).
  - Out of scope: fork, exec, threads, the loader and the runner protocol (Linux syscalls). Steps 3 and 4 serve only as regression gates. If one shows a needed change there, report it to Main with evidence.

## 1. W1 post-mortem

### What W1 built

It was 12 commits in about one hour, written by parallel agents (`131f4e8..678e073`, 2026-10-22 19:06–20:05 −0600), plus 5 repair commits (`2dd8668..f6c1e8a`). The net diff is 37 files, +12,007/−18,274. `worker.c` alone changed by 13,052 lines and patch `0190` is 7,142 lines. W1 replaced five subsystems at once:

- **0190 `ext-user-host-backed-mm`:** removed Linux user PTEs, notifier revocation and fault population for managed mms. In their place it put "VMA-authorized object extents" in sparse host objects, pooled supervisor windows, detached exec pages and a full-rlimit sparse stack. Fork copied resident anon blocks and kept native private host COW. GUP was refused.
- **0191 `ext-user-shared-objects`:** one sparse host object per shmem inode, host-COW private maps, and io_uring rings as class-E RAM.
- **0192 `ext4-native-direct-maps`:** raw ext4 image windows and coherent buffered I/O.
- **0193 `ext-user-placement-16k`:** ext4 physical-residue placement and a native-page gap around every managed VMA.
- Host side: `src/lkl/ext_objects.c`, a new object runner transport and control ABI (`aec0581`), runner-local translation with exec-range fetch (`f6413ea`), and deletion of the projection model (`347c044`). A runner-side native `SYS_fork` was added and later corrected (`INTEGRATION_16K.md:1928-1946`).
- **Guards were not removed.** EXECUTION_PLAN W1 made them "pass-through"; W2 was to delete them (session line 34111). Even a passing W1 would not have delivered #2.

### Root cause of the first-fetch failure (`20261023T023723Z-w1-file-refault`)

Symptom (`04-payload-log.stdout:69-79`): exactly one file mapping, `ino 2 pgoff 0 len 20480 addr 0x104000 prot 1`, followed by bootstrap at `rip 1069888` (`0x105340`). Then `linux_process_job_failed stage=ext_user_fault result=-1`, SIGSEGV trap 14, `translation_counts blocks 0`, zero syscalls.

The causal chain, established by the follow-up runs recorded in `f6c1e8a` (`INTEGRATION_16K.md:1812-1880`):

1. The fixture's RX `PT_LOAD` asks for `mmap(0x105000, 0x3000, PROT_READ|PROT_EXEC, MAP_PRIVATE|MAP_FIXED, fd, 0)` on tmpfs (`033401Z`). Its address residue modulo 16 KiB is `0x1000`; its file-offset residue is `0`.
2. W1's 0191 `shmem_mmap` declared every private tmpfs VMA a direct native COW view of the host object. W1's 0190 `lkl_ext_user_backing_set` correctly rejected the incongruent residue, so the mmap returned `-EINVAL`. W1 had no copy path for this case, yet the W0 census had already counted 1,528 incongruent `PT_LOAD`s (`W0_TRIAGE.md:218`).
3. The ELF loader swallowed the error. `BAD_ADDR(x)` is `x >= TASK_SIZE` (`vendor/lkl/fs/binfmt_elf.c:115`), and LKL defines `TASK_SIZE ((unsigned long)-1)` (`vendor/lkl/arch/lkl/include/asm/processor.h:75`). A negative errno is therefore treated as a valid address. Exec "succeeded" with only the first read-only page and the stack (`031504Z`).
4. The runner's execute table was empty (`025811Z`: `fetch_denied`, ranges 0). Fetch at the entry point was denied, which surfaced as `ext_user_fault −1`, SIGSEGV.

Once the `IS_ERR_VALUE` check was added, the real error appeared (`032545Z`). A copy fallback for incongruent private tmpfs VMAs then fixed first fetch (`034629Z`: 382 instructions, 4 syscalls). **The `BAD_ADDR` defect is still latent at HEAD.**

The record also needs correcting: `023723Z` was not the last W1 run. There were 19 file-refault runs (15 FAIL, then 4 PASS from `035048Z`) and 4 projection-16k runs, all between 20:05 and 21:59 −0600. The last of these reached the newly added native fork and the console dropped (`035957Z`, "PS5 needs restart"). `fc979ca` then rolled everything back.

### What the plan and process got wrong

1. **Big-bang cutover.** "One atomic cutover" (session line 34111) replaced memory ownership, shmem, ext4, placement, the runner ABI, fetch and fork together. No intermediate state could run. The first PS5 run happened minutes after integration.
2. **The console was used as the debugger.** None of the new code had a host test that exercised a 16 KiB-host ELF mapping. Each of the 23 gate runs found the next defect: argument staging, interval-tree teardown, zero code storage, granule init, the CPU mirror, vmmap records, `PRIVATE_RESET` with the wrong object, wrong-`current` bind, `BAD_ADDR`, and the shmem residue.
3. **Wrong architecture for the actual problem.** It replaced Linux PTE authority with host objects (what the user called "DESTROY EVERYTHING"). The problem was 4 KiB-on-16 KiB placement. Linux's own population, COW and placement machinery could have been reused instead.
4. **Known data was ignored.** The census of incongruent segments was known, and prior art (QEMU `mmap_frag`, Android `CompatMapSegment`) copies such segments. W1 rejected them instead.
5. **Rules were bent mid-run.** The projection-16k fixture was changed to accept union R/W on an "integration ruling" by Main, not the user (`INTEGRATION_16K.md:1890-1897`). A forbidden native runner fork reached the console.
6. **The rollback plans overcorrected.** `abandoned/GUARD_FREE_MIXED_PLAN.md` and `EXECUTION_PLAN.md` rejected union, population and order-2 placement, and ended with "not a dispatchable implementation plan" (GUARD_FREE_MIXED_PLAN:203). That leaves no route to #2 at all.

## 2. New plan

### 2.1 Design: keep Linux as owner, change only policy

Today the Linux `mm` owns 4 KiB PTEs over LKL RAM. LKL RAM is one host POSIX shm object (`lkl_posix_shmem_dup`, `worker.c:3738`). A runner maps each 16 KiB block as `mmap(backing_fd, physical_offset, MAP_SHARED|MAP_FIXED)` (`runner_trampoline.c:2607`).

A block is DIRECT (`projection_model.h:14 runner_projection_classify`) when all four slots are present, the backing is 16 KiB-aligned and contiguous, and R/W is equal across slots. Everything else is MIXED and goes through guards (`translation_dispatch.S:.Lmemory_guard`, `.Lcheck_memory`, `.Lcheck_resident`, `.Lmemory_post`, `.Lshared_pre/.Lshared_post`). In external-user mode, guards cover all of `[0, 0x800000000000)` (`worker.c:10233-10241`).

The new plan keeps that pipeline. It makes every mapped block DIRECT by policy, so no guard is ever needed:

| MIXED cause today | Policy (Linux-side unless noted) | Prior art |
|---|---|---|
| Absent slots (lazy first touch) | **Eager population.** A managed mm behaves like `mlockall(MCL_CURRENT\|MCL_FUTURE)` with `vm.overcommit_memory=2`: `mm_populate()` after mmap, brk, mremap, mprotect-adding-access, exec stack and fork. Frames come from the LKL RAM shm, which is itself the on-demand-zero object. Pages are unevictable. | Linux `VM_LOCKED` paths (`do_mmap`, `do_brk_flags`, `mremap`, `mprotect_fixup` COW-break); the user's own suggestion (line 34085) |
| VMA head/tail inside a block | Non-fixed anon mmap and brk lengths are rounded up to 16 KiB. Non-fixed placement is 16 KiB-aligned and pgoff-congruent (existing 0145). | Android `page_size_compat` (brk/mmap 16K rounding); QEMU `mmap_find_vma`; FEX #1221 (marcan) |
| Slots with different permissions | Native protection is the **union of R/W** across the block (X stays translator metadata; native code is never executed at guest VAs). Linux still enforces exact 4 KiB rules for uaccess, fetch and `/proc`. | QEMU `target_mprotect`, `mmap_frag` ("prot \| prot_old"); box64 `my_mprotect`; Android RWX boundary |
| Partial munmap or `MADV_DONTNEED` inside a block | **Retained frames.** The block keeps a page reference on its quartet until all four slots are gone, so a freed slot is never reused elsewhere. `DONTNEED` zeroes in place. A later `MAP_FIXED` into the slot reuses the retained frame (zeroed for anon, pread-filled for private file). | box64 `my_munmap` "leave partial edge pages mapped"; QEMU `mmap_frag` |
| Non-contiguous backing (COW, scattered page cache) | Anon quartets (0143/0144/0173/0177). Page-cache/shmem groups (0147/0181). Private file blocks that are incongruent or ungrouped are **copied at map time** via populate with `FOLL_WRITE\|FOLL_FORCE` (Linux's own COW). That is the approved whole-VMA copy fallback. | Linux `FOLL_FORCE` COW (ptrace/uprobes); Android `CompatMapSegment` pread; QEMU `mmap_pread` |
| Fork COW (write-protected shared frames) | **Early COW at fork.** For managed mms, `copy_present_ptes` always copies into fresh quartets, as Linux already does for DMA-pinned pages. The child stays a pool worker. | Linux "early COW for pinned pages during fork" (`folio_needs_cow_for_dma`, `copy_present_page`) |
| Shared mappings | `MAP_SHARED` file/shmem/memfd/SysV are placed pgoff-congruent (colouring), with grouped folios. A writable shared mapping that cannot be congruent (`MAP_FIXED` or an explicit `shmat` address) returns `EINVAL`; a read-only one gets a private copy. `SHMLBA` is 16 KiB for managed mms. | QEMU `mmap_frag` EINVAL for shared writable; Linux `SHMLBA`/`COLOUR_ALIGN` (arm/mips/sparc) |
| Linux moving or unmapping pages behind us | Managed user frames are unevictable and are not migrated (`vm.compact_unevictable_allowed=0`); KSM, userfaultfd and NUMA balancing stay off. Truncating a shared file revokes the native block, matching Linux's SIGBUS. | Linux mlock/RT practice |
| Runtime memory inside guest VA | Runtime reservations become `mseal`ed VMAs, so guest mmap/munmap/mprotect over them fails. Stray stores into them are not caught (decision D2). | Linux `mseal` (6.10, in this 6.12 tree); QEMU/FEX/box64 share the address space unprotected |

What results: every Linux-accessible page lies in a DIRECT block. Guest loads, stores, REP, LOCK and VSIB run natively with no check. An invalid native access kills the runner, and the supervisor reports it as the guest process dying from SIGSEGV (D2). The Linux mm, uaccess, futex identity and fork semantics stay authoritative, and the runner protocol and zygote are unchanged.

### 2.2 Steps

Every step follows the same procedure:

- The step is one reviewed commit series.
- The host test runs first, with host `cc` and no VM, then the PS5 SDK clang `-Werror` build.
- Then exactly one PS5 gate, under the console procedure (flock, `ps` before and after, `lklfb-` names, `ps5ctl kill` only). If the console drops, report "PS5 needs restart".
- Step N+1 is not started until step N passes.
- A failing gate is diagnosed before it is rerun. A guard-off fault only kills the runner; it is not a console risk.

**Common oracle.** Extend the existing `reconcile_check` event (`worker.c` / `src/lkl/worker_process.c`). At each syscall stop in gate builds it reports `mixed_blocks`, `uncovered_accessible_pages` and the first violating cause. It reads the supervisor mirror and Linux VMAs only; it is not on the guest access path. Every gate requires `mixed_blocks=0`, `uncovered=0`, guarded instructions 0, orderly exit, zero handles, and no added native PIDs.

**Transitional switch.** `TRANSLATION_NATIVE_MEMORY` is a compile flag set by `ps5/build-console-stages.sh --native-memory` and the Makefile. When on, `translation_emit.c:1955` emits `copy_instruction()` for memory instructions. That function already relocates RIP-relative operands and GS. `translation_shared_ranges()` returns 0, and `x86_decoder.c:667 fault_driven_memory_instruction` admits VSIB natively. The flag is deleted in step 8.

| Step | Scope | Code (files, functions, patches) | Host test | PS5 gate |
|---|---|---|---|---|
| **0** | Latent fixes and oracle | New LKL `0186-binfmt-elf-bad-addr` (`BAD_ADDR` += `IS_ERR_VALUE`). Oracle fields in `reconcile_check`. Native-memory switch plumbing (default off). | New `probe-projection-model-host` target building `probes/projection_model_test.c` with host `cc` (pattern: `probe-translation-repeat-recovery-host`). New `tests/translation_native_memory_host.c`: with the switch on, emitted blocks contain no `.Lmemory_guard`/`.Lmemory_post` dispatch and keep RIP relocations. | Existing `lklfb-static-translated`, guards **on** (oracle reports the baseline MIXED count; no behavior change) |
| **1** | Static BusyBox, no fork, all DIRECT | New `0187-ext-user-populate`: `lkl_ext_user_mm_init` sets populate/unevictable policy (internal `VM_LOCKED` def_flags, `RLIMIT_MEMLOCK` exemption, guest `mlock` virtualized). `mm_populate` hooks in `mm/mmap.c`, `mm/mprotect.c`, `mm/mremap.c`, `fs/exec.c setup_arg_pages` (pre-grow stack to `RLIMIT_STACK`; extends 0146). 16K length rounding for non-fixed anon/brk (extends 0145). `FOLL_FORCE` copy populate for incongruent private file VMAs (`mm/gup.c populate_vma_page_range`). `runner_projection_classify`: union R/W (requires present and contiguous). Native MAP ops batched per syscall (`worker.c` projection apply; the ring already supports count>1). | Projection-model cases: union quartet → DIRECT RW; absent or noncontiguous → not DIRECT. Rounding and placement helpers unit-tested as pure C. | New stage `lklfb-busybox-md5` (`ps5/stages/runtime_stage.c`): PID1 = `/bin/busybox md5sum /bin/busybox` on p5-rootfs, `--native-memory`. Pass = correct digest plus oracle 0/0. (First confirm on the host with `file` that the rootfs BusyBox is static.) |
| **2** | Anon dynamics in one process: partial munmap/mprotect, `MAP_FIXED` into partial blocks, mremap grow/move, brk shrink/grow, `MADV_DONTNEED`/`FREE` | New `0188-ext-user-block-retain`: per-mm xarray of retained quartets in `arch/lkl/kernel/ext_user/mm.c`. Hook in the `mm/memory.c` zap path. `lkl_ext_user_alloc_anon_group` (0143) reuses retained frames. `mm/madvise.c` zeroes in place for managed mms. mremap destination is congruent (residue-preserving `get_unmapped_area`); otherwise copy into quartets. | Projection-model sequences: retain, refill, union downgrade/upgrade. | `lklfb-projection-16k`. The fixture `fixtures/ext_user_projection_16k.c` is updated to union semantics **only after D1**, and still requires Linux `read()` into an RO slot to return `-EFAULT`. |
| **3** | Exec and dynamic linking: shared RO text, RELRO, private data, bss | 0147/0181 page-cache quartets. When grouping fails, copy-populate instead of MIXED. RELRO `mprotect` takes the union. ELF data+bss blocks are private copies. | Pure-C classification of the W0-census residue shapes (congruent text, +4K data, RX/RW boundary). | `lklfb-dynamic-translated` |
| **4** | Fork and threads | New `0189-ext-user-fork-early-cow`: `mm/memory.c copy_present_ptes` copies into quartets when `lkl_ext_user_mm_managed(src)`. `kernel/fork.c dup_mmap` re-applies the managed policy and populates file VMAs in the child. The existing pool-worker child publishes its full mapping set. Thread stacks: the glibc guard page takes the union. | Host unit test of child mapping-set publication from a mirror (no LKL). | `lklfb-fork-threads` |
| **5** | Shared mappings | Colouring for `MAP_SHARED` without fixed address (0145 extended to shared). Shmem/memfd groups (0147). `EINVAL` for incongruent writable shared mappings and `shmat` (D3); RO gets a private copy. `SHMLBA` 16K. | Placement/colouring unit test. | New fixture `fixtures/ext_user_shared_16k.c` (memfd at offset 16K, anon `MAP_SHARED` across fork, SysV shm, parent/child visibility) as the projection-16k stage variant |
| **6** | Full BusyBox boot | No new mechanism; this is integration. LKL `mem=` sized from probe P1. | — | `lklfb-busybox-init` (545 calls, 8 forks, 10 execs) |
| **7** | Measurement | — | — | `lklfb-python-import` (same binary as `SPEED_HISTORY.md:1934`), guards off. Then one informational Ubuntu run only after it passes. |
| **8** | Cutover: delete guard machinery | Delete in one change: `.Lmemory_guard`, `.Lmemory_post`, `.Lcheck_memory`, `.Lcheck_resident`, `.Lshared_pre/post`, `.Lqualify_*` (`translation_dispatch.S`); `emit_guarded_copy` and the redirect copy (`translation_emit.c:1035-1100+`); guard context fields and counters (`translation.h:315-318`, `translation_worker.c` observation fields); native-MIXED descriptors, alias arena and `ALIAS*` ops (`worker.c native_mixed_update`, `sync_mixed_ranges`, `control_page.h:340`); SHARED_PRE/POST handling (`runner_translator.c rt_stop_on_stack` shared extraction, `worker.c guest_worker_complete_shared_access`); patch `0141-ps5-mixed-access-pin`; the RIP/RSP-1 bootstrap prefaults; the switch itself; and docs (`AGENTS.md`, `INTEGRATION_16K.md`). `rt_fetch` keeps Linux-authoritative X checks; DIRECT descriptors stay at delta 0 or move to native reads. | Full host unit set, plus `scripts/check-translator-symbols.sh` | `lklfb-busybox-init`, final build |

POPF with TF set and misaligned `MOVAPS` lose their guard-path emulation. They become native traps, i.e. fatal (D2). No new instruction lowering is added.

### 2.3 PS5-unverified mechanisms: probe first

Each probe is small, reviewed against `INTEGRATION_16K.md:1474-1488` before launch, runs once, and stops at the first `ENOMEM`.

| Mechanism | Why it matters | Probe | Needed before |
|---|---|---|---|
| U1. How the ~6 GiB mapped-size budget (F13; `INTEGRATION_16K.md:816-821`) charges (a) N zygote-child `MAP_SHARED` aliases of one shm range and (b) accessible-but-untouched versus `PROT_NONE` mappings (F2/F3 unknown) | Eager population maps every accessible VMA natively. This sets LKL `mem=` and the stack policy (D4). | **P1:** 1 GiB shm mapped in the supervisor plus 3 pool runners, then count 512 MiB `PROT_NONE` reservations up to 12 (the F13 method), unmap immediately. Repeat once with the runners' mappings `PROT_READ\|PROT_WRITE` and untouched. | Step 6 (steps 1–5 are small) |
| U2. Native MAP op rate for populate-sized batches (F11) | Populate cost | No probe. The step-1 gate records op counts and time through the existing counters. | — |
| U3. Returning freed LKL frames to the host (F1: no `fspacectl`; FreeBSD `MADV_FREE` ignores multi-mapped objects) | RSS high-water only; correctness does not depend on it | **P2 (optional):** `ftruncate` shrink and regrow of a 2 MiB shm mapped in a child; read zero after regrow, RSS drops; touch only after regrow. If it works, wire it to Linux `page_reporting` (virtio-balloon free-page-reporting prior art). | After step 7, only if RSS matters |
| U4. Host demand-zero of untouched shm pages in children (F5) | Not relied on: Linux zeroes frames itself (`clear_page`). Only a later "skip zeroing fresh frames" optimization would need it. | None now | — |

Already proven in production, no probe: `MAP_SHARED|MAP_FIXED` re-map of the backing at 16K (DIRECT MAP over RESERVE), `MAP_EXCL`, runner death without console impact, and umtx.

## 3. Expected performance effect

Measured on the python import (`SPEED_HISTORY.md:1964-1978`, TSC 1.5963 GHz):

- 357,234,290 guarded executions × 115.36 cycles = 25.8 s.
- 357,231,994 posts × 30.73 cycles = 6.9 s.
- Together that is **32.7 s of the 69.2 s translated-guest scope**.
- SHARED traps total 2,299 + 122 = 2,421, costing about 2.4 ms in the runner, which is negligible.

Expected effect:

- **Python import translated scope: 69.2 s → ≈36.5 s (−47%).** [INFERENCE from sampled means.] A further ≈1–2 s may come from removing about 714 M dispatcher save/restore transitions, which were not sampled.
- Wall time ≈ 96–100 s → ≈ 63–67 s.
- Lookup (8.8 s) is unchanged here; the separately approved direct-linking work addresses it.
- Also expected: smaller emitted code, and VSIB and `lock bt*` running natively.

New costs, all at syscall time [INFERENCE]:

- Populate: one zeroed 4 KiB page ≈ 1 µs, plus one native MAP per contiguous run (~9 µs round trip, `INTEGRATION_16K.md:557-558`, batched). An 8 MiB stack costs ≈ 2 ms plus ≤ 512 ops.
- Fork early-COW: about 0.25 ms per MiB of private RSS. `posix_spawn` and vfork (`CLONE_VM`) copy nothing.
- Memory: committed equals mapped (no overcommit). Untouched frames have no RSS but do count against LKL `mem=` and the PS5 mapped budget (U1).

## 4. User decisions that are genuinely needed

**D1. Override `IMPLEMENTATION_PLAN.md:131-135` / `REPO_RULES.md:313-319`.** Accept union R/W within a 16 KiB block, natively accessible 4 KiB holes and tails, and order-2 quartet placement. Without these, #2 cannot be done on the PS5: there is no 4 KiB hardware granule, no fault interception, and guards are banned. Linux keeps exact 4 KiB checks for syscalls, uaccess, fetch and `/proc`. This is the QEMU, box64 and Android behavior. It also gates the step-2 fixture change.

**D2. Accept that native faults are fatal.** A guest access that would fault kills the guest process with SIGSEGV, and guest SIGSEGV/SIGBUS handlers are not invoked. Examples: NULL dereference, guard pages, `PROT_NONE` blocks, noncanonical or misaligned SSE access, POPF with TF set. This breaks JVM implicit null checks and similar runtimes. Stray stores into runtime-owned memory are also not detected (runtime VMAs are sealed against remapping only). Guards emulate all of this today; under the rules there is no alternative.

**D3. Accept `EINVAL` for writable shared mappings that cannot be 16 KiB-congruent** (`MAP_FIXED` or an explicit `shmat` address with an incongruent offset), and a private snapshot for read-only ones. This is QEMU's rule.

**D4. Accept commit-at-map.** This is overcommit-never plus mlock-style population: oversized RW anonymous mappings fail with `ENOMEM` at `mmap`, the main stack is pre-grown to `RLIMIT_STACK` (default 8 MiB), and LKL `mem=` is raised. If P1 shows that aliases are charged per mapping, choose either a smaller default `RLIMIT_STACK` for guests (glibc uses it for thread stacks) or fewer concurrent processes.
