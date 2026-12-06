# PS5 firmware-independent kernel binding: feasibility review and implementation plan (rev 3)

Author: SigScanPlanOpus (planning only). Repo: `~/lkl-kernel` @ `kernel-lkl`. Rev 2 folded in the user's first round of answers (§1a), rev 3 the second (§1b), both 2026-12-03.
Scope:
- The loader is `~/inneros/InnerOS-Loader`, plus `~/lkl-kernel/ps5/loader-patches/*` as selected by `ps5/release/loader.json`. Its sources are byte-identical to the copy pinned by `ps5/loader-patches/loader.lock.json` (`diff -rq` differs only in `README.md` and `.github/`), so loader line numbers are cited against InnerOS-Loader.
- `~/ps5_module_loader` (old, superseded) and Byepervisor are out of scope.

Nothing was edited, built, committed or run on a console. Execution was limited to read-only Python/Capstone/numpy analysis in memory over the kernel images already on disk, and byte reads of the SDK's `crt1.o`. No file was written apart from this plan.

Labels: **[OBSERVED-OFFLINE]** = measured from the images by that throwaway analysis (Phase 1 re-implements it as a tool). **[INFERENCE]** = reasoning, not measured. A plain `file:line` = what the source says.

---

## 0. Verdict

**Feasible in the shape the user described, with one honest limit.** The shape:
- A standalone **discovery ELF** shipped with the loader resolves every firmware fact from a **trunk** recipe database, with **per-ID alternates**.
- It writes a JSON table to a cache **keyed by firmware version**.
- **On-device verification** tests the table.
- The loader then hands it to a **firmware-free core**.

The measurements behind this (§3):
- **Addresses:** every function address moves between 10.60 and 13.60.
- **Struct layouts:** almost all are unchanged (1263/1297 displacements). The exception is the Sony-extended tails of `proc`/`thread`, which shift +8.
- **Locators:** data globals and tables are found reliably by structure and cross-references. Simple prologue signatures catch about 2/3 of functions and occasionally pick a wrong one, so every recipe needs validators, and matching recipes must agree.

**The limit.** Some things are never proven just because a match was found:
- whether a Sony function's calling convention (ABI) is still the one the core's adapter expects (38 bound functions already differ from FreeBSD on 10.60);
- whether a CFI landing is safe and admitted at its call site;
- the semantics of Sony-owned objects.

