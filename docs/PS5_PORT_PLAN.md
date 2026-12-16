# PS5 port plan: in-kernel LKL on the PS5 (firmware 10.60)
> **Update 2026-12-15 (quartet layer removed).** Sections of this plan that describe the Linux "quartet" kernel layer, the 16 KiB projection granule, the MAP_SLOTS ABI and the quartet-shim VM tier are historical: the guest kernel is a stock 4 KiB-page kernel, the projection ABI is one 4 KiB frame per MAP, and every mapping of guest memory the core makes (user projection, RAMMAP windows, kernel aliases) goes through page tables the core owns (docs/PS5_OWNED_PAGE_TABLES.md, which also lists the Sony `pmap` call sites that remain and why; the design history is docs/history/PS5_QUARTET_DESIGN.md).

Status: **plan; the first bring-up slice is implemented offline (2026-11-19, `Implementation status` below), nothing has run on a console.** Outside that slice nothing here was built, loaded or run in a VM or on a console. Revision 2 (2026-11-14) against
`~/lkl-kernel` branch `kernel-lkl`. It incorporates the user's survey answers (`docs/PS5_RESEARCH_ANSWERS.md`, cited `RA §n`), the **complete** compatibility JSONs
(`~/ps5_kernel/ps5_compat_*.json`, 2026-11-13 17:01; §4.3),
the user's existing PS5 loader (`~/ps5_kernel/byepervisor-module-loader-public`, cited `LDR:<file>`), Main's decisions of
2026-11-14 and the user-approved order of work. Revision 1 (2026-11-13) was reviewed against the revised assessment
`artifacts/ps5-port-assessment.md`; its findings that still hold are kept in §11. Facts carry file:line, raw-offset or
JSON-key citations; inference is marked **[INFERENCE]**. `JI/JH/JO[id]` cite the user's compatibility JSONs as in the
assessment. Raw kernel offsets are image offsets of `kernel_1060.bin` (RA §0).

**Loader revision (2026-11-19).** The user replaced the combined carrier + runtime loader by a standalone tree
(`~/ps5_module_loader`, cited `SL:<file>:<line>`; pinned in `ps5/loader-patches/loader.lock.json`, built by
`ps5/build_module_loader.py`). Citations `LDR:` below refer to the OLD loader and stay as history; where a fact changed,
§3.1 states the `SL:` fact. What changed: no carrier ELF and no pre-resume allocation; blob path
`/data/module-loader/phase3_hello.blob`; `module_loader.elf` does its own post-resume bootstrap (scratch page, CFI
mappings, three allocations with retry, page journal); the host-ack protocol is gone (`SL:phase3_runtime1060.c:21-26`),
so our TCP 9634 channel is the default-off patch `standalone-10-ack-channel.patch`. Deployment and launch go through
`ps5/console.py loader-upload|loader-launch` (FTP 2121 + Payload Manager) under `ps5/loader_run.py`.

## Implementation status (2026-11-19, Ps5Core; evidence: host tests only, no console run)

