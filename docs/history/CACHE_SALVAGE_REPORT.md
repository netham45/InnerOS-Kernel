# Cache salvage report: what to keep from the abandoned cache work

**Subject:** cache-independent fixes and findings in the two abandoned bodies of work, checked against the `fc979ca` baseline.
- **A:** `fc979ca..81e7a4f`, which is `c8043cb..81e7a4f` (the user's `f719ca5..81e7a4f` plus the earlier WP commits that A built on). Reverted by `1c96855`.
- **B:** `2c0e780..3b80ea2`. Reverted by `6e876e7`.

**Method:**
- `/tmp/cs_touch.txt` lists the 198 commits that changed a file which already existed at `fc979ca`. Docs, artifacts and vendor files are excluded. Every candidate was taken from that list or from the plan docs.
- Baseline code was read with `git show fc979ca:<path>`. `git diff --stat fc979ca HEAD -- host src include ps5 Makefile scripts` shows only `ps5/README.md`, so the HEAD tree runtime is identical to `fc979ca`.
- Fix hunks were read with `git show <sha>`.
- `/tmp/msh-final-dirty-*.diff` touches only `host/freebsd/code_cache_manager.c` and `probes/code_cache/manager/*`. It is all cache code: **drop** it.

**How to read the verdicts:**
- **BUG** means the code is wrong as written at `fc979ca`.
- **HAZARD** means a latent problem the code allows, never observed on the baseline.
- Nothing below is called a bug unless the baseline code shows it. `[INFERENCE]` marks anything not proven.

## Ranked table

| # | Item | Verdict at `fc979ca` | Fix source | Applies | Risk | Rec. |
|---|---|---|---|---|---|---|
| 1 | Native thread entry calls C on a stack 8 bytes off the 16-byte ABI alignment | **BUG** (ABI violation; no crash recorded) | `dbf7d68` (`runner_trampoline.S` hunk only) | clean | low | **KEEP** |
| 2 | Double `close()` of the code fd when `thr_new` fails | **BUG** (error path; unobserved) | new one-line change | new | low | **KEEP** |
| 3 | Log forwarder drops 1 byte at every 1,023-byte line split | **BUG** (observed in B logs; baseline lines are short) | new ~5-line change | new | low | **KEEP** |
| 4 | Poisoned native thread can't be killed or retired. The handshake failure is returned and native death is never checked. | **HAZARD** (code-proven; seen only with the cache on) | `da6f973` + `e581a0e` + `e05a7ff` | clean (context matches) | med | **KEEP** |
| 5 | PS5 LKL runtime rebuilt on every stage build | cost only | `afe1491` + `a004800` | adapt | low-med | **KEEP** (tooling) |
| 6 | Runner translation counters are written but never read; exec REIMAGE discards them | **HAZARD** (telemetry gap) | `92c5f0b`/`d4d5404` reader (generic fields) + `fa1b92e` | adapt | low | **KEEP** (tooling) |
| 7 | Supervisor issues a wake syscall on PARKED→BUSY claim that no waiter needs | **HAZARD** (cost unmeasured) | `5d6d11d` | adapt (different function name) | low-med | MAYBE (measure first) |
| 8 | Raw signal entry exits 127 with no record on owner/context mismatch or sysarch failure; the asm abort records site 0 | diagnostic gap | `ed7e010`+`cbaed22`+`1957c49`+`bf8229e` (final form); `81e7a4f` (A form) | adapt | med | MAYBE |
| 9 | A fork child that aborts before remapping its control page poisons the **parent's** page | **HAZARD** | none | new | low-med | MAYBE |
| 10 | Fork child's status comes from kqueue `NOTE_EXIT` data when the parent is terminal; the zygote path says that is not a wait status on Prospero | **HAZARD** `[INFERENCE: Prospero kn_data]` | none | new | med | MAYBE (probe first) |
| 11 | `rt_heap_grow` leaks the mapped region when `rt_range_add` fails | **HAZARD** | none (pattern in `rt_reserve`) | new | low | MAYBE |
| 12 | Runner heap growth is not single-flight | **HAZARD** | idea only (`b7ae7dc` `growth_lock`, A layout) | new | low-med | MAYBE |
| 13 | Watchdog snapshot of owner/endpoint/driver/job state | tool | `23ecde7`, `cf5abbb` | adapt (7 files) | med | MAYBE |
| 14 | Function-level and source-line profilers | tool | `3cad0de`, `477aa5d`, `50cfddf` + follow-ups | adapt (hard) | med-high | MAYBE |
| 15 | PS5 build of the code-island probe | tool | `0992098` (not `08e840a`) | adapt | low | MAYBE |
| 16 | Census stamp hashes all of `sources.lock.json` (any pin edit rebuilds the LKL kernel) | cost | none | new | low | MAYBE |
| 17 | `run-probe.py` artifact directory collides within the same second; console payload-folder collisions | **HAZARD** / fail-closed by design | none | new | low | MAYBE |
| 18 | Paired-receipt method | process | SPEED_HISTORY template | n/a | low | **KEEP** (process) |
| — | Signal-handler `%rbx`/FS/GS scratch slots | **not a bug** at baseline | `cbaed22` fixes a bug introduced by `ed7e010` | n/a | — | DROP |
| — | Runner heap linear scan; `heap_miss_class` | **not a bug** at baseline; measured cost was A's allocator | `816b09c`, `3cd3367`, `0c22c74`, `bdd4d01`, `09d1c28` | n/a | high | DROP |
| — | Read-path locks (`rt_heap.lock`, `pending_lock`, `rt_ranges.lock`), `resume_lock` across wait, doorbell condvar | **not a bug** (uncontended / unreachable) | `09d1c28`, `49d23d4`, `9e5bd41`, `9489eb5` | n/a | — | DROP |
| — | Control-page stride/alignment | **not a bug** (72 × 16 KiB) | `0c9e200`, `9612c65`, `6a4844e`, `633c972`, `95c6eb6` | n/a | — | DROP |
| — | `SCM_RIGHTS` descriptor count; fork fd cleanup loop | **not a bug** (3 everywhere) | `14dff3d`, `872e4fd`, `85c9901`, `99b8daf`, `9043e32`, `f755d3e`, `5bb1dd4` | n/a | — | DROP |
| — | `cc_epoch`, CK epoch alignment | cache-only | `989245e`, `ce5df84`, `5db0303`, `bcbdaa6`, `80b33b6` | n/a | — | DROP |
| — | `recovery_block_at` binary search; island NX pages | **not a bug** (sorted per island under bump allocation) | `f9d094b`, `b454256` (TLSF-only) | n/a | — | DROP |
| — | `invalidations_applied` | **not a bug** (cosmetic) | none | — | low | DROP |
| — | Live per-resolve counter publish | costs ~105 ms per boot | `7bf8fc8` | — | med | DROP |
| — | PS5 SDK `-Werror`/C11, include/dependency fixes | cache-only (baseline has no such sites) | `7c00d8e`, `938692c`, `ccf9b98`, `bacea57`, `b5cfc61`, `81b44b0`, `da48667`, `fcbfdb8`, `2918ee2` | n/a | — | DROP |
| — | `run-probe` knob guard | cache-only (cache knobs) | `444d719`, `0209d7b` | n/a | — | DROP |
| — | Native fatal JIT registry, cache abort reasons | cache-only | `757a14a`, `15a3c76` | — | — | DROP (ELF-base listing `cf34862`/`12fe905` is MAYBE) |
| — | Profiler correctness fixes | fix A-profiler code that baseline lacks | `c082349`, `941145c`, `2d1b71b`, `1011189`, `699061a`, `4b9423a` | — | — | DROP unless #14 is ported |
| — | Cache-off variant, perf-probe migration, doorbell probe, `7d90c18` | cache-only | `009f2e0`, `7775b75`, `4e649ab`, `7d90c18` | — | — | DROP |

---

## KEEP items

### 1. Native thread start stack misaligned (`dbf7d68`)

**Baseline code:** `fc979ca:host/freebsd/runner_trampoline.S:42-46`
```
runner_trampoline_thread_start:
	movq	RUNNER_RUNTIME_INITIAL_CONTEXT(%rdi), %r15
	testq	%r15, %r15
	jz	.Labort
	call	runner_trampoline_thread_main
```

**The bug:**
- The thread is created by raw `thr_new` (`fc979ca:host/freebsd/runner_trampoline.c:3025-3033`).
- FreeBSD's `cpu_set_upcall` enters `start_func` with `rsp ≡ 8 (mod 16)`, the same as after a `call` `[INFERENCE: Prospero keeps the FreeBSD amd64 upcall]`.
- This entry then makes a second `call` without adjusting the stack, so `runner_trampoline_thread_main`, `service_loop`, and everything they call run with `rsp ≡ 0` at function entry. That violates the SysV ABI.
- `runner_trampoline.c` is built `-mno-sse` (`fc979ca:ps5/build-console-stages.sh:147`). The functions it calls in `runner_translator.c`, such as `runner_translator_publish_counts`, `_invalidate` and `_reimage` (all called from `service_loop`), are built with SSE allowed (`:123-128`). So aligned vector spills are possible there `[INFERENCE]`.
- The abort label (`:57-58`) has the same problem.

**Evidence:**
- No baseline crash is recorded.
- A documented the fix as "required for aligned SIMD stores during per-LWP client creation" (`dd4231a`, README hunk).
- A also added a host probe that enters through a misaligned stack and does `vmovaps`: `probes/code_cache/cutover/native_thread_stack.c` in `dbf7d68`.

**Fix:**
- From `dbf7d68`, port only the `runner_trampoline.S` hunk: `andq $-16, %rsp` before `call runner_trampoline_thread_main` and before `call runner_trampoline_abort`.
- Skip the same commit's `runner_translator.c` hunk, which only moves `rt_spin_lock`.
- The hunk context matches the baseline lines 42-60 exactly.

**Risk:** low. Two instructions. `thread_main` never returns through this frame, because it jumps to the guest.

### 2. Double close of the code descriptor when `thr_new` fails (new)

**The bug:**
- `fc979ca:host/freebsd/runner_trampoline.c:3006` stores `thread->code_fd = descriptors[1]`.
- `:3018-3023` closes descriptors 0 and 2 and sets them to -1.
- On `thr_new` failure (`:3034-3043`) it closes `thread->code_fd` but leaves `descriptors[1]` unchanged.
- The caller then closes it a second time (`:3564-3571`):
```
if (thread_result < 0) {
    for (unsigned int descriptor = 0; descriptor < 3; ++descriptor) {
        if (descriptors[descriptor] >= 0)
            (void)runner_trampoline_syscall6(SYS_close, descriptors[descriptor], ...
```
Other runner LWPs are live, so the descriptor number may already be reused by then.

**Evidence:** none at runtime. It needs `thr_new` to fail, which happens under resource exhaustion.

**Fix:** set `descriptors[1] = -1` (or stop closing it in the callee) on the `thr_new` failure path. A and B never fixed this.

**Risk:** low.

### 3. `forward_logs` drops one byte at each 1,023-byte split (new)

**The bug:** `fc979ca:ps5/stages/runtime_stage.c:233,261-279`
```
char bytes[768], line[1024];
if (bytes[i] != '\n' && used != sizeof(line) - 1) { line[used++] = bytes[i]; continue; }
line[used] = '\0';  ... ps5log("RUNTIME %s", line); ... used = 0;   /* bytes[i] is lost */
```

**Evidence:**
- In B's `artifacts/ps5/20261026T000443Z-p4-a41dcf4-diag-warm/04-payload-log.stdout:1974-1975`, the field `"install_neutral_copy_ns"` arrives as `"install_neutr` + `RUNTIME l_copy_ns"`: the `a` is missing.
- This is the "collector splits lines at 1,024 bytes" in `CACHE_REVIEW_PLAN.md:38`, and it is why 5-7 per-image records per run were unparseable.
- `ps5/probes/ps5log.c` (`LINE_BYTES 1024`, line 20) also wraps each line again at about 997 bytes.
- Baseline records are short today (the scout found no line ≥700 chars in `artifacts/ps5/20261026T004116Z-precache-6e876e7-rlt1-busybox`). Item 6 would add long records, so fix this first.

**Fix:** none in A or B (B's `forward_logs` is identical). New change: when the buffer fills, flush it and keep `bytes[i]` as the first byte of the next chunk. Optionally add a continuation marker.

**Risk:** low.

### 4. Poisoned native thread: kill/retire fails instead of proving death (`da6f973` + `e581a0e` + `e05a7ff`)

**Baseline code:**
- `fc979ca:host/freebsd/control_page.c:2978-2984`: `freebsd_control_thread_exit` returns the handshake error as soon as the page is poisoned. It never reaches the `control_peer_dead` loop at `:2998-3019`.
- `fc979ca:host/freebsd/worker.c:8104-8106` and `:8119-8121`: `guest_worker_kill_locked` returns on a failed `freebsd_control_pause` or `control_wait_event` even when `state == POISONED`.
- `:8130-8131` then returns `-EIO` for any state other than BUSY.
- `:8188-8191`: `guest_worker_retire` aborts on a `guest_worker_kill` error before it reaches the `EVFILT_PROC` exit proof at `:8199`.

**Evidence:**
- Found in A runs where a worker was poisoned during installer callbacks and the warm run hit `EXIT 124 hard_watchdog` (`SPEED_HISTORY.md:1034`; the profile ELF was built at `1efb32c-da6f973`, `:1017`).
- The trigger was cache-era. The baseline has the same paths for any native poison (BAD_REQUEST, NATIVE_FAILURE).

**Fix:**
- `da6f973`:
  - `control_page.c`: on poison, poll `control_peer_dead` for up to 10 s.
  - `worker.c`: tolerate a poisoned state in kill and retire through `worker_control_thread_exit`.
- `e581a0e` restores a closing `}` that `da6f973` dropped. **Port both together.**
- `e05a7ff`: `guest_worker_retire` no longer returns on a kill error and lets the process-exit watch decide.
- Hunk context matches the baseline: `control_page.c:2928-2930` (`result = control_owned(channel);`) and `worker.c:8102-8131`, `8188-8193`.

**Risk:** med. It touches teardown; review the brace fix carefully.

**Recommendation:** KEEP. Run a host test that poisons a thread page, then kills it.

### 5. Stamp-guarded LKL runtime reuse (`afe1491`, `a004800`)

**Baseline:** `fc979ca:ps5/build-console-stages.sh:12` always runs `build-lkl-runtime.sh`, which deletes and re-archives the ~444 MB `liblkl.a`.

**Fix:**
- `a004800` adds `ps5/lkl-runtime-stamp.sh` (29 lines) and a 3-line change to `build-lkl-runtime.sh`.
- In `build-console-stages.sh`, take only the reuse block. Drop the `PS5_CODE_CACHE*` lines.
- B builds logged `PS5_LKL_RUNTIME_REUSED`. The saving was never timed.

**Risk:** the reuse path skips `prepare-census.sh`, including pin and patch verification. Call it before the stamp check, because the revert itself reset `vendor/lkl`.

### 6. Translation counters: reader plus publish-before-reimage (`92c5f0b`/`d4d5404` generic subset, `fa1b92e`)

**Baseline:**
- `fc979ca:host/freebsd/control_page.h:227-229` says the counters are "read by the supervisor at retire". Nothing reads `page->translation.counters`.
- `runner_translator.c:1381` writes them.
- `worker.c:2436` prints only scalars.
- The REIMAGE path calls `runner_translator_reimage()` without publishing first (`fc979ca:host/freebsd/runner_trampoline.c:3497-3500`), so each pre-exec image's counts are lost. BusyBox does 10 execs.

**Evidence:** `CACHE_REVIEW_PLAN.md:55`: no `fc979ca`-or-later run has translation counters. The plan needs a cache-off `translation_wall_ns`.

**Fix:**
- `fa1b92e` adds one `runner_translator_publish_counts(page, owner->slot)` before the reimage.
- From `92c5f0b`, keep the `guest_worker_translation_image` record (phase exec/reimage/exit, pid, blocks/discoveries, `translation_wall_ns`, `decode_emit_wall_ns`). Drop every cache field and keep each record under ~900 bytes (see item 3).

**Do not port** `7bf8fc8` (per-resolve publish). The A profile measured `runner_translator_publish_counts` at 27,501 calls / 104.9 ms per cold boot (`SPEED_HISTORY.md:1540`).

---

## MAYBE items

### 7. Claim wake on PARKED→BUSY (`5d6d11d`)

**Baseline:** `fc979ca:host/freebsd/control_page.c:997-1007` does a CAS from PARKED to BUSY, then `control_wake(page)`, which is `UMTX_OP_WAKE` (`:545`).

**Why the wake looks redundant:**
- The runner sleeps until `REPLY_READY` (`runner_trampoline.c:3325-3359`), so this wake only makes it re-sleep.
- Supervisor waiters accept PARKED or BUSY (`:936-937`, `:953-954`), and the runner's park already woke them.

**Evidence:**
- A replaced the call with a comment and added a host test (A's `freebsd_control_claim`; the same code is in baseline `freebsd_control_wait_event`).
- Cost is unmeasured on the baseline. One wake measured 12-13 µs on PS5 (`CACHE_REVIEW_PLAN.md:78`), and the runner also pays a spurious context switch. This happens once per event.

**Next step:** do an A/B run with the baseline `supervisor_umtx_wakes`/`runner_umtx_waits` switch-profile counters before porting.

### 8. Fatal-signal recorder for raw signal entry

**Baseline:** `fc979ca:host/freebsd/runner_trampoline.S:113-163`. An unmatched alt-stack slot, a missing owner or context, a context/runtime mismatch, or a failed `sysarch` FS/GS all go to `.Lsignal_abort` and `SYS_exit(127)` with nothing recorded. The asm `.Labort` (`:57-58`) calls `runner_trampoline_abort()`, which records site 0 (`runner_trampoline.c:2098-2101`). Site 0 looks the same as "no failure".

**The `%rbx`/FS/GS scratch candidate is not a baseline bug:**
- The baseline pushes six registers (`%rbx` at `rbp-40`), then `subq $24`. That leaves `[rbp-64, rbp-40)` free, and FS/GS sit at `-48`/`-56`, inside it.
- `ed7e010` moved them to `-80`/`-88`, below `rsp`. `cbaed22` fixed only that regression.

**Evidence:** in every B failure where a native worker exited with status 0 (`SPEED_HISTORY.md:1663-1697`), the recorder stayed at `reason 0`. It never diagnosed a failure.

**Port form, if wanted:** `bf8229e`'s, which leaves the baseline fast path byte-for-byte unchanged and records only after `.Lsignal_abort`. It needs a `struct runner_fatal_signal_record` in the control page (layout/version bump), registration in `capture_native_bases`, and the supervisor print from `81e7a4f`'s `trace_runner_fatal_signal`. Add a distinct nonzero abort site for the asm path (the `1957c49` idea).

### 9. Fork child poisons the parent's control page

**Baseline:** `fc979ca:host/freebsd/runner_trampoline.c:3082-3139`. Before the child remaps its own control page at `:3134`, `runner_trampoline_abort()` can fire at `:3084`, `3119`, `3124`, `3130` or `3139`.
- `abort_site` (`:2066-2095`) writes `native_failure_*`, sets `poison` and `state=POISONED`, and wakes `runner_trampoline_control`.
- At that point the control page is still the parent's inherited `MAP_SHARED` page.
- Result: the parent is poisoned and the child's failure is blamed on the parent.

Unobserved. Neither A nor B fixed it.

### 10. Fork-child exit status from `NOTE_EXIT` data

**Baseline:**
- `fc979ca:host/freebsd/worker.c:6085-6097` stores `process_exit_ready`'s kqueue `event.data` (`:1918-1923`) as `native_exit_status`.
- The zygote branch a few lines up (`:6074-6079`) says "NOTE_EXIT is readiness, not a wait-format status ... on Prospero" and reaps instead.
- With the parent terminal, `reap_detached_child` passes that value straight through (`:5713-5714`). With the parent live, a mismatch becomes `-EIO` (`:5797`).

**Risk:** if Prospero's `kn_data` is 0, a fork child killed natively after its parent's exit is reported as guest exit 0 `[INFERENCE]`.

**Next step:** write a PS5 probe of the `NOTE_EXIT` data first. No commit in either range touches `process_exit_ready` (checked with `git log -S`).

**Not a baseline issue:** the observed "native exit status 0" failures were all **PID1 root workers in B builds** (`1957c49`, `989245e`, `bf8229e` ON/OFF; `SPEED_HISTORY.md:1663-1697`). Their status came from the zygote `wait4`, which cannot invent a 0 (`runner_zygote.c:774-790`). They stopped once the B TLSF/cache fixes landed (`cdec460` passed). The root cause was never diagnosed.

### 11-12. Runner heap growth

**Item 11, leak:** `fc979ca:host/freebsd/runner_translator.c:446-450` returns on `rt_range_add` failure after the `MAP_FIXED|MAP_EXCL` map at `:434`. It neither unmaps nor releases the region. `rt_reserve` releases in the same situation.

**Item 12, not single-flight:**
- `rt_heap_exhausted` (`:409-412`) reads `wanted` without the lock.
- Two LWPs can both grow; the second overwrites `cursor`/`limit` (`:455-456`), abandoning a whole region and one of the 16 heap-chunk ranges.
- A's `b7ae7dc` added a `growth_lock`, but on A's restructured `rt_process`, so it can't be cherry-picked.

Both are unobserved.

### 13-17. Tools

- **13 Watchdog snapshot** (`23ecde7`, `cf5abbb`): the baseline watchdog prints only the native tree census (`fc979ca:ps5/stages/runtime_stage.c:345`). A's snapshot produced owner/age/scan-lock lines on a cache-era hang (`5bfb274` section). It needs adapting across 7 files, and it must stay non-blocking.
- **14 Profilers:**
  - What exists: the function ledger (`3cad0de` wire, `477aa5d`) and the line profiler (`50cfddf` macros and line bank). The renderer `scripts/summarize-line-profile.py` exists only in git history.
  - Generic mechanism, but every drilled site was cache or A-heap code. Its headline 4.2 s finding was A's `rt_heap_block` scan (`SPEED_HISTORY.md:1488`, `runner_translator.c#L413` at that commit), not baseline code.
  - If ported, include `bacea57`, `b5cfc61`, `4b9423a`, `c082349`, `941145c`, `2d1b71b`, `1011189`, `699061a` with them.
- **15** `0992098`: build the existing `probes/freebsd_code_island.c` for the PS5. It passed there (`artifacts/ps5/20261025T104123Z-code-island`).
- **16** `fc979ca:ps5/prepare-census.sh:28-32` hashes all of `sources.lock.json`.
- **17** Collisions:
  - `fc979ca:ps5/run-probe.py:56-58` names its artifact directory with second resolution and `exist_ok=False`, before the `try`.
  - The payload-folder collisions (`SPEED_HISTORY.md` §`1cfab4b`) come from `ps5/console.py:93-103` refusing an unowned folder. That is fail-closed by design, so only the naming should change.

### 18. Process: frozen paired receipts

Keep the receipt template. It is documentation only:
- frozen committed SHA;
- immutable ELF with its SHA-256;
- `timeout 175s flock ~/.ps5-console.lock`;
- free collector port;
- pre/post `ps`;
- exactly one run, linked manifest and complete stdout;
- warm only after a full cold PASS.

Note that SPEED_HISTORY itself says this is "a history of observed builds, not a controlled bisect" (`SPEED_HISTORY.md:71`, `:887`). No real bisect tool exists to salvage.

---

## DROP: evidence in brief

- **Heap scan:**
  - The baseline `rt_free` is an O(1) push (`runner_translator.c:363-371`). `large_free` is scanned only for blocks over 512 KiB (`:35`, `:325-333`).
  - The measured 4.2 s / 2.0 s of scanning was A's own allocator (`SPEED_HISTORY.md:1488`).
  - `816b09c` grew the heap to 1.74 GiB and ran out of memory (ENOMEM) (`SPEED_HISTORY.md:1488-1496`, `be70857`). `bdd4d01` repaired that A regression.
  - `heap_miss_class`/`heap_wanted` don't exist at the baseline. Baseline `wanted` is cleared once per growth (`:458`).
- **Locks:**
  - The baseline resolve takes about four uncontended spinlocks.
  - The doorbell drops `process->lock` before waiting (`src/lkl/worker_process.c:3196-3198`).
  - `resume_lock` is held across the 100 ms wait only when `direct_control` is set, and it is hard-wired false (`worker_process.c:3464`). Production waits are 0-1 ms.
  - **Precondition to record:** before `direct_control` is ever enabled, fix that hold.
- **Control page stride:** `fc979ca:host/freebsd/control_page.h:28-40` gives 131,072 + 16 × 65,536 = 1,179,648 B, which is 72 granules. The reservations are `_Alignas(16 KiB)`. The misaligned stride came from B's mailbox.
- **Descriptors:** both directions use 3 descriptors (`control_page.c:2129,2141`; `runner_trampoline.c:2784,2800`). The fork cleanup loop matches the 3-entry array (`:3524-3546`). Every descriptor-count commit repairs B's 4th "bell" descriptor.
- **`recovery_block_at`** (`translation_worker.c:5252-5276`):
  - Binary search per island over `recovery_blocks`. Under bump allocation they are appended in cursor order (`:3944`, `:4706`).
  - The cursor moves backward only in `flush_code_storage`, which clears `recovery_count` (`:6201-6204`).
  - Sealed pages are `PROT_READ` and the cursor skips past them (`:6905`, `:6917-6918`).
  - `f9d094b` and `b454256` fix TLSF-only disorder.
- **`invalidations_applied`** (`runner_translator.c:1257`): counted before the `result` check. It is a diagnostic-only field, and a failure poisons the worker anyway. Cosmetic.
- **`-Werror`/C11/build-dependency fixes:** each repairs code added by A or B. The baseline profile objects already use `-MD`/`-MMD` depfiles (`Makefile:329,355,486`).

## Suggested port order
1. Items 1, 2 and 3: small, independent, low risk.
2. Item 4: one squashed change, with a host poison/kill test.
3. Items 5 and 6: tooling, so the cache-off `translation_wall_ns` baseline can be measured.
4. MAYBEs only with a measurement or a probe in hand: item 7 (wake counters) and item 10 (`NOTE_EXIT` probe).
