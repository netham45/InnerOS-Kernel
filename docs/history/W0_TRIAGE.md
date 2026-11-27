# W0 triage: failures, classification, fix briefs, plan amendments

Read-only triage of the W0 batch `artifacts/ps5/20261023T002324Z-wave0/` against `EXECUTION_PLAN.md` (§6 W0, §8.2 W0 exit gate, §9.1 briefs). Nothing was built or run, and nothing touched the console. Anything not read directly in code, logs or artifacts is marked [INFERENCE].

**Tested build.** Runtime `089636a`. The tree also has uncommitted, unbuilt source fixes:
- `host/freebsd/worker.c`: `control_request_ops` as one `fwrite`;
- `ps5/metrics/wave_report.py`: requests reported as absent when a record is malformed;
- `tools/ext4-layout/{layout.c,ext4-layout}`: trace-eligibility filter;
- the W0 section of `INTEGRATION_16K.md`.

`EXECUTION_PLAN.md` itself is untracked.

**Inputs.**
- The final notes from W0_IO2, W0_P04, W0_P03 and W0_P02 (the P02 follow-up classifies the 1,204 whole-VMA failures).
- Run directories `20261023T0024*`–`003413Z`.
- Comparison runs: `20261022T184640Z-ubuntu-init` (pre-W0 best), `20261022T184509Z-xl4x9b-busybox-init` and `20261022T183812Z-xl4x9b-dynamic-translated` (pre-W0 gates), and `BENCH_SWEEP.md`.

---

## 0. Summary

| # | Failure | Class | Owner of the fix | One-line cause |
|---|---|---|---|---|
| 1 | Bench payloads exit 1: `lkl_image_unmount` EBUSY. Ubuntu also EBUSY | **(a)** | FX1 | The root unmount runs while guest-created submounts still exist: bench `/dev` (devtmpfs) and `/sys`; Ubuntu `/run/*`. The BusyBox stage unmounts only `/proc` and `/tmp`. Ubuntu's fixed list misses everything under `/run`. Separately, `put_super` never runs even when unmount "succeeds", so the `ext4_window` record never prints and every boot replays the journal |
| 2 | B3 `thread-budget` 64 → -8, 3 leftover handles | **(b)** W3 for the ENOMEM, **(b)** W1 for the runtime-wide abort. Gate wording corrected | — (P3.R/P3.T, P1.LC/P1.SP) | 64 per-slot 32 MiB CODE islands cannot fit in the one-sided ≤1.75 GiB translator reach above a low static anchor. The death of one runner is then mapped to a runtime-wide ENOEXEC |
| 3 | Ubuntu times out at 390 s, no SSH, pass point regressed about 6× | **(a)** regression, plus **(c)** procedure (image state) | FX2; plan amendment A3 | W0 instrumentation makes identical workloads 1.35–1.85× slower. The relaid Ubuntu root is also the *pristine* canonical image on its first boot, which is not the steady-state image the 184640Z reference ran |
| 4 | Ubuntu traced layout census fails (1,204 whole-VMA) | **(c)** plan/design flaw, plus **(a)** census/trace defects | FX3 (after ruling R10), FX2 (trace device id) | Per-segment residue placement breaks the whole-file congruence that glibc's and binfmt_elf's initial extent maps need. Holes are preserved. Past-EOF blocks are mis-scored as copies |
| 5 | No current B1 pure-user baseline | **(a)** procedure | IO; FX5 (metrics) | The old-binary B1 boot consumed B1's cursor. B2 (2 items) and B3 (6 items) are also incomplete |
| 6 | Diagnostics interleave with guest output; request ratio absent (724 malformed lines) | **(a)** | FX2 | One unbuffered pipe is shared by many writers. FreeBSD `PIPE_BUF` is 512 B, so the 1,016-byte "atomic" record in the uncommitted P0.3 fix is **not** atomic |
| — | Probe facts F1–F4 (and F5–F9, F11, F13) unknown | **(a)** | FX4 (reviewed probe) | The only probe launch (`233813Z-w0-f5-small`) lost the console. Its design differed from the proven zygote pattern |
| — | Worst waste 130,687,104 B, native census peak 2.59 GB | **(b)** W2/W3 | — | §4: "W0–W2 report counters only". Reported correctly |

**W0 cannot close on the current artifacts.** The gates are good: 5/5 PASS, orderly, 0 handles, `ps` clean. Every other exit item (1)–(5) is open. §6 lists the exact close sequence.

---

## 1. Failure 1: `lkl_image_unmount` EBUSY (class a)

### Evidence
- Every bench boot ends with `lkl_service_shutdown_failure … lkl_image_unmount … lkl_result:-16` after `leftover_handles:0`, `root_exit=0`, `orderly=1`, giving `FAIL busybox_init status=-5 … EXIT 1`. This holds for B2 `002926Z` (last 4 lines), B1-current `003320Z` and old-binary B1 `002524Z`.
- The BusyBox gate on the same ELF type passes (`002444Z`: `PASS … status=0`).
- Bench `run.sh` (`ps5/bench/run.sh:31-35`) mounts `proc`, `devtmpfs /dev`, `sysfs /sys` and `tmpfs /tmp`, then `exec poweroff -f`, which unmounts nothing.
- The BusyBox stage's cleanup (`ps5/stages/runtime_stage.c:932-939`) unmounts only `/proc` and `/tmp`, so `/dev` and `/sys` stay mounted under the root. `lkl_umount_blkdev` (`vendor/lkl/tools/lkl/lib/fs.c:316`) retries EBUSY for 1 s and gives up.
- Ubuntu: `ubuntu_cleanup` (`ps5/stages/ubuntu_stage.h:136-150`) uses a fixed list. Its `ubuntu_mount_cleanup` records show `"/run","result":-16` while all other entries succeed. systemd's `/run/lock`, `/run/user/*` and `/run/credentials/*` are not in the list.
- **Second defect, which hides W0 item 5's `ext4_window` counter.** `ext4_put_super` never runs, even on a "successful" unmount:
  - No log anywhere contains P0.6's `ext4_window windowed=… unwindowed=…` (`patches/lkl/0185…:370`) or the stock `EXT4-fs (vda): unmounting filesystem` line.
  - The passing gate *mounts* with `EXT4-fs (vda): recovery complete`, so the previous run never cleanly unmounted.
  - This predates W0: 184640Z shows `recovery complete` too.

  [INFERENCE] A superblock reference outlives the root umount. Candidates: the chrooted host task root, the moved seed/old-root mount (`0019-unmount-moved-block-device.patch`), or a lazily detached mount.