| WP / slice | State | Where |
|---|---|---|
| B1 target selection, `target_id`, 4 KiB base alignment | **done** except `target_id` in the header (ABI stays 1: the PS5 blob is told apart by `header.align == 4096` + the container; the native loader refuses it) | `core/include/lkl_target.h`, `core.mk` (`LKL_TARGET`, `PS5_CORE_STAGES`), `build.py`/`private.py` pass-through, `tests/core_target_policy_host.py` |
| B1 PS5BLB1 packer for the core | **done** | `core/build/ps5_container.py`, `pack.py --ps5-container`, `tests/ps5_blob_pack_host.py` (validator port, loader C validator and the loader's option-A permission function) |
| B1 packer for the interface-test module | existed before (`ps5/build_iface_module.py`) | not touched |
| B2 raw table | partly: kimports/kabi values are generated from the typed bindings; the JSON schema v2 / `ps5-table-check --emit-bin` of 2.3 are **not** done (the controller-passed raw table is replaced by loader-passed bases + in-blob binding) | `tools/ps5-core-table-gen.py`, `core/target/ps5/ps5_bound_table.h`, `ps5_tables.c` |
| L1 entry shims 500/504 | **done** (hello M1 shims byte-equivalent to the user's proven blob; FINI op 3) | `core/target/ps5/entry_ps5.S` |
| L0 stage-0 self-copy | **deleted: loader option A chosen** (Main, 2026-11-19); C' fallback documented, not built | `docs/PS5_FIRST_CORE_RUN.md` |
| L1 controller (the calling process) | **console-proven**: ATTACH (ctl vector + syscall 210 route, DETACH op 15; first userland use died on `sy_thrcnt` 0, fixed, m3k PASS); **offline, console pending**: stage 5 CONTROL (the app attaches to a core the payload INIT'd), BIND (`process_exit` handler: DEAD + bounded HALT in the app's exit1), PREPARE (the kproc/host layer created in the plain payload, BOOT adopts it: user rule, no process is ever created in the app's context) | `ps5_stage.c`, `ps5_exit.{h,c}`, `core/entry/boot.c` (`lkl_core_prepare`), `docs/PS5_FIRST_CORE_RUN.md` "App-bound lifetime" |
| T teardown / S3b | **FINI done offline**: HALT (bounded) for a booted or dying core, the leaver wait (no kernel thread left in the image text), LIFECYCLE seal; stage 3's `KEEP` flag reproduces the kill case. the `process_exit` handler is built (BIND, `ps5_exit.c`; host-tested, console proof pending); `thread_dtor` and a core-owned BOOT/HALT kthread stay plan-only (needed with a controller process, P3) | `ps5_stage.c ps5_fini_main`, `host_thread.c` leavers, `ctl.c` `LKL_HALT_F_BOUND_BODY`; `docs/PS5_FIRST_CORE_RUN.md` "S3b" |
| A adapters | partly: 72 raw, 7 adapted (`kmem_malloc` 6-arg, `free_soname`, page blocks, `pmap_qenter/qremove` on 16 KiB groups, `pause_sbt`, `thread_unwind_safe`), 31 required imports bound to refusal thunks, none of them on the BOOT path | `ps5_adapt.c`, `ps5_tables.c` |
| P1/P2 BOOT | **ran on the console (2026-11-20): LKL 6.12 boots and halts in the PS5 kernel at 32 and 64 MiB, log readable, nothing left (`docs/PS5_FIRST_CORE_RUN.md`, "Console results")**; stage 3 as written: BOOT of a bare guest + HALT; 16 KiB stack guard, kthread pages in 16 KiB units, RAM wired at BOOT, headroom probe; real-kernel behaviour of every adapter is console-only | `ps5_stage.c`, `host_{mem,stack,thread}.c`, `lkl_target.h` |
| X1 mocks | partly: `tests/ps5_shim_host.c` (real `core/entry` + `vec_build` + log ring over a fake 10.60 kernel) | |
| M1 (16 KiB page model), M2, M3, V1-V3, S, E1, CFI | M1 is not needed for a bare BOOT (the adapters collapse the four frames of a group); M2/M3 (projector, 4 KiB protection) are Ps5Mem's; V1-V3, S, E1, CFI plan-only | - |
| Console runs | none; plan of the first runs: `docs/PS5_FIRST_CORE_RUN.md` | |

Loader contract confirmed with Ps5Loader (2026-11-19): container PS5BLB1 v1 unchanged, image 64 MiB at `C+0x1000`, init 500 / dispatch 504 (`dispatch(ctx, 2, td, uap)`),
errno in rax and values in `td+0x408/0x410`, loader-side success = errno 0 + `td_retval[0]==0x0301060a11`, every code leaf RX unless `-DPHASE3_SEGMENT_PERMISSIONS`, one init
per boot unless the loader's re-init (`-DPHASE3_REINIT`, module FINI = dispatch op 3, success = errno 0 + `td_retval[0]==0x0301060a1f`, then a full re-copy of the image).
The segment table of 2.2 is as built: header+keep RW, text+rodata RX, data+pristine+relocs RW, bss RW.

Fixed rulings:

- FreeBSD 14.4 and 11.4 builds stay as they are. The PS5 is a separate build selected at compile time; no runtime
  detection mixing the two.
- PS5 memory: request 16 KiB pages covering any needed range and apply 4 KiB protection from the core; the survey
  confirms per-4 KiB hardware protection by editing the four PTEs after `pmap_enter` (RA §2). Not an open risk.
- The user **already has a PS5 loader**; this plan builds none. Nothing in the user's loader has to change for the core (Main,
  2026-11-14); the `standalone-*.patch` files are default-off test tooling applied to a build copy, never to the user's tree.
  Loader option A (§3.4) is available as the default-off `standalone-30-segment-permissions.patch` (unproven on the console).
  Further default-off patches (details in `ps5/loader-patches/README.md`): `40-core-mode` (staged 504 call + ring read-out),
  `50-klog-capture` (bounded `/dev/klog` read, semantics unproven) and `60-reinit` (re-init on one boot: FINI = 504 op 3, drain, overwrite
  the pinned block, re-run; host-tested only). The first console interface run uses the reduced catalog
  (`ps5/iface/run1-exclusions.json`: the base case set; the remaining classes run in widening batches).
- 32-bit Wine is required; on the PS5 build only, the core may decode the `cd 80` bytes of a user `int $0x80` (RA §1).
- One LKL session per boot cycle is acceptable for early console runs; teardown triggered by the controller's
  `process_exit` is mandatory.
- Every PS5 test run reports each test's result to the host collector **before the next test starts** (§7.5).

---

## Active scope (user, 2026-11-19: the core port is authorized)

The user authorized the LKL core port on 2026-11-19 (before that, 2026-11-14, only the BSD interface test harness was). Work in this order: S3b kill/unload safety
(finalize leaves nothing running; what re-init needs), then P1/P2 (the BOOT adapters, the 16 KiB kernel-stack guard, pre-wiring and fail-not-sleep per
`docs/PS5_MEMORY_PRESSURE_NOTE.md`) until LKL boots in the PS5 kernel with its log readable. Memory rehosting WP-M1..M3 (the projector, 4 KiB protection, the
quartet mechanism of section 5) belongs to the memory owner (`Ps5Mem`); the split between the two owners is in `docs/PS5_FIRST_CORE_RUN.md`, "Ownership split".
Everything stays inside our core and blob: nothing in the user's loader changes (the CFI routes the core needs are installed by the blob at entry). Console
runs go through `ps5/loader_run.py` (Ps5Loader), commits through Loader9, the FreeBSD smoke stays green (HostOps).

The earlier harness-only work items (target-aware catalog and build, adapters, host proofs, the first console runs of the interface-test module) remain as listed below.

What the harness work consists of, taken from the sections below:

| Item | Content | Section |
|---|---|---|
| Target-aware catalog and build | `LKL_TARGET=ps5` for the interface-test module; per-target catalog; every result records test ID, build target, firmware, commit, container SHA-256 | §2.1, §7.1 |
| Functions under test | the PS5 adapters each test calls instead of the native function (§4.2), bound to the survey's addresses and offsets through the raw table | §2.3, §4 |
| Off-console proof | host unit tests per adapter; the stock 11.0 VM tier for behaviour Sony left unchanged (no PS5-semantics emulation layer) | §7.1, §7.2 |
| Getting the module onto the console | PS5BLB1 container for the test module, writable data (stage-0 C or C′), entry shims, test-driver attach through the handshake, a CFI route for the driver's syscall slot (DN7 row 1) | §2.2, §3.3, §6.3 |
| Console run | interface tests only, smallest steps first, per-test acknowledged reporting to the host collector, idle-baseline check, diagnostics off; categories in widening batches; includes the E27 trap-signal case | §1 S3a, §6.2, §7.5, §8 |
| FreeBSD-only tests | mapped to PS5 equivalents, not dropped | §7.3 |

Harness-only estimate **[INFERENCE]**: about **34–59 engineer-days** (B1 test-module part 2–3, B2 4–7, IT 5–8, X1 2–3, X2a 2–3,
adapters A 8–12, stage-0 2–8 depending on C′/C, L1 shims/attach/driver 4–7, B3 1–2, the DN7-row-1 route 2–3, console S3a 2–3);
blocked only by DN7 row 1 and the data-slide binding rule.

---

## 0. Summary

1. **Governing order (user-approved, §1):** target-aware BSD interface tests first → prove the adapters off the console
   (host unit tests per adapter, then the stock 11.0 VM tier) → on the console, smallest steps first: interface tests only, then
   kill/unload safety cases, then Linux P1–P5 mirroring K0–K6.
2. **Build:** `LKL_TARGET=ps5` builds `lkl-core-ps5.bin` (prod/test) and the self-contained interface-test module, each
   wrapped as a **PS5BLB1 v1** container that the user's loader accepts. No PS5 loader output. PS5 adapters live in
   `core/target/ps5/` inside the blob (the user's loader runs no code of ours besides the blob).
3. **Fitting the user's loader (§3):** it publishes the whole image read-execute at `C+0x1000` and calls a one-shot init
   (syscall 500) and a dispatch (504). The core adds: a **stage-0 self-copy** into a writable kernel allocation with its
   text re-published RX by direct leaf writes (decision C), a **4 KiB base alignment** on the PS5 target, two **entry
   shims** at the container's init/dispatch offsets, a reviewed **`ATTACH_CONTROLLER`** op that gives the LKL controller
   process (started by the harness, admitted through a pid handshake inside the runtime's single 504 call, §3.3) the
   core's control vector, and **`process_exit`-driven teardown**.
4. **Discovery (§6):** the complete compatibility JSONs give a verdict for 675 of 678 IDs (468 available as is, 179 adapter,
   28 absent-with-building-blocks, 3 name collisions without a record); with the survey, no pending ID and none of DN1–DN6
   remains open except runtime values. Two blocking items remain: **E27** (do non-page-fault user traps reach `sysentvec+0x30` sendsig?) and the new **DN7 CFI census** of
   every kernel→core callback site: its syscall-entry row must close before the console interface tests, its kthread/callout/eventhandler rows before the kill/unload safety step and P2.
5. **Effort (§9.3):** **86–142 engineer-days** bottom-up; loader option A would remove 5–8. Critical path ≈ 38–63 working
   days (§9.4). Most work packages **start now** with complete evidence (§9.5).

---

## 1. Governing sequence (user-approved, 2026-11-14)

| Step | Content | Gate to the next step |
|---|---|---|
| **S1. Target-aware interface tests** | The BSD interface test set (`kmod/lkl_ifacetest`, 678 IDs, catalog `kmod/lkl_ifacetest/iface_catalog.h`) runs per target. On the PS5 target each test calls the **PS5 adapter** (`core/target/ps5/`) instead of the native function; the survey (`docs/PS5_RESEARCH_ANSWERS.md`, the PS5 raw table) supplies each test's addresses and offsets; every result records **firmware version and build target** (plus commit and blob SHA). FreeBSD-only tests are mapped to PS5 equivalents (§7.3), not dropped. | host tier green for both targets |
| **S2. Stock 11.0 VM tier** | Stock FreeBSD 11.0-RELEASE (`__FreeBSD_version 1100122`, the PS5 base) runs the PS5-target adapters wherever Sony left 11.0 unchanged. | every 11.0-shaped adapter passes; Sony-specific adapters are covered by their host unit tests and go to the console |
| **S3a. Console: interface tests only** | The interface-test module (PS5BLB1, no Linux boot) loaded through the user's loader; idle-baseline check first; diagnostics off; per-test network report. Every class runs, in small risk-ordered batches through one session loop (no-callback first; callback IDs need the callback ELF knob); no approval gates. | results banked per test; console killable throughout |
| **S3b. Console: kill and unload safety** | Prove that a killed payload leaves nothing running: kthreads stopped, callouts drained, upcalls cleared, event handlers deregistered, vectors restored or released (§8). | every safety case passes |
| **S3c. Console: Linux P1–P5** | P1–P5 mirroring K0–K6 (§7.4). | per milestone |

Work packages and the critical path (§9) are ordered by this sequence.

---

## 2. Build structure

### 2.1 Selecting the target at compile time

| Item | FreeBSD target (unchanged) | PS5 target |
|---|---|---|
| make variable / macro | `LKL_TARGET=freebsd` (default) / `-DLKL_TARGET_FREEBSD=1` | `LKL_TARGET=ps5` / `-DLKL_TARGET_PS5=1` |
| target sources / include root | `core/target/freebsd/` | `core/target/ps5/` (adapters, stage-0, entry shims, teardown) |
| Linux config | defconfig + `config/lkl-systemd.config` (`core/build/kernel.py:111-140`) | plus `config/lkl-ps5.config` (`CONFIG_LKL_EXT_USER_QUARTET=y`, §5) |
| outputs | `build/core[-V][-test]/lkl-core.bin` | `build/core-ps5[-V][-test]/lkl-core-ps5.bin` and its container `lkl-core-ps5.blob` (PS5BLB1 v1) |
| interface-test module | `kmod/lkl_ifacetest` → `lkl_ifacetest.ko` | `build/ifacetest-ps5[-V]/lkl-ifacetest-ps5.blob` (PS5BLB1 v1, freestanding PIC: test cases + PS5 adapters + stage-0 + shims, no Linux) |
| loader | `kmod/lkl_loader/lkl_loader.ko` | **none** (user's standalone `module_loader.elf`) |
| deployment name | `/boot/modules/lkl-core.bin` | the user's loader reads one fixed path, `/data/module-loader/phase3_hello.blob` (`SL:include/phase3_module1060.h:19-21`, `PHASE3_BLOB_PATH`, overridable at compile time); `ps5/console.py loader-upload` copies the chosen container there over FTP 2121 and verifies it |

Rules: `core/include/lkl_target.h` is the single target selection point and defines `LKL_TARGET_ID`. Portable core
directories do not test target identity (`LKL_TARGET_PS5`, `LKL_TARGET_FREEBSD`, `LKL_TARGET_ID`, `__PROSPERO__`,
`PS5`) in preprocessor conditions or at runtime. They may use feature constants from `lkl_target.h`, including in
preprocessor conditions when the disabled feature must compile out code or state. Target implementations stay in
`core/target/<t>/`; Linux-side code uses Kconfig
whole-file objects; native `#if __FreeBSD_version` stays in `kmod/lkl_loader`; mocks add `MOCK_110` and `MOCK_PS5`. The
blob header carries a compile-time `target_id` (header `reserved0`, `LKL_CORE_ABI_VERSION` 1→2) and the tables carry
`target_id` + `target_schema` instead of `target_major`/`target_flags`; INIT and the native loader **validate** equality,
nothing branches on it; `LKL_KABI_T_PS5` (`core/include/lkl_kabi.h:164`) is deleted.

### 2.2 The PS5BLB1 packer

`core/build/pack.py` gains a PS5 output step that wraps the packed LKL image in the user's container format
(`LDR:README.md` "Blob v1 disk contract", `LDR:build_phase3_blob.py`):

- 128-byte header `<8sHHIQQQQIIQQQQQ32s>`: magic `PS5BLB1\0`, format 1, ABI 1, header 128, `file_size` = file length,
  `image_size` = LKL `total_size`, `required_caps` 0, `firmware_mask` 1 (regular retail 10.60), `segment_count`,
  `syscall_count` 2, table offsets, `init_offset`, `fini_offset` 0, `dispatch_offset`, digest =
  `SHA256(file[0:96] || 32 zero bytes || file[128:])`.
- Segments (44 bytes each): the LKL image as laid out today (`core/include/lkl_core_abi.h:36-49`), split at 4 KiB leaves into
  the permissions the core will need **after** stage-0 (header page RW, text+rodata RX, data/pristine/reloc RW-or-R, bss RW),
  each with `R` set and no W+X (the loader's validator rules, `LDR:phase3_module1060.c:186-198`). The stock loader ignores W
  and publishes RX everywhere; with the default-off option A patch the segment permissions are what the loader publishes (chosen 2026-11-19).
- Syscall records: exactly `[500, 0, 0, INIT 1, op 1]`, `[504, 0, 0, DISPATCH 2, op 2]` (`LDR:build_phase3_blob.py:28-30`).
- `init_offset`/`dispatch_offset` point at the PS5 entry shims (§3.3) in the text segment.
- `tests/ps5_blob_pack_host.py` checks the container against a Python port of the loader's validator rules (all error
  codes -1…-11 of `LDR:README.md` "Validator and loader APIs").

### 2.3 Contracts, tables, checker, inventory

- **kimports** stays one wire struct; on the PS5 target the struct is filled **inside the blob** by
  `core/target/ps5/ps5_tables.c` from a raw-address table the controller passes at INIT. Raw table = per-function and
  per-variable addresses computed in user space by the controller as kernel base + raw offset (text and data slides bound
  separately, RA §0) — the same way the user's loader resolves symbols (`LDR:kdlsym.c`: `KERNEL_ADDRESS_TEXT_BASE` + static
  10.60 offsets). `LKL_KIMPORTS_VERSION` 4→5 for the new shared entries (FPU image accessor, eventhandler register/deregister,
  4 KiB PTE edit + `pmap_invalidate_4k`).
- **kabi**: one struct + per-target lists; `LKL_KABI_VERSION` 10→11 (adds `PDROP`, `SV_MINUSER_SIZE`, `PCB_FULL_IRET_OFF` if
  needed). PS5 values from RA §3–§8.
- **Raw table** `ps5/tables/ps5-10.60.json`: schema v2 with per-value provenance (`RA §n` / research file, raw offset,
  text-or-data base) and `firmware_id 0x10600006`; `tools/ps5-table-check.py --target ps5` checks it, `--emit-bin` produces
  what the controller passes at INIT. Values come from `docs/PS5_RESEARCH_ANSWERS.md` now, not from a future dump reading.
- **`tools/ps5-compat-join.py`** joins the compatibility JSONs + research answers + inventory into
  `artifacts/ps5/interface-ledger.json` (category, adapter, WP, test selector, coverage tier per ID).
- **`tools/bsd-iface-inventory.py --target ps5`** emits the PS5 inventory and `kmod/lkl_ifacetest/iface_catalog_ps5.h`.

---

## 3. The user's PS5 loader and how the core fits it

### 3.1 What the loader provides (source: `~/ps5_module_loader`, standalone, retail 10.60 only; the 2026-11-14 text below describes the old carrier loader where marked)

| Aspect | Fact |
|---|---|
| Stages | **No carrier** (`SL:README.md` "What changed"). The separate hypervisor-defeat payload and rest/resume come first (unchanged, the user's). `module_loader.elf` then, in a fresh post-resume process: validates profile and stock sysents (`SL:phase3_runtime1060.c:203-261`), validates the blob, makes a 16 KiB pipe buffer its executable scratch page and the CFI thunk/landing pages writable+executable, runs the all-core TLB/instruction sync routines (`0x8e2ef0`, `0x8e3140`) through the stock temporary CFI thunk before first execution (`SL:loader_bootstrap1060.inc:142-253`), allocates code = `round_up(0x1000 + image_size, 0x1000)`, state (journal) and clone 64 KiB with kernel `malloc(M_WAITOK|M_ZERO)` (retry up to 4× per block when the block is large-page mapped, `SL:loader_bootstrap1060.inc:459-505,634-641`), journals every code leaf and installs as before: ≤4 KiB chunks with read-back, leaf-table write, sync, re-walk (`SL:phase3_runtime1060.c:414-535`). |
| Container | PS5BLB1 v1 at the fixed path above; header/segments/syscall records as in §2.2; digest checked; firmware mask 1 only (`LDR:README.md` "Blob v1 disk contract"). |
| Placement | Router page at `C` (init router `+0`, hello router `+0x200`), image at **`I = C+0x1000`**; `C` comes from kernel malloc, so `I` is not guaranteed 16 KiB-aligned (`LDR:README.md` §4 table; R:H Q35). |
| Permissions | **Every code-block leaf (router page + whole image) ends RX** — W, NX and XOTEXT cleared (`LDR:hv_1060.c:713`); state and clone blocks RW+NX. Segment W is validated but not applied. |
| Entry | Syscall 500, one shot: `int init(module_context_v1 *ctx, 0, 0)`; then 504: `int dispatch(module_context_v1 *ctx, u32 op = 2, struct thread *td, void *uap)`; errno in EAX, user value in `td+0x408`. `module_context_v1 = {u32 abi 1, u32 size 40, u64 generation, u64 module_base, u64 image_size, u64 allowed_operations}` (`LDR:include/phase3_module1060.h`). |
| Routing | The private 500/504 `sy_call` points at a kernel-text CFI thunk whose 32-byte int3 landing is rewritten to jump to the router; four framework-exclusive thunk/landing pairs (`LDR:firmware_profile1060.c` `cfi_pairs`). Only the runtime process is attached (private copy of its 734-entry table); the global table is untouched. |
| Kernel base / symbols | In the runtime's user process only: PS5 payload SDK (`kernel_get_fw_version`, `KERNEL_ADDRESS_TEXT_BASE`, `kernel_copyin/out`) + static per-firmware offsets (`LDR:kdlsym.c`); DMAP base set at runtime. **Nothing about kernel addresses reaches the blob.** |
| Lifecycle | One attached process; normal exit restores its original vector and releases the attachment. No finalizer, no unload (Phase 4 absent); retained blocks pinned. A second run finds the locator and refuses unless the module is still PREPARED with zero init/hello calls (`SL:phase3_runtime1060.c:541-553`) → **one init per boot** (the user's hypervisor payload + rest/resume are needed again for the next one). A kill skips vector restoration and leaves the attachment counted (R:H Q36). |

### 3.2 Conflicts with the core

| Core need (today) | Conflict |
|---|---|
| Header writes (`relocated_base`, `boot_copyin`), first-entry relocation, `lkl_keep`, `.data`/`.bss`, RESET re-copy (`core/entry/entry.S:39-80`, `core/entry/reset.c:18-31`) | image is RX → first write faults |
| Base 16 KiB-aligned (`core/entry/entry.S:45`) | `I = C+0x1000` |
| Entry `lkl_ctl_entry(td, {op, arg})` on slot 210 / `lkl_blob_ctl` | loader calls init/dispatch with its context on 500/504 |
| Controller is the process holding the control vector | only the runtime process is attached; `exec` resets `p_sysent` (RA §3) |
| Teardown on HALT/unload (`core/entry/ctl.c` LIFECYCLE) | nothing calls the core when the payload is killed; nothing is ever freed |
| Kernel→core callbacks beyond 504 | only the loader's two routes are known CFI-valid (§6.3) |

### 3.3 Core-side adaptation (Main's decisions; nothing in the user's loader changes)

1. **Stage-0 self-copy (decision C, must-fix 1). [Superseded 2026-11-19: Main chose loader option A (3.4); stage-0 is not built, variant C' below is the written-down fallback.]** `core/target/ps5/stage0.S` + `stage0.c` (position-independent,
   read-only data only, runs from the RX image). On the first dispatch (before any write to the image):
   1. allocate a writable kernel block of `total_size` with `kmem_malloc(arena, size, M_WAITOK|M_ZERO, 0, ~0, 6)`
      (`0x52a940`, RA §2; kernel malloc memory is NX), aligned to 4 KiB (16 KiB preferred);
   2. copy `image_size` bytes, zero to `total_size`, apply the R_X86_64_RELATIVE table **against the new base**;
   3. publish the text+rodata leaves of the copy RX (clear W and NX on their PTEs, located with the RA §2 selector formula
      or by walking `kernel_pmap+0x20`), then all-core TLB and instruction sync with the same entry points the loader uses
      (`0x8e2ef0`, `0x8e3140`); re-walk and verify every leaf, exactly like `LDR:phase3_runtime1060.c:107-125`;
   4. record the copy's base where the RX original can read it: a dedicated 4 KiB **forward page** of the original image
      whose leaf stage-0 itself flips to RW+NX with the same leaf-write + sync sequence (the loader's context struct is not
      used: the routers validate it, `LDR:README.md` §6);
   5. from then on the RX original only forwards: its two entry shims load the copy's base from the forward page and
      tail-jump into the copy.
   Variant **C′** (cheaper, 2–3 d, for Main/user to choose): flip the original image's own header/data/bss leaves to RW+NX
   in place with the same mechanism and skip the copy. It is valid only if the loader never re-verifies the code leaves
   after publication in our flow (install → attach → exit). Checked against the standalone loader: its resume path
   (`SL:phase3_runtime1060.c:541-546`) re-verifies only the router page (page 0) and the CFI landings
   (`verify_router_permissions`, `SL:loader_runtime_support1060.inc:299-326`), never the other code leaves, and our
   one-session-per-boot flow does not use resume; the install-time re-walk (`SL:phase3_runtime1060.c:93-113`) finishes
   before attach. No other re-walk exists in the tree.
   The old RX image stays pinned (the loader never frees it). Cost 5–8 days (§9.3). **Loader option A** (§3.4) removes
   stage-0 entirely.
2. **4 KiB base alignment** on the PS5 target: `BLOB_ALIGN_MASK` comes from `lkl_target_const.h` (4095 on PS5, 16383 on
   freebsd) for both the original and the copy; LKL RAM blocks are allocated separately and stay 16 KiB (§5).
3. **Entry shims** (`core/target/ps5/entry_ps5.S`):
   - `ps5_init(ctx, 0, 0)`: validate `ctx->abi_version == 1 && ctx->size >= 40`, remember `module_base`/`image_size`, run
     stage-0, return 0 or an errno. No LKL INIT here (INIT needs the controller's tables).
   - `ps5_dispatch(ctx, op, td, uap)`: `op` must be 2; forward to the copy's `lkl_ctl_entry(td, uap)`. `uap` holds the
     fetched register arguments `{op, arg}` even though the records declare zero arguments **[INFERENCE from RA §3: the
     fetcher always copies the six register slots; host-tested; verified on the first S3a run]**. Results go to `td+0x408`.
4. **`LKL_CTL_ATTACH_CONTROLLER` (decision 3, reviewed change).** The unmodified runtime makes exactly two calls: 500
   (init) and one 504 "hello" with no arguments, and it checks that 504 returns 0 with `td_retval[0] == 0x0301060a11`
   (`LDR:README.md` §6 and "Debugging by failure boundary"). The core therefore performs the attach **inside that single 504
   call** and then returns exactly that value:
   - The controller (or the S3a test driver) is started first by the harness, writes its pid to a handshake file
     (`/data/lkl/controller.pid`) and blocks reading a pipe; then the runtime is started.
   - In the 504 call the core reads the handshake file (`kern_openat`/`kern_preadv` in the runtime's context), looks the pid
     up by PID hash (no list walk), and admits it only if: it has never carried a core vector, its `p_comm` is the expected
     driver name, its credentials equal the runtime's, and it is blocked in the handshake read. This is the "process the core
     attaches itself" rule; any other process is refused.
   - Attach: clone that process's actual vector (0x120 bytes) and full table, set slot 210's `sy_call` to a CFI-valid route
     into `lkl_ctl_entry` (DN7 row 1), `sy_narg` 2, `sy_thrcnt` 1 (static), rebase `+8` and `+0x108`, copy stock `nosys` (entry
     699) into the fork-family slots so the attached process cannot fork natively (fork inherits `p_sysent`, RA §3), publish
     `proc+0xa00`, register the process for teardown, and wake it through the handshake.
   - If the user later accepts a runtime change, the pid can instead come in the 504 call and admission can require "direct
     child of the runtime".
   The runtime then exits normally (the loader restores its own vector). The controller runs every further control op through
   slot 210.
5. **Teardown on payload exit (must-fix 2, mandatory).** `core/target/ps5/lifecycle_ps5.c` registers, at INIT, a
   `process_exit` handler and a `thread_dtor` handler through `0x759080(list, name, func, metadata, arg, priority)` (RA §4).
   On exit of the controller (or the runtime before attach) the handler moves the core to DEAD/HALTING without blocking
   inside `exit1`: it marks DEAD (no new entries), wakes all core sleepers, and hands the bounded teardown (stop kthreads,
   `callout_stop_safe(..., drain)`, clear socket upcalls under their sockbuf locks, release or restore endpoint vectors,
   deregister handlers) to the core's own kthread; endpoints are terminated through the existing reaper path. The
   `thread_dtor` handler frees and NULLs the core-owned `td+0x518` emuldata of a reaped core thread that missed explicit
   teardown. Blob memory is never freed (pinned), so a late callback still finds valid code.
6. **One session per boot cycle** (decision 4): the controller and harness refuse a second INIT in the same boot; each
   console step is a fresh boot + the user's hypervisor-defeat payload + rest/resume + `module_loader.elf`.

### 3.4 Loader options available to the user (not required)

| Option | Change in the user's loader | Effect on the core |
|---|---|---|
| A (recommended if the user wants it) | Publish each leaf from its segment permissions (W → RW+NX, X → RX, R → R+NX) instead of RX for all (old: `LDR:hv_1060.c:713`; standalone: the journal's per-page `final`, `SL:loader_bootstrap1060.inc:570-573`). Available as default-off `ps5/loader-patches/standalone-30-segment-permissions.patch` (`-DPHASE3_SEGMENT_PERMISSIONS`): 3 hunks, host-tested pure function, NOT run on the console | stage-0 deleted (saves 5–8 d); the header and data segments are writable in place |
| B | Keep W on the image (RWX) | stage-0 deleted; gives up the loader's W^X rule |
| — | Image at `C+0x4000` | 4 KiB alignment change unnecessary |
| — | Re-attach/re-init after a detach or kill (Phase 4) | still excluded; re-init on ONE boot (finalize and reload a module) is the separate default-off `standalone-60-reinit.patch` |

---

## 4. Adapter layer (`core/target/ps5/`, inside the PS5 blob)

### 4.1 Shapes

R symbol remap (raw table value only) · G signature shim (keeps the kimports signature over a different Sony ABI) · F
flag/constant (kabi value; never translated twice) · O offset/size/width (kabi) · A accessor (loader-neutral function returning
the location of a differently represented object) · T core target hook (`lkl_target_*()` where the core's own code shape
differs) · S semantic shim (bounds, locks, lifetime) · C callback convention (kernel calls the core; needs a CFI route, §6.3).

### 4.2 Concrete adapters from the survey

| Adapter | Shape | Sony fact (RA) | Core today | WP |
|---|---|---|---|---|
| `PCATCH` 0x1000, `PDROP` 0x2000 | F | RA §5 | callers pass `k_PCATCH` (`core/host/host_wait.c:407`, `core/proc/proc_spawn.c:542`, `core/vec/vec_dispatch.c:684`); no `PDROP` use today | A, X |
| Mutex lock-word pointer | R+O+S | `struct mtx` 0x20, word +0x18, unowned 4, destroyed 6; functions take the word (RA §5) | already passes `(char *)mtx + kabi.mtx_mtx_lock` (`core/include/lkl_kimports.h:82-84`) → table values; audit that no core path treats zeroed memory as unlocked; spin lock/unlock are separate entries | A |
| SX | R+O | unlocked 1, destroyed 6; entries RA §5; no `_sx_assert` code → none compiled on PS5 | imports `sx_*` | A |
| `kmem_malloc` 6 args, `kmem_free` | G | `0x52a940(arena, size, flags, low, high, memattr)` = FreeBSD 12's `kmem_alloc_attr` with an arena in front; ordinary call `(*0x1ac2b60, n, flags, 0, ~0, 6)`; `kmem_free` `0x52b3b0(arena, va, size)` (RA §2, research README item 10) | 11-form 3 args (`lkl_kimports.h:70`) | A |
| `kva_alloc/free` | R+S | round to 0x4000 (RA §2) | 4 KiB math in `host_mem.c` | A, M1 |
| Page blocks | G+S | `vm_page_alloc_contig` 9 args with `obj=NULL`; **never sleeps** (no NOWAIT bit); free = `vm_page_unwire(m,0xff)` + `vm_page_free` (RA §2) | ladder in native loader (`kmod/lkl_loader/lkl_tables.c:71-200`) | A, M1 |
| `pmap_enter`/`remove`/`protect` | S | whole 16 KiB groups only; overrun on unaligned end (RA §2) | 4 KiB ops (`core/mm/mm_proj.c:186-250`) | M2, M3 |
| 4 KiB PTE edit + flush | T+A | selector formula / `pmap+0x20` walk; `pmap_invalidate_4k` `0x8e2a40` (RA §2) | none | M3 |
| `thread_alloc` 1 arg | R | `0xb88bb0(pages)` | import already `(int pages)` (`lkl_kimports.h:160`) | A |
| `kern_thr_alloc(p,pages,&td)` | G | no such entry; `thread_create` `0x477a30(td, rtp, initialize, thunk, name)`: checks `proc+0xb40` against the limit, allocates via `0xb88c20`, calls `initialize(newtd, thunk)` after a **CFI range check (must be a kernel-text function)**, links; `name` is a 32-byte buffer copied to `td_name` (`td+0x294`) or NULL (RA §4, research README item 15) | `proc_thread.c:46` | A, V2: preferred route is `thread_alloc` + core-side setup + link (no callback); `thread_create` only with a kernel-text landing (DN7 row 10) |
| `fork1` + 0x30-byte request | O+S | `0xcabc10`, no `fr_flags2`, `RFSTOPPED` 0x20000 (RA §4) | `fork_req` kabi incl. `fr_flags2` | V2 |
| `kproc_create`, `kproc_kthread_add` | R+C | RA §4 | imports | A, DN7 |
| `fget` | G | `0x749750(td, fd, out, mode)`; `fdrop` `0x749240` (RA §8) | `(td, fd, rights, fpp)` | A |
| `kern_ioctl`, `EBUSY`, `td_realucred` | R | one-to-one (RA §1, §8) | — | A |
| `kern_fsync` | R | ignores `full` (RA §8) | core passes `fullsync` | A (documented) |
| Sockets | G+R | socket/listen/shutdown only as `(td, args*)` syscall bodies (adapter packs the record, reads the fd at `td+0x408`); setsockopt/getsockopt through the option engines `0x532790`/`0x533780` with a kernel-segment option record; `kern_accept` 6 args. **Send/receive need no adapter:** socket-level `sosend` `0x530ac0` and `soreceive` `0x532430` accept kernel buffers (`kimports.soreceive` one_to_one with proven UIO_SYSSPACE copying in the complete JSON; R:G Q32); only the `kern_sendit`/`kern_recvit` wrappers are user-only. The core already receives through `soreceive`; its send path calls `sosend` directly with a kernel uio on a held socket instead of `kern_sendit` (RA §8) | `kern_*` imports (`lkl_kimports.h:203-233`) | A |
| Socket upcalls | S+C | no setter: set `so+0x190/+0x198` and OR 0x20 at `so+0x178` **last** under the receive mutex word `so+0xf0`; clear with `0x534cc0(so,1)` under the same lock; invoked `fn(so,arg,1)` at `0x924555` (RA §8) | `soupcall_set/clear`, `solisten_upcall_set` imports | A, DN7 |
| `sigaction` | G | user pointers only, no kernel route (RA §6). **Adapter: scratch page** — map one user page into the stopped endpoint's vmspace outside the Linux range (core owns that vmspace), write the 0x20-byte action there, call `0x583680(td, uap)` with user pointers into it, unmap. Fallback if rejected in review: re-implement the inlined update under `proc+0x148` then `sigacts+0xcc0` (RA §6) | `proc_start.c:50` | V3 |
| Signals | R+O | `tdsignal` `0x5877a0`, `tdksignal`, `pksignal(p,sig,NULL)`; mask `td+0x3b0`; `proc+0x148` held (RA §6) | `tdsignal` | V3 |
| FPU image | A | accessor `0xa505f0(td)` (inline after PCB, `pcb+0x1c0`); `fpusetregs` `0x74d0a0` 4 args; sanitize MXCSR/header (RA §6) | dereferences `pcb_save` pointer (`core/proc/proc_xstate.c:62`) | V3 |
| Full-iret bit | O | `pcb = *(td+0x3f8)`, flags `pcb+0x100`, bit 0 (RA §6–§7) | kabi `PCB_FULL_IRET` + `pcb_flags` | V1, S |
| `td_emuldata` | O+S | `td+0x518`, not zeroed by fork, never freed by the base kernel; `p_emuldata` `proc+0xbb8` (RA §4) | core already NULLs it on its own exit paths (`core/proc/proc_exit.c:72`, `proc_thread.c:177`) → add `thread_dtor` backstop at reap | V2, T |
| `thread_dtor` at reap | C | runs at reap, `(arg, td)` (RA §4) | none | T, DN7 |
| Syscall arg fetch | T | `0x42ce70(td, sa)`, record 0x58, no `original_code` (RA §3) | one-argument fetch writing `td+td_sa` (`core/vec/vec_syscall.c:41-79`) | V1 |
| Private sysentvec | T+S | copy 0x120 + whole table; rebase `+8` and `+0x108`; fields `+0x30` sendsig, `+0xa8` retval, `+0xb0` fetch, `+0xe8` detach, `+0xf0` trap (#PF only), flags `+0xa0` 32-bit; sysent 48 bytes, `sy_thrcnt` +0x2c (RA §3) | kabi offsets (`lkl_kabi.h:62-64`) | V1 |
| Fork inheritance of private vectors | S | `fork1` copies `proc+0xa00` to every child; exec resets it (RA §3) | Linux vector is shared and counted (`core/entry/boot.c:541`) | V1/V2: (1) core-owned vectors carry stock `nosys` in the fork-family slots, so attached processes cannot fork natively; (2) count references through the `process_exit` handler (decrement when an exiting process's `proc+0xa00` is a core vector); (3) the `+0xe0` first-thread hook as a detector only if DN7 permits |
| Trapframe 0x110 | O | RA §3 | kabi sizes/offsets; `fault.c:69` bounds 512 | V1 |
| Names | O | `MAXCOMLEN` 31, `p_comm` `proc+0x5dc`, `td_name` `td+0x294` (RA §4) | kabi | V2 |
| Unwind-safety thunk | G | counters `td+0x47c/0x13c/0x138/0x480` (RA §4) | optional import NULL | A |
| LDT store | S | `0x4b9620(td,start,num,descs)` no locking/checks → core validates, holds `dt_lock` `0x3a1c2f0` (sleep mutex) around allocator `0x4b9390(p,0)` + store; `max_ldt_segment` 1024 live (RA §7) | `ldt_set` thunk contract (`lkl_tables.c:223-245`) | S |
| `int $0x80` | T | #GP err 0x402, RIP at `cd 80` → serve the i386 call, then **RIP += 2** (RA §6–§7); route depends on E27 | stub identity via `ia32_syscall` (`core/vec/vec_syscall.c:33-40`) | S |
| `_ucodesel` | F | constant 0x43 (RA §7) | kabi `UCODESEL` | A |
| Entropy | R+S | `arc4rand` `0x995550` thread context only (RA §5) | `host_ops.c:37-45` boot seed in thread context | A |
| Clock | S | `CLOCK_MONOTONIC` = uptime + offset; `hz` 1000 (image) (RA §5) | `kern_clock_gettime` | A |
| Spin locks | S | panic at 60M contended iterations (RA §5) | no core spin on kernel spin locks; thread lock held only briefly (`sched_add` path) | audit |

### 4.3 Category status: re-join against the complete compatibility JSONs

The user's completed files are `~/ps5_kernel/ps5_compat_{import_symbols,kabi_inline_hooks,other_cases}.json` (SHA-256
`867d0f81…270`, `f66f75f5…74d`, `30bbdedf…c1c`; 2026-11-13 16:46–17:01). The copies in `~/lkl-freebsd` are still the
assessment snapshot (SHA-256 `caf9ac18…`, `01abee59…`, `49480c03…`, 13:05) and should be replaced by Main/user. Join against
`artifacts/bsd-interface-inventory.json` `.entries` (678 IDs): **675 records match, 0 stale, 3 without a record** (`loader.max`,
`loader.socket`, `symbol.version`: the name collisions with no production site). Verdicts: **468 `one_to_one`, 179
`present_different`, 28 `doesnt_have_with_building_blocks`, 0 null.**

| Inventory category | a: one_to_one | b: present_different | x: absent, building blocks | no record | Total |
|---|---:|---:|---:|---:|---:|
| hook | 3 | 8 | 2 | 0 | 13 |
| inline | 79 | 10 | 5 | 0 | 94 |
| kabi_constant | 22 | 2 | 1 | 0 | 25 |
| kabi_offset | 79 | 41 | 6 | 0 | 126 |
| kabi_size | 13 | 3 | 0 | 0 | 16 |
| kimports | 69 | 44 | 3 | 0 | 116 |
| loader | 185 | 68 | 10 | 2 | 265 |
| symbol | 18 | 3 | 1 | 1 | 23 |
| **All** | **468** | **179** | **28** | **3** | **678** |

Movement against the snapshot the assessment used (650 matched / 24 null / 28 no record): of the 24 nulls, 8 → a, 4 → b,
12 → x; of the 28 no-record IDs, 15 → a, 5 → b, 5 → x, 3 stay without a record; 9 b → a (`kern_preadv`, `kern_pwritev`,
`kproc_create`, `kproc_kthread_add`, `vmspace_exec`, `vm_object_t`, `hook.kimports.cpu_fork_kthread_handler.fn` and two loader
aliases), 5 a → b (`fpusetregs`, `kern_fsync` and aliases, `loader.__mtx_unlock_sleep`), 2 a → x and 9 b → x (socket upcall
setters and hooks, `M_EXEC`/`malloc_exec`, `_ucodesel`, `_sx_assert`/`SA_XLOCKED`). Nine records carry a `rejected_verdict`
(an earlier verdict replaced by the final one).

**x — absent, built from building blocks (28)**, each covered by an adapter in §4.2 or §3: socket upcall setters
(`kimports/loader.soupcall_set`, `…solisten_upcall_set`, both hooks); `ia32_syscall` (`int $0x80` decode, RIP += 2);
`fr_flags2`, `syscall_args.original_code`, `sv_onexec/onexit/ontdexit` (optional ABSENT / event handlers); `p_handler` (no write);
`M_EXEC` ×2 and `malloc_exec` (stage-0); `_ucodesel` (0x43); `i386_ldt_args` ×4 (direct store under `dt_lock`); syscall-helper
facility ×5 (private vectors); `_sx_assert`/`SA_XLOCKED` (compiled out on PS5).

**b clusters** (179) keep revision 1's grouping (vector, lifecycle, signals/FPU, locks/sleep/time, memory, files/sockets,
entry assembly, native-loader-only, test-only types), now with the Sony values of §4.2. The native-loader-only IDs map to the
user's loader stages and are tested as placement cases (§7.3). The usercopy gate (`copyin/copyout/copyinstr` and aliases)
stays b: qualify owned process states, host-test the adapter, observe on S3a.

**a (468)** still needs raw-table binding with provenance and the S1/S2/S3a runs; "available as is" is a statement about the
interface boundary, not a console result.

---

## 5. Memory rehosting (WP-M1, M2, M3)

### 5.1 Why the PS5 build needs the quartet mechanism

`pmap_enter` maps one 16 KiB descriptor as four 4 KiB PTEs at `va & ~0x3fff`; `pmap_protect`/`pmap_remove` work in whole
16 KiB groups (RA §2). One native user mapping therefore covers a 16 KiB-aligned VA granule whose four Linux slots must be
backed by one physically contiguous 16 KiB owner: the usermode quartet invariant (`IMPLEMENTATION_PLAN.md:126-150`;
`ps5/history/README-lab-notebook.md:2420-2428`). The current core projects independent 4 KiB entries and accepts only a
4 KiB granule (`kernel/arch/lkl/kernel/ext_user/mm_projection.inc:387-394`; `core/mm/mm_proj.c:144-220`). AGENTS.md:18 and
plan §2.2/Q14 ("quartets are removed") describe the FreeBSD targets; their owner scopes that text (O2). Old and new trees pin
the same Linux upstream `d0f76a77e8c2`.

**Protection (resolved).** The core maps each owner granule with `pmap_enter` and then sets each slot's hardware PTE itself
(clear RW, set NX, or clear V for a hole), flushing each changed PTE with `pmap_invalidate_4k` (RA §2). DN1/DN2 of revision 1
are closed. The union-permission stage of revision 1 survives only as an internal implementation step, not as a delivered
behaviour.

### 5.2 Old → new mapping

Old paths are in `~/lkl-freebsd` (HEAD `68368396e`); new paths in `~/lkl-kernel`. "New file" names are proposals.

| Old file:function:lines | Role | Destination in the PS5 build |
|---|---|---|
| `kernel/mm/memory.c:lkl_ext_user_alloc_anon_group`, `_anon_group_vma`, `_rebuild_anon_group` :3459-3512 | order-2 anonymous allocation split into four base folios; rebuild partially populated groups | `kernel/mm/lkl_quartet.c` (new, `obj-$(CONFIG_LKL_EXT_USER_QUARTET)`); hook in `do_anonymous_page` as the old `memory.c:5283,5297` call sites |
| `memory.c:lkl_ext_user_alloc_anon_quartet` :5105-5137; `lkl_ext_user_fault_block` :6051-6135 (callers :5283, :6819, :6857) | populate four folios from one order-2 block; prepare an owner before private-anon/private-file fault installation | `lkl_quartet.c`; called from the current `lkl_kernel_page_fault` (`kernel/arch/lkl/kernel/ext_user/mm_fault.inc:160-294`) before `lkl_kernel_project_page`, and from the anonymous/file fault hook sites |
| `memory.c:__lkl_ext_user_rehome_block` :5538-5971 (+ `_rehome_block` :5973, `_rehome_range` :5984-6040, `_noretry` :6042-6045) | the COW/backing replacement transaction: scan four PTEs, reject DMA/unsafe shared, invalidate native first, pin sources, copy/zero-fill, recheck under PTL, commit four PTEs (permission/dirty/young, rmap), drop sources after commit, revoke on failure | `lkl_quartet.c` unchanged in logic; "invalidate native first" calls the current synchronous notifier revoke (`mm_pte_notifier.inc:69-108`) for the whole 16 KiB granule instead of the supervisor flush |
| `memory.c:lkl_ext_user_log_rehome_failure`, `_count_pinned_rehome` :5483-5527 | refusal diagnostics | counters only (snapshot group), **no printk** in fault paths (AGENTS.md:33) |
| `kernel/arch/lkl/kernel/ext_user/mm_blocks.inc` :7-78 (key/find/visible, slot predicates) | per-mm 16 KiB owner index and slot state | `kernel/arch/lkl/kernel/ext_user/mm_quartet_blocks.inc` (new), included by `ext_user/mm.c` under the Kconfig; per-mm ledger fields added to the current `struct` at `ext_user/mm.c:48-71` under the same option |
| `mm_blocks.inc:lkl_ext_user_pin_shared_file_block` :351-~635, `_pin_shared_special_block` :637-~715 | canonical page-cache/shmem quartets, short VMAs, ghost slots, MAP_SHARED write identity | `mm_quartet_blocks.inc`; the S4 policy carries over: a writable shared mapping that cannot get an aligned contiguous cache quartet fails `EINVAL` at mmap (`README-lab-notebook.md` S4) |
| `mm_blocks.inc:block_prepare/commit/copy_ghosts/retire/installed/zapped/abort/adopt` :799-1089 | owner publication, ghost preservation, ownership transfer, rollback | `mm_quartet_blocks.inc` |
| `mm_reconcile.inc:revoke_block[_queue]` :168-201, `revoke_failed_rehome` :207-226, `block_reconcile_nf` :304-557, `mmap_revoke_edges` :570-620 | whole-granule revoke and republish after PTE changes, fork, migration and VMA edges; M94 stale-ghost fix (`ps5/KNOWN_FACTS.md:156`) | `kernel/arch/lkl/kernel/ext_user/mm_quartet_reconcile.inc` (new); revocation goes through the current projector fan-out (`mm_projection.inc:70-125`) with a 16 KiB-aligned range |
| `mm_projection.inc:projection_append` :210-261, `project_ops` :328-420, `flush_mm` :558-638, `projection_for_pte` :711-775 | queue/transport native ops, synthesize MAPs for pinned PTE-less ghosts | the current queue/flush (`mm_projection.inc:92-125,153-179`) carries 16 KiB MAP/UNMAP/PROTECT records; `lkl_kernel_lookup` (`mm_fault.inc:9-66`) emits one 16 KiB MAP of the owner when the granule is DIRECT, including pinned ghost slots |
| `mm_projection.inc:migration_ticket_begin/done` :850-1078, `migration_park` :1080-end | PARK affected mms during migration and reconcile moved quartets | **dropped**: in-kernel the notifier START revokes the granule synchronously before Linux moves a frame (`mm_pte_notifier.inc:69-108`); the next access refaults and rehomes if the four PFNs are no longer one owner |
| `host/freebsd/projection_model.h:runner_projection_classify` :15-47, `_direct_permissions` :52-67, per-slot record :129-164, native op :277-302 | DIRECT/MIXED/EMPTY classification, union permissions, one 16 KiB native op | pure functions moved to `core/target/ps5/mm_quartet_model.h` (core side) and mirrored by the Linux-side classifier; MIXED never becomes a mapping (no translator guards exist in-kernel): private MIXED is rehomed to DIRECT, shared non-representable fails at mmap |
| `projection_model.h:runner_projection_block_requires_stop` :170-218, `_stale_slots` :226-251 | translator stop/stale decisions | **dropped** (no translator) |
| `probes/quartet_projection_backend.c` backing fd / PARK (:155-160,182-224,292-324) | supervisor mmap mirror transport | **dropped**; replaced by the core projector (`core/mm/mm_proj.c`) |
| — | core projector | `core/target/ps5/mm_proj_target.c` (new): `attach` reports 16384; MAP takes the owner's 16 KiB descriptor (`lkl_ram_frame[off>>12]` of slot 0) and requires a 16 KiB-aligned VA and offset; UNMAP/PROTECT require 16 KiB-aligned ranges; the freebsd file keeps today's 4 KiB `one_op` |

### 5.3 Native page model (WP-M1)

`core/host/host_mem.c` records per-4 KiB `vm_page` pointers and maps RAM with per-4 KiB `pmap_qenter`
(`core/host/host_mem.c:241-255`); `host_stack.c` does the same for kernel stacks (`core/host/host_stack.c:6-10`). On the PS5 a
frame's page is its block's 16 KiB descriptor (PA at `+0x30`, stride 0x78) plus a sub-index, `pmap_qenter` counts
descriptors, KVA rounds to 0x4000, page blocks come from `vm_page_alloc_contig(NULL, …)` which never sleeps, and frees are
`vm_page_unwire(m, 0xff)` + `vm_page_free` (RA §2). M1 puts these shapes behind `lkl_target_const.h`
(`LKL_NATIVE_PAGE_SHIFT` 12/14) and `lkl_target_frame_*()`; Linux still sees independent 4 KiB frames.

### 5.4 Core-owned 4 KiB protection (WP-M3)

`core/target/ps5/mm_pte.c`: locate the four PTEs of a mapped granule (selector dword `0x39afd4c` formula, or walk
`pmap+0x20` via the DMAP), edit RW/NX/V per slot under the pmap lock (`pmap+0x18`), flush each with `pmap_invalidate_4k`
`0x8e2a40(pmap, va)`; on UNMAP/PROTECT of one slot edit only that PTE; full-granule removal still goes through
`pmap_remove` with whole-group bounds (RA §2, R:B1 Q7). Host unit tests drive the same operations against a mock page table;
the first console exercise is P3/P4.

### 5.5 Test plan for the memory port

| Level | Tests | Source of the assertions |
|---|---|---|
| Host, Linux side | Port `~/lkl-freebsd/probes/lkl_quartet_host.c` and `lkl_quartet_rollback.inc` (lazy group faulting, physical offsets, fork/compaction, rollback, mapped-file cases) into `tests/kernel_quartet_host.c`, driven like `~/lkl-freebsd/tests/lkl_quartet_host.py:119-133` (fragmented RAM, 16-mm acceptance). | old proofs |
| Host, model | Port the per-slot data/permission/owner oracle from `~/lkl-freebsd/probes/projection_model_test.c` (:161-314 shapes, :505-603 ghosts, :702-703 file visibility, :870-909 partial batches), minus translator stop/descriptor cases. | old oracle |
| Host, core projector | `tests/core_mm_host.c` gains a `MOCK_PS5` build: 16 KiB descriptor mock pmap that **asserts** on any non-16 KiB-aligned protect/remove (the Sony walk-past behaviour, `JI[kimports.pmap_protect].verdict_scope`), plus fan-out/revoke/release-race cases mirroring `test_lifecycle_and_fanout` :238-422 and `test_release_race` :423-461. | current tests |
| Console (P3/P4) | The quartet fixtures below run first on the console at P3/P4 after the host tiers: single-slot COW, different private file sources in one granule, partial `munmap`/`mremap`, mixed shared/private, neighbour data and permissions, `MAP_SHARED` write visibility, stale shared ghost revocation (`ps5/KNOWN_FACTS.md:156`), once-only owner free (assessment §4 item 1 acceptance list), then fork storms and browsers. The FreeBSD targets keep running the same fixtures natively with the 4 KiB projector. | assessment §3 M5 |
| Per-4 KiB protection | Per-slot permission fixture: write to a read-only slot and read of a `PROT_NONE` slot inside a writable granule must fault; neighbour slots unaffected; after `mprotect` of one slot only that PTE changes. | new |
| FreeBSD regression | Kconfig off: `kernel/mm/memory.o` and `ext_user/*.o` for the freebsd config are byte-identical before and after the port (objdump diff), and the 14.4/11.4 host suite is unchanged. | new |

Estimate: **M1 3–4 d, M2 9–14 d, M3 2–4 d** (evidence complete; the assessment budgeted 4–8 d for all of it). Reasons for the difference: about
2,900 lines of old logic (`mm_blocks.inc` 1,091, `mm_reconcile.inc` 655, rehome/fault/alloc ranges of `memory.c` ~1,000,
`projection_model.h` 304) must be re-hooked into a projector that was redesigned (current `mm_projection.inc` is 533 lines vs
1,121 old) and whose revocation is now synchronous; the old hook sites in `memory.c` (8,487 lines old vs 6,987 now) are gone;
and the port needs its own FreeBSD-unchanged proof.

---

### 5.6 Full-system guest RAM (design item; user decision 2026-11-20)

Bring-up RAM is domain 0 of the VM page allocator through `page_block_alloc` (about 250 MiB at idle, more as the page daemon evicts; `docs/PS5_FIRST_CORE_RUN.md` "Console results"). The full system takes its RAM from the budget of a **foreground app's direct memory** (about 12 GB, the context the ps5_wayland runtime already runs in): the idle console has only 54 MiB of dmem free and no other multi-GiB pool, so the memory exists only while such an app runs. Design (nothing of it is built; it depends on Ps5Mem's direct-memory findings, `docs/PS5_DIRECT_MEMORY_NOTE.md`):

1. **Who owns the memory.** The foreground app (userland, controller process of the core) allocates direct memory with the SDK (`sceKernelAllocateDirectMemory`) and maps it into its own address space; the process owns the dmem segment, so the memory exists exactly as long as the app (`dmem_handle_process_exit` reclaims it at exit). The core must therefore be halted and detached before the app exits: the controller's exit is already the S3b kill case (FINI in a later process; a core left RUNNING after a kill must be reaped by the next FINI, but its RAM then no longer exists: the dmem-backed core must also be made safe against the loss of its RAM, see 4).
2. **Handing it to the core.** A new ctl op `LKL_CTL_RAM_ADD {user va, length, flags}` (syscall 210, user pointers, 16 KiB granules, one call per contiguous mapping, called BEFORE BOOT). The core resolves each 16 KiB page of the app's mapping to its physical address in the app's pmap (the extract path used by `pmap_extract`; read-only walk, the memory is the app's own and mapped), records `{pa}` per 4 KiB frame in `lkl_ram_frame[]` (the host layer's table already carries `pa`) with one synthetic descriptor per 16 KiB group in place of a Sony `vm_page` (only `+0x30 = pa` and the few bytes `pmap_enter` tests are read: `docs/PS5_DIRECT_MEMORY_NOTE.md` 5), and takes a wire reference where the kernel offers one (dmem pages are not on the VM queues, so nothing pages them out; whether anything else can move them is a console question).
3. **Mapping into the core's own KVA.** The RAM window in kernel space is made with the physical-range mapper `0x8f2d80(pmap, sva, eva, pa, prot, memattr)` into the `kva_alloc`ed window (or through the DMAP if it covers the carve-out: open, MEMSURVEY already prints the DMAP indices), instead of `pmap_qenter` of `vm_page` descriptors; the projector (Ps5Mem) already works from `lkl_ram_frame[].pa`, and for user mappings it can call the same mapper directly with the physical address.
4. **Lifetime and safety.** `lkl_host_mem_release` must not free dmem frames through `page_block_free` (the host layer needs a per-group "foreign RAM" flag: unmap only, never `vm_page_free`); the controller (the app) is attached to the core, so its exit is the core's exit: the stage code registers the process for teardown (plan 3.3 item 5, `process_exit`/`thread_dtor` handlers, still plan-only; the CFI row 11 route is the open item) or the app halts the core itself before it exits; the loader's FINI covers the rest. The core never frees memory the app owns and the app never unmaps memory the core still uses: ordering is HALT, then unmap.
5. **Sizing.** Guest RAM is whatever the app maps (up to the budget); `mem=` follows `LKL_CTL_BOOT.ram_bytes`; the bring-up page-block path stays as the fallback and for the core's own stacks and small blocks.
6. **First milestone after P3's bring-up needs** (each console-runnable): (a) RAM_ADD of one app mapping, BOOT on it, HALT, release (userland test ELF + the attach path of P3); (b) the same under the projector; (c) the foreground-app handoff with the real app.

## 6. Discovery status after the survey

### 6.1 Re-classification (survey + complete JSONs)

Every former pending ID now has a final JSON verdict (§4.3); the status column combines it with the survey.

**Resolved** = the survey gives the value or absence and no adapter is needed beyond a table value. **Resolved-with-adapter**
= the shape is known and an adapter is written now. **Open** = still needs a result.

| ID | Item | Status | Result (RA) → consequence |
|---|---|---|---|
| D01 | `sizeof sysentvec` | resolved | copy 0x120; rebase `+8`, `+0x108` (§3) |
| D02 | `SYSENT_FLAGS_SIZE` | resolved-with-adapter | sysent 48 bytes; flags at `+0x28`, 4 available bytes, values 0/1; C width not determinable → core copies stock entries and writes a 32-bit 0/1 |
| D03 | `M_EXEC` | resolved | absent; kernel malloc is NX; executability by PTE (stage-0) (§2) |
| D04 | `MAXCOMLEN` | resolved | 31; `p_comm` `proc+0x5dc`, `td_name` `td+0x294` (§4) |
| D05 | `p_emuldata` | resolved | `proc+0xbb8` |
| D06 | `td_emuldata` | resolved-with-adapter | `td+0x518`, core-owned free + `thread_dtor` backstop (§4) |
| D07 | `sizeof syscall_args` | resolved | 0x58 (§3) |
| D08 | `original_code` | resolved | absent → optional ABSENT; raw number at `tf+0x30` |
| D09 | `sizeof fork_req` | resolved | 0x30 (§4) |
| D10 | `fr_flags2` | resolved-with-adapter | absent → target request marshaller; kabi field becomes optional (KABI 11) |
| D11 | `VM_ALLOC_NOWAIT` | resolved (JSON a) | no bit; allocators never sleep → ladder without the flag, bounded pause only between attempts |
| D12 | noobj contig allocator | resolved (JSON a) | `vm_page_alloc_contig(NULL, …)` 9 args |
| D13 | `vm_page_unwire_noq` | resolved (JSON a) | `vm_page_unwire(m, 0xff)` + `vm_page_free` |
| D14 | `p_handler` | resolved | absent → no handle write; plan Q1 closed for this firmware |
| D15/D16 | `ldt_set` / `amd64_set_ldt` | resolved-with-adapter | store `0x4b9620(td,start,num,descs)` under `dt_lock`, allocator `0x4b9390` (§4) |
| D17–D20 | `i386_ldt_args` | resolved | not used (direct store) |
| D21/D22 | `max_ldt_segment` / `LDT_MAX` | resolved | 1024 live at `0x1aa2018` → TLS alias capacity N−65 = 959; per-process thread cap is the lower **512** (`max_threads_per_proc`, RA §1) |
| D23 | `ia32_syscall` | resolved-with-adapter | absent; #GP 0x402 with RIP at `cd 80`, decode allowed on PS5, RIP += 2; **routing depends on E27** |
| D24–D26 | `sv_onexec/onexit/ontdexit` | resolved | absent; `process_exit`/`process_exec` event lists; `thread_dtor` at reap |
| D27 | `td_realucred` | resolved | one-to-one |
| D28 | `memset` | resolved (JSON a) | bind the Sony entry or a local fill |
| D29–D33 | syscall-helper facility | resolved | absent; static tables only → private vectors (as planned) |
| D34–D36 | local wire layouts | resolved (JSON a) | the current 32-bit wire layouts match |
| DN1/DN2 | PTE locate / TLB flush | resolved | selector formula or `pmap+0x20` walk; `pmap_invalidate_4k` etc. |
| DN3 | RWX placement and lifetime | resolved-with-adapter | user's loader: RX image at `C+0x1000`, pinned forever → stage-0 (§3.3) |
| DN4 | handler capability | resolved-with-adapter | loader's private vector for the runtime; `ATTACH_CONTROLLER` for the controller (§3.3) |
| DN5 | firmware binding | resolved-with-adapter | raw offsets relative to the kernel base; text and DATA slides bound separately; **open detail:** the data-slide rule (§6.4) |
| DN6 | kernel-pointer sigaction | resolved-with-adapter | none exists → scratch-page syscall body (§4.2) |
| **DN7** | **CFI census of kernel→core callbacks** | **open, blocking: row 1 before S3a, rows 8/9/11 before S3b and P2; `thread_create` initialize known checked** | §6.3 |
| **E27** | non-#PF user traps → `sysentvec+0x30` sendsig? | **narrowed** (sendsig proven for #PF on console; non-#PF unobserved) | §6.2 |

### 6.2 E27 (main open question, narrowed)

Question: do user #GP (including `int $0x80`, error 0x402), #UD, #BP and #DE go `trap()` → the trap-signal producer →
the process's `sysentvec+0x30` sendsig, with which signal and code, and is `+0x30` CFI-checked at those sites?

**Static survey (RA §6):** `+0xf0` is called for user #PF only; #GP first calls `0xb24a00(td, frame)` and otherwise
produces SIGBUS code 3, #UD SIGILL 5, #DE SIGFPE 2, #BP SIGTRAP, #NP/#SS SIGBUS 2; `+0x30` is called at `0x5857a2–0x5857da`
and `0x5867b7–0x5867f0`, the latter inside the address range of the trap-signal producer `0x586390` **[INFERENCE from address
ranges only]**.

**Supervisor-era console history (`~/lkl-freebsd`), mined 2026-11-14:**

- **Established:** a native PS5 user process received **#PF-derived SIGSEGV/SIGBUS** through an installed `sigaction`
  handler with valid `siginfo` (`si_code`, `si_addr`) and `mcontext` (`mc_trapno`, `mc_err`), and could resume after handling
  (`host/freebsd/runner_trampoline_signals.inc:340-352` capture, `:508-620` the `__PROSPERO__`-only fault handler, which checks
  `SEGV_MAPERR/ACCERR`, `BUS_ADRALN/ADRERR/OBJERR` and error bits; `ps5/KNOWN_FACTS.md:146-148` (#35: that handler is PS5-only);
  `ps5/KNOWN_FACTS.md` #47: PS5 M123/M124 deaths with `SEGV_MAPERR`, error 0x14). So the kernel's trap → trap-signal → sendsig
  path works on the PS5 for page-fault signals through the **stock** vector. The PS5 `mcontext` sits at `ucontext + 64`, not at
  the SDK's offset (`runner_trampoline_signals.inc:36-37`).
- **Not observed:** no delivery of #GP-, #UD-, #BP- or #DE-derived signals from guest code. The old runtime **never let
  those reach the kernel**: guest code ran through the translator, which lowered guest `INT3` to a synthetic `UD1` normalized to
  Linux SIGTRAP (`~/lkl-freebsd/IMPLEMENTATION_PLAN.md:842-843`), turned undecodable bytes into a translator decode fault
  delivered to Linux as SIGILL (`host/freebsd/worker_wait.inc:910-930`; PS5 run M74, `ps5/RUNS.tsv:74`: "exited on signal 4 =
  content process SIGILL: guest_decode_fault"), and synthesized SIGSEGV code 128 / trap 13 for bad targets
  (`worker_wait.inc:903-909`). Native signals other than SIGSEGV/SIGBUS were fatal in the runner
  (`runner_trampoline_signals.inc:455-460`). `ps5/KNOWN_FACTS.md:161` (#44) records "SIGBUS/SEGV" at
  `runner_projection_executor_claim+0x7c` on "PS5 M111-M117/native" without separating PS5 from native or giving trap/code, so
  it cannot be counted as a PS5 #GP observation. No PS5 `int $0x80` or far-transfer trap was ever executed (no 32-bit guest).
- **Result:** E27 is **narrowed, not closed**. The sendsig mechanism for trap-generated signals is proven on the console for
  #PF; the per-trap route for #GP/#UD/#BP/#DE and the `+0x30` call condition remain unobserved.

**Retirement (smallest steps):** (1) static: the user's research reads the body of `0x586390` around `0x5867b7` (condition
for calling `p_sysent+0x30`: caught, not masked, not traced) and `0xb24a00` (what it does with #GP error 0x402); (2) console,
inside S3a: one interface-test case in which the test driver installs ordinary `sigaction` handlers and executes `ud2`, `int3`,
a divide by zero and `int $0x80`, reporting signal, `si_code`, `si_addr`, `mc_trapno`, `mc_err` and RIP per case (non-memory,
killable, per-test reporting; this is the stock vector, so it needs no core callback). A caught signal with the RA §6 values
plus (1) closes E27 for the private-vector route. If either shows no sendsig delivery, the remaining routes (global pre-hook
`0x3a0dfa8`, DPL3 gate) need a user decision. Blocks: P4 and the stock-Wine part of P5; nothing earlier.

### 6.3 DN7: CFI census of every kernel→core callback site (row 1 blocks S3a; rows 8, 9, 11 block S3b and P2)

The user's loader reaches its code only through four CFI thunk/landing pairs (`LDR:firmware_profile1060.c` `cfi_pairs`), and
the global pre-hook has an explicit CFI range check (`0x42cd26–0x42cd3b`, RA §6). For each site below the research must
report: (a) whether the indirect call is CFI-checked and how (range/type check, instruction addresses); (b) if checked, which
thunk class it accepts and whether a free thunk+int3 landing pair of that class exists, or how many targets one landing can
multiplex; (c) the argument registers at the call.

| # | Site (raw offsets where known) | Core callback installed there | Needed from |
|---|---|---|---|
| 1 | Syscall dispatcher `sy_call` call, `0x42d3cb`/`0x42d3f9–0x42d400` (`call r12`) | `lkl_ctl_entry` (driver/controller slot 210); Linux-vector dispatcher entry | **S3a** (test driver), P3 (Linux) |
| 2 | `sysentvec+0x30` sendsig at `0x5857a2–0x5857da`, `0x5867b7–0x5867f0` | `lkl_sv_sendsig` | P3/P4 (with E27) |
| 3 | `sysentvec+0xa8` set retval at `0x42d504–0x42d536` | `lkl_set_syscall_retval` | P3 |
| 4 | `sysentvec+0xb0` fetch args at `0x42d061–0x42d096`, `0x42d27b–0x42d2c7` | `lkl_fetch_syscall_args2` | P3 |
| 5 | `sysentvec+0xe0` new-thread bootstrap at `0xcad54e–0xcad565` | none planned; inheritance detector only if permitted | optional |
| 6 | `sysentvec+0xe8` sibling detach at `0xb89f2b–0xb89f91` | `lkl_sv_thread_detach` (if used) | P4 |
| 7 | `sysentvec+0xf0` user trap at `0x42bff7–0x42c037` | `lkl_sv_trap` (#PF) | P3 |
| 8 | Kernel-thread start: the `fork_exit`-equivalent call of the start function before `0xcad54e` (address to locate) | `kproc_create`/`kproc_kthread_add` functions; endpoint first-return via the `cpu_fork_kthread_handler`-equivalent | S3b, P2 |
| 9 | Callout handler call in the softclock-equivalent (address to locate) | host timers (`core/host/host_timer.c`) | S3b, P2 |
| 10 | `thread_create` `initialize(newtd, thunk)` call at `0x477bcf` — **known CFI range check: target must be kernel text** | thread-creation adapter only if `thread_create` is used (preferred route avoids it, §4.2) | P4 |
| 11 | Eventhandler dispatch: `process_exit` at `0xbd8153` (`call [rbx+0x28]`), `thread_dtor` at `0xb885a0–0xb885a9` | teardown handlers (§3.3) | S3b |
| 12 | Socket upcall call at `0x924555` (`call r15`) | network/console bridge upcalls | P5 (K5) |

**Known so far:** the global trap pre-hook (`0x42cd26–0x42cd3b`) and `thread_create`'s `initialize` call are CFI
range-checked and accept only kernel-text targets; the loader reaches its code only through kernel-text thunk + int3 landing
pairs. **Neither the loader's image nor the stage-0 copy is kernel text** — both live in kernel heap (loader block `C` from
kernel malloc, R:H Q35; the copy from `kmem_malloc`) — so a heap address passes no such check, and stage-0 does not change
that. Every checked site therefore needs a kernel-text landing that jumps to the core, as the loader's routes do. Per checked
site the census must also answer: (d) is the check a kernel-text range test or a type-class test; (e) are there enough free
int3 padding runs reachable for one landing per callback (or one multiplexing landing per class); (f) whether rewriting
kernel-text padding for our landings is acceptable to the user, given plan Q4 "no BSD kernel code or data is patched"
(`docs/KERNEL_LKL_PLAN.md`, §10 Answered) — the user's loader already does it for its own routes (`LDR:firmware_profile1060.c`
`cfi_pairs`, `LDR:page_publication1060.c`). Sites found unchecked take a direct heap pointer.

Consequence if a site is checked and no free route exists: the core cannot install a callback there and the dependent step
waits for a user decision (e.g. a multiplexing landing per class, or a different mechanism). Nothing is assumed.

### 6.4 Remaining open questions from the A–H list

Per `~/ps5_kernel/research/README.md`, B8, C11, C13, C14, C16, C19, D23, D24, G34, H35, H36 and H37 are answered (RA §2–§9).
Still open:

| Item | Needed for |
|---|---|
| A: page size / any 4 KiB API, live `hz`, TSC frequency, cores a payload may use, physical memory a payload can allocate | BOOT RAM size and timer calibration (P2) |
| Live `maxproc`; live XSAVE mask/size (`0x3805b88`, `0x39f5f08`); live trap pre-hook value | P3 limits, P4 FPU, safety review |
| Rule for applying the separate text and DATA slides to raw offsets | raw table builder (S1 tables, S3a) |
| `sy_flags` C width; identity of `sysentvec+0x68` as minuser | V1 (operational defaults chosen in §6.1) |
| Fork-family syscall numbers in the 734-entry table | `ATTACH_CONTROLLER` fork denial (§3.3) |
| Kernel-thread start and callout dispatch call sites | DN7 rows 8–9 |

### 6.5 Dependency graph

```
S1 tables (research values) ─► S1 target-aware ifacetests ─► S2 11.0 tier ─► S3a console ifacetests
DN5 slide rule ──────────────┘                                                                   │
DN7 row 1 ─► slot-210 route ─► S3a;  DN7 rows 8/9/11 ─► CFI routes ─► teardown handlers live ─► S3b kill/unload safety ─────────────────┤
                                                       ─► kthreads/callouts live ─► P1 ─► P2 ─────┤
M2 quartet port (no input) ───────────────────────────────────────────────────────► P3 ◄── V2 ───┤
E27 ─► V3 fault/int80 routing ─────────────────────────────────────────────────────► P4 ─► P5 (+ stock Wine)
A-list live values ─► P2 sizing
```

---

## 7. Test strategy

### 7.1 S1: the BSD interface tests become target-aware

- One **native ID catalog**, two independent bindings: the FreeBSD `kmod/lkl_ifacetest/iface_catalog.h` remains the source of 675 runnable per-interface cases (three inventory-only records are not runnable). `tools/lkl-ifacetest/ps5_catalog.py` joins those IDs to `ps5/iface/ps5_bindings.json` (typed, cited 10.60 survey facts) and reviewed `ps5/iface/cases/*.json` families admitted in `ps5/iface/approved_families.json`; E27 adds one PS5-only stock-vector experiment. No PS5 core blob or PS5-like emulation layer is built for the harness.
- The PS5 `ps5/build_iface_module.py` compiles only genuine per-ID typed tests (native assertions shared where possible; otherwise independent live-object invariants), then wraps the RX-only PIC `iface-module.bin` as a `PS5BLB1` v1 module, retaining syscall **500 init / 504 dispatch**. Loader mapping ignores per-segment W flags: mutable callback owner and payload state lives in pinned M_TEMP allocations, never image globals; the builder rejects nonempty writable sections before link.
- An **unapplied**, opt-in patch in `ps5/loader-patches/interface-test-mode.patch` adds the user's Phase 3 loader interface mode without changing normal behavior or container ABI. Its owned 64-byte writable private-vector extension carries a callback owner, active counter, verified original stock sendsig pointer and original sy_call/fetch/retval-setter/trap snapshots outside the native 0x200-byte sysentvec; callbacks run in a final, simplest-first phase. Every hook restores its slot and proves bounded trigger/counter quiescence before success; timeout pins the module/vector and stops subsequent callback cases. See `docs/PS5_IFACE_CASE_CONTRACT.md` and `ps5/loader-patches/README.md`.
- Host network collector ACKs each fsynced **BEGIN before syscall 504**, then each fsynced **RESULT before the next case**; every record carries ID, target, firmware, status, checks and elapsed time. A killed run retains prior records. `NOT_IMPLEMENTED` and `NOT_RUN` fail; `STATIC_ONLY` build proofs and exec-forbidden calls never masquerade as console PASS. FreeBSD uses the same durable protocol around its **unchanged** native CLI; firmware/tier ledgers are separate.
- Host checks cover typed-record provenance and drift, forbidden calls, independent family predicates and negative cases, RX-only module build, user's unmodified PS5BLB1 validator, mode-only loader patch dry-run, and collector mid-suite termination. Only a real console run can establish PS5 execution; every console launch needs explicit Main approval.

### 7.2 S2: proving the adapters off the console

- **Host unit tests per adapter** (§7.1, T1) are the first proof for every adapter, Sony-specific ones included: each
  `core/target/ps5/` adapter is exercised against a scripted model of the surveyed Sony call shape (`tests/ps5_shim_host.c`).
- **S2, stock FreeBSD 11.0-RELEASE** (`__FreeBSD_version 1100122` = the PS5 dependency metadata; revision 1 §8 item 1):
  new `--tier 11.0` in `scripts/kvm-kmod.py` (official archive image, checksums, overlay). The PS5-target adapters whose
  Sony shape equals stock 11.0 run against real 11.0 symbols: two-argument fetch called by the real `syscallenter`, unowned
  mutex 4, the 0x30-byte fork request without `fr_flags2`, socket syscall bodies, the 11.0 `sysentvec`.
- **No PS5-semantics emulation layer** (user, 2026-11-14): Sony-specific behaviour (`PCATCH`/`PDROP` values, lock-word +0x18,
  one-argument `thread_alloc`, 16 KiB pages and pmap strides, stage-0, entry shims, `ATTACH_CONTROLLER`, trap routing) is
  verified by its host unit tests and then on the console, interface tests first (S3a) with per-test reporting (§7.5). The
  coverage ledger records for every PS5-only function whether its first execution is S2 or the console.
- Precedent and limit: native forced-16K runs found real runtime bugs, but a clean native run is not evidence that a console
  run is safe (`ps5/KNOWN_FACTS.md:70-72`).

### 7.3 FreeBSD-only tests mapped to PS5 equivalents (none dropped)

| FreeBSD-only test / mechanism | PS5 equivalent |
|---|---|
| `kldload lkl_loader.ko` / `lkl_ifacetest.ko`; blob read with `vn_open`/`vn_rdwr` (`kmod/lkl_loader/lkl_loader.c:165-234`) | user's `module_loader.elf` loads the PS5BLB1 container from the fixed path (read by `open`+`mmap` in user space); checks: every validator error code (-1…-11) on crafted containers (host: `tests/ps5_loader_deploy_host.py` cross-checks `ps5/loader_blob.py` against the loader's C validator), image read-back, stage-0 leaf verification, `STATE` NONE→BOOTING |
| `kldunload`, LIFECYCLE seal, `allproc` unload scan (`lkl_loader.c:50-68`) | no unload exists: SEALED state + `process_exit` teardown completes with all LIFECYCLE counters zero; a second INIT in the same boot is refused (S3b) |
| bootstrap syscall via `syscall_helper_register` on slot 210 (`lkl_loader.c:479-510`) | loader's 500/504 + `ATTACH_CONTROLLER` and slot 210 in the controller's private vector |
| sysctl `debug.lkl_table_dump` (`tools/ps5-table-dump`) | a test-module op returning the table the blob built, compared with `ps5-table-check.py` output |
| `/dev/lkl_ifacetest` ioctl (`kmod/lkl_ifacetest/iface_main.c:187-238`) | one test per slot-210 call from the attached test driver |
| sysctls read by tests (`machdep.max_ldt_segment`, `stathz`, `kern.threads.max_threads_per_proc`) | live kernel variables read through raw-table data addresses (`0x1aa2018`, `0x1a9e1b8`, …), never a sysctl call from the kernel |
| loader pre-INIT control tests (`tests/loader_preboot_ctl_native.sh`) | dispatch calls before INIT (only STATE/LIFECYCLE accepted) |
| `M_EXEC` / `malloc_exec` cases | stage-0 RX/RW leaf verification |
| `vmstat -m` M_LKL accounting | statistics of the core-registered `malloc_type` through SNAPSHOT |

### 7.4 S3c: P1–P5 mirror K0–K6

| PS5 step | Native milestone | Content |
|---|---|---|
| P1 | K0 | stage-0, INIT/STATE through 504, `ATTACH_CONTROLLER`, syscall sweep through the controller's cloned vector, LIFECYCLE, exit + teardown |
| P2 | K1 | BOOT, mount, HALT, RESET (one session per boot: RESET then BOOT again inside the session) |
| P3 | K2 | first kernel-created endpoint (Q13), hello through SPAWN |
| P4 | K3 + K4 | threads, COW (quartets + per-4 KiB protection), signals and faults (E27), FPU, multiple `mm`s |
| P5 | K5 + K6 (+ 6.W) | bridges, Ubuntu PID 1 and desktop; stock Wine with LDT and `int $0x80` |

### 7.5 Per-test result reporting (user requirement)

Every PS5 run — interface tests, safety cases, P1–P5 — sends **each test's result to the host collector before the next test
starts**, so a console hang never loses earlier results:

1. The user-space driver (the attached test driver, later the LKL controller) connects to the host collector over TCP at
   start and sends a run header (build target, firmware, commit, container SHA-256, test list).
2. Per test: send `BEGIN <id>` and wait for the collector's one-byte acknowledgement; run exactly one test (one control
   call); send `RESULT <id> <status> <errno> <fields>` and wait for the acknowledgement; only then start the next test. A
   missing acknowledgement within a bounded time stops the run cleanly (no further tests). Same one-ack-per-marker pattern as
   the loader's attended protocol (`phase_listener.py`, `LDR:README.md` "Phase 0 hypervisor canaries").
3. The kernel never does network I/O; the driver drains the core log ring (`LKL_CTL_LOG_READ`) after each step of P1–P5 and
   sends it in the same acknowledged way.
4. Host side: a collector in `ps5/live/` writes one JSON line per message to the run's artifact directory and the
   RUNS.tsv row; a run whose last line is `BEGIN <id>` without `RESULT` names the test that hung.

---

## 8. Console safety argument

Common invariants for every console step (AGENTS.md:28-35, plan §6 run discipline `docs/KERNEL_LKL_PLAN.md:958-985`):

- Launch only through `ps5/console.py` with the idle baseline (tell the user when a restart is needed); the user's `module_loader.elf` (`console.py loader-upload`/`loader-launch`, run by `ps5/loader_run.py`), our driver
  ELFs and the container paths are reviewed in the run record (B3).
- Diagnostics off: production core (`LKL_CORE_TEST=0`) except where the run's single question needs test ops; the interface
  test module has no debug printing; nothing prints from kernel mm/fault/fork paths (AGENTS.md:33); results travel by
  syscall return and the acknowledged network report (§7.5).
- **Killability:** (K1) no spin or poll loops anywhere and never on a kernel spin lock (contended spin panics at 60M
  iterations, RA §5); (K2) every core sleep is bounded or interruptible with the verified `PCATCH` 0x1000 (RA §5); (K3) no
  process-list or fd enumeration (`ps5/KNOWN_FACTS.md:60-63`): processes are found only by the handshake pid; (K4) endpoints
  exit cooperatively and are reaped (KNOWN_FACTS 1); (K5) no pmap range that Sony's walker can overrun (whole 16 KiB groups
  only); (K6) code never disappears under a caller: the loader pins every image forever (R:H Q36) and the stage-0 copy is
  never freed; (K7) `process_exit` of the controller triggers the bounded teardown (§3.3); (K8) one session per boot, so no
  state carries into a second session.
- Evidence survives a hang: per-test acknowledged reporting (§7.5) and the log-ring address in the blob header for crash
  extraction.

| Step | Why it stays killable | What a kill leaves | Proof before the run |
|---|---|---|---|
| S3a interface tests | test driver is an ordinary user process; each test is one bounded control call; no kthreads, callouts or upcalls are created in this category set | nothing besides the pinned image and the driver's private vector (released by process exit; the module refuses later calls) | host tests + S2 pass of the 11.0-shaped cases; DN7 row 1 resolved |
| S3b kill/unload safety | cases create one kthread, one callout, one upcall, one endpoint each, then the driver is killed at defined points | must be **nothing running**: case passes only if after the kill every LIFECYCLE counter is zero and the console is at the idle baseline | DN7 rows 8, 9, 11 resolved; teardown host tests; S3a passed |
| P1 | no BOOT, no kproc, no fork; core runs only in the controller's syscalls | as S3a | S3b passed |
| P2 | kproc/kthreads sleep bounded or interruptible; RAM via never-sleeping allocators with bounded pauses between attempts; HALT drains before return; controller kill → teardown | nothing running after teardown | K1 ×20 natively (FreeBSD targets) + PS5 host tests |
| P3 | one endpoint, exits by itself, reaped; admission failure returns an error, no retry loop | as P2 | K2 natively; endpoint SIGKILL 150/150 natively; PS5 lifecycle host tests |
| P4–P5 | bounded fixtures; memory/fork-heavy guest work is runtime and is declared per run | as P2 | K3–K6 natively; E27 closed (§6.2) |

---

## 9. Work packages, sequencing and staffing

### 9.1 Phases (ordered by the governing sequence, §1)

| Phase | Content | Entry | Exit |
|---|---|---|---|
| **Φ1 = S1** | B1, B2 (tables from the survey), IT target-aware tests, X1 mocks, adapters A, V1/V2/V3/S/E1 code, L0/L1/T code, M1–M3 started | plan reviewed | both targets build; host suites green for freebsd, `MOCK_110`, `MOCK_PS5`; every interface ID runs against the PS5 adapters on the host tier with recorded target/firmware |
| **Φ2 = S2** | X2a 11.0 tier; the 11.0-shaped part of the interface set | Φ1 exit | every 11.0-shaped adapter executed on S2; every Sony-specific adapter host-tested (coverage ledger) |
| **Φ3 = S3a** | console interface tests | Φ2 exit; DN7 row 1 route; data-slide rule; B3 approved; Main/user go | per-test results banked; console at baseline after the run |
| **Φ4 = S3b** | console kill/unload safety cases | Φ3 exit; DN7 rows 8/9/11 routes | every case leaves nothing running |
| **Φ5 = S3c P1, P2** | K0, K1 on console | Φ4 exit; A-list live values for BOOT sizing | P1, P2 evidence |
| **Φ6 = P3, P4** | M2/M3 integrated, V2, V3; host tests, then console | Φ5 exit; DN7 rows 2–4, 6, 7, 10; E27 for P4 | P3, P4 evidence |
| **Φ7 = P5** | bridges, desktop, stock Wine (S) | Φ6 exit; DN7 row 12 | Ubuntu desktop + stock Wine on console |

### 9.2 Work packages

Owners by area. **[INFERENCE] engineer-days**, implementation + its own tests.

| WP | Content | Owner area | Days | Starts now? |
|---|---|---|---:|---|
| **B1** | target selection, outputs, `target_id`, PS5BLB1 packer for core and test module, 4 KiB base alignment, policy test | build & config | 3–5 | yes |
| **B2** | kimports 5 / kabi 11 lists, raw-table schema v2 populated from the survey, checker v2 + `--emit-bin`, compat-join ledger, per-target inventory | build & config | 4–7 | yes (data-slide rule pending) |
| **B3** | run-record review text for the loader ELFs, drivers and container paths | build & config | 1–2 | draft yes, apply after approval |
| **IT** | target-aware interface tests (§7.1), FreeBSD-only mappings (§7.3), per-result target/firmware fields, test driver + per-test acknowledged reporting + host collector (§7.5) | tests (entry/boot/census owner) | 5–8 | yes |
| **X1** | `MOCK_110`/`MOCK_PS5` mocks, `tests/ps5_shim_host.c` harness | build & config (+ every area adds cases) | 2–3 | yes |
| **X2a** | stock 11.0 VM tier | entry/boot/census | 2–3 | yes |
| **L0** | stage-0 self-copy + RX re-publication + forward page (decision C) — or C′ (2–3 d) if chosen | loader integration (core side) | 5–8 | yes |
| **L1** | entry shims, `ATTACH_CONTROLLER` with handshake admission, PS5 controller/driver ELF with the user-space raw-table builder | loader integration (core side) | 4–7 | yes |
| **T** | `process_exit`/`thread_dtor` registration and bounded teardown, one-session-per-boot guard, vector reference counting | loader integration / proc | 2–4 | yes (live routing waits DN7) |
| **CFI** | kernel-text landings / multiplexing router for every checked site from the census, publication and restoration like the loader's routes | loader integration | 4–8 | **no** (DN7, Q4 ruling) |
| **A** | PS5 adapters of §4.2 for locks, sleep, memory, files, sockets (syscall-record and option-record wrappers only; send/receive bind `sosend`/`soreceive` directly), entropy, clock, malloc type, unwind thunk | host/mm + loader integration | 8–12 | yes |
| **M1** | 16 KiB native page model | host/mm | 3–4 | yes |
| **M2** | quartet memory rehost (§5) | host/mm | 9–14 | yes |
| **M3** | per-4 KiB PTE protection | host/mm | 2–4 | yes |
| **V1** | private vectors (0x120 clone, rebase, fork-family `nosys`), two-argument fetch, retval at `td+0x408`, trapframe 0x110, `+0xf0` trap | proc/vec/signals/segments | 3–5 | yes |
| **V2** | 0x30-byte fork request, thread creation over `thread_alloc`/`thread_create`, emuldata, names, reaper | proc/vec/signals/segments | 4–7 | yes |
| **V3** | scratch-page `sigaction`, signal posting, FPU accessor/`fpusetregs`, fault routing (E27-dependent part last) | proc/vec/signals/segments | 3–5 | yes (E27 part blocked) |
| **S** | LDT under `dt_lock`, full-iret bit, `int $0x80` decode + RIP += 2, TLS/thread capacity (959 / 512), D34–D36 | proc/vec/signals/segments | 4–6 | yes (activation waits E27) |
| **E1** | entry assembly, local layout asserts, boot/HALT/RESET drain, crash-ring address, diagnostics-off audit | entry/boot/census | 3–5 | yes |
| **Q** | console steps S3a, S3b (3–5) and P1–P5 (12–20): runs, analysis, fixes | Main + owners | 15–25 | gated |
| | **Total** | | **86–142** | |

### 9.3 Effort reconciliation

| | Days |
|---|---:|
| Revision 1 bottom-up (assessment-equivalent scope 53–85 + memory 12–20 + new build/tooling/emulation 15–22) | 80–127 |
| − PS5 loader of our own (revision 1 L1 payload) | −5 to −8 |
| − discovery uncertainty now closed by the survey (M3, V1, V2, pending-null incorporation) | −4 to −6 |
| + stage-0 self-copy (decision C) | +5 to +8 |
| + `ATTACH_CONTROLLER`, entry shims, handshake, PS5 driver | +3 to +5 |
| + `process_exit`/`thread_dtor` teardown and safety cases | +2 to +4 |
| + CFI route provisioning (kernel-text landings) | +4 to +8 |
| + target-aware interface tests, per-test reporting, console test steps S3a/S3b | +7 to +12 |
| − kernel-buffer send/receive adapter (not needed: `sosend`/`soreceive` take kernel uio) | −1 |
| − PS5-like semantic layer and loader emulator (not requested; removed) | −5 to −7 |
| **Revision 2 total** | **86–142** |

The rows explain where revision 2 differs from revision 1; their ranges are not added endpoint by endpoint. The authoritative
total is the sum of the §9.2 work packages (low 86, high 142).

The completed JSONs change no estimate beyond this: every former pending ID resolved with a shape the survey had already
given, and the 9 b→a moves offset the 5 a→b moves within the adapter WP's range.

Loader option A (§3.4) removes L0 (−5 to −8). The assessment's 53–90 covered neither the user's loader integration, nor the
CFI routes, nor the test-first console sequence.

### 9.4 Critical path (by the governing sequence)

```
B1 (3–5) → B2 survey tables (2–3) → A core subset + IT target-aware tests (6–9)
  → S2 (11.0) runs of the 11.0-shaped interface set (1–2; X2a and L0/L1 built in parallel from day 1)
  → S3a console interface tests (1–2)                          [needs DN7 row 1 route]
  → CFI routes + teardown live (4–7) → S3b safety cases (1–2)   [needs DN7 rows 8/9/11]
  → P1 (1–2) → M1 + E1 + kthread/callout adapters (3–5) → P2 (2–3)
  → V2 (+ M2, started day 1) (4–7) → P3 (2–3)
  → V3 + E27 routing (3–5) → P4
  → bridges + S (5–8) → P5
≈ 38–63 working days end to end, if DN7 and E27 arrive before their gates.
```

M2 (9–14 d) starts on day 1 and must land before P3 (≈ day 25–40); L0 (5–8 d) starts on day 1 and must land before the first
console run (S3a). With 5–6 agents the calendar estimate is **9–13 weeks** [INFERENCE], dominated by the serialized console
steps (one session per boot) and the DN7/E27 answers.

### 9.5 Work that can START NOW with complete evidence

| WP | Evidence it relies on |
|---|---|
| B1, B2 (schema and values), B3 draft, X1 | RA §0–§8; `LDR:` container format |
| IT target-aware tests and per-test reporting | catalog + RA values; §7.5 protocol |
| X2a 11.0 tier | stock releng/11.0 |
| L0 stage-0 | RA §2 (PTE formula, `pmap_invalidate_*`, `kmem_malloc` 6 args), `LDR:firmware_profile1060.c` (`0x8e2ef0`, `0x8e3140`), `LDR:phase3_runtime1060.c:107-125` (verification pattern) |
| L1 entry shims, attach, driver | `LDR:include/phase3_module1060.h`, RA §3 (vector clone rules), RA §4 (PID lookup by hash) |
| T teardown code + host tests | RA §4 (eventhandler ABI `0x759080`, `process_exit` at `0xbd8153`, `thread_dtor`) |
| A adapters | RA §2, §5, §6, §8 (all values listed in §4.2) |
| M1, M2, M3 | RA §2; old quartet sources |
| V1, V2, V3 (non-E27 part), S (code; activation waits E27) | RA §3, §4, §6, §7 |
| E1 | repo-local |

**Blocked:** CFI route provisioning (DN7), activation of non-#PF fault routing and `int $0x80` (E27), BOOT RAM/timer sizing
(A-list live values), final raw-table binding of data addresses (data-slide rule).

### 9.6 Staffing (4–6 agents)

| Agents | Assignment |
|---|---|
| 4 | A: build & config + tests (B1, B2, B3, X1, IT) · B: loader integration (L0, L1, T, CFI) · C: host/mm + adapters (A, M1, M2, M3) · D: proc/vec/signals/segments + entry (V1, V2, V3, S, E1) |
| 5 | as 4, plus E: the 11.0 tier (X2a), E1 and the interface-test console runs |
| 6 | as 5, plus F: takes M2's Linux-side port; C keeps M1, M3 and the adapters |

Contracts fixed in week 1: `core/include/lkl_target_ops.h`, kimports 5 / kabi 11, the raw-table schema, the
`module_context_v1`/stage-0/forward-page contract, the per-test reporting protocol.

---

## 10. Risks and open questions

### 10.1 Risks

| # | Risk | Retirement |
|---|---|---|
| R1 | PS5-only code never executed natively (AGENTS.md:77) | host tests + S2 + coverage ledger; console steps smallest first |
| R2 | Sony `pmap_protect/remove` overrun on an unaligned end (RA §2) | whole-group adapter; host mock asserts on violation; T0 check that the core reaches pmap only through it |
| R3 | wrong interruptible bit → unkillable payload | `PCATCH` 0x1000 from the survey; host test; host double-translation test; kill-during-sleep case in S3b |
| R4 | a kernel→core callback site is CFI-checked (kernel-text range) with no free landing, or landings need a Q4 ruling | DN7 census before S3a/S3b; nothing installed at a site without a verified route |
| R5 | stage-0 leaf writes behave differently from the loader's (HV state, CFI on the copy's entry) | same write/sync/re-walk sequence as `LDR:phase3_runtime1060.c`; host test of the leaf plan; first S3a run reports the re-walk result before any test |
| R6 | a killed driver leaves kthreads/callouts running | `process_exit` teardown; S3b proves "nothing running" |
| R7 | handshake-pid admission attaches the wrong process | name + credential + never-attached + blocked-in-handshake checks; host negative cases |
| R8 | one session per boot slows console iteration | bundle questions per session (AGENTS.md:30 bisect rule still applies) |
| R9 | quartet port touches Linux mm hooks shared with FreeBSD | Kconfig-off byte-identical objects (§5.5) |
| R10 | kernel panic on console | crash-ring address, per-test reporting, two-crash stop rule |
| R11 | per-process thread cap 512 (`max_threads_per_proc`) limits Wine/desktop | report as a known limit; raising it is a console-setting change needing review (RA §1) |

### 10.2 Open questions

| # | Question | Owner |
|---|---|---|
| O1 | E27 (§6.2) | user research |
| O2 | AGENTS.md:18 and plan §2.2/Q14 scoped to the FreeBSD targets for quartets | Main (owner edit) |
| O3 | Plan §2.0 "one identical blob" superseded by the separate build | Main/user |
| O4 | DN7 census results (§6.3) | user research |
| O5 | data-slide binding rule; A-list live values (§6.4) | user research |
| O6 | stage-0 variant C or C′ (§3.3) | Main/user |
| O7 | approval path for the loader ELFs, drivers and containers (`ps5/loader_run.py` run record) | Main/user |
| O8 | handshake admission rule for `ATTACH_CONTROLLER` (§3.3) as the reviewed change | Main review |
| O9 | may the core install kernel-text landings (rewriting int3 padding) for CFI-checked callback sites, as the user's loader does (plan Q4) | user |
| O10 | replace the stale compatibility JSONs in `~/lkl-freebsd` with the complete ones from `~/ps5_kernel` | Main/user |

## 11. Review of the assessment (revision 1 findings, updated)

1. **The PS5 base is FreeBSD 11.0, not the 11.4 KPI.** The assessment cites `JO[loader.moduledata_t]` dependency metadata
   `1100122` but treats differences against native 11.4 as Sony deltas. `1100122` is exactly stock 11.0-RELEASE
   (releng/11.0 `sys/sys/param.h:61`), and several items match stock 11.0: two-argument `sv_fetch_syscall_args` with no
   `td_sa` (11.0 `sysent.h:122`; 11.4 `sysent.h:122`, `proc.h:349`), `MTX_UNOWNED` 4 (11.0 `mutex.h:70`; 11.4 `mutex.h:68`
   = 0), no `fr_flags2` (11.4 `proc.h:986` only), no `kern_socket`/`kern_listen` (11.0 `syscallsubr.h`; 11.4 :154, :263),
   `sysentvec` ending at `sv_trap` (11.0) vs `sv_hwcap2` (11.4). Consequences: (a) a stock 11.0 VM tier runs those PS5 shapes
   natively (§7.2); (b) `fr_flags2` handling belongs in the baseline, not in a conditional branch; (c) "the core targets the
   FreeBSD 11 KPI" (AGENTS.md:41) is really the 11.4 KPI. Sony-specific items remain (PCATCH 0x1000 vs stock 11.0 0x100,
   11.0 `param.h:216`; one-input thread allocators vs stock 11.0's three-input `kern_thr_alloc`, 11.0 `syscallsubr.h:240`;
   the user-pointer `kern_sigaction` vs stock 11.0's kernel-pointer one, 11.0 `kern_sig.c:651`; trapframe 0x110; 16 KiB pages).
   X0 classifies the rest.
2. **Memory port: 4–8 days is too low.** The scheme is proven, but ~2,900 lines of old logic must be re-hooked into a
   redesigned, synchronous projector and old `memory.c` hook sites that were removed (§5.5). Plan 12–20 days including the
   per-PTE stage and the FreeBSD-unchanged proof.
3. **Memory port is not on the P1/P2 path.** The assessment's critical path puts the memory-mechanism port before P1
   (assessment §6.2). P1 places the blob and runs control ops on the payload only; P2 boots LKL using RAM allocation and KVA
   (M1), not user mappings. The quartet port gates P3. Moving it off the P1/P2 path lets the console answer placement, vector
   and boot questions earlier.
4. **181 b IDs overstate distinct work.** 39 loader b IDs alias b imports, 3 alias other imports, 11 are the native loader's
   file-reading path that the PS5 replaces with payload placement, 6 are ifacetest-only types: about 122 distinct adaptations
   (§4.3 / revision 1). The day estimate is not driven by the raw count, but test planning is: the 11 native-loader IDs need placement tests,
   not shims.
5. **"Core-owned 4 KiB protection" needs interfaces the inventory does not contain.** Hardware per-4 KiB narrowing inside a
   Sony 16 KiB mapping needs a PTE-locate and a TLB-invalidate primitive (DN1/DN2); the b-listed `pmap_protect` cannot do it
   (its 16 KiB stride is the R2 hazard). The survey has since supplied both (RA §2).
6. **Interfaces missing from the discovery list.** Beyond DN1/DN2: RWX placement/lifetime (DN3), handler capability (DN4),
   firmware binding (DN5) and a kernel-pointer signal-action route (DN6) gate P1/P3 but are not among the 36 pending IDs.
7. **New scope the 53–90 does not price.** The separate PS5 build, per-target contracts/tooling and emulation tiers add 15–22
   days (§9.3). Total 80–127.
8. **Agreement.** The assessment's category accounting for its snapshot (430/181/9/6/16/12/24, 650/7/28 join; superseded by the
   complete JSONs, §4.3), its refusal to read nulls as
   absence, its refusal to bypass the usercopy gate, its keeping of the syscall-helper facility off the PS5 bootstrap path, and
   its runtime-only evidence boundary (§6.4) are correct and adopted unchanged.

Updates from the survey: item 1 is confirmed by RA §3–§5 (two-argument fetch, unowned mutex 4, 0x30-byte fork request,
syscall-body socket entries); item 5's interfaces now exist (RA §2: selector formula, `pmap_invalidate_4k`); item 6's DN3–DN6
are resolved with adapters (§6.1), and DN7 (CFI) is new.

---

## 12. Files this plan creates or changes (when implemented)

New: `core/include/lkl_target.h`, `core/include/lkl_target_ops.h`, `core/target/{freebsd,ps5}/` (PS5: adapters, `ps5_tables.c`,
`stage0.S/.c`, `entry_ps5.S`, `lifecycle_ps5.c`, `mm_proj_target.c`, `mm_pte.c`), `config/lkl-ps5.config`, `kernel/mm/lkl_quartet.c`,
`kernel/arch/lkl/kernel/ext_user/mm_quartet_{blocks,reconcile}.inc`, `ps5/tables/ps5-10.60.json`, PS5 driver
and controller sources under `ps5/`, the host collector in `ps5/live/`, `tools/ps5-compat-join.py`, `tests/core_target_policy_host.py`,
`tests/ps5_shim_host.c`, `tests/ps5_blob_pack_host.py`, `tests/kernel_quartet_host.c`, `artifacts/ps5/*.json`,
`docs/BSD_INTERFACE_INVENTORY_PS5.md`.
Changed: `core/build/core.mk`, `core/build/{build,kernel,pack,bundle,private}.py`, `core/include/{lkl_core_abi,lkl_kimports,lkl_kabi}.h`,
`core/entry/{entry.S,keep.c}`, `core/vec/{vec_syscall,vec_build}.c`, `core/proc/{proc_xstate,proc_start,proc_thread,proc_core}.c`,
`core/host/{host_mem,host_stack}.c`, `core/mm/mm_proj.c`, `kernel/arch/lkl/Kconfig`, `kernel/arch/lkl/kernel/ext_user/*`,
`kernel/mm/memory.c` (hook sites only), `kmod/lkl_loader/{lkl_tables,lkl_loader}.c` (target validation, new shared imports),
`kmod/lkl_ifacetest/` (target-aware build), `tools/ps5-table-check.py`, `tools/bsd-iface-inventory.py`, `scripts/kvm-kmod.py`
(`--tier 11.0`), `docs/PS5_TABLE_CHECK.md`, `docs/KERNEL_LKL_KPI.md`, `docs/KERNEL_LKL_PLAN.md`, and after approval
`ps5/loader_run.py`. AGENTS.md is edited by its owner (O2). Nothing in the user's loader changes.
