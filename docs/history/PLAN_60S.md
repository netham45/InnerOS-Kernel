# Stock Ubuntu to `multi-user.target` + `ssh.service` in ≤ 60 s: implementation plans and dependency graph

Base: HEAD `e8ddc3f`, plus `REVIEW_60S.md` (Main's review). Waves 0–2 are implemented; **§S below records the latest status and overrides older work plans, but authorizes no console runtime.** Anything not measured is marked `[INFERENCE]`. Paths are absolute under `/home/netham45/lkl-ps5-launch` (written `$R/…` below).

`REVIEW_60S.md`'s title says the target is now 30 s. The arithmetic for both 60 s and 30 s is in §3.

---
## S. Current state (2026-10-27; restored runtime is not console-authorized)

### S.1 Not reached
No run has reached `local-fs.target`, let alone `multi-user.target` + `ssh.service`. The 60 s goal is open.

### S.2 Landed (all lanes plus integration fixes)
All wave-1 lanes (A, B, D, E, F, G, H) and their review fixes are committed. Integration fixes found on the console, each with a confirmed root cause:

| Commit | Fix |
|---|---|
| `54891bf4` | Runner pool spawning serialized (4 concurrent replenishers never produced a ready runner, so PID1 was never resumed) |
| `429707f7` | Build staleness check: `make -q` with no recipe always passed, so stale translator objects were linked |
| `021b8a91` | `0219`: native MAP merge required physical contiguity (fork mapped wrong frames into the parent) |
| `b8ebe2d2` | `0226`: fork-child attach repopulates to DIRECT again (`0220` project-only attach left MIXED blocks) |
| `18395809` | vfork parent not re-armed while `vfork_waiting` (EINVAL on exec release) |
| `f8cd84ce` | Transient root bind EBUSY deferred |
| `f6d1123c` | `0228`: synchronous virtio completion advances `avail_idx` again (first net TX looped forever holding the LKL CPU lease) |
| `72dccaf7`, `75b2db8f`, `4f8e31e7`, `006090da`, `d70c4cbc`, `9a835787` | Translator: fetch-fault routing, page-bounded authenticated decode, R12 SIB, undecodable instruction delivered as guest SIGILL |
| `e72abb84`, `ab3af58f` + `0229` (`358e0554`), `c4318652` | Translator metadata heap is Linux-reserved, placed top-down over the full window, inherited at fork |
| `509e41e9` | All native kills: SIGSTOP → confirm stopped → SIGKILL |
| `cf2a7576` | `run-probe.py` no longer bare-SIGKILLs a failed payload |
| `b3473ccd`, `82317822`, `b695e77b` | Plain command line keeps `printk.devkmsg=on`, back to `mem=512M`; `ps5/env/run` defaults `RUNNER_LOCAL_TRANSLATION=1` (a default of 0 had silently produced mode-0 builds) |

### S.3 Historical measured boot (not a safe baseline)
Local mode, HEAD `7c2dfbd4`, `artifacts/ps5/20261027T100906Z-ubuntu-init`:
- systemd banner 0.84 s; journald started 16.3 s;
- fork 100 at about 21 s, fork 200 at about 69 s;
- dies around fork 230 (about 111 s) on native `mmap` ENOMEM in runner island and heap reservations;
- never reached `local-fs`.

`artifacts/ps5/20261027T084355Z-ubuntu-init` (HEAD `7139504a`) reached Linux pid 341 before failing.

The restored runtime matching `7c2dfbd4` was launched again in `artifacts/ps5/20261027T140517Z-ubuntu-init`; the console became unreachable during launch. No log established a cause. The earlier measured boot is evidence of progress, not evidence that this runtime is safe.

### S.4 Dead (user ruling, 2026-10-27, after two console crashes: `20261027T104914Z`, `20261027T124045Z`)
Do not revive or authorize:
- **The specific experimental commits** `8bb54adf`, `37f787ed`, `a6999afe`, `1b333e1c` and `94f05761` (constant shrinking). Their changes were reverted by `0dbb2a75`, `73317496`, `5d811a5b`, `46764ef8` and `1aa648a7`. The native-memory requirement remains; the rejected M1–M4 redesign is removed from this plan.
- **The runner exit-protocol rework** (`7381a1e6`, `096bdf99`, with follow-on `424a0d00`, `557ab6a1`; removed from the runtime by `1aa648a7`).
- **Investigation or bisection of those crashes.**

### S.5 Console rules
- Only the Integrator builds for or touches the console.
- Builds always set `RUNNER_LOCAL_TRANSLATION=1` explicitly, and the Integrator checks `.runtime-flags` and object freshness before running.
- Preflight `console.py ps` before every run. Kills are SIGSTOP → confirm → SIGKILL only. On any outage, stop and report "PS5 needs restart".
- No runtime tree is currently authorized by `ps5/console-safe.json`. Off-console checks are necessary but do not themselves make a failed runtime safe; do not launch it on the console.

### S.6 Open
1. **Restoration did not establish safety:** `1aa648a7` removed the rejected changes and returned the affected runtime files to `7c2dfbd4`; the later restored-runtime launch made the console unreachable (S.3). The failed runtime tree has been removed from `ps5/console-safe.json` without authorizing a replacement. The cause of the outage is not identified.
2. **Native `mmap` ENOMEM at 28-62 live runners: per-runner native overhead is about 100-1000× too large.** The budget is about 6 GiB, shared by the fork tree; Ubuntu must fit about 250 processes in a couple hundred MB. Measured per runner:
   - idle 47 MiB;
   - active 150-250 MiB: 32 MiB per code island, 16 MiB heap regions, inherited 104 MiB zygote image and BSS reservations.

   The full inventory is in `agent://RunnerInventory` (report). The measured memory requirement remains; it does not authorize the removed M1–M4 redesign.
3. **Speed.** Even where a run survives, fork 200 arrives at 55–110 s and `local-fs` is never reached, so the S.1 target is far off.
4. **Wedged runner processes** stay listed on the console after failed runs (SSTOP, SIGKILL pending).

---

## 0. Common contract: copy into every implementation brief

- **Repo:** `/home/netham45/lkl-ps5-launch` only. Never create worktrees, clones or branches. Never touch `~/lkl-freebsd`. Edit only the files your item owns (§2); anything else goes to its owner via `agent://<owner>`.
- **Binding rules** (`$R/REPO_RULES.md`, `$R/AGENTS.md`, `$R/GUARD_FREE_PLAN_V2.md`):
  - No software memory guards and no emulation of guest memory access, stack operations or CALL/RET semantics. Guest pushes and pops still hit the guest stack natively; translating control transfers is permitted.
  - No ptrace. No reliance on BSD faults or signals. D1–D4 apply, so a native fault is fatal to that guest process.
  - Stock Ubuntu configuration: no unit masks, drop-ins or image edits. The launcher command line is runtime configuration.
  - Linux `mm` is authoritative. One LKL instance.
  - **No translation cache work of any kind** (user ruling, 2026-10-27). No shared, persistent or cross-process store. `da715df` (runner translations kept across exec) is reverted in wave 0.
  - Memory overhead per process and per thread must be bounded and justified (`REPO_RULES.md:293-311`).
- **Testing:**
  - Write host tests first (host `cc`, existing `probes/`, `tests/`, `fixtures/` patterns), then run the PS5 SDK clang `-Werror` build (`ps5/build-console-stages.sh`; reuse the cached `liblkl.a` unless LKL sources changed).
  - **No console runs by implementers.** The integrator runs R1 and V1 only.
- **Delivery:** commit your own files with host-test evidence, then report to the integrator. Make no claims about PS5 behaviour.
- **TSC:** 1.5963 GHz. Python baseline is `$R/artifacts/ps5/20261026T214621Z-python-import/04-payload-log.stdout` (lines 112-114, 243-257). Ubuntu baseline is `$R/artifacts/ps5/20261027T021426Z-ubuntu-init/04-payload-log.stdout` (`L` below).

---

## 1. Time budget (critical chain, 021426Z guest seconds)

| Segment | Today | Evidence (L line) | Projected after this plan [INFERENCE] | Budget (60 s) |
|---|---|---|---|---|
| kernel → systemd banner | 1.4 | 101 | 1.0 | 1.0 |
| generators (ds-identify: 10 serial helpers) | 13.7 | 114→355 | 4.2 | 4.2 |
| unit load (PID1 alone) | 4.3 | 355→364 | 2.2 | 2.2 |
| → `local-fs` (15 serial spawns at ~0.6 s; journald 12.9 s; multipathd fails) | 24.8 | 364→1117 | 7.5 | 7.5 |
| → cloud-init-local start (tmpfiles-setup 7.1 s) | 9.3 | 1117→1270 | 2.8 | 2.8 |
| cloud-init-local (no fork for 54 s; banner "Up 108.91"; 6.4 s after the banner) | 63.4 | 1270→1658 | 16–20 | 15.0 |
| networkd + wait-online | 6.7 | 1697→1747 | 2.0 | 2.0 |
| cloud-init.service | 26.4 | 1757→1843 | 9.5 | 9.0 |
| → `basic` | 0.8 | 1843→1936 | 0.4 | 0.4 |
| `basic` → `multi-user` (snapd.seeded, dbus, logind, polkit, rsyslog, udisks2, apport, …; died at 172.5 s with none finished) | ≥ 21.6, unmeasured | 1936→2019 | 9–13 | 10.0 |
| **Total** | **≥ 172.5 (not reached)** | | **≈ 60–68** | **54.1** (5.9 s margin) |

---

## 2. Dependency graph, waves, owners, file sets

```mermaid
graph TD
  W0[Wave 0 · Integrator: revert da715df] --> LaneA & LaneB & LaneD & LaneE & LaneF & LaneG & LaneH
  subgraph LaneA[Lane A · DispatchOwner]
    D1A[D1-A] --> T3 --> T8[T8 superblocks, back-edge polls, cold stubs] --> T1 --> T2
  end
  subgraph LaneB[Lane B · TranslatorOwner]
    D1B[D1-B] --> T4r[T4-runner] --> T5
    D1B --> X1[X1 clock fastcall]
    D1B --> R2[R2 runner residuals]
  end
  subgraph LaneD[Lane D · SupervisorOwner]
    D1D[D1-D] --> C1[C1 -EIO fix + per-process death] --> S5[S5 ready queue, one kqueue] --> S1 --> S2
    D1D --> P1[P1 runner pool 32, 4 replenishers]
    D1D --> T4h[T4-host]
    D1D --> I2h[I2 pid-72 backpressure removal]
  end
  subgraph LaneE[Lane E · LklMmOwner]
    T4k[T4-kernel 0218] --> M1[M1 0219] --> M2[M2 0220]
  end
  subgraph LaneF[Lane F · LklCpuOwner]
    D1F[D1-F lease patch gating 0210/0211/0213] --> S3[S3 0221]
    D1F --> U1[U1 uaccess cache 0224]
  end
  subgraph LaneG[Lane G · LklIoOwner]
    I1[I1 async block I/O 0223]
  end
  subgraph LaneH[Lane H · Config]
    CFG[X2, I2 cmdline, I3 mem=2048M, D1 config rows, K1 HZ=1000, build-script hash scope]
  end
  T1 -. CALL linkable contract .-> T4r
  T2 -. flush hook contract .-> T4r
  T8 -. cold-stub region contract .-> T4r
  S3 -. lkl_ext_user_stop API .-> S1
  T4k -. exec_content op flag .-> T4h
  LaneA & LaneB & LaneD & LaneE & LaneF & LaneG & LaneH --> INT[Integrator: merge, one SDK -Werror build]
  INT --> V1{{V1: one final run-ubuntu.py}}
```

| Wave | Items | Owner | Files (exclusive within the wave) | Start condition |
|---|---|---|---|---|
| 0 | **Revert `da715df`** (new revert commit) | **Integrator** | `host/freebsd/runner_translator.c`, `host/freebsd/translation_worker.c`, `host/freebsd/translation_worker.h`, `host/freebsd/runner_trampoline.c` (exactly the files `da715df` touched) | now |
| 1 (all lanes start together when the revert lands) | Lane A: D1-A, T3, T8, T1, T2 | DispatchOwner | `host/freebsd/translation_dispatch.S`, `host/freebsd/translation_emit.c`, `host/freebsd/translation.h`, new `probes/translation_fastpath_host.c` | wave 0 committed |
| 1 | Lane B: D1-B, T4-runner, T5, X1 (stub, plus the gate flip in `runner_translator.c`) | TranslatorOwner | `host/freebsd/translation_worker.c`, `host/freebsd/runner_translator.c`, `host/freebsd/runner_trampoline.c`, `host/freebsd/control_page.h` | wave 0 committed |
| 1 | Lane D: D1-D, C1, S5, P1, S1, S2, T4-host, I2 hack removal | SupervisorOwner | `src/lkl/worker_process.c`, `src/lkl/service.c`, `host/freebsd/worker.c`, `host/freebsd/control_page.c`, `host/freebsd/config.c`, `include/lkl_worker_process.h`, `include/guest_worker.h`, `host/freebsd/runner_zygote.c`, `host/freebsd/process_events.c`, `include/guest_process_events.h` | wave 0 committed; S1 uses the S3 API (stub fallback: existing calls) |
| 1 | Lane E: T4-kernel, M1, M2, 0206 deletion | LklMmOwner | `patches/lkl/0218-*`, `0219-*`, `0220-*`, `0206` touching `vendor/lkl/mm/{memory,mmap,mprotect,gup}.c`, `vendor/lkl/kernel/fork.c`, `vendor/lkl/arch/lkl/kernel/ext_user/mm.c`, **ABI headers** `vendor/lkl/arch/lkl/include/asm/ext_user.h` and `vendor/lkl/tools/lkl/include/lkl_ext_user.h` (Lane E adds S3's `lkl_ext_user_stop` declaration in 0218, to Lane F's signature) | wave 0 committed |
| 1 | Lane F: D1-F, S3, U1 | LklCpuOwner | `patches/lkl/0210/0211/0213` (re-gate), `0221-*`, `0224-*` touching `vendor/lkl/arch/lkl/kernel/{cpu.c,external_tasks.c,ext_user/entry.c,ext_user/uaccess.c}`, `vendor/lkl/lib/{strncpy_from_user.c,strnlen_user.c}`, `vendor/lkl/arch/lkl/include/uapi/asm/host_ops.h`, `ps5/prepare-census.sh` `KCFLAGS` line only (`LKL_EXT_DIAGNOSTIC`) | wave 0 committed |
| 1 | Lane G: I1 | LklIoOwner | `patches/lkl/0223-*` touching `vendor/lkl/tools/lkl/lib/virtio.c`, `virtio_blk.c`, `virtio.h`; `src/lkl/image.c`; `host/freebsd/lkl_image_file.c`, `host/freebsd/lkl_image_file.h` | wave 0 committed |
| 1 | Lane H: X2, I2 command line, I3, D1 config rows, K1, build-script hash scope | LaneH_Config | `ps5/stages/runtime_stage.c`, `config/lkl-systemd.config`, `ps5/build-console-stages.sh` | wave 0 committed |
| 2 | Merge all lanes, then one SDK `-Werror` build and docs. | **Integrator** | all | all lanes report |
| 3 | V1 | **Integrator** | none | wave 2 build green |

**No measurement step.** Every decision that R1 used to feed is now fixed, and the sections below that mention R1 are superseded by this list:
- **T2:** return stack of 32 entries; target-indexed inline cache of 1,024 × 16 B, per thread.
- **T5:** implement items 1–4 (authenticated-page fast path, SHA-NI with a CPUID fallback to a 128-bit hash plus exact `memcmp`, slot-free source keying, hash-based relink). Lookahead stays 64.
- **C1:** implement C1a steps 1–3 as the fix: trace the three silent `-EIO` returns, retry the zygote reap on EBUSY (bounded, same as `worker.c:8390-8394`), and convert a non-root native death into a Linux signal death of that task. PID1's death stays fatal. Step 4 and the C1b branches are dropped.
- **S3:** implement as written.
- **Dropped:** T7, R1, L1, M3 and the `0217` profiler patch (deleted, not committed).
- **X2 and the D1 config changes** land in wave 2 with no precondition.

**Items added by the second review (verified in code):**

- **I1: block I/O runs with the LKL CPU held.** `virtio_write` QUEUE_NOTIFY calls `virtio_process_queue` synchronously (`vendor/lkl/tools/lkl/lib/virtio.c:473-474`), `blk_enqueue` calls `ops->request` synchronously (`virtio_blk.c:58`), and `image_request` does one blocking `pread` per iovec (`src/lkl/image.c:38-79`, `host/freebsd/lkl_image_file.c:106`). Every page-cache miss (every first read of a library, `.pyc` or unit file during boot) stalls **all** processes for the full storage latency. Python `read` averages 431 k cycles (270 µs), `openat` 230 µs (HP1_SYSCALL L244).
  - **Design:** complete block requests asynchronously. The notify path queues the request to a small pool of host I/O threads (4) and returns, releasing the LKL CPU. Each I/O thread runs `preadv`/`pwritev` for the whole request (one syscall, not one per iovec), then posts completion through the existing virtio completion and `lkl_trigger_irq`. Several requests are in flight at once. Flush waits for all outstanding writes.
  - **Host test:** host-LKL block fixture: concurrent readers on two files, with a slow backing file (injected delay); one reader's syscalls proceed while the other's read is outstanding; data is identical; flush ordering holds.
  - **Savings:** removes storage latency from the serialized LKL lane and overlaps it across processes. The boot reads hundreds of MB cold; at even 100 µs per miss with ~20 k misses that's ~2 s of global stall removed, and more if PS5 `/data` latency is higher [INFERENCE].
- **I2: logging throttles the boot.**
  - The Ubuntu kernel command line carries diagnostic flags (`runtime_stage.c:818-823`: `ignore_loglevel printk.devkmsg=on systemd.journald.forward_to_kmsg=1 systemd.journald.max_level_kmsg=info`). Every journald line becomes a printk, and every printk is a synchronous console write under the LKL CPU (`service.c:1156,1162`).
  - When pid 72 (journald) is forked, `worker_process.c:4654-4655` turns on **ps5log backpressure** globally: every console and trace write then blocks until the TCP collector drains it, over a link that loses 16 of 20 full-MTU packets.
  - **Design:**
    - The plain build drops the diagnostic flags from the launcher command line (launcher config; units and image unchanged).
    - Remove the pid-72 backpressure hack (Lane D). Backpressure becomes diagnostic-build only.
    - V1 reads milestones over SSH (`systemctl show -p ActiveEnterTimestampMonotonic`, `systemd-analyze critical-chain`) instead of from the console log.
  - **Savings:** unknown share of the serialized lane; the whole log path is currently on it [INFERENCE].
- **I3: `mem=512M` with eager, locked population.** Every mapping of ~200 processes is populated and `VM_LOCKED` at map time, plus the page cache, in 512 MiB, so reclaim evicts page cache and every re-read pays I1's stall again.
  - **Design:** raise to `mem=2048M` on the launcher command line (the native memory census showed 8.5 GiB flexible available). Launcher config, not Ubuntu config.
  - **Savings:** fewer cache misses and less reclaim [INFERENCE].
- I2 (command line) and I3 land in wave 2 with X2. The I2 hack removal is a one-line change in Lane D's file.

**Items added by the third review pass (verified in code):**

- **S5: the event owner polls every process with native syscalls on every wakeup.**
  - The owner loop (`worker_process.c:6066-6291`) walks **all** processes per iteration. For each running process it calls `guest_worker_wait(...,0)`, which runs `control_wait_event` (`worker.c:6147-6223`): `timeout_deadline` (clock read), `wait4(WNOHANG)`, another clock read, and a `kevent` exit poll (`worker.c:1885, 1940, 2016-2061`). That's about 4 native syscalls per process, ×~200 processes, **on every event**, all on the single serial owner. Every event post is also a `write` to a pipe plus `kevent` plus a `read` drain (`process_events.c:42-78`).
  - **Design:**
    1. Drivers push the process onto a lock-free ready queue when its doorbell rings, and the owner pops only those.
    2. Register EVFILT_PROC for every worker on the owner's one kqueue, so native exits arrive as events, with no per-process `wait4`/`kevent` polling.
    3. Remove the per-iteration `complete_invalidation_dispatch` scan except when its counter is nonzero (S1 item 3).
  - **Owner:** Lane D.
- **P1: runner pool of 4 with one serial replenisher, claimed on the owner.**
  - `PROCESS_WORKER_POOL_CAPACITY 4` (`worker_process.c:87`), and a single `worker_pool_replenish` thread spawns runners one at a time (`:841-884`).
  - `worker_pool_claim` blocks on an empty pool (`:926-929`), and it's called from `ext_finish_child`/`ext_finish_exec` **on the serial owner**. A udev burst (10 workers plus ~25 helpers) or a PID1 spawn burst drains the pool and stalls the whole runtime behind runner creation.
  - **Design:** capacity 32; 4 replenisher threads; claims happen on the process's own driver (S2).
  - **Owner:** Lane D.
- **U1: every user access is a full map/unmap.**
  - `get_user`/`put_user` go through `lkl_get_user_fn` → `raw_copy_from_user` (`uaccess.c:414-432`). Each call does `mmap_read_lock`, `vma_lookup`, a page-table walk under the PTE lock, `ptep_set_access_flags`, `get_page`, `kmap`, `mark_page_accessed` or `set_page_dirty_lock`, `put_page` and unlock (`uaccess.c:118-211`).
  - `strncpy_from_user` does this per word, so a path lookup costs one full map per 8 bytes of the path. That fits `openat` at 230 µs and `newfstatat` at 99 µs.
  - **Design:** a per-task, per-syscall one-entry mapping cache {mm, page, kaddr, writable, mm generation}, used by `get_user`/`put_user`/`strncpy_from_user`/`strnlen_user` and by the copy loops. `mark_page_accessed`/dirty is done once per page per syscall, and the cache is invalidated by the existing notifier generation and at syscall exit. Arch `strncpy_from_user` and `strnlen_user` work a page at a time.
  - **Host test:** KUnit cases in `uaccess.c` (existing harness) for page-crossing strings, faults mid-string, and invalidation between calls.
  - **Owner:** Lane F (patch `0224`, `vendor/lkl/arch/lkl/kernel/ext_user/uaccess.c`).
- **T8: blocks average 3.9 guest instructions, and every linked transition pays a pause poll.**
  - Python translated 603,771 instructions in 153,717 blocks into 41.4 MB of code (~269 B per block, ~18× expansion).
  - Each exit carries a ~25 B poll, an 8 B patchpoint, a 39 B terminal stub and a 23 B fallback tail (`translation_emit.c:13-17, 31-93`), all inline with hot code.
  - **Design:**
    1. **Superblocks:** continue translation through not-taken conditional fallthroughs and direct unconditional jumps within the page, up to 32 guest instructions.
    2. **Poll only on backward branches, calls and returns.** Forward linked exits carry no poll; pause latency stays bounded because every loop contains a back-edge.
    3. **Move terminal stubs and fallback tails to a per-island cold region,** so hot code is dense.
  - **Host test:** `probes/translation_fastpath_host.c` fixtures: identical results; pause honoured within one loop iteration; block-count and code-size reduction asserted.
  - **Owner:** Lane A (emitter); Lane B adds island cold-region allocation to the contract.
- **K1: `CONFIG_HZ=100`** (`build/ps5/lkl-systemd/.config:210`). Timer-driven waits (sd-event timers, `schedule_timeout`, `msleep` in drivers) round to 10 ms.
  - **Design:** `CONFIG_HZ_1000=y` in `config/lkl-systemd.config`.
  - **Owner:** Integrator, wave 2.

- **R2: runner residuals (Lane B).**
  - **Native projection is one `mmap` per 16 KiB block** (`runner_trampoline.c:2595-2619`). Coalesce consecutive MAP ops whose addresses and physical offsets are both contiguous, with the same protection, into one `mmap`.
  - **Every published stop does both a `.S` `fxsave64` (`runner_trampoline.S:24`) and a C `xsave64` (`runner_trampoline.c:1952-1971`).** Drop the redundant `fxsave64`/`fxrstor64` once the C path owns the full state.
  - **The guest FS base is set by a `sysarch` syscall on every resume** (`runner_trampoline.c:2029-2041, 3309, 3874`). Skip the syscall when the base is unchanged since the last set on this LWP.
**Shared-file conflicts and how they're resolved:**
- **T1 needs a hunk in `translation_worker.c`** (link eligibility at `:3310-3311` and in `refresh_direct_links`). Lane B does it to Lane A's contract: CALL exits are linkable with the same patchpoint layout.
- **T2 needs a flush hook and per-thread fast-path state allocation** in `runner_translator.c`/`translation_worker.c`. Lane B does it, calling `freebsd_translation_fastpath_reset(ctx)`, which Lane A declares in `translation.h`.
- **X1 needs one-line gate flips:** `worker.c:10672-10680` goes to Lane D and `runner_translator.c:1239` goes to Lane B, inside their lanes.
- **T4 needs an op flag:** Lane E adds `exec_content` to projection invalidation ops in the LKL ABI header, and Lane D consumes it.
- **Patch numbering:** Lane E owns 0218–0220 and Lane F owns 0221–0222. They touch disjoint files, so apply order is free.
- **D1 is split by file owner** (D1-A/B/D/F; the 0206 deletion is Lane E's) and runs first in each lane, so perf changes land on clean code.
- **ABI headers** (`asm/ext_user.h`, `tools/lkl/include/lkl_ext_user.h`) belong to Lane E only. Lane F's `lkl_ext_user_stop` declaration and Lane E's `exec_content` op flag both go into patch 0218.
- **`ps5/prepare-census.sh`:** the Integrator owns it in wave 0. Lane F owns the single `KCFLAGS` line in wave 1. The Integrator owns it again in wave 2.

---

## 3. Feasibility arithmetic

### Python import (16.3 s isolated, 214621Z line 112)

| Component | Today | After | Item |
|---|---|---|---|
| guest including dispatcher round trips | 8.51 s | 5.6 s: 46.2 M dispatches × ~110 cycles saved × 0.9 coverage ≈ 4.6 G cycles ≈ 2.9 s | T1–T3 |
| decode_emit | 1.58 s | 0.82 s (unique blocks ≈ 80 k instead of 153.7 k re-translations) | T4 |
| invalidate (nested in resolve) | 0.76 s | 0.05 s | T4 |
| resolve other (fetch, auth/SHA, install, publish, links) | 2.55 s | 0.4 s (≈ 25 µs × ~15 k discoveries) | T5 |
| syscalls (driver) | 1.10 s | 0.75 s (clock fastcall ≈ 0.2 s; lease folding ≈ 0.12 s) | X1, S3 |
| owner | 0.41 s | 0.3 s | S1 |
| dispatch + fetch | 0.34 s | 0.3 s | — |
| **Total** | **16.3 s** | **≈ 8.2 s cold** | |

### Spawn-heavy segments (generators, local-fs, → cil, network: 54.5 s, plus unit load 4.3 s)

Per-process cost shares [INFERENCE: from `agent://StartupCost` and `agent://SlowdownScout`, guarded and guard-free mixes]:
- translation 30–50 %, of which T4+T5 remove ≈ 45 % (precise invalidation stops the re-translation; resolve overhead drops; first-time decode remains in every process), giving −14 to −22 %;
- dispatcher ≈ 35 % of guest time ≈ 18 % of the total, of which T1–T3 remove ≈ 85 %, giving −15 %;
- eager populate and fork copy ≈ 15–25 % (PID1 exec +4.1 s; modprobe +2.2–2.8 s CPU each), of which M1+M2 remove ≈ 70 %, giving −12 %;
- stop and serialization ≈ 10 %, of which S1–S3 remove ≈ 50 %, giving −5 %.

Remaining fraction ≈ 0.38–0.46 from these four items alone, i.e. **2.2–2.6×**, which takes 58.8 s to about 23–27 s. The later review items attack the same segments further and are not included in this fraction:
- S5, P1 and I1 take the serialized owner polling, the pool stalls and disk stalls off the single lane;
- U1 cuts per-syscall uaccess cost (path lookups, futex, poll arrays);
- T8 cuts block-boundary overhead and code size;
- I2 and I3 remove the log throttling and the reclaim-driven re-reads.

### cloud-init-local (63.4 s)

Today's split [INFERENCE: isolated import 16.3 s, plus interpreter start, plus ~2–4 s executor]:
- ≈ 22 s of the process's own work;
- ≈ 33 s contention, which coincides with udev workers 168–176/189 being alive 66.1→107.7 s (L1327-1572);
- 6.4 s after the banner.

After the plan:
- own work: 1 + 8.2 + 1 ≈ 10 s;
- post-banner: 2.5 s;
- contention: the udev window shrinks 3.3× (41 s → 12 s). At today's ≈ 60 % slowdown during overlap that is ≈ 7 s; with S1/S2 removing owner queueing [INFERENCE], ≈ 3–7 s.
- **Total 16–20 s** before S5, P1, I1 and U1. Those four target exactly the contention window: udev's ~35 forks claim pool runners on the owner (P1); every event costs ~800 owner syscalls (S5); every cold file read freezes all processes (I1). With them the 15 s budget is reachable [INFERENCE].

### Tail (basic → multi-user)

Unmeasured: the run died at 172.5 s, 21.6 s after `basic`, with only cron and dmesg finished (L1943-2019). The likely long pole is snapd plus snapd.seeded (Go, static binary; T1–T5, T8 and U1 help) [INFERENCE]. Projection: 30–40 s today ÷ 2.6 ≈ 12–15 s. V1 measures it.

### LKL lane floor

- 331,891 Linux calls by 172 s (L2264).
- At today's 91 µs per stop (Python `ext_run_job` 1,754.9 M cycles / 12,051) that is ≈ 30 s of serialized supervisor/LKL time.
- Of that, U1 removes the per-access map/unmap (path strings at one full map per 8 bytes), S3 removes ~8 of ~9 lease acquisitions, S5 removes ~800 owner syscalls per event, and I1 removes disk latency from the lane. A target of ≈ 30–40 µs per stop gives ≈ 10–13 s, ~20 % occupancy of the lease within a 55 s boot [INFERENCE].
- Calls themselves don't shrink, except clock reads (X1).

### Verdict

- **60 s cold: the first four item groups alone project ≈ 60–68 s. S5, P1, I1, U1, T8, I2 and I3 come on top**, and they target the two dominant unexplained costs: the serialized lane and the contention window. 60 s is reachable if they deliver their share; V1 is the measurement.
- **30 s:** not reachable with this plan. The irreducible pieces are:
  - native-rate guest work plus first-time translation across ~200 processes;
  - ≈ 16 s of serialized LKL time;
  - stock-config serial chains: cloud-init-local → networkd → wait-online → cloud-init (≥ 4 Python and daemon starts in series), plus PID1's serial dispatch.

  30 s would additionally need LKL per-syscall cost cut ≈ 3× (open 230 µs, newfstatat 99 µs, clock_gettime 13.5 µs inside LKL today; HP1_SYSCALL line 244) and guest code within ~1.5× of native (code is 269 B native per block today, 41.4 MB for one Python import) [INFERENCE].

---

## 4. Item plans

Each item lists **Owner**, **Files**, **Problem (evidence)**, **Design**, **Host test**, **Acceptance**, **Risks**, **Savings**, **Depends on**.

### T7: runner config and stream plumbing (wave 0)

- **Owner:** Integrator.
- **Files:** `$R/host/freebsd/runner_translator.c` (`rt_config` :850-855, `rt_stream_open` :780-783, `rt_worker` host setup ~1226-1255); `$R/host/freebsd/control_page.h` (runner image counters ~250-252, `runner_image_elapsed` ~760); `$R/ps5/build-console-stages.sh`.
- **Problem:**
  - `rt_config` always returns NULL, so `LKL_TRANSLATION_PUBLICATION_PROFILE` (`translation_worker.c:2340-2342`), `LKL_EXEC_ATTRIBUTION`/`LKL_CALL_ATTRIBUTION` (`:2346-2350`) and `LKL_TRANSLATION_RECORD_CACHE` (`:1093`) are dead in RLT=1.
  - `host.trace` is NULL in runners, so the per-resolve JSON (`:5259-5322`) can't be emitted anyway.
- **Design:**
  1. Under `PS5_HOTPATH`, `rt_config` returns `"1"` for exactly `LKL_TRANSLATION_PUBLICATION_PROFILE` and `LKL_EXEC_ATTRIBUTION`. Use a compile-time allow-list: no per-call parsing, and no new control-page ABI is needed for R1.
  2. **Aggregate instead of printing.** When `publication_profile.enabled`, accumulate the 16 `*_ns` fields and the hit/miss counts into a new `runner_image_publication` block in the control page (`control_page.h`, next to `image.resolve`). The supervisor prints it once per image in the existing `guest_worker_translation_image` record (`worker.c:2396-2489`; that hunk goes to the Integrator in wave 0).
  3. `rt_stream_open` stays a stub. Record-cache persistence is decided under T6 option B.
- **Host test:** extend `probes/freebsd_translation_direct_link.c`, or add `tests/runner_publication_profile_host.c`. It builds the runner translator with `PS5_HOTPATH=1` on the host, resolves a fixture page, and asserts the aggregate fields are nonzero and sum to within 5 % of `image.resolve`.
- **Acceptance:**
  - With the flag off, the generated code is unchanged (compare the `objdump` of `runner_translator.o`).
  - With the flag on, one record per image carries the split.
- **Risks:** the record grows past the trace-line split limit (~1 KiB; see HANDOFF note). Emit it as a second record, `translation_publication_image`.
- **Savings:** none directly; it enables R1.
- **Depends on:** nothing.

### C1: poll `-EIO` correctness

- **Owner:** Integrator (C1a, wave 0); SupervisorOwner (C1b, wave 1).
- **Files:** `$R/host/freebsd/worker.c` (`control_wait_event` 6147-6374; untraced returns at **6186-6188, 6209-6212, 6264-6265**; retire EBUSY retry pattern 8390-8394); `$R/src/lkl/worker_process.c` (owner poll fatal path 6265-6289; `ext_reconcile_dead_endpoint` 4872); `$R/host/freebsd/runner_zygote.c` (REAP WNOHANG → EBUSY 775-781).
- **Problem:**
  - 021426Z L2019-2021: pid 236 (snapd.service; mapping from fork order L1984→1986), worker 12066, `worker_poll_eio` stage control_wait, state RUNNING, poison 0, `native_exit_observed:false`, last syscall mmap. The runtime then stopped, followed by `retire_worker -110` ×2.
  - 020123Z L2007: same pattern, pid 242, last syscall fstat.
  - Every logging `-EIO` path is ruled out (`agent://Plan60b.StopPathCode`). The remaining untraced ones:
    - zygote reap failure or status mismatch (6186-6188);
    - **NOTE_EXIT consumed, then zygote reap returns EBUSY** with no retry (6209-6212), which explains both `native_exit_observed:false` and the later retire −110 [INFERENCE];
    - `remaining_timeout < 0` (6264).
  - 4dfcbab's traces (`worker.c:4956,5005,5049`; `control_page.c:606,643,672`) have never run on the console.
- **Design, C1a (pre-R1):**
  1. Trace each of the three untraced returns with `{event:"worker_poll_eio_site", site, reap_result, reaped_status, wait_status, errno}`.
  2. At 6209-6212, retry `runner_zygote_reap` on EBUSY with the same bounded loop as 8390-8394 (WNOHANG ready after NOTE_EXIT can lag by a scheduler tick) [INFERENCE].
  3. **Per-process death, not runtime death.** When a non-root runner terminates natively (reaped terminal status, not via the exit protocol), deliver D2: mark the Linux task killed by SIGSEGV (`WIFSIGNALED`) or SIGKILL (exit status), reconcile the endpoint through `ext_reconcile_dead_endpoint`, and keep the runtime running. PID1's runner death stays fatal. Today `worker_process.c:6265-6289` stops the whole runtime for any owner-poll error.
  4. Under `PS5_HOTPATH`/`PS5_UBUNTU_DIAGNOSTIC`, dump the dead runner's last-dispatch `GUEST_PC`/`TARGET`/`EXIT` from its translation context (the dispatcher stores them at `translation_dispatch.S:132-142`), if the context page is supervisor-mapped. Otherwise arm the existing block-entry ring (`bc2d676`/`eac4046`) for all processes, in the R1 build only.
- **Design, C1b (post-R1)**, by R1 outcome:
  - reap EBUSY → C1a step 2 is the fix; done;
  - signalled death at a guest address that Linux says is **inaccessible** → genuine guest fault; C1a step 3 is correct behaviour under D2, so file a semantic note;
  - signalled death at a Linux-**accessible** address → missing native projection. Hypothesis [INFERENCE]: an UNMAP+MAP window during a multi-threaded `mmap` (Go arena `MAP_FIXED` over a PROT_NONE reservation) while a sibling LWP runs. The fix is in the barrier at `worker.c:15040-15052`, so revocation keeps siblings stopped until the MAP is applied; coordinate with Lane E;
  - runtime abort (status 0, `rt_abort`) → the runner terminal breadcrumb names the translator site; route to Lane B.
- **Host test:** `tests/worker_poll_origin_host.py` (exists; extend it) plus a new zygote-reap EBUSY simulation in `probes/` that drives `control_wait_event` with a fake queue reporting exit before waitability. Assert the retry path and that the per-process death is converted, not runtime-fatal.
- **Acceptance:**
  - R1 names the site.
  - In V1, no `linux_process_runtime_stop` occurs for a non-root death, and any native death appears as a Linux signal death of that task.
- **Risks:** masking real runtime bugs. Mitigation: every conversion emits a `native_death_converted` record with full evidence, and V1 acceptance requires zero such records on the chain to `multi-user`.
- **Savings:** the boot reaches `multi-user` at all.
- **Depends on:** nothing (C1a); R1 (C1b).

### R1: the one measurement step (wave 0 → decisions)

- **Owner:** Integrator.
- **Prep commits:**
  1. Commit `$R/patches/lkl/0217-lkl-kernel-cycle-profile.patch` (untracked today) and add the missing caller: `lkl_profile_dump("runtime_stop")` from the service shutdown path (`$R/src/lkl/service.c`), compiled only when `PS5_LKL_PROFILE`.
  2. T7.
  3. C1a.
  4. Dispatcher exit-kind counters under `PS5_HOTPATH` only (`translation_dispatch.S:148-169`: one `incq %gs:KIND_COUNT+8*kind` per kind; slots in `translation.h`), exported in `dispatch_image`.
  5. Add `LKL_EXEC_ATTRIBUTION=1` to the Ubuntu config block when `PS5_HOTPATH` (`$R/ps5/stages/runtime_stage.c:477-480`; config reaches `lkl_config_get` via the embedded stage config).
- **Build:**
  1. `PS5_LKL_PROFILE=1 $R/ps5/prepare-census.sh`. This rebuilds `liblkl.a` with schedstats, lock_stat and `-finstrument-functions` (prepare-census.sh:16-20, 69-76).
  2. `$R/ps5/build-console-stages.sh --hotpath-ubuntu` (requires that prebuilt `liblkl.a`; L61, 68-73, 128).
  3. The matching Python-import stage with the same flags.
- **Runs:** one Python import run, then one Ubuntu run, using the existing limits (390 s runner).
- **Outputs → decisions:**

| # | Output (record) | Decision |
|---|---|---|
| D-R | resolve split per image (`translation_publication_image`, T7) | T5 scope: implement every sub-cost ≥ 0.2 s per Python import; ordered by size |
| D-K | exit-kind mix (`dispatch_image` kind counts) | T2: RAS depth (default 32) and IBTC size (default 1,024 × 16 B); if indirect JMP > 30 % of dispatches, the IBTC is target-indexed, not per-site |
| D-E | `worker_poll_eio_site`, reap status, last PC | C1b branch (above) |
| D-C | for cloud-init-local: runner busy cycles (guest+resolve) vs wall before the banner; owner/driver lanes; `LKL_PROFILE lease_wait/hold` by comm | runner-busy ≈ wall → CPU-bound: only less work helps, and the 15 s budget moves to 18 s. Owner or lease wait > 30 % of wall → S1/S2/S3 first in Lane D/F |
| D-L | `LKL_PROFILE` exclusive top functions in syscall paths | L1: target each function ≥ 5 % of LKL exclusive time; one round only |
| D-P | per-process `HP1_PROCESS` fork/first/exec/exit, `HP_FORK`/`HP_EXEC` (`include/ps5_hotpath.h:17-45`), mmap/execve/clone in `HP1_SYSCALL` | M1/M2 priority; M3 memo input |
| D-X | per-process translation counters (blocks, resolve, invalidated) for PID1 children, udev workers, ds-identify helpers, both Python stages | T6 sizing (store size); confirms T4 per process |
| D-T | unit start→ready after `basic`, and `multi-user` time if reached | tail budget; if snapd.seeded > 12 s, it's a single-process Go cold start, so T1–T5 only |

- **Caveat:** `-finstrument-functions` inflates LKL time, so R1 wall times are not a baseline. Decisions use runner-side cycles (unperturbed) and LKL proportions.

### T1: link direct `call` exits

- **Owner:** DispatchOwner (emitter and dispatcher); the `translation_worker.c` hunk by TranslatorOwner to contract.
- **Files:** `$R/host/freebsd/translation_emit.c` (`emit_single_exit` :391 `linkable = kind == TRANSLATION_EXIT_JUMP`; direct CALL :1811-1816; `emit_link_poll` 31-90); `$R/host/freebsd/translation_dispatch.S` (call commit :321-330); `$R/host/freebsd/translation_worker.c` (`:3310-3311`, `refresh_direct_links` 3061-3116, prelink 3302-3333) [Lane B].
- **Problem:** only JMP, Jcc and fallthrough link. Every direct CALL goes through the dispatcher (~138 instructions, `agent://Plan60b.DispatchCode` §1), which then pushes `NEXT_PC` on the guest stack.
- **Design:**
  - Emit at a direct CALL site, all flags-free:
    1. `lea -8(%rsp),%rsp`;
    2. `movl $lo32(ret),(%rsp)`;
    3. `movl $hi32(ret),4(%rsp)`;
    4. the T2 RAS push;
    5. the T3 poll;
    6. the 8-byte patchpoint (`e9 …` into the fallback stub that enters the dispatcher with kind CALL **after** the push already happened, i.e. a new exit kind `CALL_PUSHED` that dispatches like JUMP).
  - This is the guest's own push, executed natively on the guest stack. It isn't emulation; it's the same store the dispatcher does today at :321-330.
  - Lane B: treat CALL exits as linkable in eligibility and `refresh_direct_links`.
- **Host test:** new `probes/translation_fastpath_host.c` (host-built translator, pattern `probe-translation-repeat-recovery-host`). It runs a recursive guest fixture (fib, plus a call through a page boundary), compares guest stack contents and results with the unlinked build, and asserts dispatcher `hits` drop by ≥ the call count.
- **Acceptance:** fixtures bit-identical. `direct_links` grows by the number of call sites.
- **Risks:**
  - The guest RSP at the exit must stay correct for signals; a syscall stop can only happen at a block boundary, after the push.
  - `call` into an unmapped target follows the existing discovery path.
- **Savings:** direct calls are about half of call+ret traffic. Python: ≈ 10–15 M dispatches × ~120 cycles ≈ 0.8–1.1 s [INFERENCE until D-K].
- **Depends on:** T3 (poll form); R1 not needed.

### T2: shadow return stack and indirect-branch cache

- **Owner:** DispatchOwner; the flush/allocation hunks by TranslatorOwner.
- **Files:** `$R/host/freebsd/translation_emit.c` (RET :1818; indirect JMP/CALL :1836-1849); `$R/host/freebsd/translation_dispatch.S` (return :203-207, 278-319; indirect :194-262; hash :365-452); `$R/host/freebsd/translation.h` (context layout; 32-B table entries :294-296); `$R/host/freebsd/runner_translator.c` + `translation_worker.c` [Lane B] for per-thread allocation and reset.
- **Problem:** `ret` takes about 153 instructions and an indirect JMP about 155, including `pushfq`/`popfq`, a call/ret pair, the kind chain and a probe loop with 45 % collisions (20.9 M of 46.2 M). There is no inline cache or RAS (`agent://Plan60b.DispatchCode` §2).
- **Design:** all sequences are flags-free (`mov`, `lea`, `jrcxz`, BMI2 `shrx`/`shlx`; Zen 2 supports BMI2) and spill only RAX/RCX to `%gs:RAX/RCX`.
  - **RAS:** per-thread ring of 32 × `{neg_guest_ret, native_ret}` (512 B) in the GS context, plus a `%gs:RAS_TOP` index.
    - A linked call (T1) pushes the entry.
    - At `ret`:
      1. `mov (%rsp),%rcx` (the guest return address);
      2. load the top `neg_guest_ret` into RAX;
      3. `lea (%rcx,%rax),%rcx`;
      4. `jrcxz hit`.
    - On a hit: pop the index, `lea 8+imm16(%rsp),%rsp`, run the T3 poll, then `jmp *native_ret` (loaded into `%gs:TARGET` before RAX/RCX are restored).
    - On a miss: fall through to the IBTC.
  - **IBTC:** per-thread, direct-mapped, target-indexed, 1,024 × `{neg_guest_pc, native_pc}` = 16 KiB, on-demand-zero.
    - Index: `shrx` and `shlx` produce `(pc>>4) & 1023`; compare with the same `lea`/`jrcxz`.
    - Hit → poll → jump. Miss → existing dispatcher exit, which fills the IBTC entry after a successful hash hit.
  - **Invalidation and pause:** T4/T5 invalidations set the per-thread pending word (T3). The thread then enters the dispatcher, which calls `freebsd_translation_fastpath_reset(ctx)` (zero RAS and IBTC) before resuming. A stale entry never runs, because every hit runs the poll first.
  - **Exceptions, longjmp, coroutines, Go stack switching:** a mismatch is a miss, which falls back to the existing path. Correctness doesn't depend on hit rate.
- **Memory:** 16.5 KiB per thread, on-demand-zero. At 500 threads that's ≈ 8 MiB of reservation, with RSS only where touched; justify against `REPO_RULES.md:293-311`.
- **Host test:** `probes/translation_fastpath_host.c`:
  - deep recursion (RAS overflow wrap);
  - `setjmp`/`longjmp`;
  - a computed-goto interpreter loop (polymorphic indirect);
  - SMC: rewrite a target page, invalidate, assert the new code runs;
  - a pause request during a tight `ret` loop is honoured within one iteration.
- **Acceptance:** fixtures identical. On the fixtures, RAS hit ≥ 95 % and dispatcher hits fall ≥ 80 %.
- **Risks:**
  - The context layout change ripples to `translation.h` users.
  - IBTC thrash on large indirect working sets (falls back to today's cost).
  - Native code size grows ≈ 20 B per ret/indirect site.
- **Savings:** remaining dispatches (rets plus indirects, ≈ 30 M) × ~110 cycles ≈ 2.0 s per Python import. With T1, ≈ 2.9 s total (§3).
- **Depends on:** T1 (call push), T3 (poll), R1 D-K (sizes).

### T3: one-load pause poll

- **Owner:** DispatchOwner.
- **Files:** `$R/host/freebsd/translation_emit.c` (`emit_link_poll` 31-90); `$R/host/freebsd/translation_dispatch.S` (`.Lpause_pending` 511-525; call at ~145); `$R/host/freebsd/translation.h` (context field); context setup in `runner_translator.c` [Lane B, one line].
- **Problem:** the linked-jump poll chases context → runtime → control → pending (3 loads, 3 `jrcxz`). The dispatcher does 2 dependent loads plus call/ret.
- **Design:**
  - Add `CONTEXT_PAUSE_WORD_PTR`, set once per thread at context creation to `&control->pause_pending` (a stable address for the runner's lifetime). Poll: `mov %rcx,%gs:RCX; mov %gs:PAUSE_PTR,%rcx; mov (%rcx),%ecx; jrcxz resume; …`.
  - Fold the T2/T4 per-thread invalidation-pending flag into the same word as a separate bit, so any pending work exits through the fallback.
  - The dispatcher uses the same pointer inline, with no call.
- **Host test:** existing pause/park fixtures (`a9495a6` park-resume stress target), built on the host, plus `translation_fastpath_host` pause cases.
- **Acceptance:** identical pause latency semantics. Emitted poll shrinks from ~25 B to ~16 B.
- **Risks:** the pointer must be valid before the first guest instruction and after fork, where the child's control page differs. The `runner_translator_fork_child` path (1337-1393) must rewrite it.
- **Savings:** unknown count of linked transitions (not counted today); smaller code [INFERENCE: ~0.2–0.5 s per Python import].
- **Depends on:** nothing.

### T4: precise translation invalidation (runner, host, kernel)

- **Owners:** TranslatorOwner (T4-runner), SupervisorOwner (T4-host), LklMmOwner (T4-kernel, patch 0218).
- **Files:**
  - runner: `$R/host/freebsd/runner_translator.c` (`RT_PENDING_RANGES` :38, `rt_apply_pending` 1258-1298 with `pending_all` at 1283-1285, `runner_translator_invalidate` 1301-1334); `$R/host/freebsd/translation_worker.c` (`freebsd_translation_worker_invalidate`: four O(blocks) passes at 6299/6337/6358/6442; island-page retirement 6296-6355; mprotect flips 6413-6438, 6502-6531);
  - host: `$R/host/freebsd/worker.c` (`vm_invalidate` 10111-10144; `runner_translation_invalidate` 10089-10107; revocation and barrier with whole-range invalidation ~14785-15111);
  - kernel: `vendor/lkl/arch/lkl/kernel/ext_user/mm.c` (notifier start/end 1429-1485; `translation_invalidate_end` call ~1479; reconcile UNMAPs 2213-2233); `vendor/lkl/mm/memory.c` (rehome CLEAR on owned blocks 5518-5579; anon-group rebuild CLEAR 3558).
- **Problem:**
  - Python: 178 invalidations retired 73,834 of 153,719 blocks (48 %).
  - Every data `munmap`/`mprotect`/rehome/COW sends an invalidate op, and more than 32 pending ranges invalidates everything.
  - Each range retires every block sharing a 16 KiB **island** page.
  - The host invalidates the full range for PROTECT ops and for re-sent UNMAPs of already-unmapped pages.
- **Design:**
  - **Kernel (0218):** set `exec_content` on projection invalidation ops only when the VMA was `VM_EXEC`, or when frames are actually replaced in a range that was ever executable. Don't open `INVALIDATION_OPEN` for rehome CLEARs that replace nothing (pairs with M1's fast path). Add the flag to the ext-user projection op ABI header.
  - **Host:** in `vm_invalidate` and the revocation path, send translation invalidation only for ops with `exec_content`. PROTECT that keeps frames and keeps read permission never invalidates translations; the barrier stays for native-mapping revocation.
  - **Runner:**
    1. Keep a sparse two-level bitmap of guest 4 KiB pages that have live translations (set at publish, cleared at retire). Drop ranges that miss it.
    2. Replace the 32-slot list with a sorted, merged, growable array (rt_heap). Never use `pending_all`; if allocation fails, apply immediately.
    3. Retire only blocks overlapping the range, not whole island pages. Remove table entries, unpatch incoming links through the existing RW alias (no `mprotect`), and set the T3 pending bit for sibling threads.
    4. Replace the four full `block_count` passes with a per-page block list (an index built at publish).
- **Host test:**
  - extend `probes/freebsd_translation_direct_link.c`: data `munmap` storm (> 32 ranges) leaves code translations intact; code-page rewrite retires exactly its blocks; neighbouring blocks in the same island stay live; links into retired blocks fall back;
  - LKL side: `fixtures/ext_user_projection_16k.c` and `ext_user_mapping_16k.c` must still pass on the host-LKL build.
- **Acceptance:** fixtures pass. In R1/V1, `invalidated_blocks` for the Python import is ≤ 5 % of blocks.
- **Risks:**
  - **Missing a real code change** (SMC/JIT through a writable mapping with no exec bit change). Today's runtime already depends on projection ops for this, and W^X JITs mprotect to exec, which sets `exec_content`.
  - Writable+exec mappings must keep `exec_content` on every write-revoking op.
- **Savings:** invalidate 0.76 s + decode 0.76 s + share of publication ≈ **1.5–2.5 s per Python import**, and proportionally in every process.
- **Depends on:** T3 (pending bit), T2 (flush hook).

### T5: resolve and publication overhead

- **Owner:** TranslatorOwner.
- **Files:** `$R/host/freebsd/translation_worker.c` (`authenticate_source_page` 4313-4337; `source_content_digest_locked` 4176-4219; `sha256_bytes` 755-775; `install_page_image` 3801-4121; `resolve_block` 4376-4837; lookahead 5173-5205, `DIRECT_LOOKAHEAD_BLOCKS` :51; `publish_code_batch` 3418-3443; `page_image_cache_store` 2849-3005 with O(batch²) relink; `publish_authenticated_page` 4902-4975); `$R/host/freebsd/runner_translator.c` (`rt_fetch` 928-972; `rt_worker` sets no `host.source` 1235-1254).
- **Problem:**
  - 10,486 discovery resolves cost 4.92 s: decode 1.58, invalidate 0.76, other **2.55 s**, ≈ 240 µs non-decode per discovery.
  - Each resolve fetches 8 KiB, fingerprints 1,024 words, `memcmp`s 8 KiB, and on a miss (only 128 slots) runs software SHA-256 over 8 KiB and copies 8 KiB.
  - The key-hit path never fires, because the runner has no `host.source`.
- **Design** (final order from R1 D-R):
  1. **Authenticated-page fast path.** Per guest page: an `authenticated` bit and content digest, kept in the T4 bitmap structure and cleared by T4 invalidation. A resolve on an authenticated page skips fetch, fingerprint and digest. Correctness: any change to source bytes reaches the runner as a projection op (T4 `exec_content`), the same contract the cache already relies on.
  2. **Cheaper digest on a miss.** Use SHA-NI (`sha256rnds2`; Zen 2 has SHA extensions) behind a CPUID check, or drop to a 128-bit non-cryptographic hash plus exact `memcmp` validation. The cache rule already rests correctness on exact source-byte validation (`REPO_RULES.md:387-393`).
  3. **Source slots:** 128 → keyed by page in the bitmap structure, removing the slot limit.
  4. `page_image_cache_store`: replace O(batch²) relink with a hash of batch PCs.
  5. **Lookahead:** cap by R1's ratio of translated-but-never-executed blocks (needs a counter: blocks with zero dispatch hits at retire). Default 64 → 16 if that ratio is > 50 %.
  6. Any other ≥ 0.2 s sub-cost from D-R gets the targeted fix named in the R1 notes.
- **Host test:** `probes/freebsd_translation_direct_link.c` plus a host benchmark (`tests/translation_resolve_bench_host.c`) that replays the 214621Z block-PC sequence shape: ~10 k discoveries over ~2 k pages. Assert identical emitted code and table state, and print µs per resolve.
- **Acceptance:** identical translations. Non-decode resolve ≤ 40 µs per discovery on the host benchmark; in V1, Python non-decode resolve ≤ 0.6 s.
- **Risks:** a stale authenticated bit if any source-change path bypasses projection ops (e.g. `pwrite` to a file mapped executable elsewhere: page-cache update without PTE change). Mitigation: page-cache writes to mapped files already go through ext-user writeback hooks (0207/0212). Verify these emit `exec_content` for executable mappings (Lane E check).
- **Savings:** ≈ 2.0 s per Python import, and ~40–60 % of resolve in every cold process [INFERENCE].
- **Depends on:** R1 (D-R), T4 (bitmap and invalidation).

### T6: dropped

- **No translation cache of any kind** (user ruling, 2026-10-27). The shared, cross-process and persistent store designs are removed from this plan.

### S1: driver-owned dispatch for syscall events (plus O(P) scans)

- **Owner:** SupervisorOwner.
- **Files:** `$R/src/lkl/worker_process.c` (`start_driver` :3891-3893 sets `process->direct_control = false`, the only assignment in the file; driver loop 3577-3877; `driver_can_own_event` 2502-2508; `resume_direct_control` 2511-2545; owner loop 6010-6290; `invalidation_dispatch_pending` 2365-2376 called at 3758/3792/6016; `complete_invalidation_dispatch` 2401-2456); `$R/host/freebsd/worker.c` (`accessible_prefix` 2763-2820, called up to 3× per resume; fast resume ~8018-8066).
- **Problem:** direct control is always off, so every syscall goes runner → driver doorbell → **single owner** (capture: bind/LKL/unbind) → job → driver (bind/LKL/unbind) → resume. All processes queue on one owner thread.
- **Design:**
  1. Set `direct_control = true` for external-user processes. The driver then handles `GUEST_WORKER_ENTRY` (syscall) events end to end (capture, job, resume) with one bind. Lifecycle events (fork/exec/exit), faults and attribution builds keep owner handoff as today.
  2. Merge the capture bind and the job bind into one bind per event (uses the S3 API when available).
  3. Make invalidation-dispatch-pending a per-process atomic flag plus a global counter, so a scan happens only when the counter is nonzero.
  4. Cache `accessible_prefix` results per `{vm generation, rip/rsp block}`.
- **Host test:** existing host lifecycle and park-resume probes (`a9495a6` target, `tests/console_fail_fast_host.py`), plus a new `tests/driver_direct_dispatch_host.c` that runs N fake processes with interleaved syscall and lifecycle events. Assert no lost events, ordering per process, and owner involvement only for lifecycle.
- **Acceptance:** host tests pass. In V1, `HP1` owner-lane counts ≈ lifecycle events only.
- **Risks:** this path was off since `0c78ff3`. Earlier deadlocks came from bind/lease ordering (`aaa705e`, `515a985`). Keep task-bind a leaf, and preserve `direct_pause_requested` semantics (3618-3630).
- **Savings:** removes owner queueing under concurrency, which feeds D-C. Estimate −3 to −8 s on the chain (cloud-init-local contention, PID1 spawn bursts) [INFERENCE].
- **Depends on:** C1a (same file, earlier); S3 for the merged bind (optional).

### S2: lifecycle finishing on the process's own driver

- **Owner:** SupervisorOwner.
- **Files:** `$R/src/lkl/worker_process.c` (`ext_finish_child` 4557-4752; `ext_finish_exec` 4397-4555; `ext_bound_image` 4196-4256; job finish 4998-5012; `worker_pool_claim` 905-952; publish under `process_scan_lock`+`task_bind` 4678-4682).
- **Problem:** fork and exec finishing (pool claim, bind, attach with whole-mm populate under the LKL lease, driver start) run on the serial owner, so every other process stalls behind them.
- **Design:** the owner only classifies the event and hands it to the parent process's driver, which runs `ext_finish_child`/`ext_finish_exec`. Only the process-table publish (4678-4682) takes `process_scan_lock`. The pool claim gets its own mutex.
- **Host test:** the same harness as S1, with fork/exec storms (40 forks across 10 parents). Assert child visibility ordering and no double-claim of pool runners.
- **Acceptance:** host tests pass. `HP_FORK`/`HP_EXEC` move to the driver lane in V1.
- **Risks:** races between a parent's driver finishing a fork and the owner handling the parent's exit. Hold the parent `process->lock` across finish.
- **Savings:** with M1/M2 shrinking the work, −2 to −5 s of queueing during udev and PID1 bursts [INFERENCE].
- **Depends on:** S1.

### S3: one LKL lease hold per stop

- **Owner:** LklCpuOwner (LKL API, patch 0221); SupervisorOwner (caller, in S1).
- **Files:** `vendor/lkl/arch/lkl/kernel/ext_user/entry.c` (`lkl_ext_user_begin/end` 226-262: `lkl_cpu_get` + `switch_to_host_task` per call); `vendor/lkl/arch/lkl/kernel/external_tasks.c` (bind ~2900-2986 with `kzalloc`; unbind 3008-3035); `vendor/lkl/arch/lkl/kernel/cpu.c` (lease 90-256).
- **Problem:** about 9 lease get/put pairs per syscall stop: bind/unbind ×2, set_xstate, syscall, get_xstate, signal events, flush. Each put may run the fairness pass and handoff (cpu.c:206-245).
- **Design:**
  - Add `lkl_ext_user_stop(task, regs, xstate_in, xstate_out, *signals)`, which does set_xstate → syscall-or-fault → pending projection flush → get_xstate → signal events in **one** `lkl_cpu_get`/`switch_to_host_task`/`lkl_cpu_put`.
  - Make bind allocation-free (per-process preallocated host-task record).
  - Under `PS5_HOTPATH`, keep lease wait/hold counters per comm (cheap, no `-finstrument-functions`).
- **Host test:** host-LKL build running the BusyBox fixtures (`fixtures/`) with the new entry, plus a lease-count assertion: ≤ 2 acquisitions per syscall stop.
- **Acceptance:** fixtures pass. In V1, Python `ext_run_job` inclusive per syscall falls from 145 k to ≤ 90 k cycles.
- **Risks:** long holds starve kernel threads. Keep the fairness pass at the single put.
- **Savings:** −10 to −20 µs per stop × ~330 k stops ≈ 3–7 s of serialized lease time [INFERENCE].
- **Depends on:** nothing; S1 consumes it.

### S4: exec runner reuse

- **Decision:** no code. `EXEC_INPLACE` (`ext_user/mm.c:334-370`) is correct as it stands, and vfork/`CLONE_VM` execs take a fresh runner. Spawn cost is cut by M1 (populate), M2 (fork attach), S1/S2 (owner serialization) and T1–T5 (translation and dispatch cost).
- **Acceptance:** covered by those items.

### M1: range-at-once population

- **Owner:** LklMmOwner (patch 0219).
- **Files:** `vendor/lkl/mm/mmap.c` (do_mmap managed loop 566-622: rehome :603, GUP :606, rehome :611, project :615; brk 231, 2041); `vendor/lkl/arch/lkl/kernel/ext_user/mm.c` (`populate_vma_range` 1586-1610; `populate_managed_mm` 1703-1730; `block_prepare` 750-791 with `clear_highpage` :778; `block_reconcile` 2194-2276, unbatched with 4 single ops per block; `lookup_projection` 2140-2187); `vendor/lkl/mm/memory.c` (`rehome_block` 5423-5733, early return only at 5497-5499; CLEAR at 5518; extra clears :5601, :5802; `alloc_anon_group` clear :3425); `vendor/lkl/mm/mprotect.c` (891-925).
- **Problem:** per 16 KiB block: 2 rehomes plus GUP of 4 pages. A partly present or owned block opens `MMU_NOTIFY_CLEAR`, which costs 2 host calls plus translation invalidate even when nothing is replaced. Pages are zeroed 2–3× (plus `init_on_free`). Python `mmap` costs 1.84 ms per call (513.6 M cycles / 175, HP1_SYSCALL L244); PID1's exec was +4.1 s in the eager era.
- **Design:**
  1. One `populate_vma_page_range` over the whole range.
  2. One rehome scan that skips blocks whose present PTEs already equal their block slots. This fast path returns before `mmu_notifier_range_init`, also for owned partial blocks with nothing to replace.
  3. Zero once: `block_prepare` allocates `__GFP_ZERO` and skips `clear_highpage` when the slot will be copied over (fault_block file, rehome copy, fork copy).
  4. `block_reconcile` collects ops into the 128-run buffer used by `project_mm_range` (0208) instead of one `project()` per block.
  5. mprotect: drop the pre-rehome (894-901) when no frame changes.
- **Host test:** host-LKL fixtures `fixtures/ext_user_projection_16k.c`, `ext_user_mapping_16k.c`, `ext_user_fork_generations.S`, plus a new op-count assertion: `mmap` of 1 MiB anon produces ≤ 1 host project call and 0 notifier CLEARs.
- **Acceptance:** fixtures pass. In V1, Python `mmap` ≤ 0.4 ms per call.
- **Risks:** the skip predicate must match exactly what the old double rehome guaranteed (contiguous, aligned, no private-file write). Keep the old path for anything the fast predicate rejects.
- **Savings:** Python −0.25 s. Exec of systemd-executor and daemons (~20–100 mmaps each) −30 to −150 ms per exec × ~180 execs, a large share of it on the chain (PID1 serial spawns, generators) [INFERENCE: −4 to −8 s on the chain].
- **Depends on:** T4-kernel (same files; 0218 first).

### M2: fork copies file PTEs; attach only projects

- **Owner:** LklMmOwner (patch 0220).
- **Files:** `vendor/lkl/mm/memory.c` (`copy_page_range`/`vma_needs_copy`; early copy predicate 1133-1134 `mm_managed && is_cow_mapping`; copy 1009-1031, 1214-1272); `vendor/lkl/kernel/fork.c` (739-742); `vendor/lkl/arch/lkl/kernel/ext_user/mm.c` (`attach_vmspace` 1732-1810 → `populate_managed_mm`).
- **Problem:** VMAs without `anon_vma` (read-only file text) are skipped by `copy_page_range`, so child attach re-populates the whole mm (2 rehomes + GUP per block). The early copy also copies anon folios in **read-only** private mappings.
- **Design:**
  1. For managed mms, `vma_needs_copy` returns true, so file PTEs are copied: shared page-cache quartets are referenced, not copied.
  2. Restrict early copy to `VM_WRITE` VMAs. Read-only private anon stays shared COW; a later `mprotect(PROT_WRITE)` rehomes (copies) through M1's path.
  3. `attach_vmspace` for a fork child skips `populate_managed_mm` and projects from the copied PTEs in one batched walk.
- **Host test:** `fixtures/ext_user_fork_generations.S`, plus a new fixture: fork, then child `mprotect(RW)` of an RO private page and write; the parent's byte is unchanged. Op count: child attach issues 0 rehomes.
- **Acceptance:** fixtures pass. In V1, `HP_FORK` per udev worker fork ≤ 20 ms.
- **Risks:**
  - COW correctness of read-only private anon shared across a fork that later becomes writable (fixture above).
  - Ghost slots not inherited (`mm_init` copies only stack fields, mm.c:430-447).
- **Savings:** udevd 10 worker forks plus 24 helpers, PID1's non-vfork forks, generator forks (guard-free 1.26–2.75 s each in the eager run). −3 to −6 s on the chain [INFERENCE].
- **Depends on:** M1.

### M3: no-fault mm complexity: decision memo, no code

- **Owner:** Integrator, after R1.
- **Output:** a memo to the user using R1 D-P: measured populate/fork/exec cost after M1/M2 estimates, memory (VM_LOCKED population against `mem=512M`), and the defect history of 0187–0216.
- **Constraint:** `PTRACE_FAULT_PLAN.md` conflicts with standing rulings (`REPO_RULES.md:149-193`; D2, D4), so **only the user can reopen it**.
- **Code:** none in this plan.

### X1: clock fastcall on PS5 (own finding)

- **Owners:** TranslatorOwner (`runner_trampoline.c` stub and the `runner_translator.c` gate); SupervisorOwner (`worker.c` gate flip).
- **Files:** `$R/host/freebsd/runner_trampoline.c` (`runner_trampoline_time_fastcall` 773-849, ranges 593-661); `$R/host/freebsd/worker.c:10672-10680` (`__PROSPERO__` forces `time_fastcall_pc = 0`: "until the in-worker C fastcall has an independently qualified guest-TLS entry contract"); `$R/host/freebsd/runner_translator.c:1239`.
- **Problem:** with `vdso=0` (runtime_stage.c:780), every clock read is a full stop. Python makes 5,643 `clock_gettime` calls, 122 M cycles inside LKL alone (13.5 µs each), plus ≈ 24 µs stop overhead each.
- **Design:** an entry stub that saves guest FS/GS bases, installs the runner's TLS, calls the C fastcall, and restores. That is the qualified contract the comment asks for. The time source must equal LKL's clock (same host monotonic plus LKL offset, published read-only in the control page).
- **Host test:** host runner fixture calling `clock_gettime`/`gettimeofday`/`time`/`getcpu` from guest code with guest TLS in use. Values are monotonic and within 1 ms of the LKL clock; guest FS/GS are preserved.
- **Acceptance:** V1 shows clock syscalls absent from `HP1_SYSCALL` top-8 for systemd and Python.
- **Risks:** guest-visible time skew between fastcall and syscall paths (CLOCK_REALTIME after `settimeofday`/timesyncd). Publish the realtime offset on every LKL time change.
- **Savings:** Python ≈ 0.2 s; systemd daemons and journald are heavy clock users [INFERENCE: 1–3 s boot-wide].
- **Depends on:** nothing.

### X2: drop the diagnostic `init_on_free=1` (own finding)

- **Owner:** Integrator.
- **Files:** `$R/ps5/stages/runtime_stage.c:775-782` (the comment calls it observation only).
- **Change:** remove `init_on_free=1` from the Ubuntu launcher command line. This is launcher configuration, not Ubuntu configuration; units and image are unchanged. Keep it in diagnostic builds.
- **Test:** none on the host. R1 runs with it, and the LKL profile shows the `clear_page`/`free_pages` share.
- **Savings:** unknown until D-L.
- **Depends on:** R1 (keeps R1 comparable).

### L1: LKL syscall hotspots (bounded, opened by R1)

- **Owner:** LklCpuOwner (patch 0222).
- **Scope:** each function ≥ 5 % of LKL exclusive time in syscall paths (D-L). Expected candidates [INFERENCE]: ext-user uaccess page walks for path strings (`newfstatat` 99 µs, `openat` 230 µs, Python L244), lock_stat-reported contention, `switch_to_host_task`.
- **Rule:** one round only; anything else is reported, not looped on.
- **Host test:** host-LKL microbenchmark of the named syscall before and after.
- **Savings:** unknown until R1.

### D1: gate diagnostic scaffolding out of production paths

- **Problem:** inventory from `agent://Plan60b.ScaffoldInventory`, verified per file:line there.
  - On PS5, `getenv` is `lkl_config_get` (`$R/include/lkl_config.h:18`). That takes `config_lock` and does a linear `strcmp` scan (`$R/host/freebsd/config.c:218-240`).
  - The plain build runs about **8 of these per syscall, 4–6 per reply and 1 per projection op**, plus about 20 stall-phase atomic stores per event and 9 projection-phase stores per op.
  - The production Ubuntu config enables `LKL_LOCK_ORDER_ASSERT` and `LKL_PROCESS_COST` (`$R/ps5/stages/runtime_stage.c:477-480`). Stall snapshots are enabled implicitly by `timeout >= 380` (`worker_process.c:5908`).
  - Already compiled out, nothing to do: the operand ring, dispatcher breadcrumb asm, lock/passive ring, lifetime trace and fork reimage.
- **Rows by owner** (file:line from the inventory):

| Owner | Rows (inventory #) | Sites | Change |
|---|---|---|---|
| D1-D SupervisorOwner | 1–5 | `$R/src/lkl/worker_process.c` 1457-1468 (called 3241-3245, 3766), 1514-1520 (3262, 3518), 1522-1650 (3448-3449), 2973-2982 | Delete the read-coherence bisect (#3–5). Cache `LKL_CONTROL_TRACE` and `LKL_VFORK_CPU_TRACE` as bools at runtime init, under `PS5_UBUNTU_DIAGNOSTIC` |
| D1-D | 6–7 | `worker_process.c` 345-555, 2985-3003, 3085-3095, 3319-3461, 3736-3870, 5085-5091, 6010-6377 | Stall-phase atomics and the snapshot go under `PS5_UBUNTU_DIAGNOSTIC`. **Keep `stall_syscall_completions` (3090)**: the watchdog EXIT 125 reads it. Delete the uncalled `lkl_worker_process_trace_stall` (546-549) |
| D1-D | 8–9, 11 | `worker_process.c` 2762-2960, 3035-3049, 3246-3260, 4246-4254; per-fork JSON 4114, 4375, 4737, 4831, 4926 | Audits under `PS5_UBUNTU_DIAGNOSTIC`. Keep `ext_user_child`/`ext_user_exit` lifecycle lines (V1 and R1 parse them) |
| D1-D | 10 | `worker_process.c` 1270, 3698, 5078, 5106, 5230, 6168, 6356 | Process-cost timing compiled only under `PS5_HOTPATH` or `PS5_UBUNTU_PROFILE` |
| D1-D | 12–17, 32 | `$R/host/freebsd/worker.c` 898-904 (called at 5391, 5815, 5829, 6763, 7219, 7893, 7925, 7927, 11565, 11650), 6427-6450, 14359-14380, 509-510 + 14807-15377, 182-190 + 13566-13876, 2510-2680, 3796-3798 | Cache keys at spawn, or put under `PS5_UBUNTU_DIAGNOSTIC`. Projection-phase atomics and mixed census go diagnostic-only. Terminal snapshot: keep the failure line, move crumbs to diagnostic |
| D1-D | 20–21 | `$R/src/lkl/service.c` 745-826, 849-899, 1163-1179, **1209** (unconditional `sem_down` wrapper overriding 1177-1179) | Install the wrapper only when the assert, lock trace or profile is on |
| D1-B TranslatorOwner | 18, 31 | `$R/host/freebsd/runner_translator.c` 1516-1520, 1568-1621; `translation_worker.c` 590-660, 2358-2361 | Crumbs and the per-block table under `PS5_UBUNTU_DIAGNOSTIC` |
| D1-B TranslatorOwner | 18 | `$R/host/freebsd/runner_trampoline.c` 208-209, 3253, 3303, 3314, 3988 | Crumbs under `PS5_UBUNTU_DIAGNOSTIC` |
| D1-F LklCpuOwner | 23–25 | patches `0210` (cpu.c 268-283), `0211` (cpu.c 57-58, 65-78, 115, 136, 251-252: owner pid/comm copy on every unowned acquire), `0213` (cpu.c 82-88, 118, 135, 138, 238, 250) | Add kernel define `LKL_EXT_DIAGNOSTIC` via `KCFLAGS` (`$R/ps5/prepare-census.sh:76-77`). 0211/0213 compile out without it; 0210 stays as a cold export |
| D1-E LklMmOwner | 26 | patch `0206` (`ext_user/mm.c` 2636, `asm/ext_user.h` 144, `tools/lkl/include/lkl_ext_user.h` 100; no readers) | Delete the patch and its hunks |
| Integrator | config | `$R/ps5/stages/runtime_stage.c` 477-480, 490-497; `$R/ps5/build-console-stages.sh` 299-302 (pass `PS5_UBUNTU_DIAGNOSTIC` through to `prepare-census.sh`) | Plain Ubuntu config drops `LKL_LOCK_ORDER_ASSERT` and `LKL_PROCESS_COST` (they move to the diagnostic and profile blocks), **after R1** |

- **Rule:**
  - Anything per syscall, dispatch, projection op, lease or fork compiles to nothing in the plain build.
  - Failure-only lines stay.
  - Nothing R1 or C1 depends on is removed from the `--hotpath-ubuntu`/diagnostic builds.
- **Host test:**
  - Build plain and diagnostic variants on the host. `objdump -d` of `worker_process.o`/`worker.o` in the plain build shows no `lkl_config_get` calls in `ext_run_job`, `handle_event_service` or `guest_worker_vm_project`.
  - Existing host tests pass in both variants.
  - Host-LKL fixtures pass with and without `LKL_EXT_DIAGNOSTIC`.
- **Acceptance:** plain SDK `-Werror` build is green, and the diagnostic build keeps every capability.
- **Savings:** about 10–15 locked config lookups per stop plus ~30 atomic stores. At ~0.3–1 µs each that is 3–15 µs per stop × ~330 k stops ≈ 1–5 s of supervisor time, a share of it on the serialized lane [INFERENCE].
- **Depends on:** R1 (the R1 build keeps diagnostics on). D1 lands in wave 1, first in each lane.

---

## 5. V1: the one final verification run

- **Owner:** Integrator. Wave 3, once, after wave 2's host probes and SDK `-Werror` build are green.
- **Build:**
  - plain `$R/ps5/build-console-stages.sh` (no `--hotpath`, `--diagnostic` or `--profile`; RLT=1 default);
  - LKL rebuilt once from the merged patches with `PS5_LKL_PROFILE=0`;
- **Run:** `$R/ps5/run-ubuntu.py --key <key>` with existing limits (370 s readiness, 450 s collector). It copies `build/ps5/console-stages/lklfb-ubuntu-init.elf` (line 35) and runs `systemctl is-active multi-user.target ssh.service` over `ssh -p 2228` (lines 38-43).
- **Acceptance:**
  - harness PASS (lines 105-107: ready, poweroff 0, collector 0, no leftover processes, `leftover_handles==0`);
  - **`ActiveEnterTimestampMonotonic` of `multi-user.target` and `ssh.service` both ≤ 60.0 s**;
  - zero `native_death_converted` records for chain units, and no `linux_process_runtime_stop` before poweroff.
- **On failure:** report the measured segment table against §1. Don't do another run without a user decision.

## 6. User decisions

- None open. Target: 60 s (user, 2026-10-27). No translation cache (user, 2026-10-27).
