# Patches for the standalone module loader (firmware-table release)

The user's loader tree (`~/inneros/InnerOS-Loader`, README there) is **never modified**. Our changes are patch files that
`ps5/build_module_loader.py` applies to a build copy under `build/ps5loader-<label>/src`. The copy is staged only from
files whose SHA-256 match `loader.lock.json` (the user's `SHA256SUMS`; the tree's `README.md` is documentation and does not
match its listed hash, recorded in the lock). If the user changes the loader the build refuses until the lock is reviewed.

| Patch (apply in numeric order) | Knob (default OFF) | What it is for |
|---|---|---|
| `standalone-00-build-knobs.patch` | none | `EXTRA_CFLAGS` in the Makefile and `HEADERS += loader_*.inc`; always applied by the builder; no code change |
| `standalone-10-ack-channel.patch` | `-DPHASE3_ACK_CHANNEL` | the loader listens on TCP 9634 **before touching the kernel**, accepts one collector (poll-bounded 150 s, no spinning, else status 20), then every `p3phase`/`phase` marker and new bootstrap markers (`bootstrap-pmap`, `bootstrap-plan` (abort gate before the first PTE write), `bootstrap-ptes-applied`, `bootstrap-sync-done`, `prealloc-fired`, `prealloc-journaled`, rollback failures) is sent as `PHASE3_ACK name a=.. b=..` and waits for `K` (30 s I/O timeout); the terminal `PHASE3_RESULT` line goes to the socket as well as stdout. The collector (`ps5/loader_ack_collector.py`, started by `ps5/loader_run.py`) fsyncs each line before the `K`, so the last durable marker names the last step reached if the console is lost. This is the log-capture hook; kernel crash dumps and host/guest kernel logging are separate arming steps of the run (AGENTS.md) |
| `standalone-20-iface-test-mode.patch` | `-DPHASE3_IFACE_MODE` (requires `PHASE3_ACK_CHANNEL`, `#error` otherwise) | port of the old `interface-test-mode.patch`: the 64-byte clone-vector extension (`ps5/iface/runtime/clone_extension.h`, offsets +0x200..+0x238, stamped and read back **before** `proc->p_sysent` is published) and the post-ACTIVE per-case dispatch loop `iface_run()` (`ps5/iface_runtime_mode.h`) driven by `tools/lkl-ifacetest/ps5_iface_gateway.py`; the loader never detaches after a timeout/crash case. Needs `-pthread -I$ROOT/ps5` (added by the builder) |
| `standalone-30-segment-permissions.patch` | `-DPHASE3_SEGMENT_PERMISSIONS` | PS5_PORT_PLAN §3.4 option A: the journal's per-page `final` PTE follows the blob's segments (RX for X, RW+NX for W, R+NX for R and uncovered pages; router page and XOTEXT rule unchanged) so a core with writable data needs no stage-0. Not needed for the interface-test module (its segments are all RX). **Unproven on the console** |
| `standalone-40-core-mode.patch` | `-DPHASE3_CORE_MODE` (+ `-DPHASE3_CORE_STAGE=N`, default 0; needs ACK; exclusive with the interface mode) | the core run: replaces the hello call by the staged 504 call (`rax=504 rdi=2 rsi=TEXT_BASE rdx=stage r10=DATA_BASE r8=pid r9=0`), records rax, rdx (the module's stage status word, td_retval[1]) and carry as ack markers, and **always** (success or any mismatch, before cleanup) reads the core's header and log ring out of the retained image with `kernel_copyout` (read-only) and sends them as `PHASE3_ACK ring-header\|ring off=<16 hex> len=<4 hex> <hex>` lines for `ps5/core_ring.py`. Before the call it sends `core-image`/`core-ring-location` (kernel address + size of the ring) so a kernel crash dump can be searched for it. Header offsets (Ps5Core): magic +0, log_off +0xc0, log_size +0xc8, header 0x130 |
| `standalone-50-klog-capture.patch` | `-DPHASE3_KLOG_CAPTURE` (needs ACK) | bounded read of the console kernel log `/dev/klog` before and after the run (O_NONBLOCK plus alarm(), <=64 KiB, no thread, no writes) sent as `PHASE3_ACK klog-pre\|klog-post` lines. **Sony `/dev/klog` exclusivity, history and loss semantics are unproven** (the old `ps5/klogsrv` payload was built, never launched); failures are only markers. Host-tested against a fake device |
| `standalone-60-reinit.patch` | `-DPHASE3_REINIT` (needs ACK) | re-init without reboot, see below. The FIRST run of a boot must also be a REINIT build (v2 router, FINI in the context) |
| `standalone-70-session-mode.patch` | `-DPHASE3_SESSION_MODE` (needs ACK, CORE_MODE, REINIT; replaces patch 20, never with `PHASE3_IFACE_MODE` or `PHASE3_CORE_STAGE`) | one ELF for a whole boot: what each run does with the blob is read, before any kernel contact beyond the stock preflight, from `/data/module-loader/session.cfg` (`mode=iface digest=<64 hex>` or `mode=core stage=<0\|1\|2\|none> digest=<64 hex>`; exact one-line grammar, digest = the blob header's own digest so a stale config cannot steer another blob; any deviation = status 69, nothing touched). `iface` = patch 20's clone extension + `iface_run()`; `core` = patch 40's staged call with the stage taken from the config (`none` = plain hello for the M1 container: no status word expected). `ps5/loader_run.py --session iface\|core:N\|core:none` writes and uploads the config between blob and ELF |
| `standalone-80-session-loop.patch` | `-DPHASE3_SESSION_LOOP` (needs SESSION_MODE; also sets a 12 h accept window for the next step (it was 15 min: the resident loader vanished between sessions)) | ONE bootstrap per boot: the loader process stays alive between modules. The install keeps the bootstrap's scratch page (the pipe fd) and the later steps re-init in the SAME process (`reinit-reuse-bootstrap`: no PTE writes, no all-core sync). After each step the loader listens again (new collector) and re-reads `session.cfg` and the blob; `mode=end` leaves the loop. `ps5/loader_run.py --more` (loader stays resident), `--continue-session` (upload blob+config only, no ELF, no launch), `--session end` (no blob). Rationale: `ps5/iface/reinit-bootstrap-analysis.md` (run55k wedged in the 6th bootstrap of a boot). Host/builder/console-gate tested; the loop itself is UNPROVEN on the console |
| `standalone-99y-temp-route-trace.patch` | `-DPHASE3_TEMP_TRACE` (needs ACK, REINIT; `-DPHASE3_TEMP_HEARTBEAT` additionally) | re-arm trace for the wedge-#3 class (docs/PS5_FIRST_CORE_RUN.md): ack markers only, no kernel-executed byte changes: `loader-clock` (a = CLOCK_MONOTONIC ns, b = per-boot re-arm ordinal) at every re-init and `temp-syscall-begin` / `temp-syscall-return` (a = size / carry<<32\|result, b = ns) around the temporary syscall of every re-init handler; the heartbeat knob adds a thread sending `temp-hb` every ~1 ms while the syscall is outstanding (changes the concurrency of that window, so a separate knob). Knob off: `.text/.rodata/.data/.data.rel.ro` byte-identical to core15 (receipt `section_comparisons`). |
| `standalone-99h-reinit-hold.patch` | `-DPHASE3_REINIT_HOLD` (needs REINIT; apply AFTER 99y), `-DPHASE3_REINIT_HOLD_ONLY` (needs HOLD) | a module of THIS digest is already installed, ACTIVE and idle (a previous loader process died while attached: the existing dead-attachment recovery of the re-init binding clears the record first, only kernel reads/writes of the router global, attachment record and module state): the run touches nothing else (no FINI, no landing/leaf write, no temporary route, no all-CPU sync, no bootstrap/exec page), sends read-only `reinit-hold-global/-global-proc/-module/-module-calls/-module-proc/-attachment/-digest-*` markers and returns status 0 with `reinit-hold-same-blob`; the router is LIVE and idle, what the foreground app's `ml_attach` needs. HOLD_ONLY (recovery tool) refuses (`reinit-refused a=10`) instead of continuing into a normal re-init when the digest differs or the state is not idle/ACTIVE. Knob off: sections byte-identical to core16 (receipt `core18off`). Host: `tests/ps5_loader_hold_host.py`. |
| `standalone-99zs-reinit-soft.patch` | `-DPHASE3_REINIT_SOFT` (needs REINIT; sorts after 99y/99z, before 99zz), `-DPHASE3_REINIT_SOFT_ONLY` (needs SOFT) | SOFT same-blob re-init: a core that has BOOTed can only be made bootable again by a new INIT from the blob's initial data (its lifecycle NONE -> BOOTING -> RUNNING -> HALTING -> HALTED/DEAD is one-way; hold cannot help: BOOT then gives EBUSY). Clean HALT does not change the loader module state: it remains ACTIVE (7). The next same-blob loader runs FINI, drains, rewrites only writable segments through their virtual addresses (each page first checked present + writable + NX + not XOTEXT: no leaf changes), moves FINALIZED -> LOADED -> PREPARED, then runs attached INIT + stage to restore ACTIVE. If that loader stops after PREPARED (3) but before INIT, a subsequent same-blob loader accepts PREPARED only when init/hello counters and reserved are zero and the router/module are idle and unquarantined; it skips FINI, drains, then repeats the writable-data reset and INIT. Unsafe states still refuse. NO landing write, NO leaf write, NO temporary route, NO sync/IPI, NO bootstrap/exec page (`landings`/`leaves` are NULL in the soft ops; the host test installs tripwires on the real function). A different blob takes the normal re-arm (SOFT_ONLY refuses: `reinit-refused a=13 b=2`). Markers: `reinit-soft-refused[-page]`, `reinit-fini-before/after` (ACTIVE only), `reinit-finalized`, `reinit-soft-prepared`, `reinit-soft-status`. Host: `tests/ps5_loader_soft_host.py` (REAL reinit_run_soft against a fake kernel: transitions, tripwires, kill sweep, 8 mutants). |
| `standalone-99zsr-fini-retry.patch` | none (needs 60-reinit; sorts after 99zs, whose FINI call it also takes over) | FINI of an ACTIVE module is called again while the core answers EBUSY (its own bound ran out: HALT of what still runs, the process_exit drain, a kernel thread leaving the blob text; after the exit handler was unbound the core is half-finalized and only a later FINI completes it). The loader can see the condition only through FINI's own return (on EBUSY `rdx` is not a status word: `reinit-fini-after b=0`), so it waits 1 s and calls again, at most 8 calls, then status 61 as before. Between calls the module is ACTIVE again, so a loader killed during the wait leaves the state the next run expects. A call that could not be issued is still refused at once (61) and any other result still quarantines (62). Markers: `reinit-fini-busy a=<call> b=<FINI step the core last entered>` (header `fini_step_off`; `ps5_stage.c` FINI_STEP, e.g. 5 = HALT, 8 = exit unbind, 12 = leavers, 13 = seal; ffffffffffffffff = unreadable), `reinit-fini-wait a=<call> b=8` (the manager shows that it waits for the previous session to stop), `reinit-fini-gave-up a=8`. Works with any resident core: nothing in the core changes. `tests/ps5_loader_fini_retry_host.c` drives the patched `reinit_run` and `reinit_run_soft` with a fake FINI. |
| `standalone-99zt-reinit-auto.patch` | `-DPHASE3_REINIT_AUTO` (needs HOLD, SOFT, CORE_MODE; default off) | Before HOLD, reads the core header's `booted_off` and its `lkl_keep.booted` word using `kernel_copyout`; this is the same bit returned by `LKL_CTL_STATE.booted`. An unattached loader cannot call the core's syscall route, so an unreadable or unknown status refuses rather than guessing. Same digest, ACTIVE, idle and `booted=0` holds; `booted=1` falls through to SOFT. Different digest takes the existing full re-arm with LOCAL_SYNC/LAYOUT_PAD. `ps5/release/loader.json` records this knob, the release paths and patch chain; `tests/ps5_loader_auto_host.py` gates the status read and routing. |
| `standalone-99zzz-layout-pad.patch` | `-DPHASE3_LAYOUT_PAD` (needs LOCAL_SYNC + SEGMENT_PERMISSIONS) | All-zero padding in a new executable segment stays NX when previously NX; the journal retarget and role collector use the same rule. `layout-pad-nx` reports pages kept NX. The historical standalone pad test (`tests/ps5_loader_pad_host.py`) gates behavior without the later layout-reload patch; real nonzero code can be reloaded with the patch below. |
| `standalone-99zz-local-sync.patch` | `-DPHASE3_LOCAL_SYNC` (needs REINIT and SYNC_PMAP) | Pins the loader thread and performs a local CR4.PGE flush instead of Sony's unbounded all-CPU visibility routines. The historical standalone local-sync gate refuses NX→X changes before FINI; patch 99zzzz replaces that gate with targeted cross-CPU invalidation. Host: `tests/ps5_loader_localsync_host.py`. |
| `standalone-99zzzz-layout-reload.patch` | `-DPHASE3_LOCAL_SYNC` (existing knob; sorts after layout-pad) | Snapshot changed writable/executable protections before FINI; after the writable/NX copy and published final leaves, invoke the production projection-revoke `pmap_invalidate_4k(kernel_pmap, va)` for every page whose W or NX bit changes, before reinstalling landings. Final journal words become the next reload's stored layout. The pre-FINI journal scan validates its bounds and reads at most 128 entries per copyout; `layout-journal-begin a=<first index> b=<address>` and `layout-journal-end a=<first index> b=<copyout status>` bracket every chunk. A failed read or ACK refuses with `a=11` before FINI; a kernel copyout that never returns still cannot be timed out safely by the loader. Interrupted FINALIZED resumes invalidate the whole image. The per-leaf kernel primitive shares projection revokes' no-timeout liveness risk. Host: `tests/ps5_loader_layout_reload_host.py`. |
| `standalone-9a-drop-dead-kdlsym.patch` | none | Removes the unused 10.60 kdlsym symbol slots and gadget table/lookup helpers, plus the uncalled legacy `pmap_kextract`/`get_proc_pmap` paging functions. The following patch removes the remaining fixed DATA_CAVE use. Applied after all other release patches. |
| `standalone-9b-fw-table.patch` | none | Refuses before kernel mutation unless a verified firmware/SoC/build/ID-set cache entry matches the live kernel, builds the shared wire table, binds all loader offsets/bytes through registry IDs, and passes a pinned table at 504 `uap[3]`. Replaces the DATA_CAVE with a mapped pipe bootstrap buffer, kernel-malloc scratch passed via module context ABI 2, and an atomically persisted, boot-keyed locator. Copies an interface wire table into the module image's declared reserved RX slot before changing page permissions. |
| `standalone-9c-xom-guard.patch` | none (needs 9b and 99z) | Before the first kernel-text read (it runs between `profile-preflight-end` and `stock-preflight-begin`, and gates the `diag-getpid` text read), reads the page-table LEAF of the first and last text pages and the CFI thunk pages with data-only reads. A leaf with `XOTEXT` (bit 58) set means kernel text is still execute-only, i.e. the hypervisor defeat (byepervisor + rest/resume) was not run this boot: the loader acks `xom-guard-fail` (a = the PTE, b = the address), logs to stderr and the pre-blob flight, sends a notification (`hypervisor defeat (byepervisor) not run this boot`) and exits with `PHASE3_RESULT status=75` WITHOUT touching text. A leaf that cannot be read is status 76 (`xom-guard-unreadable`, fail closed). On pass it acks `xom-guard-ok` (a = the first text leaf, b = pages checked). Review: `local://xom-guard-review.md`. The user ordered this stop; it is not a demand to reboot, and nobody removes or weakens it. |
| `standalone-9d-old-core.patch` | none (needs 60, 95, 96, 99zs, 99zsr, 99zz, 9b; applies last) | A launch over an old core ends with a running core. (1) A core up to v0.1.72-pf210 answers FINI with 32 when the table is not of its own ID set, as after an update: FINI is asked again with the core's own table, found in its image (`reinit-fini-core-table`). (2) A quarantined, attached or half-finished module is put back to a state the re-init starts from as soon as nothing is inside it (`unquarantine-*`); an app that is still exiting is waited for, up to 60 s. (3) The quick same-blob path is taken only when the landings are installed: a re-arm that stopped in between (64-68) is done in full. (4) When the old core still cannot be used, its state and log are sent (`old-core-*`, `ring`), it is left alone with its memory (about 65 MiB, plus what it holds), and the fresh path installs a new one. (5) Landings with an earlier core's stub are reset instead of refused (`cfi-landing-heal`, `temp-landing-heal`). (6) Before a new core is installed beside an old one, the disks are taken from the old one: every file its kernel process `lkl` has open to write loses `FWRITE`, which `fget_write` checks on every `kern_pwritev`, all of them before anything is waited for, and writes already under way get 30 s together (`old-core-disk-taken` a = references and index, b = ms waited so far). Test: `tests/ps5_loader_launch_host.py`, the whole loader on a simulated kernel, killed at every marker. |

### Firmware cutover and offline gate

The loader reads `/data/inneros/core/fw/<identity-sha256>.json` only when its `state` is `verified`, its identity digest and compiled ID-set digest match, and its firmware, SoC and **actual mapped-kernel build string** agree with the running kernel. Missing or invalid entries return `PHASE3_RESULT status=71` with a cache-specific error (71 means only that; the launcher reruns `discover.elf` on it). Other table failures have their own statuses: 72 = live boot identity for the module locator unreadable, 73 = cannot retain the table in kernel memory after preallocation, 74 = retained table missing or unreadable; no fixed 10.60 fallback remains. The profile, paging, CFI pair bytes, sync call offsets and inherited interface clone offsets read the validated wire table. Both core 504 HELLO and FINI dispatch receive the kernel-resident table through `uap[3]`. An interface blob must declare its reserved, page-aligned zeroed table slot at container byte 208 (`PS5FWS1\0`, image offset, capacity); it is populated and read back while still writable, then sealed RX.

The loader fsyncs `/data/inneros/core/loader-preblob.log` before and after klog capture, firmware-cache selection, profile validation and blob open, with matching ACK markers. It also records candidate filenames and 8-MiB build-string scan offsets. This precedes the compositor's `flight.bin`: retrieve it after reboot if `kernel-bases` is the last ACK. The build-string scan reads only present, non-XO/NX pages within the verified `ps5.const.kernel_image_bytes` envelope.

No fixed kernel DATA_CAVE remains. Before kernel malloc is available, a single 64-KiB write grows a separate pipe buffer; the loader reads the pipe's buffer pointer/capacity through table offsets, checks capacity and each page's writable mapping, and uses that buffer only for the temporary sysent/vector clone. Once malloc works, durable runtime/locator/clone storage moves into allocated mapped kernel scratch pages (`scratch_base`, `scratch_size` in module context ABI 2); no state remains in the pipe after bootstrap. A later process reads `/data/inneros/core/module.locator` only for the same `kern.boottime` and kernel text base and validates module magic/generation and pinned memory by `kernel_copyout`; a stale/unreadable locator never becomes an unverified kernel address. The locator is written by fsync + atomic rename. **UNPROVEN ON CONSOLE:** FreeBSD pipe's BIG_PIPE_SIZE growth and capacity, writable mapping continuity, the live kernel image build-string scan, kernel scratch's long-term lifetime, and the boot-keyed file's crash/reboot persistence.

Foreground clients call `uint64_t ml_fw_table_kernel(void)` from `include/ml_lib.h` after successful `ml_attach()`. It reads the retained pointer slot in the live module state, requires a canonical aligned kernel address, and compares the kernel table bytes against the verified owned table; it returns zero on any failure (including an unattached client). Pass the nonzero result as the fourth argument (`a3`, syscall register `r10`) of each core `ml_dispatch` call, never `KERNEL_ADDRESS_DATA_BASE`.

The PS5BLB1 header's historical `firmware_mask` slot now identifies the compiled table schema
and ID set (the first eight SHA-256 bytes, little-endian, with the schema XORed into its top
byte), not a firmware number or a permissive version mask. The loader accepts it only when
it matches the generated ID-set compiled into its validator; the verified live table is
separately checked against that same full SHA-256 and schema before any blob is examined.
An old `firmware_mask=1` blob is refused and must be repackaged for the table-backed loader.

Offline test: `python3 tests/ps5_fw_loader_host.py` stages the release patch chain into a private directory, generates the golden 10.60 wire table, runs the patched loader's `make host-smoke`, and compiles its cache/profile and atomic boot-keyed locator logic against a fake kernel. Cases cover absent/unverified/mismatched identity, 10.60 CFI/profile/struct values, a stale boot, invalid module generation and corrupt locator checksum. This does **not** execute kernel PTE transitions or prove pipe growth, real 504 invocation, on-console physical mappings or recovery after process death. Build the release ELF without launching it using `python3 ps5/build_module_loader.py --toolchain sdk-host --release ...` with `ps5/release/loader.json`'s patch/knob/define lists.

With knobs off, the earlier optional patches preserve the unpatched ELF sections. The unconditional
`standalone-9a-drop-dead-kdlsym.patch` deliberately changes `.text` and `.rodata` by removing dead code and tables;
section identity with an unpatched build is no longer expected.

## First interface run: reduced catalog (withdrawn ban)

`tools/lkl-ifacetest/ps5_run1_catalog.py` derives the first-run catalog from the full one using `ps5/iface/run1-exclusions.json`. Excluded
cases keep their index, become host-recorded `FORBIDDEN` (never sent to the console) and are never dispatched by the module (the
family headers are still compiled whole, so their macros exist; the generated dispatcher answers NOT_IMPLEMENTED without entering
the fixture). Since the 2026-11-19 wedge (`ps5/iface/session1-case129-analysis.md`) a case is judged on EVERY binding it can reach: its own
rules (callback phase, memory mapping, process enumeration, user copy gate, E27) AND the `binding_classes` (memory mapping, process chain, user copy,
VFS/fd, network, locking/sleep, fork/exec/signal, shm/JIT/mmap) matched against its typed binding, all its supporting bindings and its static
call plan; the audit re-derives this independently. 57 of the 364 executing cases remain (37 family: layout_entry, layout_trapframe, function_mem,
layout_constants_sizes; 20 live layout/time/random reads); 307 are excluded. The loader additionally refuses THREAD owners and +CLONE/+FAULT/+REENTER
modes unless built with `-DPHASE3_IFACE_CALLBACKS` (`ps5/iface_runtime_mode.h`).

## Capture assessment (AGENTS.md: crash dumps, host kernel log, guest kernel log)

The branches `dumpimpl*`, `hostlog-*` and `m161-klog-193c17b6` were built for the retired supervisor: in-process USER-space crash dumps of
the supervisor/zygote/runner processes (`host/freebsd/crash_dump*.c`, native FreeBSD proof only) and a `/dev/klog` reader thread /
the standalone `ps5/klogsrv` payload (TCP 3232, built, never launched on the console; Sony exclusivity unknown). None captures a kernel
panic of the in-kernel core, and none can be ported unchanged. The kernel crash-dump tools named in `KERNEL_LKL_PLAN` (`ps5/recover-crash-keys.py`,
`ps5/receive-kernel-data.py`) exist in no branch of this repository. What the loader can do is covered by patches 10, 40 and 50: durable
marker stream, `kernel-bases` (text/data base) and the retained block addresses for reading a dump offline, the core's ring address and its
read-out before any crash, and the optional `/dev/klog` capture.

## Toolchain and reproducibility

`sdk-host` (default): the pinned SDK (`ps5/sdk.lock.json`, v0.44) over the host clang-18/lld-18. The user's tested
`module_loader.elf` was produced by exactly that toolchain (its `.comment`: Ubuntu clang 18.1.3, LLD 18.1.3), and an unpatched
build here has identical `.text/.rodata/.data/.data.rel.ro/.dynstr` (the only differences are debug paths). `container`
(`ps5/env/run`, clang 23.1.1) generates different code (`.text` 0x1879e vs 0x19d36 bytes): it builds but is not the proven
codegen. `--verify-reproducible` builds twice in different directories (`-fdebug-prefix-map`) and requires identical ELFs.

```
python3 ps5/build_module_loader.py --label ack --patch 10-ack-channel --enable-knob PHASE3_ACK_CHANNEL --verify-reproducible
python3 ps5/build_module_loader.py --label iface --patch 10-ack-channel --patch 20-iface-test-mode \
    --enable-knob PHASE3_ACK_CHANNEL --enable-knob PHASE3_IFACE_MODE --verify-reproducible
```

Output `build/ps5loader-<label>/{module_loader.elf,receipt.json}`. The receipt is the recorded source state: loader lock and
`SHA256SUMS` digests, patch hashes, knobs, repo-owned headers compiled in, toolchain, section hashes, and `source_state`
(hash of all of it). `receipts/` holds copies of the receipts of ELFs proposed for the console.
The release workflow passes `--release` (`-O2 -g0 -DNDEBUG`); local diagnostic
builds keep the standalone loader's debug flags unless `--release` is requested.

## Frontend session source archive

InnerOS tags built with the standalone loader configured publish `frontend-session-src.tar.gz` alongside `loader.elf`
and `loader-receipt.json`. `loader.manifest.json` lists the archive and its size. Its layout mirrors the source inputs
staged by the frontend's `compositor/tools/stage-session.sh`:

- `loader/`: `ml_lib1060.c`, `phase2_router1060.c`, `phase3_module1060.c`, `firmware_profile1060.c`, `kdlsym.c`,
  `paging.c`, `util.c`, and `include/ml_lib.h`, plus the other C, header, inline and assembly files and `COPYING` at
  their original relative paths. These are from the patched `src/` used for the `ps5/release/loader.json` build,
  without generated objects or binaries. Point `LOADER_SRC` at this directory for manual staging.
- `app/`: `ps5wl_boot_core.c`, `ps5wl_donate.c`, `ps5wl_donate.h`, `ps5wl_rammap.c`, and `ps5wl_rammap.h` copied from
  `ps5/app/` of the same InnerOS-Kernel snapshot as the core blob.

Extract at the frontend's session-inputs root and supply the matching core ABI headers separately from that tag's core
ABI release assets. No `src/` wrapper, ABI headers, or prebuilt ELF are part of this archive.

## Running (never without Main's go)

`ps5/loader_run.py` is the only runner. Default is a dry run (offline gates only). A real run needs an entry for the exact
`--launch --confirm-launch <elf sha256[:16]>`, the idle
process baseline (`ps5/live/baseline-loader.json`: the resident hypervisor-defeat payload is part of it and the file stays unconfirmed, so every run refuses, until Main or the user fill `confirmed_by`), a RUNS.tsv row written before anything is uploaded, and it ends by confirming the
baseline again. Deployment is the user's procedure (FTP 2121 to `/data/module-loader/phase3_hello.blob` and
`/data/pldmgr/payloads/module_loader/module_loader.elf`, then `POST /loadpayload:`), implemented in `ps5/console.py`
(`loader-upload`, `loader-launch`, `idle`).

## `interface-test-mode.patch` (old loader, history)

It targeted the old carrier-era `~/ps5_kernel/byepervisor-module-loader-public` and is **not applied or buildable against
the standalone loader**. It is kept because `ps5/iface/ps5_bindings.json` cites its clone-extension hunk as evidence
(`ps5/iface/validate_bindings.py` requires that path); `tests/ps5_iface_clone_extension_host.py` asserts that
`standalone-20-iface-test-mode.patch` carries the same hunk. Use the `standalone-*` patches for every console run.

The interface-test module: build the reduced catalog (section above) with `tools/lkl-ifacetest/ps5_run1_catalog.py`, then
`ps5/build_iface_module.py --catalog <reduced> --image-bytes 67108864`; its `iface-module.blob` is what `loader-upload` puts at
`/data/module-loader/phase3_hello.blob` (init and dispatch shims still 500/504; dispatch now also answers the trivial FINI op 3, which
only a REINIT loader can route). The builder rejects any nonempty writable object or linked section before packaging the RX-only image.

## Re-init without reboot (`standalone-60-reinit.patch`)

A run on a boot that already has a module: **FINI** (504 op 3, only while the module state is FINALIZING) -> entries removed (all four CFI
landings back to int3, all-core sync) -> grace pause and the router/global in-flight counters read zero twice -> restore the journal's
original leaves -> zero the whole image -> copy the new blob (same `image_size`; with segment permissions the same per-page leaves) ->
rebuild routers/landings -> publish leaves -> install landings -> state PREPARED -> the normal attach, init (500) and the mode call.
FINI success = errno 0 AND `td_retval[0] == 0x0301060a1f`; after any other answer the module is ACTIVE again and the old core is left aside for a new one
(patch 9d). FINALIZED is resumable after a failed or killed run. The blob container is
unchanged (v1, `fini_offset` 0, two syscall records): FINI is the existing 504 dispatch with op 3. Host-tested: router machine code
executed on the host (`tests/ps5_loader_router_host.c`), the orchestration against a fake kernel with failure injection at every
operation and mutation checks (`tests/ps5_loader_reinit_host.c`). NOT tested offline: the live bindings in `loader_reinit1060.inc`
(TLB/CFI visibility, the real FINI, quiescence of other CPUs, a hung FINI).

With `-DPHASE3_SEGMENT_PERMISSIONS` a new blob may lay its segments out differently (an all-RX interface module replaced by a core with RW data pages): right before the publish step the journal's per-page `final` words are rewritten for the new blob (`reinit_retarget_journal`: only `final`, only differing words, read-back, idempotent; `original` is never touched; host-tested in `tests/ps5_loader_retarget_host.c`).

## One-boot session (`standalone-70-session-mode.patch`)

Run 1 installs (first run of the boot: iface module), every later run re-inits (with patch 80 in the SAME loader process, one bootstrap per boot; without it a new process, hence a new bootstrap, per run: capped at 2 loader runs per boot after the run55k wedge) (FINI of the previous module first). Sequence: `loader_run.py --session iface --collector gateway` (reduced-catalog module), `--session core:none --collector ack` (M1 hello container), `--session core:0|1|2 --collector ack` (M2a, stage N runs stages 0..N). All blobs must have the same padded image size (64 MiB). A pinned iface result (a case left callback state behind) quarantines the module and ends the session (reboot). A failed or ambiguous FINI also ends it. The three blobs have different segment permission maps (iface all RX; M1/M2a about 2.8k RX / 3.6k RW+NX / 9.9k R+NX pages), which is why re-init retargets the journal.

`PHASE3_RESULT status=` of the patched loader: 0 ok; 10 profile; 11 locator unreadable; 13 stock preflight; 14 blob open; 15 blob invalid;
16 exec page (also re-init); 17 allocation/journal; 20 no collector connected (nothing touched); 40-49 install; 46 attach/run (also the interface
mode's pinned-callback end); 51/52/53 stock resume (REINIT builds do not use resume); 69 session config missing/invalid/for another blob;
71 no firmware table; 75 kernel text still execute-only; 76 that check itself failed. Re-init (patch 60) failures 60-68 and 74 (its firmware table is unreadable) do not
end the run: the loader goes on with a new core (patch 9d), so they appear as the `a` of `old-core-aside`, and as a status only when this process
could not leave the old core's vector (62): the next loader process continues.