The plan turns these into explicit **variant** and **route** recipes that either resolve to a known case or fail. On-device verification is the backstop. On an unknown firmware a bad binding can surface **as a console wedge during verification rather than a clean report**. The user accepts that, on condition that a report survives for review on the next boot (§1b #2), so every verification step is announced in a durable write-ahead record before it runs (§7.3).

---

## 1. Decisions recorded (user, 2026-12-03)

### 1a. Round 1 (answers to rev 1's questions)

| # | Question (rev 1) | Answer | Consequence in this plan |
|---|---|---|---|
| 1 | Where does scanning run? | Eventually in the loader, **as its own .elf**, pre-computing the data passed to a **generic core**. | `discover.elf` (§8.2). The core carries no firmware data (§8.4). |
| 2 | Unknown firmware | **Run when everything resolves; report if there are failures.** | Resolve-all-or-report gate (§6.4), plus verification (§7.3, §1b #2). |
| 3 | Allow a documented scanner (AGENTS.md:22) and record it | **Yes.** | Applied by this agent at the user's direction: `AGENTS.md:23` (uncommitted; §8.7). |
| 4 | Point `build_module_loader.py` at InnerOS-Loader; remove dead gadget/HV tables | **Yes, yes.** | P0 items (§9). Dead-code findings in §4.4. |
| 5 | Firmware mask | **Eventually dropped.** | P5 (§9). |
| 6 | Table delivery to the core | "**A JSON or something that the kernel core loads on run from a set location.**" | §8.3. The core cannot open a file itself, so the loader reads the file from the set location and hands over a flat ID-indexed array (§1b #1). |
| 7 | Single source / matching model | **A trunk of signatures shared across firmwares, then per-signature alternates; once everything has a match it may go.** | Recipe DB design (§6). |
| 8 | Milestone 1 gate | Byte-identical may not be feasible, **but it must operate 1:1.** | 1:1 gates defined by table equality and filled-struct equality (§7.1). Byte identity is only a cheap check on the pure refactor step. |
| 9 | Corpus | Images are stored fine already; **no more kernels for now**; 13.60 has served well. | Corpus = `kernel_1060.bin`, the two 10.60 DATA captures, `kernel-13.60-live.bin` (§7.2). |
| 10 | 13.60 HV/kernel R/W path | **Somebody else already made it.** | The 13.60 console phase (P6) is possible once a tester exists (§1b #4). SDK v0.44 already carries firmware cases through 13.60 (E13). |
| 11 | Compile out 10.60-only diagnostics elsewhere? | "**no?**" | No per-firmware compile-outs. With §1b #3 ("no such thing as optional"), diagnostic offsets are **required IDs**, discovered like everything else. |
| 12 | Interface suite as per-firmware acceptance | **Yes.** End goal: on first boot of a new system, **discovery → test verification → record to a cache keyed on version**, so an update never breaks it. | First-boot state machine and cache (§7.3, §8.5). The iface module also becomes generic (§8.4). |

### 1b. Round 2 (answers to rev 2's questions)

| # | Question (rev 2) | Answer | Consequence in this plan |
|---|---|---|---|
| 1 | Table form at the core boundary | **Yes**: the loader builds a flat ID-indexed array from the JSON. | §8.3. The core never parses text and never opens files. |
| 2 | May first-boot verification run tests that can wedge a user's console? | **Yes, as long as it logs a report that can be reviewed on the next boot.** | §7.3 write-ahead report: each step's record is durable before the step runs; on the next boot the launcher turns an unfinished step into a failure report. Whether an fsynced write survives a wedge or hard power-off on the PS5 is unproven, so it becomes a P3 console proof (§10 #9). |
| 3 | Optional IDs | **No such thing as optional.** | §6.4: every registry ID must resolve, or nothing runs. The registry is exactly what the working 10.60 code binds, across all its builds (i386, `LKL_PRI_ELEVATE`, diagnostics). Contract imports that the 10.60 build deliberately leaves NULL (`printf`, forced NULL at `ps5_tables.c:281-286`; `ia32_syscall` and `smp_rendezvous`, never bound anywhere in `core/target/ps5`) and the survey-ABSENT kabi fields are fixed facts of the PS5 target, not IDs. Diagnostic Sony offsets (MEMSURVEY/DMEMWALK, PT pool, domains) are therefore required and gate every firmware (§10 #10). |
| 4 | Must discovery equal a shipped reference? | **10.60 must match the working code. No 13.60 tester yet; the user is looking for one.** | The 10.60 golden table is the shipped reference: discovery on a 10.60 console must equal it, or the run refuses and reports. The 13.60 console phase is blocked on a tester. The product first-boot flow (with its report) becomes the tester's whole procedure, so it moves ahead of the 13.60 console phase (§9 P5/P6). |
| 5 | Cache location and reports | **Sure.** | `/data/inneros/core/fw/<key>.json`; reports kept in that entry and shown in the launcher web UI. |

---

## 2. What exists today

### 2.1 Core blob
- The table is filled at INIT inside the blob by `ps5_tables_build()` (`core/target/ps5/ps5_tables.c:184-324`). It reads compile-time X-macros from the generated `core/target/ps5/ps5_bound_table.h`, which `tools/ps5-core-table-gen.py` produces from `ps5/iface/ps5_bindings.json` (`ps5_bound_table.h:1-7`).
- Only two bases arrive at run time: text in `uap[1]` and data in `uap[3]` of the 504 call (`core/target/ps5/ps5_abi.h:39-47`). `ps5_bases.data` is then overwritten with `text` (`ps5_abi.h:187-193`; KNOWN_FACTS 55, `ps5/KNOWN_FACTS.md:93`). **`uap[3]` is therefore redundant today**, which makes it the natural slot for a table pointer.
- All offsets, layouts, constants, CFI routes and expected bytes are **compiled into the blob**. The blob has **no runtime firmware check**: `0x10600006` appears only in comments (`ps5_bound_table.h:2`).
- The fail-closed vocabulary already exists: RAW / ADAPTED / REFUSED (ENOSYS thunk) / NULL (`ps5_tables.c:1-15,276-293`). BOOT is refused while REFUSED imports remain (`PS5_E_BOOT_BLOCKED`, `ps5_abi.h`).
- **A host harness already runs `ps5_tables_build` with fake bases** and checks the filled structs (`tests/ps5_shim_host.c:425-445`; also `tests/ps5_bridge_presenter_host.c:573`). This is the basis of the 1:1 gate.

### 2.2 Loader (InnerOS-Loader + patches)
- Identity is an exact match on firmware `0x10600006`, SoC `0x00840f80`, 16 CPUs and 734 syscalls (`include/firmware_profile1060.h:9-12`; `firmware_profile1060.c:105-118`; `phase3_runtime1060.c:572`).
- One static profile, `g_fw1060_profile` (`firmware_profile1060.c:11-70`), holds:
  - sysent/sysentvec offsets;
  - router path offsets;
  - the temporary CFI thunk and landing;
  - 4 CFI pairs with expected bytes;
  - malloc, free and M_TEMP;
  - the malloc flags;
  - `td_retval0`;
  - the two all-core sync routines.
- **Live verification already exists.** `p3_stock_preflight` reads the running process's `p_sysent`, `sv_size`, `sv_table` and three sysent entries, compares them with the profile, and refuses on mismatch (`phase3_runtime1060.c:203-261`). The CFI pair bytes are compared before install (`firmware_profile1060.c:131-144`). This is the template for "verify the table against the live kernel before use".
- Kernel R/W and bases come from the PS5 payload SDK v0.44: `kernel_copyin`/`kernel_copyout`, `KERNEL_ADDRESS_TEXT_BASE`/`DATA_BASE`/`ALLPROC` (`~/lkl-freebsd/.sdk/target/include/ps5/kernel.h:25-62`; pin `ps5/sdk.lock.json:2-5`).
- The DMAP base is derived at run time as `pm_pml4 - pm_cr3` of the kernel pmap, reached via proc0+0x200 → vmspace+0x1d8 (`loader_bootstrap1060.inc:266-271`; `loader_runtime_support1060.inc:287-297`).
- Files at a set location already exist: the blob at `/data/inneros/core/lkl-core-ps5.blob` and `session.cfg` (`ps5/release/loader.json:18-21`). `session.cfg` is bound to the blob by digest, with a strict grammar, and is read before any kernel access (`ps5/loader-patches/standalone-70-session-mode.patch:94-102`). **The firmware table follows the same convention.**
- The launcher "starts or reuses the production loader, initializes the Linux core" and installs under `/data/inneros` (`~/inneros/InnerOS-Launcher/README.md:55,70`). The first-boot flow hooks in there.

### 2.3 Bindings ledger
`ps5/iface/ps5_bindings.json`:
- schema v1, `firmware: "10.60"`, `coordinate_system: raw_image_offset`;
- image pinned by SHA-256 `fc93309f…`, 63,488,000 B, linked base `0xffffffff9bc50000`; text `[0,0xcc0000)`, data `[0xcc0000,0x3c8c000)`;
- 799 records, 589 proven: function 126, symbol 31, kabi_offset 126, size 16, constant 25, inline 141, loader 317, hook 17;
- validated by `ps5/iface/validate_bindings.py:19,343-372`.

Only 31 of 799 records carry instruction bytes, and those are exact-image witnesses rather than masked or unique signatures. Port plan §2.3 planned a per-firmware table `ps5/tables/ps5-10.60.json` that was never created (`docs/PS5_PORT_PLAN.md:171-186`).

---

## 3. Evidence from the images on disk [OBSERVED-OFFLINE]

Images:
- `~/ps5_kernel/kernel_1060.bin`: 63,488,000 B, sha256 `fc93309f…`, base `0xffffffff9bc50000`, contiguous text and data.
- `~/ps5_kernel/kernel-13.60-live.bin`: 103,546,880 B, sha256 `c3f745e2…`. Base `0xffffffff9e3f0000` was recovered here (E2) and agrees with `~/lkl-ps5-launch/docs/PS5_CPU_RESEARCH.md:24-51`.
- Two 10.60 DATA captures from other boots, with page-validity sidecars (22,016 one-byte entries per file; zero = page not captured): `~/ps5_kernel/kernel-10.60-data{,-2}.bin(.pages)`, bases `0xffffffffa0710000` / `0xffffffff86ee0000` (`~/ps5_kernel/ps5_target_globals_evidence.json:3-4`; `~/ps5_kernel/research/C2_proc.md:103-110`).

| # | Experiment | 10.60 | 13.60 | Lesson |
|---|---|---|---|---|
| E1 | **sysent by structure**: 24 consecutive `sy_narg` values at stride 0x30, each with a kernel pointer at +8 | unique, raw `0xe6d120` (= DATA_BASE+0x1ad120, the loader profile value) | unique, `0xe76e50` | Structural recipes work and are unique. |
| E2 | **Text base from data**: the base for which all sysent `sy_call` values land on `e9 rel32 cc cc cc` thunks whose targets start `55 48 89 e5` | 296/300 at the known base | `0xffffffff9e3f0000` 298/300; next best 279 | Text base can be cross-checked independently of the SDK. |
| E3 | **sysentvec** = the qword equal to &sysent, minus 8; self-pointer at +0x108 | `0x1a7a6d8` (= profile 0xdba6d8+0xcc0000), `sv_size` 734 | `0x1a9d8f8`, **`sv_size` 735** | The loader's `FW1060_SYSCALL_COUNT 734` must become a discovered value. Slot layout +0x30/+0xa8/+0xb0/+0x108 unchanged. |
| E4 | `sy_call` values are CFI thunks (`0x2b5988…0x2b7658`), not functions | — | thunks near 0x265xxx | Every xref through a pointer table must follow the `e9 rel32` thunk. |
| E5 | **Masked 48-byte prologue signatures** (rel32 and RIP displacements masked) for the 102 bound text imports | 97 unique; **5 ambiguous even on 10.60** (`wakeup`/`wakeup_one`, `nanotime`/`nanouptime` ×4, `tdsignal` ×2) | **68 unique, 29 no match, 5 ambiguous** | A prologue trunk alone covers about 2/3 across one release, so alternates will be common. |
| E6 | **False positives** from shorter prefixes on the 29 misses | — | `kern_sendit` prefix → 0x8e17e0, but the xref gives **0x531bb0**; `kern_recvit` prefix → 0xc02e10, but the xref gives **0x5322a0** | A unique match can be wrong. Recipes need validators, and all matching recipes must agree (§6.4). |
| E7 | Why prologues break | — | register swaps (`kern_wait6`, `vm_map_remove`); stack-slot change (`pmap_enter`); a `kmem_malloc` look-alike with different argument handling | Recompilation noise breaks bytes; a changed ABI is a separate, worse case. |
| E8 | **Xref chasing** from sysent (syscall → thunk → `sys_*` → callee) | — | 24 imports resolved, e.g. `kern_wait6` 0xbe8620, `fork1` 0xcb1430, `kern_openat` 0x8f6ea0, `copyin` 0x259280 | Strong, but positional callee choice broke where call graphs changed (`sys_wait6` 38→27 callees; `sys_close` 10→11 gave a wrong `sx_xunlock`). The callee must be identified by its own signature, not by position. |
| E9 | **Struct displacements** compared instruction by instruction in 75 matched pairs | — | **1263 equal, 34 different**, all +8: 0xa00→0xa08 (`p_sysent`); 0xb40→0xb48 (`p_numthreads`, 9 functions); 0xb48→0xb50 (`proc_ldt`); 0xbb0→0xbb8; 0x5c4→0x5cc; 0x588→0x590; 0x589→0x591 (copyin gate byte); 0xc88/0xc90 +8 | FreeBSD-shaped low offsets are stable (td_pcb 0x3f8, td_frame 0x460, td_retval 0x408, priority 0x3c2–0x3cc, td+0x47c, +0x5a8). **Sony-extended proc/thread tails shift.** Owner of 0x588/0x589 = [INFERENCE]. |
| E10 | **Data xref transfer** (RIP-relative targets of aligned instructions in matched pairs) | — | 333 mappings, 2 conflicts. `hz` 0x3920440 (=1000), `mp_ncpus` 0x3d0e8bc (=16), `ticks` 0x3df3168 (stathz at +4 = 1000), `kernel_arena` 0x1ae8b10, M_TEMP 0x2bfc080, M_SONAME 0x1ace110, `kernel_pmap` 0x3b48ff8, DMAP idx 0x3b49294/8 (284/476 vs 283/352) | Data globals transfer and value-check well. DMAP indices differ per boot, so they are read live, never cached. Not reached: PT pool, dmem units, max_threads. |
| E11 | **CFI tables via the check idiom** `lea rcx,[rip+T]; sub; shrx/shlx; or; cmp rax,N-1; ja; call reg` (10.60 `0x42d3c4–0x42d400`) | recovers 0x2b5980/0x39c, 0x2bc580/0x686, 0x2b7670/0xa5, 0x2b3b30/0x104 (0x2ae950/0x41 missed by the crude parser) | re-laid out; `sv_fetch` thunk 0x2656e8 sits in a ~0x8bd-entry table at ~0x2652d0 [INFERENCE]. Free thunks (landing = 32×int3): **1946 → 2326** | CFI tables are discoverable. Route choice is a constrained recipe (§5). |
| E12 | stock FreeBSD 11.4 vs 10.60 (`tools/ps5-table-check.template-11.4.json:120-292`) | `p_sysent` 1000→2560, `td_frame` 1048→1120, `vm_pmap` 312→744, `tf_rip` 152→232 | — | FreeBSD says *what*, never *where*. |
| E13 | SDK v0.44 `crt1.o` firmware immediates (`cmp` with `0x....0000`) | `0x10600000` present | **`0x13600000` present**; cases from 1.00 through 13.60 | [INFERENCE] The SDK's `KERNEL_ADDRESS_*` switch already covers 13.60, so `discover.elf` can use the SDK there after the 13.60 HV payload. |
| E14 | Absolute kernel pointers inside text | text: **2** aligned (9 at any alignment); data: 83,314 | — | Text is effectively position-independent, so a text digest (with those few qwords masked) should be stable across boots and usable in the cache key [INFERENCE: no second-boot text dump exists; `~/lkl-freebsd/artifacts/ps5/kernel-10.60-text.bin.partial` is 0 bytes]. |

---

## 4. Inventory of firmware-specific values

Classes:
- **K-FUNC**: function (code address).
- **K-DATA**: global (data address).
- **K-BASE**: base or derivation.
- **OFF / SIZE / CONST**: layout and constants.
- **BYTES**: expected or replacement instruction bytes.
- **CFI**: table, thunk, landing or route.
- **CB**: a kernel→core callback slot.
- **VAR**: an ABI variant (new class, §6).
- **FW**: firmware identity.
- **DIAG**: diagnostic-only.

Origin: **FB** = FreeBSD-11-shaped (Sony may have changed the ABI or layout); **S** = Sony-only.

### 4.1 Core, generated table (`core/target/ps5/ps5_bound_table.h`; generator `tools/ps5-core-table-gen.py:22-25,55-109`)

| Lines | n | Class | Notes |
|---|---:|---|---|
| `:11-118` `PS5_BOUND_KIMPORTS` | 107 = 102 T + 5 D | K-FUNC 102, K-DATA 5 (`hz`, `kernel_arena`, `mp_ncpus`, `ticks`, `m_lkl`=M_TEMP) | FB. Per row: survey verdict (1 one_to_one / 2 present_different) and adapter flag. |
| `:121-236` `PS5_BOUND_KABI_OFFSETS` | 115 | OFF | FB-shaped; 36 of 126 are present_different in the ledger |
| `:239-254` `_SIZES` | 15 | SIZE | FB |
| `:257-278` `_CONSTS` | 21 | CONST | FB |
| `:280-281` `PS5_BOUND_STATHZ` | 1 | K-DATA | value read live (`ps5_tables.c:315-318`) |

Consumer requiredness (`docs/BSD_INTERFACE_INVENTORY.md`, "Loader table"): **261 required / 37 optional** (kimports 110/21, offsets 110/16, sizes 16/0, consts 25/0). Optional lists: `core/include/lkl_kimports.h:411`, `core/include/lkl_kabi.h:102-110`.

**For the PS5 table there is no optional class (§1b #3).** Imports that are optional in the shared core contract but bound by the 10.60 build (`tdfind`, `m_freem`, `arc4rand`, the shm/kq/bridge adapters, GDT/LDT in the i386 build, …) become required IDs. The ones it leaves NULL by design stay fixed target facts outside the registry.

### 4.2 Core, hand-written raw offsets (compiled in, outside the ledger)
**128 `#define PS5_*RAW*`** (108 unique values, 39 of which duplicate the bound table): 112 K-FUNC, 15 K-DATA, 1 CFI table base.

| Header:lines | n | Content | Origin |
|---|---:|---|---|
| `ps5_abi.h:35,61-67,121-123,133` | 9 | fetch 0x42ce70; dmem units 0x3395140 / `dmem_available` 0x407400; DMAP idx 0x39b1194/0x39b1198; eventhandler register/find/deregister; CFI table 0x2b5980 | S (dmem, CFI); FB (eventhandler, fetch) |
| `ps5_ad_bridgenet.h:22-35` | 14 | fget, fdrop_last, dofileread/write, socreate/close/connect2, falloc, fdclose, finit, unp_peercred, kern_ioctl/close, m_get2 | FB |
| `ps5_ad_fdnet.h:22-38` | 17 | fd ops, socket/listen bodies, accept4, getsock, so*, m_freem, soupcall_clear, mtx, tdsignal | FB |
| `ps5_ad_fpu.h:28-38` | 10 | fpu get/set, user-save, critical_*, env_mxcsr + 4 data words | FB (Sony save area) |
| `ps5_ad_gdt.h:23-24`, `ps5_ad_ldt.h:23-28` | 2+6 | update_gdt_fs/gsbase, ldt alloc/store, mtx, dt_lock, max_ldt_segment | FB (i386 build) |
| `ps5_ad_shmkq.h:22-32` | 11 | ftruncate, shm_open body, kqueue body/register/scan, fd ops, wakeup | FB |
| `ps5_ad_shmmap.h:30-46` | 17 | rw locks, vm_page ops, pager getpages, kva, pmap q*/kextract | FB (16 KiB pages S) |
| `ps5_ad_signal.h:20-21` | 2 | tdsignal, sigaction body | FB |
| `ps5_ad_thread1.h:16-22`, `ps5_ad_thread2.h:30-37` | 7+8 | thread alloc/charged/free/link/cow_get/lock, max_threads; cpu_copy_thread, thread_single, proc_set_cred, crhold/crfree, mtx, ext-state size | FB (Sony ABIs) |
| `ps5_ad_wait.h:26-27` | 2 | kern_wait6, vm_map_remove | FB |
| `ps5_adapt.h:14-20` | 7 | vm_page_alloc_contig, unwire, free, page zero, qenter/qremove, _sleep | FB (Sony 6-argument allocator) |
| `ps5_mm_adapt.h:25-35` | 10 | pmap_enter/remove/invalidate_*/map_pa + DMAP idx ×2 + kernel_pmap 0x39b0ef8 | FB + S (HV sync) |
| `ps5_pri.h:26-30` | 4 | sched_prio/lend/unlend/user_prio | FB (Sony fields) |
| `ps5_ptpool.h:22` | 1 | PT pool 0x39afd90 | S |
| `ps5_cpu.inc:23` | 1 | cpuset_setthread 0x847710 | FB |

Other compiled-in literals:
- **Hand-decided values in `ps5_tables.c`:**
  - `:207-212`: `tdfind` 0xb8a5a0, kmem_malloc 0x52a940, free 0xc04cf0, M_SONAME 0x1aaa0a0.
  - `:306-319`: `p_emuldata` 0xbb8 (at risk: E9 shows 0xbb0→0xbb8), `td_emuldata` 0x518, `pcb_save` 0x148, `sv_minuser` 0x68, `sizeof(sysentvec)` 0x120, `SYSENT_FLAGS_SIZE` 4, `M_EXEC` 0.
- **Non-RAW data and table addresses:**
  - `ps5_ad_bridgenet.h:36`: socket ops 0x1a96688.
  - `ps5_ad_fdnet.h:39-41`: upcall table 0x2b7670/0xa5.
  - `ps5_ad_shmkq.h:33-35`.
  - `ps5_ad_shmmap.h:47-53`: pagerops 0x1aa04f0, page locks 0x3bdc640, haspage 0x2ac9e0/14, unswapped 0x2b8120/0x88a.
  - `ps5_ram.c:48-56`: domain base 0x3579a10 / stride 0x8c0 / valid +0x8b4.
- **DIAG data offsets:** `ps5_stage.c:373-385,467-490`. The DMEMWALK node layout is unproven (`:423-436`).

### 4.3 Core, hand-written layouts, page geometry, bytes, routes, callbacks
**OFF/SIZE/CONST, compiled in.** Their exact count is a P0 deliverable.
- `ps5_abi.h:30-36`: td_proc 0x8, td_retval 0x408/0x410, p_sysent 0xa00, sv_fetch 0xb0.
- `ps5_pri.h:11-25`: td 0x3c2–0x3ca, 0x400, 0x5a8, 0x9c, 0x294, 0xe4; mtx 0x18.
- `ps5_ad_thread1.h:25-35`: proc 0xb40, 0x5c4, 0x578.
- `ps5_ad_thread2.h:40-61`, `ps5_ad_fpu.h:40-61`.
- `ps5_ad_ldt.h:30-35`: proc_ldt 0xb48.
- `ps5_adapt.h:22-34`: vm_page descriptor 0x78.
- `ps5_adapt.c:150-154,190,202`: td+0x47c/0x480/0x13c/0x138.
- `ps5_ad_signal.h:23-31`.
- `ps5_ad_fdnet.c:36-87`: sockbuf upcall +0x108/+0x110.
- `ps5_ad_bridgenet.c:23-43`, `ps5_ad_shmkq.c:24-90`, `ps5_ad_shmmap.c:20-52`.
- `ps5_ptpool.h:22-29`, `ps5_mm_adapt.h:38-41`, `ps5_mm_selftest.c:28-29`, `ps5_netprobe.c:33-41`, `ps5_exit.c:15-16`.
- `ps5_cpu.inc:19-39`: Sony CPU-mode gate.
- `core/host/host_thread.c:259-272`.

**Page tables:**
- `mm_pte.h:21-27` (including the Sony walker mark `0x0050000000000001`);
- `ps5_cfi_route.h:74-91` (XOTEXT bit 58; DMAP formula);
- 16 KiB groups in `ps5_mm_adapt.h:38-43`, `ps5_ad_wait.h:43`, `ps5_ad_signal.h:27`;
- `ps5_ram.c:30-43`.

**BYTES:**
- GDT/LDT prologue arrays (`ps5_ad_gdt.h:26-29`, `ps5_ad_ldt.h:69-71`; their verify knobs are off by default);
- the stock-fetch `e9 rel32` check (`ps5_stage.c:91-107`);
- the landing pattern and replacement (`ps5_cfi_route.h:115-125,141-207`; `ps5_cfi.c:62-94`).

**CFI/CB:**
- 7 core routes `{table, entries, thunk, landing}` (`ps5_cfi_route.h:48-59`), plus `PS5_TEXT_FETCH_THUNK` and `PS5_CFI_TABLE_RAW/LAST` (`ps5_abi.h:36,133-134`).
- Kernel-held pointers into the blob:
  - five sysentvec slots and the ctl `sy_call`, all via route thunks (`ps5_stage.c:229-304`; `core/entry/vec.c:60-110`; `core/vec/vec_build.c:29-54`);
  - the sockbuf upcall, via a thunk;
  - the `process_exit` eventhandler (direct pointer, `ps5_exit.c:25-42,95-115`);
  - kproc start (direct, `core/host/host_thread.c:433-455`);
  - the callout (direct, `core/proc/proc_core.c:622-649`).

### 4.4 Loader (`~/inneros/InnerOS-Loader` + `ps5/loader-patches`)

| Where | Items | Class |
|---|---|---|
| `include/firmware_profile1060.h:9-12` | FW 0x10600006, SoC 0x00840f80, 16 CPUs, 734 syscalls | FW (E3: 735 on 13.60) |
| `firmware_profile1060.c:15-24` | `p_sysent` 0xa00, sysent 0x1ad120, size 0x30, `sy_call` +8, sysentvec 0xdba6d8, size 0x200, `sv_table` +8, uap backoff 0x10 | OFF/K-DATA (FB) |
| `:25-29` | router path offsets 0x42ce70, 0x42cfb0, 0x42d3f9, 0x42d400; temporary thunk 0x2b59c0 → landing 0x3fa50 + bytes | K-FUNC/CFI/BYTES (S) |
| `:30-63` | 4 framework-exclusive CFI pairs + expected bytes | CFI/BYTES (S) |
| `:64-70` | malloc 0xc04a50, free 0xc04cf0, M_TEMP 0x2ad5670, M_* flags, td_retval0 0x408, all-core TLB 0x8e2ef0, insn sync 0x8e3140 | K-FUNC/K-DATA/CONST/OFF |
| `include/paging.h:43-46`; `loader_runtime_support1060.inc:251-252,292-293`; `loader_bootstrap1060.inc:268-271,283` | proc+0x200, vmspace+0x1d8 (**pmap pointer**; the core's `vm_pmap` 0x2e8 is the **embedded** pmap, so these are two distinct facts: `~/ps5_kernel/ps5_compat_kabi_inline_hooks.json:4500-4505`), pmap+0x20/+0x28, pipe file+0x10 | OFF |
| `include/offsets/10_60.h:7-45`, `kdlsym.c:13-33` | 14 symbol slots + 21 gadget slots, gated on firmware | **Dead except `DATA_CAVE`** (`phase3_runtime1060.c:571`) and `kdldmap`/`kdset_dmap`. `kgadget`/`rawoff` have no callers. `paging.c:41-73` `pmap_kextract` and `paging.c:10` `get_proc_pmap` have no callers and are the only users of the zeroed DMPML4I/DMPDPI/PML4PML4I slots. Live paging code is `find_mapping_leaf`/`find_p*e`, which uses the pmap-derived DMAP. User approved removal (§1 #4). |
| patches | allproc calibration 0x3425d70 (`standalone-10-ack-channel.patch:331-332`); hz/mp_ncpus/ticks (`standalone-40-core-mode.patch:51-53`); 0x8e2ef0 (`-92:78`, `-93:9`); pmap_invalidate_4k 0x8e2a40 (`-99zzzz-layout-reload.patch:20`) | K-DATA/K-FUNC |
| container | `FIRMWARE_MASK_1060_REGULAR = 0x1` (`ps5/loader_blob.py:22,61`; `core/build/ps5_container.py:102`; `include/phase3_module1060.h:11`) | FW (to be dropped, §1 #5) |
| build | `ps5/build_module_loader.py:29` `DEFAULT_SOURCE = ~/ps5_module_loader` | → InnerOS-Loader (§1 #4) |

### 4.5 Interface test module
`ps5/iface_module.c`, `ps5/iface/families/*.h`, `ps5/iface/runtime/*.h`:
- its own **5 CFI routes** (`ps5/iface/runtime/cfi_route.h:40-44`) and route constants (`:20-27`);
- 264 source lines with hex literals of 3 or more digits, an upper bound on its firmware facts.

The 569-case catalog over 20 families is the per-firmware acceptance suite (§1 #12). Its 10.60 results (`ps5/iface/results-ledger.json`) are 346 results: 317 good, 27 fail, 2 crash (`hook.kimports.cpu_fork_kthread_handler.fn`, `kimports.thread_lock_flags_`). Separately, two cases wedged the console: case 129 (KNOWN_FACTS 54) and case 425 (`ps5/iface/session2-soupcall-wedge.md`).

### 4.6 Totals

| Class | Core generated | Core hand-written | Loader | Data/code | Mostly |
|---|---:|---:|---:|---|---|
| K-FUNC | 102 | 112 defs (≈69 unique not in table) + 3 | ~12 | code | FB; 38 bound ones have Sony ABIs |
| K-DATA | 6 | 15 + ~10 non-RAW + DIAG | ~6 | data | FB + S |
| K-BASE | 2 bases + DMAP formula | — | SDK bases, DMAP from pmap | — | per boot |
| OFF/SIZE | 130 + 7 hand | ~150+ literals (P0 counts) | ~10 | layout | FB-shaped, Sony-extended |
| CONST | 21 | many | ~6 | — | FB/x86 |
| CFI/CB/BYTES | — | 7 routes + table consts + 3 prologue arrays | 5 thunk/landing sets + 4 router paths | text | S |
| FW | comment only | — | 4 identity values + kdlsym gates + container mask | — | — |

---

## 5. Feasibility per class

| Class | Trunk recipe (likely) | Typical alternates / validators | Stability 10.60→13.60 | False-positive risk | Verdict |
|---|---|---|---|---|---|
| **Text/data base** | SDK `KERNEL_ADDRESS_TEXT_BASE` | E2 thunk-landing vote; sysentvec self-pointer | per boot (never cached) | low | **Easy** |
| **sysent / sysentvec / `sv_size`** | E1 structural pattern | E3 back-pointer + self-pointer; live `p_sysent` of own process | moved; layout stable; count changes | very low | **Easy** |
| **Syscall-reachable FB functions** | xref: syscall → thunk → `sys_*` → callee identified by its own signature | long masked interior signatures; argument-flow validator | all move; ~2/3 prologues stable | medium (E6, E8) | **Moderate** |
| **Other FB functions** (sched, pmap, vm_page, mtx/sx, callout, kproc, critical, eventhandler) | xref from a resolved caller; string xrefs (panic/witness/eventhandler names); data xrefs (e.g. users of `kernel_pmap`) | masked signature + callee-set fingerprint | moves | **high for twins** (E5) | **Moderate**; twins **hard** (must be told apart by caller/xref recipes) |
| **ABI of present_different/adapter functions** (38 bound + kmem_malloc, tdfind lock-held, `_sleep` priority bits, thread charge semantics…) | **VAR recipe**: fingerprint (argument registers read, return use, locks taken) → one of the variants the core has adapter code for | unknown fingerprint = unresolved; a new variant needs new adapter code + review | can change silently (E7) | consequence high | **Hard**, but **fail-closed** once modelled as VAR |
| **Global data** | RIP-relative target of an instruction in a resolved function (E10) | value predicates (hz=1000, ncpus, stathz adjacency, pm_pml4 ↔ DMAP); ≥2 users agree | moves; semantics stable | low | **Easy–moderate** |
| **FB-shaped struct offsets** | displacement captured from a signature inside a resolved function (E9) | same field in ≥2 functions agrees; size bounds | low fields stable; **Sony tails +8** | medium | **Moderate**; no-anchor fields (`sv_minuser`, `p_emuldata`, some sizes) **hard** |
| **Struct sizes** | allocation/zone immediates, copy extents, strides | checker bounds | mostly stable | medium | **Moderate–hard** |
| **Constants** | fixed value + verify signature at one use site | — | stable [INFERENCE] | low | **Easy** |
| **PTE bits / 16 KiB geometry** | architectural; `hw.pagesize` | Sony bits by VAR/verify | stable [INFERENCE] | — | **Easy** |
| **CFI tables** | E11 check idiom at the call site of each consumer | run of `e9 rel32 cc cc cc` thunks; thunk → target agreement | re-laid out | medium | **Moderate** |
| **CFI routes** (free thunk + landing per callback class) | constrained search: in the table that the **specific call site** range-checks; landing = 32×int3; **no reference anywhere in the image**, including data pointers (cf. the dev-switch reference in `ps5_cfi_route.h:55-57`); disjoint from loader and iface routes; deterministic choice (e.g. lowest qualifying) | `tests/ps5_cfi_host.py`-style image checks | changes per release | **high consequence** | **Resolvable by recipe; safety proven only on device** (ROUTE stage, `ps5_abi.h` `PS5_STAGE_F_ROUTE`) |
| **Callback call sites / admission** | locate the site by idiom; whether it is checked and which class | — | per release | high | **Resolvable; admission proven only on device** |
| **Sony-owned objects** (dmem, PT pool, domains, CPU-mode gate, +0x5a8, gate byte, vm_page 0x78 descriptor, upcall slots, HV sync routine) | xref from FB anchors where they exist | value/shape predicates | some moved (gate byte +8) | high | **Hard**: need VAR + review when a new firmware first breaks them. DIAG ones are required IDs too (§1b #3), so they gate every firmware |
| **Loader router paths, temp thunk, CFI pairs** | router path = the `call r12` site of the E11 idiom; pairs as CFI routes | — | moves | high | **Moderate** |
| **FW identity** | `kernel_get_fw_version` + build string + masked text digest (E14) | — | — | — | **Easy** |

The user's premise holds for semantics and low offsets. It does not hold for addresses (all move), Sony-extended tails (shift), ABIs (Sony-specific already on 10.60) or CFI tables (a build artefact, re-laid out per release).

---

## 6. Recipe database: trunk + per-ID alternates (§1 #7)

### 6.1 Single source of IDs
**[recommendation]**
- `ps5/iface/ps5_bindings.json` stays the 10.60 evidence ledger and the **golden source** for its IDs.
- P0 adds the hand-written values of §4.2–4.5 as records, so there is one golden source.
- Recipes live in a sibling file keyed by the same IDs, e.g. `ps5/fw/recipes.json`.
- A generated C header gives every ID a stable index (`X(id, kind)`; there is no required/optional flag, §1b #3), used by `discover.elf`, the loader, the core and the iface module.
- **The registry is exactly what the working 10.60 code binds**, in all its builds. NULL-by-design imports and survey-ABSENT fields are fixed PS5-target facts kept in code, not IDs.
- Discovered per-firmware values live only in caches (device) and reviewed reference outputs (repo, e.g. `ps5/fw/reference/<fw>.json`), never hand-edited.

### 6.2 Recipe record
```
{ id, kind: func|data|off|size|const|cfi_table|cfi_route|var|base, deps: [ids],
  trunk: <recipe>, alternates: [<recipe> + {added_for: "13.60", evidence}], validators: [...] }
```
A recipe is a pattern with `??` wildcards and **typed capture slots**: `[rel32]` → code target, `[rip32]` → data target, `[disp8/32]` → offset, `[imm]` → constant. It also has a **scope**: whole text, inside resolved function X, a data envelope, or a structural table walk.

Typed operations cover the remaining recipe kinds:
- follow an `e9` thunk;
- the n-th thunk of a resolved table;
- the callee at a matched call;
- the structural sysent pattern;
- the CFI check idiom;
- a VAR fingerprint.

This avoids a full disassembler on the device. Capstone stays an offline authoring and review aid. [INFERENCE] The E1–E11 recipes are all expressible this way.

### 6.3 Validators (per ID)
- **Functions:** 16-byte aligned, inside the text envelope, preceded by padding/ret, prologue shape; for callees, the expected caller relationship.
- **Data:** inside the data envelope; value predicate; at least two users agree where they exist.
- **Offsets:** below the struct size bound; agreement across uses.
- **CFI:** the thunk resolves to an int3 landing; table membership.

### 6.4 Resolution rule ("once everything has a match it's allowed to go")
1. Evaluate the trunk **and all alternates** (cheap: one pass over text).
2. Each recipe that matches must match **exactly once in its scope** and pass its validators.
3. **All matching recipes must agree.**
4. Outcomes: ≥1 agreeing match → `resolved`; none → `unresolved`; disagreement → `conflict`.

Compared with "first alternate that matches wins", this guards against E6-type silent wrong matches at no runtime cost.

**Go** = every ID in the registry is resolved, with no conflict anywhere (there are no optional IDs, §1b #3). Otherwise the run stops, nothing is installed, and a **failure report** lists each unresolved or conflicting ID with every recipe's match count.

### 6.5 Authoring loop
1. Write the trunk against 10.60.
2. Run it on 13.60.
3. For each miss, prefer **fixing the trunk** (longer interior pattern, better anchor) so it matches both; add an alternate only when no shared pattern exists.
4. The offline tool (Python + Capstone) proposes candidate patterns and prints review data (diffs, fingerprints).

---

## 7. Verification design

### 7.1 Milestone 1: "operates 1:1 on 10.60" (§1 #8)
Byte-identical builds are not the milestone: a core that reads a table cannot be byte-identical to one with compiled constants. The milestone is these gates, in order:
1. **Golden extraction.** Every current firmware value is extracted mechanically (the generated header, the RAW defines, hand literals, the loader profile and patches, the iface families) into golden records. Self-consistency checks:
   - duplicates agree (e.g. `mtx_lock` appears in six headers);
   - distinct facts stay distinct (`vm_pmap` 0x2e8 embedded vs 0x1d8 pointer);
   - every value lies inside the envelopes.
2. **Discovery == golden, offline.** The engine on `kernel_1060.bin` (plus the DATA captures for value validators) resolves **every** ID to exactly the golden value.
3. **Filled-state equality, host.** Extend `tests/ps5_shim_host.c:425-445`. For the same bases, the generic `ps5_tables_build` fed the discovered table must produce **byte-identical** results to the compiled build:
   - `struct lkl_kimports` and `struct lkl_kabi`;
   - every adapter's bound raw pointers;
   - route specs.
   
   The same comparison applies to the loader's profile struct and the iface module's bound values. This is the "operates 1:1" proof that byte-identical binaries cannot give.
4. **Pure-refactor check (P0 only).** While hand literals move into the generator, the built blob and loader should stay byte-identical. This is a cheap transcription check; where it cannot hold, gate 3 applies instead.
5. **Console (10.60).** `discover.elf` reproduces golden on the live kernel (read-only, installs nothing). Then a session with the delivered table. Then the iface suite gives the same results as the 10.60 results ledger on the agreed case set.

### 7.2 Offline harness
- **One C engine** (`ps5/fwscan/`, freestanding), built twice:
  - for the host as `tools/ps5-fwscan`, reading image files;
  - into `discover.elf`, scanning an in-memory snapshot of the live text plus the data pages it needs.
  
  One implementation means no reference/runtime drift.
- **Corpus manifest** (repo; images stay where they are, §1 #9): `{fw, path, sha256, size, base, text_end, data_start, pages_sidecar}` for `kernel_1060.bin`, both 10.60 DATA captures and `kernel-13.60-live.bin`. Pages marked uncaptured are never read as values.
- **Tests** (gate mode: a missing image is a **failure**, unlike the "SKIP exit 0" of `tests/ps5_e27_image_check.py`):
  - per-ID uniqueness;
  - mutation tests: corrupt a pattern → unresolved; duplicate a body → conflict; swap twins → still told apart or refused; shift a field → disagreement;
  - the 10.60 golden equality;
  - a 13.60 "everything resolves" check;
  - a per-firmware diff report.
- **Limit:** with only two firmwares, the trunk can be over-fitted to them. Every recipe should be justified by semantics (why this pattern identifies that function), recorded in its evidence.

### 7.3 On-device verification and first-boot flow (§1 #12)
**Cache-entry state machine** (one JSON file per key, §8.5). Each transition is written and fsynced before the step it announces:
```
absent → discovering → discovered (or failed:discovery + report)
       → verifying(step k) → verified (or failed:verify step k + report)
```
After any reboot, a `verifying(k)` entry with no completion means **step k wedged the console**. It is recorded as `failed:verify k`, reported, and that table is never used. That is the "doesn't go fubar" property. A firmware update changes the key, so the old entry is simply not found and discovery runs again.

**Per-test result log (§1b #2; design as specified by the user).**
- **After every test** (each verification step and each iface case), the suite writes `success` or `fail` with its detail to the log in the cache entry, then **syncs the log to disk before the next test starts**.
- **Fixed order:** the log header records the run's test order (with, for each test, the IDs it uses including supporting bindings, KNOWN_FACTS 54, and the recipe each ID matched). After a wedge, the culprit is therefore the first test in that order with no synced result.
- **Why a new mechanism:** today the loader's only durable progress channel is the ack channel to a **host** collector, which fsyncs each marker before replying (`ps5/loader-patches/standalone-10-ack-channel.patch:7-14`). The product has no host, so the log is written on the console itself.
- **Next boot:** the launcher marks the entry `failed:verify k`, shows the report (all synced results plus the unfinished test and its IDs) in its web UI, and keeps the file.
- **Unproven:** [INFERENCE] that an fsynced write on the PS5 survives a kernel wedge or a hard power-off. It is a P3 console proof.

**Verification steps, ordered by risk.** Each step uses mechanisms that already exist:
1. **Read-only checks in `discover.elf`:**
   - re-read every resolved function entry and compare bytes;
   - own `p_sysent` → sysentvec → `sv_size`;
   - data value predicates;
   - DMAP derivation consistent with `kernel_pmap`.
2. **Loader install** with the table (`p3_stock_preflight` and CFI pair checks, generalised to table values).
3. **Iface suite, safe set**, in session `mode=iface` (`standalone-70-session-mode.patch:94-102`):
   - cases that are `good` on 10.60, **excluding** everything that ever crashed or wedged (the 2 crash entries, cases 129 and 425);
   - ordered: data/layout reads → leaf calls → alloc/lock pairs → callouts → routed callbacks;
   - then FINI + re-init (KNOWN_FACTS 56, `ps5/KNOWN_FACTS.md:94`).
4. **Core ladder:** INIT, PREPARE, `PS5_STAGE_F_ROUTE` (install every route with a probe handler, read back, remove), then the endpoint ladder / proctest rungs.
5. **verified** → normal sessions use the cache.

**10.60 must equal the working code (§1b #4).** Discovery on a 10.60 console must equal the shipped golden reference exactly; any mismatch refuses and reports. A 13.60 reference stays offline-resolved only until a 13.60 tester has run the full flow.

### 7.4 Console safety (dev phases, `AGENTS.md:26-43`)

| Must be proven offline/host before any console run | Only the console proves |
|---|---|
| discovery == golden on 10.60; host filled-state equality; mutation tests fail closed; loader table validation and flat-array build host-tested | bulk `kernel_copyout` of ~12.75 MiB text from `discover.elf` (never exercised; text readability itself is a user fact, KNOWN_FACTS 58) |
| route census for each firmware passes image checks; loader refuse paths tested with a fake kernel | that the live kernel equals the image the recipes were authored on |
| state-machine crash-resume tested on the host (kill at every transition) | CFI admission, ABI semantics, Sony objects; the iface suite |
| reviewer sign-off on every new alternate/VAR | the unexplained in-blob text-read hang R2 (`docs/PS5_FIRST_CORE_RUN.md:530-550`) stays a reason to keep all scanning in `discover.elf`, never in the blob |
| report journal crash-resume tested on the host | that an fsynced report record survives a wedge or hard power-off (the precondition of §1b #2) |

During development every console step follows the operator-command lock, one loader process at a time (KNOWN_FACTS 57) and RUNS.tsv recording. The first-boot flow is product behaviour, built and proven under those rules first.

---

## 8. Architecture

### 8.1 Components and flow
```
launcher (first boot / cache miss for this key; shows any report left by the previous boot)
  └─ discover.elf      read-only: snapshot text, read derived data, run recipes, step-1 checks
        → /data/inneros/core/fw/<key>.json  {state, key, recipe_db, values{id:…}, write-ahead step log, report}
  └─ loader.elf mode=iface   generic iface module + safe case set         → step log / state
  └─ loader.elf mode=core    generic core: INIT/PREPARE/ROUTE/ladder       → verified
normal session: loader.elf reads <key>.json (verified), checks key vs live kernel, builds the flat ID array, installs, hands it to the core
```

### 8.2 `discover.elf` (§1 #1)
- **What it is:** a separate PS5 payload, built alongside `loader.elf` from the loader source set (InnerOS-Loader + patches, built by `ps5/build_module_loader.py`). It links the shared C engine and the generated ID header.
- **Kernel access:** after the user's HV payload, exactly like the loader: SDK `kernel_copyout` and `KERNEL_ADDRESS_TEXT_BASE`. E13 suggests SDK v0.44 covers 13.60. The 13.60 HV/R/W path exists (§1 #10). [INFERENCE] `discover.elf` needs nothing beyond what the loader already uses.
- **Reads:** text into user memory once (10.60: 0xcc0000 B; 13.60: text end discovered); data **only** at addresses derived by recipes, never a blind data scan.
- **Writes:** the cache JSON and the report; it never writes kernel memory.
- **Key:** computed by `discover.elf`, checked again by the loader.

### 8.3 Delivering the table to the core (§1 #6)
**Constraint (fact, not preference):** the core cannot open a file itself. It would need `kern_openat`/`vn_*`, whose addresses come *from* that file, and the one console VFS fixture (`vn_open`/`vn_rdwr`) wedged the console (KNOWN_FACTS 54, `ps5/KNOWN_FACTS.md:92`).

So, "the core loads a JSON from a set location" is realised as follows:
1. **The loader reads the file at the set location.** This is the same convention as the blob and `session.cfg` (`ps5/release/loader.json:18-21`), with the same strict validation and digest binding: the table names its key, recipe-DB digest and contract versions; the loader refuses a mismatch before any kernel access.
2. It copies the payload into kernel memory, as it already does the image.
3. It passes the pointer in the **redundant `uap[3]` data-base slot** (`ps5_abi.h:39-47,187-193`), under a contract revision (`PS5_CTX_ABI`/`PS5_GENERATION` bump, ABI seal via `build/ps5core-work/abi-seal.py`).

**What the core receives (decided, §1b #1):** a flat array `{magic, version, id_set_digest, key, count, u64 values[ID]}`, built by the loader from the JSON using the generated ID header.
- There is no presence bitmap: every ID is present or the loader refuses (§1b #3).
- The core never parses text and never touches the filesystem.
- It checks magic, version, size and the ID-set digest against its own seal, and refuses INIT on any mismatch.
- The JSON file on disk stays the single human-readable artefact.

### 8.4 Generic consumers
- **Core:**
  - `ps5_tables_build` fills `lkl_kimports`/`lkl_kabi` from the table, so `LKL_KIMPORTS_VERSION`/`LKL_KABI_VERSION` and the core contract do not change;
  - adapters read their raw addresses, offsets, route specs and VAR selections from table IDs;
  - all 128 `PS5_*RAW*` defines and the hand literals are deleted (clean cutover);
  - a table that lacks any ID never reaches the core, because the loader refuses it. REFUSED/NULL remain only for the NULL-by-design PS5 target facts (§6.1);
  - DIAG features read their IDs from the table like everything else (§1a #11, §1b #3).
- **Loader:** `g_fw1060_profile` constants become table IDs. `fw1060_identity_validate` becomes "the key in the table equals the live kernel and the state is verified". The dead `kdlsym` gadget/HV/paging pieces are removed (§4.4).
- **Iface module:** `ps5/iface/families/*.h` and `runtime/cfi_route.h` values come from the delivered table, so the same suite verifies any firmware.
- **Container:** the firmware mask stays at 1 until P5, then is dropped (§1a #5).

### 8.5 Cache key
`{kernel_get_fw_version(), build string from the image (10.60: "r222754/releases/10.60 …", ~/ps5_kernel_re/10.60-freeze-analysis.md:3), masked text digest (E14), recipe-DB digest, LKL_KIMPORTS_VERSION, LKL_KABI_VERSION, table schema}`.
- An InnerOS update that changes recipes or contracts also misses the cache and re-discovers.
- Boot-variant values (bases, DMAP indices, `ticks`) are never cached; they are read live.
- Location `/data/inneros/core/fw/<key>.json` (§1b #5). Failure reports live in the same entry and are shown in the launcher web UI.

### 8.6 Build and ABI sealing
- The engine and ID header are shared sources in `~/lkl-kernel/ps5/fwscan/`, consumed by the loader build (`build_module_loader.py`), the core build and the host tool.
- A contract change (new ID, new VAR) bumps the table schema, which changes the cache key.
- The blob seal covers the ID-set digest, so a core and table from different ID sets refuse each other.

### 8.7 AGENTS.md rule (§1a #3): applied as `AGENTS.md:23`
Applied by this agent at the user's direction while Main is disabled; **not committed** (only Main or its named committer commits). It records the user's ruling: the documented recipe database (trunk + per-ID alternates), run by the standalone discovery ELF and by the same engine as a host tool. No other scanning, and none in the core blob. Every ID must resolve, uniquely, validated, with all matching recipes agreeing. 10.60 must equal the working code. New firmware is used only after verification marks its version-keyed cache entry verified. The suite writes success/fail after every test and syncs between tests. The core gets a flat ID table. The `#GP` decode exception is not widened.

---

## 9. Phases and gates

| Phase | Work (files are proposals; none created) | Gate | Console-only proof | Risk |
|---|---|---|---|---|
| **P0 Registry, golden, one source** | Extractor → golden records for all of §4; hand literals moved into the ledger/generator; RAW defines deleted from adapters (generated instead); `build_module_loader.py` → InnerOS-Loader; loader patch removing dead kdlsym gadgets/HV symbols/`pmap_kextract`/`get_proc_pmap` (keep DATA_CAVE, `kdldmap`); AGENTS.md rule (§8.7). | Golden self-consistency; blob + loader byte-identical where possible (pure refactor), otherwise gate 7.1-3; existing host tests (`tests/ps5_shim_host.c`, `ps5_bindings_host.py`, `ps5_cfi_host.py`, `ps5_ad_*_host.py`, `core_mm_host.py --ps5`) pass. Under the build-hold rules (`AGENTS.md:39`). | none | low, laborious (~300 core IDs) |
| **P1 Engine + trunk, offline 10.60 1:1** | `ps5/fwscan/` C engine + host tool; `ps5/fw/recipes.json` trunk; corpus manifest; `tests/ps5_fwscan_image.py` (gate mode); Python/Capstone authoring aid. | **Every ID resolved == golden on `kernel_1060.bin`**; DATA captures validate data predicates; twins resolved by xref; mutation tests fail closed. | none | medium (recipe effort) |
| **P2 Generic consumers** | Table delivery (§8.3: flat ID array, contract revision, seal); generic `ps5_tables_build` and adapters; generic loader profile; generic iface module. | **Host filled-state equality** compiled vs table (7.1-3); loader fake-kernel refuse tests; flat-array build and validation tests. | none | medium (touches every adapter) |
| **P3 10.60 console, 1:1 operation** | `discover.elf` (read-only); cache state machine with write-ahead report; session with table. | Host crash-resume tests of the journal. | `discover.elf` == golden on the live kernel; session boots; iface safe set == 10.60 ledger results; an fsynced step record survives a hard power-off (user-performed) and is reported on the next boot. | medium (bulk text read untested; report durability unproven) |
| **P4 13.60 offline** | Run the trunk on `kernel-13.60-live.bin`; add alternates / fix trunk until **everything resolves**; VAR fingerprints for all 38+ Sony-ABI functions; route census per call site; diff report reviewed; reference table `ps5/fw/reference/13.60.json`. | Every ID resolved, no conflicts; image checks for routes; review records for every new alternate/VAR. Known already: base `0xffffffff9e3f0000`, sysent `0xe76e50`, sysentvec `0x1a9d8f8` (735), proc/thread tails +8, CFI tables re-laid out. | none | **high** (Sony tails, possible ABI drift) |
| **P5 Product first-boot flow (10.60)** | Launcher integration (`~/inneros/InnerOS-Launcher`, session startup `README.md:70`): discovery and verification on a cache miss; the previous boot's report shown in the web UI; firmware mask dropped; 10.60 reference cross-check. | Host tests of the launcher flow, including crash-resume at every transition. | A fresh 10.60 system reaches a session through discover → verify → verified; a simulated firmware change re-discovers; a forced failure leaves a report that is shown on the next boot. | medium |
| **P6 13.60 console (blocked on a tester, §1b #4)** | The P5 bundle is the tester's whole procedure; uses the existing 13.60 HV/R/W path (§1a #10). | Bundle built from a recorded commit; P4 complete. | The tester's first boot: discover → verify → verified → session, or the report from the step that failed. That report file, recorded with the bundle commit, is the evidence. | high |

**Per-new-firmware checklist** (when a new firmware breaks the trunk):
1. identity and key;
2. the sysent/sysentvec slot layout;
3. alternates for each miss, preferring trunk fixes;
4. a VAR fingerprint for every Sony-ABI function (new variant → adapter code + review);
5. proc/thread offsets above 0x500;
6. CFI tables, route census and callback sites (port plan §6.3, `docs/PS5_PORT_PLAN.md:547-584`);
7. Sony objects;
8. DIAG IDs (required like all others, §1b #3);
9. the console verification ladder.

---

## 10. Risks and unknowns
1. **Verification by wedge.** Accepted, on condition that a report survives for the next boot (§1b #2). On an unknown firmware, a binding that resolved cleanly but is wrong is caught by a test that may hang the console. Ordering by risk and the safe set reduce this but cannot remove it.
2. **ABI drift.** A changed Sony calling convention at the right address. Mitigation: VAR recipes fail closed, but only for the properties the fingerprint captures.
3. **Silent wrong matches** (E6). Mitigation: validators, all matching recipes must agree, mutation tests.
4. **Over-fitting.** Only two firmwares exist (§1 #9), so trunk recipes may share accidents of these two builds. Mitigation: a semantic justification per recipe.
5. **CFI route safety.** Admission is proven only on the device. Unreferenced-landing proofs rely on the whole-image reference scan being complete (data pointers included).
6. **Bulk kernel text read** from userland has never run. Data has unmapped holes. The in-blob read hang (R2) is unexplained, which is why scanning stays out of the blob.
7. **Cache-key stability.** The masked text digest is an inference (E14). If text differs per boot, the key falls back to version + build string.
8. **Effort.** About 300+ IDs of recipes, plus VAR adapters for each newly diverging Sony ABI.
9. **Report durability.** §1b #2 depends on an fsynced write surviving a kernel wedge or hard power-off on the PS5, which is unproven. If it does not hold, the report has to leave the console before each step (over the network, as the development ack channel does), or the guarantee is lost.
10. **Required diagnostics.** With no optional IDs, the Sony-only diagnostic objects must resolve on every firmware or nothing runs: dmem units and nodes, the PT pool, the domain tables. The DMEMWALK node layout is unproven even on 10.60 (`ps5_stage.c:423-436`). These are among the hardest items to keep resolving.
11. **13.60 console proof** waits for a tester (§1b #4). Until then 13.60 is resolved offline only.

## 11. Open questions
None block P0–P5; everything asked so far is answered in §1a and §1b. Remaining action items:
- Commit `AGENTS.md:23` (Main or its named committer, when enabled).
- P6 needs a 13.60 tester (the user is looking).

---

## 12. Implementation status (2026-12-03)

Contracts: `docs/PS5_FW_DISCOVERY_SPEC.md`. Rule: `AGENTS.md` "Kernel-image discovery". Nothing below has run on a console.

**Built**
- Registry: `ps5/fw/registry.json` (958 IDs, frozen golden 10.60 values extracted from baseline commit 62bc541a by
  `tools/ps5-fw-registry.py`, `tools/ps5-fw-extract-adapters.py`, `tools/ps5-fw-extract-loader-iface.py`), family
  ownership `ps5/fw/assignment.json` + `tools/ps5-fw-assign.py`.
- Engine: `ps5/fwscan/` (C11 library + CLI `tools/ps5-fwscan`); recipes `ps5/fw/recipes/*.json` (trunk + per-ID
  alternates); authoring aid `tools/ps5-fw-author.py`; gate `tools/ps5-fw-gate.py`.
- `discover.elf`: `ps5/fw/discover/` + `ps5/build_discover.py` (version-keyed cache, per-test result log with sync
  between tests).
- Wire table: `tools/ps5-fw-table-gen.py` → `core/target/ps5/ps5_fw_ids.h`; `ps5/fw/table/ps5_fw_table.h`, builder.
- Cutover: the PS5 core (`core/target/ps5/**`, `core/host/host_thread.c` via `lkl_target.h`), the loader (patches
  `standalone-9a-drop-dead-kdlsym.patch`, `standalone-9b-fw-table.patch`; no kernel data cave) and the interface module read
  every kernel fact from the table. `ps5_bound_table.h`, `tools/ps5-core-table-gen.py` and the M1 `PS5_CORE_STAGES=0`
  path are gone.

**Verification path today:** 10.60 is verified by exact equality with `ps5/fw/reference/10.60.json` (958/958 on the
host); any other firmware stays `discovered` until the verification suite (§7.3; launcher integration, P5) exists.

`tools/ps5-fw-gate.py` is strict by default: exit 0 means all selected images
passed, exit 1 means a scanner/structure/integrity failure (including a
SHA-256 mismatch), and exit 2 means only corpus images are unavailable. Host
image-backed tests skip missing corpus images by name, but fail on mismatched
image size or SHA-256; synthetic and source-contract tests still run.

**Offline/host results (executed)**
- Gate, 10.60: every ID resolved and equal to the working code's value (957/957 at last full gate). 13.60: all but two
  resolved — `loader.profile.soc_id` (supplied by the console at run time; the corpus has no 13.60 value) and
  `ps5.const.cpumode_pair_excluded` (13.60 selects the excluded CPU pair at run time; needs variant code, not a recipe).
- 1:1 host proof: the table-driven `ps5_tables_build` reproduces the pre-refactor filled state (143 imports, 188 kabi
  fields, 132 adapter bindings, 7 routes) built from 62bc541a; empty diff.
- Literal lint: baseline (1918 classified keys) and live source (~6.8k classified keys) with zero unlisted literals.
- `core_mm_host.py --ps5`: the same three refcount/replay failures as HEAD (pre-existing, not caused by the cutover).

**Review items (not decided by tooling)**
- Bare constants: ~250 ABI constants resolve as constants without an image use site; 19 Sony ones are marked `UNPROVEN:`.
- Positional/structural layouts: `p_emuldata`, `sv_minuser`, `sizeof(sysentvec)` (as the golden derivation).
- 13.60 CFI routes are deterministic candidates; several have data-pointer references (`data_refs`); safety is proven
  only on the console (ROUTE stage). 10.60 golden routes also carry data refs (core trap/upcall, iface ext_free/soupcall/sv_trap).
- Registry kind labels to tidy: `ps5.off.pt_ext_domain` (selector), `ps5.off.req_domain10` (bit),
  `ps5.off.nameidata.guard_tail_start` (fixture boundary).

**Only the console can prove**: bulk kernel-text reads and the page-table walk in discover.elf; fsync durability of the
per-test log across a wedge; the pipe-buffer bootstrap scratch and boot-keyed module locator; the 504 table handoff and
the interface module's embedded table; CFI route admission; everything on 13.60 (needs a tester).