### Fix brief FX1: orderly unmount of the whole mount tree; `ext4_window` visible
Prepend §9.0 (W0, package "FX1").

**Owns:**
- `src/lkl/service.c`, `src/lkl/image.c`, `include/lkl_image.h`;
- `ps5/stages/ubuntu_stage.h` (delete `ubuntu_cleanup`'s fixed target list only);
- the `ps5/stages/runtime_stage.c` lines 932–939 (BusyBox cleanup block). Coordinate with FX2, which owns the rest of the file: FX1 sends its hunk to FX2 and the IO.
- An update of `patches/lkl/0185-ext4-16k-window-ownership.patch`, touching only vendor `fs/ext4/super.c`. Coordinate with nobody else; no other package edits 0185.

**Precedent:**
- systemd-shutdown `umount_all()`: parse `/proc/self/mountinfo`, unmount in reverse order, loop while progress is made, then remount the remainder read-only.
- util-linux `umount -R`.
- ext4's `lifetime_write_kbytes`, which is published at `sync_fs`.

**Change:**
1. In `lkl_service_shutdown`, before `lkl_image_unmount`:
   - `lkl_sys_sync()`.
   - Read the mount table through procfs. If none is visible in the host task's root, mount a private `proc` instance on a fresh directory under the root's `/run` (or `/`), read it, and unmount it.
   - Unmount every mount strictly below the root mount, deepest and most recently mounted first, with `umount2(path, 0)` (never `MNT_DETACH`).
   - Repeat while progress is made. Then `MS_REMOUNT|MS_RDONLY` whatever remains.
   - Emit one `service_mount_cleanup` record per failure, `{path, result}`, failure-only.
   - Delete the stage-specific fixed lists: BusyBox's `/proc` `/tmp` pair and `ubuntu_cleanup`'s targets loop. Keep its network teardown.
2. Make the root superblock actually go away before `lkl_sys_halt`:
   - Find which reference keeps `ext4_put_super` from running after a 0-returning unmount. Check the host task root/cwd after the `old_root_file` rehome (`service.c:1150-1177`), the moved CIDATA/seed mount, and `0019`'s moved-device unmount.
   - Remove that reference.
   - Acceptance evidence: `EXT4-fs (vda): unmounting filesystem` appears in the gate log, and the next boot of that image has no `recovery complete`.
3. In 0185, also print the `ext4_window` record from `ext4_sync_fs(sb, wait=1)` when the counters changed since the last print. Keep `put_super`. Also print one failure-only `ext4_window_unwindowed {ino, lblk}` record for each of the first 16 unwindowed allocations. The shutdown `sync` from step 1 then always publishes the counters, even if a later step fails.

**Acceptance (local):** stages build (`RUNNER_LOCAL_TRANSLATION=1 ps5/build-console-stages.sh`); LKL builds.

**PS5 (IO):**
- Every bench boot ends `PASS … EXIT 0` (B3's known-abort boots excepted, §2).
- The Ubuntu run has no `lkl_image_unmount` failure. It still times out at 390 s by design, so its status stays -110.
- Every log contains `ext4_window`, and the gate shows `unmounting filesystem`.

---

## 2. Failure 2: B3 `thread-budget` 64 (class b; W0 gate wording corrected)

### Evidence
W0_P04's chain in `003144Z-w0-B3/04-payload-log.stdout`:
- l.22127/22136: `runner_island_failed kind0 CODE length 33554432 result -12`;
- l.22143: `kind1 METADATA length 16777216 result -12`;
- l.22146: `native_control_dead_peer peer_exited=true`;
- l.22147-22148: `projection_scratch_retire_failed -3`, then `control_protocol_rejected`;
- l.22149: `linux_process_runtime_error … result -8`;
- l.23068-23071: `leftover_handles 3`, `before_kernel_halt -16`, `orderly 0`, `EXIT 1`.

Supporting:
- `worker.c:6846-6869` maps every protocol error to `-GUEST_ENOEXEC`.
- The heap held 11 × 16 MiB, plus 40 × 256 KiB translator stacks.
- The failure came at slot 42 while 64 threads were requested.

### Why this is expected at W0
- The reach is `LKL_EXT_USER_TRANSLATION_REACH = 7<<28` (1.75 GiB, `vendor/lkl/arch/lkl/kernel/ext_user/mm.c` near l.40).
- The anchor is guest code at 0x41f9ed (≈4 MiB, a static non-PIE fixture), so the window is practically one-sided.
- 64 slots × 32 MiB CODE = 2 GiB > 1.75 GiB before the heap (176 MiB) and guest mappings are counted. **64 threads cannot fit by construction**, and 500 certainly cannot.
- Which constraint actually returned ENOMEM (reach gap, protected-range ceiling or VMA allocation) is unproven (W0_P04). The arithmetic bound holds regardless.
- Per-thread islands are the TIW step-3 design. The plan removes them in **W3** (P3.T/P3.R: one domain, sectors, one translator stack). W3's gate already requires "ISLAND/sector requests per process independent of thread count" and budgets at 1, 64 and 500 threads.
- That one runner's death aborts the whole runtime (protocol error → ENOEXEC → `runtime_error`) is today's semantics. **W1** replaces it with C-FAULT `lkl_ext_user_fatal_native` (P1.LC, P1.SP): "unexpected native death … reported as a fatal SIGSEGV for the thread group".

### Corrected W0 gate wording (replace §8.2 W0 item (4))
> (4) Baseline §8.1 table from B1–B3, each item measured on the accepted build (manifest SHA in the report). B3 fixtures are informational before W1/W2/W3. **`thread-budget 64` and `thread-budget 500` are expected to fail at W0**: per-slot 32 MiB CODE islands exhaust the translator reach window (W3, P3.T/P3.R). The report records the slot count at the first `runner_island_failed` and its `result`. The runtime-wide abort that follows a runner's death is expected until W1 (C-FAULT, P1.LC/P1.SP). A boot aborted this way is reported, its item is skipped by the durable cursor, and the boot does not count against the bench-boot hygiene of other items. Such a boot must still leave `ps` clean.

### Note for the rerun
- B3's cursor stands at item index 2 (`thread-budget 500`). That item will fail on the same path near slot 42; it does not create 500 runner LWPs. The path was observed with `ps` clean after 64.
- The boot after it resumes at `stack-guard`.
- No queue edit is possible without an image re-upload, and none is needed.

---

## 3. Failure 3: Ubuntu 390 s timeout and the ~6× pass-point regression (class a, plus c for procedure)

### Evidence: the slowdown on identical workloads is W0 instrumentation

| Workload | Pre-W0 | W0 `089636a` | Ratio | Log lines pre → W0 |
|---|---:|---:|---:|---:|
| BusyBox gate, 545 calls, guest time to `reboot` | 3.60–3.66 s (x9b/x9c/x9e) | 6.18 s | 1.69× | 1,046 → 2,077 |
| `dynamic-translated` gate | 0.33 s | 0.45 s | 1.35× | 120 → 346 |
| `lat_proc fork` / `exec` / `shell` (vs BENCH_SWEEP) | 59.9 / 106 / 285 ms | 95.6 / 208 / 505 ms | 1.6 / 2.0 / 1.8× | — |
| `sng-mmap`, `sng-sem`, `lat_pipe` | 2.55 ops/s, 178 ops/s, 402 µs | 1.38, 128.9, 505 | 1.85 / 1.38 / 1.26× | — |
| `sng-mutex` (mostly user/futex) | 40.06 | 37.09 | 1.08× | — |

What changed in W0 on these paths (`git diff b03cb36 089636a`):
- `LKL_PROCESS_COST=1` is now set in **every** stage (`runtime_stage.c:433-459`, commit `7638ba5`; previously `""`).
- A **1 s** periodic loop on the event-owner thread (`worker_process.c:5630-5650`) runs, for every live process:
  - `trace_process_costs` (3 `process_cost` lines plus up to 9 `process_cost_hot` lines);
  - `guest_worker_budget_census`, which does a **synchronous runner round trip** (`freebsd_control_budget_refresh`, 1,000 ms publish timeout, `control_page.c:3099`) and prints **17 lines** (`worker.c:8289-8309`);
  - one `process_budget` line.
- The plan's cadence is "at retire and with every periodic census", i.e. the existing 30 s census (`runtime_stage.c:339`). 1 s is a W0 defect.
- `native_runner_census` prints **15 lines** at every runner spawn and retire (`control_page.c:537`). The 0184 `file_map` trace prints one line per file mmap.
- The forwarder handles at most about one line per ms (`ps5log_flush_wait(1)` per line, `runtime_stage.c:279-280`). The writer side is an unbuffered pipe, so writers block when it is full:
  - B2 spent **56 of 97 s at ≥800 lines/s** (saturated);
  - the BusyBox gate's time in back-to-back ≤1 ms lines rose from 0.59 s to 1.46 s;
  - in `dynamic-translated`, the added transport time (+0.19 s) covers the whole 0.14 s difference.

### Evidence: the Ubuntu run is also a different, first-boot workload

| Marker | 184640Z (old `/data/lklfb-ubuntu-rootfs.ext4`, booted many times) | W0 (relaid `rootfs16k`, first boot) |
|---|---|---|
| Hostname | `lkl-ps5-ubuntu` (applied by cloud-init from the seed earlier) | `ubuntu` (cloud-init never ran) |
| `Initializing machine ID from random generator` | absent | present |
| `ldconfig.service` | skipped ("no trigger condition") | ran 296→336 s |
| Generators (PID 35–69) | 1.5→15.6 s | ≈3→56.6 s |
| PID 1 alone after generators, until `Queued start job` | 12.5 s | **130.6 s**. PID 1 spends 830–1,180 ms of every second in native guest code at 50–176 calls/s (`process_cost` deltas) |
| `cloud-init-local` start | 62 s | 349 s |

- The relaid image was built from the pristine canonical `4d43fde7…` image (`EXECUTION_PLAN.md` P0.2 step 3; `INTEGRATION_16K.md` "first post-upload console boot … inherited cloud-init filesystem state was not independently reset or boot-counted").
- The reference 184640Z ran on a copy that earlier boots had already advanced.
- The 10× PID 1 phase cannot come from the ≤1.85× instrumentation cost. `sng-mutex` is 1.08×, so pure user code did not regress 10×. [INFERENCE] It is one-time first-boot work in systemd PID 1 (unit/preset processing with an empty machine-id), compounded by the 500× pure-user slowdown.
- The SSH failure follows from the same cause: pre-W0, `ssh.socket` comes after `cloud-init.service` at 289 s, and W0 had only just started `cloud-init-local` at 349 s.
- There was no runner ENOMEM (0 `runner_island_failed`), `poison` or supervisor death.

### Fix brief FX2: diagnostic transport and volume (also closes failure 6)
Prepend §9.0 (W0, package "FX2").

**Owns:**
- `ps5/stages/runtime_stage.c` (except the BusyBox cleanup hunk FX1 sends);
- `src/lkl/worker_process.c`, `host/freebsd/worker.c`, `host/freebsd/control_page.c`;
- `patches/lkl/0184-ext-user-file-map-trace.patch` (vendor `mm/mmap.c` only).

**Base:** commit the current uncommitted `worker.c` hunk first and keep it.

**Precedent:**
- journald's native protocol (`SOCK_DGRAM` AF_UNIX, one record per datagram);
- syslog datagrams;
- C-TRACE ("failure-only or once per process, never one per syscall").

**Change:**
1. **Separate diagnostic transport.**
   - The native diagnostic `FILE *trace` gets an `AF_UNIX SOCK_DGRAM` socketpair with `setvbuf(trace, buf, _IOLBF, 4096)`, so each record is one `write` and therefore one datagram. Message boundaries are preserved and nothing interleaves.
   - Guest/LKL console output stays on the existing pipe.
   - The forwarder `poll`s both and forwards whole lines from each source unchanged.
   - Every diagnostic record must be ≤4,096 B (`_Static_assert` where formatted from fixed fields). Delete the 1,016 B bound comment that assumed pipe atomicity. FreeBSD `PIPE_BUF` = 512, so it was wrong.
2. **One record per snapshot.** Emit `translation_budget` and `native_runner_census` each as one line containing all items/categories, ≤4 KiB. Delete the per-item/per-category split lines and the `item_index`/`category_index` reassembly fields. Tell FX5 the final field names.
3. **Cadence.**
   - Delete the 1 s `next_budget_ns` loop from the event-owner thread.
   - Budgets are printed at worker retire (existing), and at the 30 s watchdog census from the watchdog thread.
   - The 30 s census reads `page->translation.budget` as last published by the runner (EXIT/THREAD_EXIT/census request). It never calls `freebsd_control_budget_refresh` from the owner loop.
   - `native_runner_census` stays once at spawn and once at retire, one line each.
4. **Stage config.**
   - Normal stages: `config[] = ""` again.
   - `LKL_PROCESS_COST=1` only in the `PS5_PROFILE_CAMPAIGN` and `PS5_UBUNTU_PROFILE` builds, as before W0.
   - Requests per call uses the run summary's `calls=` (§8.1 already says so).
5. **Exec record for exit item (2).** Unconditionally emit one `process_exec {pid, path, t_ns}` per successful execve (once per exec, as `capture_pending_exec_path` already captures). `linux_process_ext_user_child` already carries the fork, and needs a `t_ns` field added. This lets the report compute "cloud-init-local python3 exec → first subprocess" without `LKL_PROCESS_TIMELINE`.
6. **0184** adds the superblock device (`s_dev` major:minor) to `file_map` (P02: inode-only records cannot prove the filesystem of origin).

**Acceptance (local):** stages build; `scripts/check-translator-symbols.sh` passes.

**PS5 (IO), in the rerun batch:**
- The BusyBox gate reaches `reboot` at ≤3.8 s guest with 545 calls, and `dynamic-translated` at ≤0.36 s (pre-W0 values +5%).
- `malformed_json_lines` = 0. Requests per call is present in the report.
- No log reaches 800 lines/s for more than 2 consecutive seconds outside guest console bursts.

### Plan amendment A3 (procedure, class c): Ubuntu image state
- R6 relays the pristine canonical image, so the first boot of every newly uploaded root does one-time work the reference never did. §8.2's Ubuntu clause "pass point not earlier than the previous wave's" therefore compares different workloads.
- **Amend §7 step 5 and §8.2.** After any Ubuntu root upload (W0 only), the batch may contain up to **two warm-up Ubuntu boots** (same bounds 390/420/450, bare `run-ubuntu.py`) before the measured run. A warm-up boot counts as complete when the log shows `Finished cloud-init.service`, or when it is the second one. The measured run is the next boot. The report records the root's boot count (R6 already requires it) and the warm-up artifacts.
- **W0's own Ubuntu clause becomes:** "ends inside its bound without runner ENOMEM, poison, runtime_error or supervisor death; pass points reported. The **W0 measured-run pass point becomes the W1 reference**. The pre-W0 184640Z figures (journald 43 s, local-fs 53.7 s, dbus 311 s) are context only, because they ran on a different image state."
- No offline mutation of the image (pre-seeding machine-id or cloud-init state) is proposed: it would need a user ruling and has no prior art here.

---

## 4. Failure 4: Ubuntu file-map layout census (class c, plus a)

### Evidence
Census `ubuntu-layout-census.json`:
- 16,557 maps, 6,526 failed blocks, 1,204 whole-VMA copies, 19,142 straddles, 600 boundary copies (9.83 MB), 1,528 incongruent PT_LOADs;
- the log's `layout_rules` line says `"elf_residue":"per_segment","non_elf_holes":"preserved"`.

W0_P02's classification of the 1,204:
- **945** are the dynamic loader's initial map (flags 0x802);
- **153** are `MAP_SHARED` whole-file maps (flags 1), e.g. `libappstream.so.1.0.2` len 700,416;
- **63** are `MAP_FIXED_NOREPLACE` (0x100012), i.e. binfmt_elf's total-size map of the interpreter/PIE main;
- **41** are private;
- **2** are ambiguous;
- **0** are final segment remaps (0x812).

Examples:
- libcrypto (ino 17115): the RW segment's `vaddr − offset` differs from seg0's by 4,096. Logical 0–1200 are physically contiguous, logical 1201 jumps. The initial map fails non-contiguous at 1200, residue 1204–1292, past-EOF 1296.
- libc (17103) and libsystemd-core (19036): the residue shifts by 4K at the RW boundary.
- `locale-archive` (2979): real sparse holes, preserved by the builder rule. 8 failing windows per view, 328 hole/unwritten blocks.

### Why the current design cannot reach zero
- glibc `dl-map-segments.h` maps the **whole extent** from file offset `mapoff` with seg0's protection (l.85–101, 29–30), then `MAP_FIXED`-remaps the later segments (l.135–142). Kernel binfmt_elf does the same for `ET_DYN` (total-size map, then unmap the excess).
- The whole-extent map is congruent only if physical ≡ file offset (mod 16K) **throughout the file** ("identity" layout: in-window position = logical position, which is the P0.6 window rule itself).
- A segment remap is congruent only if p_vaddr ≡ p_offset (mod 16K). Ubuntu's x86-64 ELFs are linked with 4 KiB `max-page-size`, so the RW (RELRO+data) segment's `p_vaddr − p_offset` is typically +4 KiB from the others.
- One file block has one physical location, so **no layout satisfies both** for such a file. The builder chose "per segment" and so fails every initial map. That is 945 + 63 failures, and the non-contiguous and residue counts inside them.
- The 153 shared whole-file maps (e.g. by `ldconfig`, which ran on this first boot) fail for the same reason: per-segment residue shifts break whole-file congruence.
- **Past EOF (1,833).** The initial extent and the bss tail extend past EOF. Whole 16 KiB blocks entirely past EOF have no file bytes. Linux gives SIGBUS on access, so they need **no native map** (an access kills the runner, reported as fatal: GF R3, kept). The census scores them as failures. That is a census defect, not a copy.
- **Holes (328).** `locale-archive` is sparse and the builder preserves holes, so hole windows fail C4.

### Prior art for the loader's reservation map
- **Android bionic** (`linker_phdr.cpp`, `ReserveAddressSpace`): reserves the whole extent with **anonymous `PROT_NONE`** (`MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE`), then maps each segment `MAP_FIXED`. The reservation carries no file bytes, so the problem never arises. For 16 KiB devices Android also *requires* ELFs whose `PT_LOAD`s are 16 KiB-congruent (NDK r27, `-z max-page-size=16384`; Play's 16 KB requirement). Non-compliant apps run through `linker_phdr_16kib_compat.cpp`, which **reads** the segments into anonymous memory, i.e. copies.
- **QEMU linux-user** (`target_mmap` / `mmap_pread`): when the offset is not congruent with the host page it allocates anonymous memory and `pread`s, i.e. copies. glibc's whole-extent map under QEMU with 16K host pages is copied.
- **prelink** (Red Hat/Fedora): offline rewriting of installed distro ELFs, with `rpm --verify` integration. This is the precedent for an offline ELF rewrite on an installed root.
- **Fedora Asahi** (16K kernels): rebuilds user space with 16K `max-page-size`.

No system makes an incongruent ELF zero-copy without changing either the loader (bionic's PROT_NONE reservation) or the file layout (16K-congruent PT_LOADs). We cannot change glibc's loader in the guest image (R9 rejects runtime ELF heuristics, and patching ld.so is no better than patching the ELFs).

### Plan amendments (class c)

**R10 (new ruling; Main asks the user before FX3 is dispatched): offline 16 KiB PT_LOAD congruence of ELF files in the relaid images.**
- The builder rewrites every ELF regular file with `PT_LOAD`s so that each `PT_LOAD` has `p_offset ≡ p_vaddr (mod 16384)`. It inserts zero padding in the *file* before a segment and shifts the later `p_offset`/`sh_offset`/`e_shoff`.
  - **Virtual addresses, sizes and section contents are unchanged**, so no relocation, dynamic entry, symbol or build-id changes.
  - `PT_DYNAMIC`, `PT_NOTE`, `PT_GNU_EH_FRAME`, `PT_TLS`, `PT_INTERP` and `PT_GNU_RELRO` `p_offset`s are adjusted with their containing `PT_LOAD`.
- Skipped, and listed in the report: files with no `PT_LOAD` (`.ko`, `ET_REL`), and files whose checksum is verified at load time (the list includes `*.hmac`-paired libraries).
- Precedent: Android's 16 KB `PT_LOAD` requirement and Asahi's rebuilds (the property), prelink (offline rewrite of installed ELFs).
- **Cost:** file bytes change (dpkg `--verify` md5 mismatches for rewritten files); the image grows by less than 16 KiB per rewritten ELF.
- **Fallback if refused:** amend R3 so a whole-VMA copy of an **incongruent ELF segment** (`segment_copy`: `MAP_PRIVATE` file maps whose `(addr − offset) mod 16K` differs from the file's identity residue, almost always the RW segment, whose pages ld.so relocates and dirties anyway) is allowed and counted separately. Precedent: Android `linker_phdr_16kib_compat.cpp`, QEMU `mmap_pread`. The W1 gate becomes "`whole_vma_copy` = 0 and `segment_copy` bytes reported, ≤ Σ incongruent `PT_LOAD` `p_filesz` of the mapped ELFs".

**A4. P0.2 layout rules.** These replace "each `PT_LOAD`'s file range starts at a physical residue equal to `p_vaddr mod 16K`":
1. **Identity layout for every regular file:** physical ≡ logical (mod 16K), contiguous in naturally aligned windows. This is the same rule P0.6 enforces for runtime-written files, so offline and runtime layouts agree.
2. **No preserved holes** inside a file's mapped extent. Holes become allocated, zeroed windows. Unwritten tails up to the window end stay zeroed unwritten (already the rule). Precedent: `cp --sparse=never`, e2fsdroid explicit placement. For runtime-written files, a whole-window hole that is mapped is served as follows:
   - `MAP_PRIVATE` read: class A demand-zero, no copy;
   - `MAP_SHARED`: allocated by `lkl_ext4_prepare_shared_write_map` (C-FILE), extended from unwritten→written to hole→allocated, as ext4's `page_mkwrite` does for shared writable maps.

   This goes into P1.LE's brief at W1.
3. With R10: the ELF congruence pass above. Without R10: the R3 `segment_copy` amendment.

**A5. W0 exit item (5) wording.** Replace from "relaid images pass C1–C5 …" to the end with:
> (5) Census (offline, local images plus the run's `file_map` trace, records filtered by the root filesystem's device id): every traced file map and every ELF `PT_LOAD` passes C1–C5 except
> - straddle blocks (≤12 KiB, counted as `block_copy`);
> - blocks lying entirely past EOF (not mapped natively: Linux SIGBUS semantics, counted `beyond_eof`);
> - with R10 refused only, `segment_copy` VMAs (bytes reported).
>
> 0 `whole_vma_copy` predicted. Files created at runtime are covered by the `ext4_window` record with `unwindowed` = 0. `e2fsck -fn` is clean on all three relaid images. The measured W0 Ubuntu run ran on the relaid image after warm-up (A3).

### Answer: can relayout plus placement reach near-zero whole-VMA copies for real Ubuntu maps?
**Yes with R10, and only with R10 or an equivalent copy exception.** Per cause:
- **Residue and non-contiguous (4,365):** caused by per-segment placement. Identity layout removes them for every whole-file and initial-extent map. Segment remaps become congruent through R10.
- **Past EOF (1,833):** not copies. Reclassified (`beyond_eof`, no native map).
- **Holes (328), `locale-archive` and other non-ELF files:** fixed by not preserving holes (A4.2). `locale-archive` is a plain non-ELF file; identity layout makes its whole-file maps direct.
- **153 `MAP_SHARED` whole-file maps:** direct under identity.
- **Runtime-written files:** P0.6 windows. Residual risk only for `EXT4_STATE_LKL_UNWINDOWED` files, reported by `ext4_window_unwindowed` (FX1).
- **Without R10:** the residue is exactly the incongruent ELF segments (mostly RW), as in Android compat mode and QEMU. That needs the R3 fallback amendment.

### Fix brief FX3: identity layout, hole fill, ELF congruence, census classes
Prepend §9.0 (W0, package "FX3"). **Dispatch only after Main has the user's R10 ruling.**

**Owns:** `tools/ext4-layout/**`, `ps5/storage/relayout-image.sh`, `ps5/storage/populate-rootfs.sh`.

**Change:**
1. **Builder.**
   - Replace per-`PT_LOAD` residue placement with identity layout for all regular files.
   - Allocate and zero every hole inside `[0, i_size)`, at window granularity.
   - With R10, add the `PT_LOAD` congruence rewrite (`--elf-congruent`, default on). Precisely: pad the file so each `PT_LOAD` has `p_offset ≡ p_vaddr (mod 16384)`; adjust the program header offsets of `PT_DYNAMIC`, `PT_NOTE`, `PT_GNU_EH_FRAME`, `PT_TLS`, `PT_INTERP` and `PT_GNU_RELRO`, plus `sh_offset` and `e_shoff`; leave vaddr, sizes and bytes unchanged.
   - Write `elf-rewrite.json` listing `{path, ino, old_sha256, new_sha256, pad_bytes}` and every skipped ELF with its reason.
2. **Census.**
   - `--layout-model identity|per_segment` predicts from an existing trace without rebuilding.
   - New classes `beyond_eof` (not a failure), `segment_copy` (reported separately) and `hole` (should become 0).
   - Filter trace records by the device id from FX2's 0184 change. For the current trace, which lacks the id, keep the existing inode-eligibility rule and report `skipped_trace_maps`.
3. **Offline evidence before any image is uploaded** (local only):
   - census of the **existing** `ubuntu-file-map.log` against an identity+R10 rebuild of the Ubuntu image, of the BusyBox and bench images, and of the bench trace;
   - `e2fsck -fn` on all three;
   - a byte-identical check for every non-rewritten file;
   - for rewritten ELFs: `readelf -lW` congruence, plus a local x86-64 smoke test of a sample of rewritten binaries in a chroot of the extracted tree (`/usr/bin/true`, `ls`, `python3 -c 0`, `systemctl --version`). This is a local tool run, not a console run.

**Acceptance (local):**
- predicted `whole_vma_copy` = 0 on the existing Ubuntu trace (with R10), or only `segment_copy` (without R10);
- `failed_blocks` other than `beyond_eof` and straddle = 0;
- `e2fsck` clean;
- the smoke runs pass.

**PS5 (IO):** a second upload of the three images is needed. This deviates from R6's "once each", so Main must confirm it with the user. The bench image upload also resets the bench cursors, which is useful (§5).

---

## 5. Failure 5: no current B1 pure-user baseline (class a, procedure)

### Evidence
- `002524Z-w0-B1` ran the old BenchSweep ELF (`71083d9b…`) and executed B1 items 1–14 (`bw_mem 1m rd` … `sng-vm`), advancing `next-B1` to 14.
- `003320Z-w0-B1-current` (current ELF) resumed at item 15, `sng-mmap`, wrapped `next-B1` to 0, and ended.
- B2 `002926Z` ran items 1–9; its cursor is 9, so `bw_pipe` and `lat_sig catch` are missing.
- B3 ran items 1–2; its cursor is 2.
- `boots` = 4, so the next boot is B2.

### Fix
- **Preferred (with FX3's re-upload):** the new bench image starts with `boots=0` and all cursors at 0. Run boots until every item of B1–B3 has one result on the accepted build. Expect 2 boots for B1 (14 items took 94 s, over the 90 s per-boot window), 1–2 for B2, and 3–4 for B3 (each aborting thread-budget item costs a boot), so about 8 boots ≤180 s each.
- **If the bench image is not re-uploaded:** boots go B2 (items 10–11, then cursor 0) → B3 (from `thread-budget 500`) → B1 (from item 1) → B1 again via B2/B3 … The IO repeats the B1→B2→B3 cycle until every item has a result *on the accepted build*.
- Before every bench launch, the IO verifies the launched ELF's SHA against the accepted build's `make-bench-elf.py` output. This is the cause of the old-binary launch.

### Fix brief FX5: metrics on the accepted build
Prepend §9.0 (W0, package "FX5").

**Owns:** `ps5/metrics/**` (start from the uncommitted `wave_report.py` diff and keep it).

**Change:**
- `wave_report.py --build-sha <sha>` takes each bench item's latest result whose artifact `manifest.json` payload SHA belongs to that build (normal or bench-patched ELF of the same build; the IO passes both SHAs). Results from other builds are listed as `excluded` with their SHA, never used.
- Report per-queue coverage (`items_measured / items_total`).
- Parse FX2's single-line `translation_budget` and `native_runner_census`, `process_exec` and `ext4_window`.
- Compute "cloud-init-local python3 exec → first subprocess" from `process_exec` plus child records.
- Compute requests per call from `control_request_ops` and the summary `calls=`.

**Acceptance (local):** reproduces 1.03 for `184640Z`; on the W0 artifacts it reports B1 coverage 1/15 (current build) and excludes `002524Z` by SHA.

---

## 6. Failure 6: log interleaving and absent request ratio (class a)

**Evidence:**
- W0_P03: `file-refault` l.148-149 has `file_map` inside `native_runner_census`; `projection-16k` l.231-232 has guest output inside it.
- The report shows `malformed_json_lines` 724 and `requests_per_call` absent, with 6 sources missing request records.
- 136 of 511 ready runners lack a usable complete budget, 2 lack a census.
- The uncommitted P0.3 fix assumes ≤1,016 B writes are atomic. On FreeBSD pipes only ≤`PIPE_BUF` (512 B) writes are, so it does not fix the transport.

**Fix:** FX2 items 1–2 (separate `SOCK_DGRAM` diagnostic channel, one record per write, ≤4 KiB, one line per snapshot).

---

## 7. PS5 facts F1–F11, F13 (class a): a reviewed standalone probe

### What is already known (do not re-probe)
From `INTEGRATION_16K.md` "W0 facts from existing evidence":
- **F12** is answered: XCR0=7; 0xD.0 EBX=832, ECX=1024; 0xD.1 EAX=15.
- **F10** is partial and sufficient for P2.D: text 9.93 MB, rodata 6.90 MB, data 2.69 MB, BSS 2.05 MB; idle runner ≈49.3 MB mapped.
- **F13** is partial: twelve 512 MiB `PROT_NONE` reservations succeed and attempts 13–16 return ENOMEM, about a 6 GiB mapped-size ceiling.
- **F5** is narrow: native `mincore` works on a 32 MiB island (`20261022T111137Z`, l.989).
- SCM_RIGHTS, supervisor→zygote→runner forks and JIT objects in runners are proven daily by every gate.

**Unknown:** F1, F2, F3, F4 (these gate W1), F5 in its full form, F6, F7, F8 (fd limit), F9, F11, and F13's same-run comparison.

### Review of earlier console losses (needed before any probe)

| Event | What ran | Evidence | Lesson |
|---|---|---|---|
| `20261022T233813Z-w0-f5-small` (outage, restart) | `probes/ps5_mem_facts.c` F5. Payload → `fork` zygote (first op, single-thread check) → per-fact `fork` → F5 grandchild `fork`: **three fork generations from a loader-launched payload**. Inherited loader descriptors (0–2 and loader sockets) were **not closed**. Inherited low loader mappings were **not released**. `timed_pair()` set socket timeout options **before** forking. The facts ran in the grandchild | Upload/launch rc 0. The log collector used port 9630 instead of the probe's 9631, so **no step was logged**. Afterwards: `[Errno 113] No route to host` | The crashing step is unknown. The production zygote does the opposite on every point: `zygote_client.c:114-138` (`SOCK_CLOEXEC` socketpair, `dup2`→3, close 0–2, `closefrom(4)`) and `runner_zygote.c:821-848` (unmap everything inherited below 4 GiB), with exactly two generations |
| `20261022T074941Z` restore receiver | content-bound image receiver, heavy network transfer | console lost ≈22 s after launch | Outages also occur with no fork tree. Causation is not proven for either case [INFERENCE]. The probe must log every step before doing it |
| `…052859Z` era Ubuntu run | ~20 live runners, native ENOMEM; runner 3081 unkillable after `ps5ctl kill --force` | restart needed | Avoid kernel-memory exhaustion: no object/JIT-count sweeps to failure |

### Fix brief FX4: reviewed minimal mem-facts probe (two launches)
Prepend §9.0 (W0, package "FX4"). The old F5-small probe **must not be relaunched unchanged**.

**Owns:** `probes/ps5_mem_facts.c` (rewrite), `mk/p0-probe.mk`.

**Read:** `host/freebsd/zygote_client.c:100-170`, `host/freebsd/runner_zygote.c:800-860`, `host/freebsd/control_page.c:244-343` (charge method: vmmap plus `sceKernelAvailableFlexibleMemorySize`), `ps5/probes/ps5log.*`, `ps5/run-probe.py`.

**Structure, copying the proven runtime shape exactly:**
1. `main`: the first operation is the zygote fork, exactly as `runner_zygote_preinit`:
   - `SOCK_CLOEXEC` socketpair, no `setsockopt`;
   - the child `dup2`s to fd 3, closes 0–2, `closefrom(4)`, then releases all mappings below 4 GiB (copy `release_low_inherited_mappings`).
   - Only then does `main` call `ps5log_init`.
2. **Generation count:** payload → zygote (generation 1, plays the *supervisor*) → fact child (generation 2, plays the *runner*). No generation 3 in launch A. The zygote forks one fact child at a time and waits with `poll` timeouts (no signals, no socket timeouts).
3. **Logging:** before **every** step, the child sends `{"fact":"Fn","step":k,"op":"…"}` to the zygote, which forwards it to `main`, which `ps5log`s and `ps5log_flush_wait(1000)`s it *before* replying "go". A console loss then pinpoints the last step.
   - The port is a single `#define` exported by `mk/p0-probe.mk` into a sidecar `build/ps5/probes/lklfb-mem-facts.port`.
   - The IO launches with `run-probe.py --port $(cat …port)` and must read back `BEGIN` within 20 s or stop.
4. **Sizes, small and bounded:**
   - objects ≤16 MiB, total VA per fact ≤64 MiB;
   - F7: 64 adjacent 16 KiB commits and **≤256** JIT objects, stopping at the first failure (no sweep to 4,096);
   - F8: 64 fds;
   - F11: 1,000 pairs; copies at 1/16 MiB.
   - Every fact gets a hard wall limit of 10 s, and the whole launch ≤150 s.
5. **Charge:** before/after deltas of `sceKernelAvailableFlexibleMemorySize`, plus the vmmap totals, in the child and the zygote.

**Launch A (no generation 3):** F1, F2, F3, F5, F6, F7, F8, F9, F11, F13, in that order (F1–F3 first). Each runs in its own fact child.

**Launch B (separate launch, only after A ended orderly with `ps` clean):** F4, the only fact that needs generation 3 (a natively forked runner). Each step is gated on the previous one:
- B.0: the generation-2 child, already sanitized, calls raw `SYS_fork`. The grandchild `_exit(0)`s immediately and is reaped. Record the reap method; no `procctl` reaper.
- B.1: the grandchild remaps a `MAP_SHARED` SHM range `MAP_FIXED` with a fresh object before touching anything.
- B.2: `MAP_PRIVATE` `/data` scratch-file COW isolation, both directions.
- B.3: the grandchild creates and runs one JIT `ret` stub.

If B.0 loses the console, that is F4 **negative** → R5 fallback; Main stops and asks the user. B is never rerun unchanged.

**Output:** one JSON line per fact `{fact, steps_done, result: measured|failed|child_died|timeout, values…}`. On failure the facts are reported, not retried. `/data/lklfb-probe-*` files are unlinked.

**Acceptance (local):** builds; a local FreeBSD-target compile if available; per-fact time limits are statically bounded.

**PS5 (IO):**
- Before launch A, `ps` is recorded. Launch A, `ps`. Launch B, `ps`.
- Cleanup only with `ps5ctl kill`. If anything survives that, write `PS5 needs restart` and stop.

---

## 8. Budget and census values (class b)
- `budget_waste_max` 130,687,104 B: `control_free` 86.6 MB, `heap_open` 66.9 MB, `nobits` 17.3 MB, `xlate_stack` 10.5 MB.
- `native_memory_census_peak` 2.59 GB.
- `slot_bytes` 123,648.

These are expected. §4: "W0–W2 report counters only; HEAD is MiB-scale." The rows are removed by W2 (P2.R: NOBITS, packed slots) and W3 (P3.R: one heap range, one translator stack; budget gate). No wording change, except that W0 item (3) needs "for every runner", which becomes satisfiable once FX2 removes split records.

---

## 9. Exact list to close W0

**Rulings first** (Main, with the user):
1. R10 (offline ELF `PT_LOAD` congruence) or the R3 `segment_copy` fallback (§4).
2. The second upload of the three relaid images (deviation from R6 "once each").
3. A3: up to 2 warm-up Ubuntu boots before the measured run, and the W1 reference taken from W0's measured run.
4. Adopt the gate wording in §2 (item 4) and §4 (A5, item 5) into `EXECUTION_PLAN.md`.

**Packages** (parallel, disjoint ownership; merge order FX2 → FX1 → FX5 → FX4 → FX3):
5. **FX1:** whole-tree unmount, root superblock really put, `ext4_window` at `sync_fs`.
6. **FX2:** diagnostic `SOCK_DGRAM` channel, single-line records, 30 s off-loop budgets, no `LKL_PROCESS_COST` in normal stages, `process_exec`, 0184 device id. This includes committing the current uncommitted `worker.c` hunk.
7. **FX5:** `wave_report.py` build-SHA filtering, coverage, new records. This includes committing the current uncommitted `wave_report.py` hunk.
8. **FX4:** reviewed probe, launches A and B.
9. **FX3:** identity layout, hole fill, ELF congruence (per ruling 1), census classes, offline evidence, three rebuilt images. This includes committing the current uncommitted `tools/ext4-layout` hunks.

**Integration owner:**
10. Commit the base: the uncommitted fixes folded into their packages, `EXECUTION_PLAN.md` amendments, and `INTEGRATION_16K.md`. Full builds: `RUNNER_LOCAL_TRANSLATION=1 ps5/build-console-stages.sh` (normal and `--profile`), `scripts/check-translator-symbols.sh`, the LKL rebuild with updated 0184/0185, and `sources.lock.json` and the stamp.
11. Offline census (FX3 outputs) meets A5 on the existing Ubuntu and bench traces before any upload.

**Console batch** (one attempt, §7 order):
12. FX4 launch A, then launch B, with `ps` before and after each.
13. Upload the three rebuilt images, if ruling 2 was given.
14. Gates `ps5/run-gates.sh w0`: 5/5 PASS, orderly, 0 handles. BusyBox gate guest ≤3.8 s, `dynamic-translated` ≤0.36 s, `ext4_window … unwindowed=0` present, no `recovery complete` on the second gate mount.
15. Bench boots on the verified bench ELF SHA until every B1–B3 item has one result on this build (§5). EXIT 0 on every boot except the expected `thread-budget 64/500` aborts (§2 wording).
16. Ubuntu: up to 2 warm-up boots (A3), then one measured run, all bare `run-ubuntu.py`. No runner ENOMEM, poison, `runtime_error` or supervisor death. No `lkl_image_unmount` failure. Report pass points, `process_exec`-derived cloud-init timing, and the root boot count.
17. `wave_report.py --wave 0 --build-sha …` checks:
    - requests per call present and ≤1.5;
    - no DISCOVERY, CODE_MAP = 0, translator MPROTECT/MUNMAP = 0, COPY ≤ 2 × `pin_stops` + 1%;
    - budgets and census for every runner;
    - B1–B3 coverage complete;
    - `malformed_json_lines` = 0;
    - census A5 with the run's trace.
18. F1–F4 answered (or F4 negative → R5 question), F5/F6 not negative. §3/§4 sensitivities written up.
19. `INTEGRATION_16K.md` W0 section, then commit.
