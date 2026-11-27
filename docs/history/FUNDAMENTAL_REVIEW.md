# Fundamental review: why stock Ubuntu (and everything else) is slow on the PS5

Branch `ps5-launch` at `a3a24f6`. This is a read-only review: nothing was built
or run, and no console or Slot H was used. Line numbers are from this tree.
Abbreviations: W = `host/freebsd/worker.c`, WP = `src/lkl/worker_process.c`,
DS = `host/freebsd/translation_dispatch.S`, TE = `host/freebsd/translation_emit.c`,
RT = `host/freebsd/runner_trampoline.c`. Anything not observed directly in code
or artifacts is marked [INFERENCE].

## Headline: MIXED is serviced by a supervisor round trip on every access, and nothing requires it

**The fundamental mistake.** A "MIXED" 16 KiB block is one whose four Linux
4 KiB PTEs are not one uniform, contiguous, fully present quartet. Every guest
memory instruction that touches such a block traps to the supervisor
(SHARED_PRE). The supervisor pins the page in LKL, maps a private anonymous
scratch copy of the block, copies the operand bytes in, and resumes for exactly
one instruction. A second trap (SHARED_POST) then copies the stores back, and
the block is unmapped again. The next access to the same block, even the same
byte, repeats all of this.

The model treats "MIXED" as "slow forever". It is merely "not expressible as
one native 16 KiB PTE". Nearly all MIXED blocks are ordinary present RW
memory next to a 4 KiB hole. The translator already software-checks *every*
guest memory operand in the dispatcher before native execution. MIXED could be
resolved there, natively, at the cost of a table lookup. The round trip is only
needed when Linux would actually fault.

### Evidence

**1. Every MIXED access re-takes SHARED_PRE; it is never promoted.**
- The whole user domain is guarded in external-user mode:
  `translation_shared_ranges` returns `[0, 0x800000000000)` (W:9265-9275).
- The resident allow-list contains only DIRECT blocks (W:10803-10817).
- MIXED is natively `RESERVE`, i.e. `PROT_NONE` (`host/freebsd/projection_model.h:168-177`).
- At PRE, the scratch path authorizes only the exact operand span (W:16290-16330).
  At POST, the persistent list is republished without it (W:16509-16516).
- The pin maps only the touched 4 KiB pages (`0141` pin). Anonymous quartets are
  allocated only when all four PTEs are none *and* the VMA covers the whole
  aligned block (`patches/lkl/0143-ext-user-anon-quartets.patch`:
  `vma->vm_start > addr || vma->vm_end - addr < size → return 0`).
- So partial and edge blocks stay MIXED permanently.

**2. One pair is roughly 12–13 control publications, two owner claims and
three native mmap/mprotect calls.** Traced end to end:
- COPY_OUT ×2 to read context and memory record at PRE, and again at POST. On
  PS5 a code re-read goes through the transport even though the local mirror
  already has the bytes (`translation_worker.c:1394-1400`).
- The instruction is decoded twice (W:15800, W:16420).
- PROJECTION SCRATCH, then PROTECT, then RESERVE (W:16314-16380, W:16468-16478).
- COPY_IN of operand bytes, plus three slots of resident publication
  (W:16485 → `translation_worker.c:5560-5611`).
- COPY_OUT of the store bytes, `pread`/`pwrite` of the backing, and two RESUMEs.
- Measured for `snapd-env-generator` (`artifacts/ps5/20261021T231612Z-ubuntu-init/04-payload-log.stdout`,
  `control_request_ops`, worker 2137): 192,879 requests for 10,665 POSTs,
  i.e. **18.1 per pair** (COPY_IN 8.7, COPY_OUT 4.3, PROJECTION 3.0, RESUME 2.0).
- Every other thread of the mm is stopped for the whole window,
  including both owner-sweep waits (`projection_scratch_claim`, W:16166-16221).

**3. Volume: the cost is in ordinary memory, not exotic cases.** Same artifact,
`process_cost` records:

| Process | Guard pairs | Syscalls | Guard service (owner) | Waiting for owner | Native |
|---|---:|---:|---:|---:|---:|
| PID1 systemd (whole run) | 523,533 | 1,812 | 71.95 s | 49.83 s | 7.99 s |
| PID40 cloud-init-generator | 17,082 | 68 | 5.02 s | **83.17 s** | 1.33 s |
| PIDs 40–52, 13 generators | 134,100 | — | 45.4 s total | — | — |

That is 289 pairs per syscall in PID1 and 251 in PID40.

**4. Block classes, measured pre-pin by `classify_guard_block` (WP:1590-1637).**

| Class | PID1 | 13 generators |
|---|---:|---:|
| Partly outside any VMA (hole) | 353,826 (68%) | 69,370 (52%) |
| Absent PTE in a neighbouring VMA | 91,558 (17%) | 35,331 (26%) |
| Absent PTE in the same VMA | 48,264 (9%) | 24,702 (18%) |
| Permission split | 17,764 (3%) | ~1% |
| Noncontiguous | 12,082 (2%) | ~3% |
| DIRECT-eligible | 298 | ~0.5% |

Earlier H4 census: 98% of touched PID1 guard blocks are partial-presence
(`PROFILING_RESULTS.md:288`).

**5. Mechanism for the dominant hole class.**
- Patch 0145 aligns the *start* of every non-fixed mmap to 16 KiB
  (`0145-ext-user-virtual-layout-16k.patch`, `mm/mmap.c` hunks). It does not
  pad the length, and must not: Linux semantics are exact.
- The stock getty generator strace
  (`artifacts/ps5/20261021T233900Z-ubuntu8/local-stock-kernel-getty-generator.strace`)
  shows ld.so making six 8 KiB anonymous maps (lines 6, 29, 52, 75, 93, 102). It
  then makes a **12 KiB TLS/TCB map**, line 103, with `ARCH_SET_FS 0x…220940`
  (line 104).
- With an aligned start, the TCB's block has a permanently unmapped fourth
  slot. Every `%fs:0x28` stack-protector canary read is therefore a guard pair:
  Ubuntu compiles with `-fstack-protector-strong`, so that is two per protected
  function. The same applies to every TLS variable and every touch of an rtld
  link map.
- This is [INFERENCE] until a run records the new `guard_roles`/hot-block
  fields (added in `e850284`, never run on the console). The mechanism and the
  class counts agree.

**6. The cost relative to DIRECT is about 590×.**
- Slot H K16 `mixed_load` loop: 2.857 ms MIXED vs 4.862 µs K4 DIRECT
  (`PROFILING_RESULTS.md`, "Mixed-load loop means"; `artifacts/profile/20261021T192053Z-continued/reference-core-summaries.json`).

**7. Reference: the same boot on FreeBSD with 4 KiB pages, where nothing is MIXED.**
- FreeBSD 4 KiB residency is whole VMAs, not 16 KiB blocks (W:10818-10828).
- perf-next PID1 run `~/lkl-freebsd-perf-next/artifacts/ubuntu-pid1-acceptance/20261018T003342713025Z/run-1/guest-runtime.log`:
  - systemd banner at **1.25 s**;
  - all generators done, "Queued start job", at **6.94 s**;
  - multi-user / "Startup finished" at 52.6 s.
- The qualified two-boot acceptance `~/lkl-integrate/artifacts/ubuntu-pid1-acceptance/20261019T114019821720Z`
  had `PID1_SSH_SERVICE_ACTIVE_USEC=304690493` and a `/bin/true` mean of
  94.8 ms. That run includes DHCP/online waits.
- PS5: banner at about 122 s (`agent://PS5Ubuntu5`, `linux_systemd_banner_seconds` 122.34).
  The generator window is still running after more than 90 s.
- The ratio is roughly 100× on the banner and more than 15× on the
  generator window.

### Is the per-access round trip a rule? No. It accreted.

| Source | Text | Class | Forbids native MIXED? |
|---|---|---|---|
| `AGENTS.md:13-21` (Non-negotiable invariants) | Silent on MIXED, SHARED_PRE, scratch and permission widening. `:17` requires lazy fault-driven installs and synchronous per-mm revocation. | invariant | **No.** Aliases installed on fault and revoked under the existing per-mm stop satisfy it. |
| `IMPLEMENTATION_PLAN.md:131-134` | "must not be made direct by exposing absent neighbors, taking a permission union, recognizing an ELF layout, or requiring an order-2 allocation" | design rule | **No.** It restricts making a block *DIRECT*. The native-MIXED path keeps the guest-VA reservation `PROT_NONE`. |
| `IMPLEMENTATION_PLAN.md:138-150` | "Translated memory guards are the correctness path for MIXED … temporary worker-local 16 KiB scratch mapping … SHARED_POST … The host never interprets or performs guest CALL, JMP, RET, load, store, or atomic semantics." | design description and gate | **Partly.** It describes the chosen mechanism. Its prohibition is host emulation, which the alias path does not do: the CPU executes the instruction. It needs amending. |
| `PS5_PLAN.md:121-130` (the original P3 design) | "Translated memory operands consult that mirror before native access. A slow operand validates every byte against the four guest slots and then addresses the canonical backing through a private 16 KiB alias of the aligned physical block." | plan | **No. It prescribes exactly the native design.** It was never implemented in launch. |
| `PERFORMANCE_PLAN.md:1064` (P5.M) | "MIXED by adaptive lowering: retranslate the faulting block with a mirror-checked slow path" | plan | **No.** It endorses the native design. |
| `PROFILING_PLAN.md:27` | "MIXED blocks are handled only by guards plus SHARED_PRE/SHARED_POST" | **profiling-campaign scope rule** | **Yes, literally.** It is the *only* explicit prohibition. It was introduced with the profiling lane (`1e49e8c`), then echoed into `PROFILING_RESULTS.md:143,222,286` and the status JSON `scope` (`artifacts/ps5/ubuntu-pid1-stage-status.json:464`). That scope itself allows a "projection-transport redesign" *with measured evidence*. |
| `INTEGRATION_16K.md:53-54` | "Missing PTEs, holes, permission splits … take the existing SHARED_PRE/Linux pin/projection path" | lane | Partly. It is the Step 7f lazy-PTE contract (`c5c1b6a`), which widened guards to the whole domain. |

**History** (reflogs; see `agent://FundamentalReview.RulesArchaeology` for the
commit chain). The bringup MIXED path was fault-and-emulate, at about 1.66 ms
per access (`PERFORMANCE_PLAN.md:1064`). Fork children cannot take native
signals (`ps5/README.md:1059-1062`), so `27c7de1`/`0e1c1b6` replaced signal
retirement with explicit SHARED_PRE/POST events. The bringup **scratch
transaction was carried over as the payload**. The `ad26bdb` permission-union
WIP produced the "no exposure / no union / no ELF heuristic" rule. Then the
profiling brief froze "guards plus SHARED_PRE/POST only" as a scope rule. No
one re-derived whether a per-access supervisor round trip was needed.

"Never expose absent neighbours" and "per-access SHARED_PRE" are lane rules. The
real invariants are that Linux semantics are exact, installs are lazy,
revocation is synchronous per mm, nothing emulates guest instructions, there
are no native signals, and there are no PS5 kernel writes. The native-MIXED
design keeps all of them.

### Minimal cutover design (native MIXED, round trip only on a genuine Linux fault)

The existing precedents in this codebase:
- guest-GS operand rewriting (`copy_guest_gs_instruction`, TE:617-680;
  `append_rewritten_memory_instruction`, TE:461-518);
- far-RIP lowering (TE:690-731);
- the dispatcher already computing each operand's exact linear address,
  including FS/GS/RIP/index and address size, in `%r11` (DS:262-333);
- RW/RX code aliases of one object (RT:1292-1362).

The cutover:
1. **A block-indexed descriptor table** replaces the linear resident list
   (DS:684-705 scans up to 1006 ranges per memory instruction; the cap is W:75-77,
   silently truncated at W:10763).
   - Key it by `VA>>14`, as a two-level table or a hash.
   - The entry is `{state, per-subpage valid/R/W, per-subpage delta}`.
   - A DIRECT block has delta 0 for all four slots.
   - A MIXED block has, per present subpage,
     `delta = alias_window(phys & ~0x3fff) + (phys & 0x3fff) − subpage_va`.
   - It is published to every member inside the existing projection barrier
     (W:13900-14110), behind the existing generation.
   - DIRECT and MIXED then pay the same lookup: "MIXED no slower than DIRECT".
2. **An alias arena** in the runner-private protected range. Guest-named
   accesses to it already fault through `.Lprotected_memory` (DS:596-615).
   - Map one 16 KiB `MAP_SHARED` window of `RUNNER_BACKING_FD` per distinct
     physical granule referenced by a present MIXED subpage.
   - Make it RW only if some writable slot of this mm references the granule,
     otherwise R.
   - The PROJECTION op needs a new internal-address kind;
     `runner_projection_shape_valid` currently requires user addresses
     (`control_page.h:211-247`).
3. **Dispatcher.**
   - Check every byte of every operand against the slot bits.
   - Require one common delta per operand, otherwise take the slow path.
   - Store `linear + delta` in a context slot and jump to the record's new
     `redirect_pc`.
   - CALL/RET/indirect-target accesses are already performed by the dispatcher
     on `%r11` (DS:876-931): add the delta there.
4. **Emitter.** Beside the unchanged copy, emit a redirect copy:
   - save a free GPR; `mov %gs:REDIRECT_ADDRn → reg`;
   - the original opcode with a `[reg]` ModRM, with `0x64/0x65/0x67` stripped,
     reusing `append_rewritten_memory_instruction`;
   - restore the GPR;
   - record new PRE/POST PC classes for pause and fault recovery, as the GS path does (TE:604-614, 670-679).
   - String ops get per-chunk deltas on RSI/RDI. REP chunks are already bounded
     at 4 KiB edges (DS:400-424).
   - Instructions that cannot be redirected (no free GPR, VSIB, a mismatched
     cross-subpage delta, implicit-RSP PUSH/POP until an RSP-adjust variant
     exists) keep the existing SHARED_PRE/POST path.
5. **Slow path = Linux fault.**
   - Applies to an absent subpage inside a VMA, a hole, or a permission
     violation.
   - It goes through the existing `ext_defer_shared_fault` → `handle_mm_fault`
     → projection-update path (WP:2906-2908). The descriptor is republished, and
     the retry runs natively.
   - Holes and true violations get exact Linux SIGSEGV, as now.
6. **Revocation.** Unmap, COW or downgrade:
   - stop the members (`shared_stop_for_revoke`);
   - clear descriptors (as `shared_clear_residents`, W:10951-10976);
   - RESERVE or unmap stale alias windows in the same native batch, before the
     frame can be freed (the mmu-notifier → `lkl_ext_user_flush_mm` ordering,
     `0100`/`0171`);
   - republish.

**Correctness risks.**
- **(a) Neighbour frames.** A 16 KiB alias of a granule exposes three other
  LKL frames to the worker. The software check and the protected range prevent
  guest access, but a translator bug or speculation could leak them.
  - Mitigation, an allocation fix within the rules: allocate VMA-edge anonymous
    pages as slot `(va>>12)&3` of an order-2 run owned by the mm. The padding
    frames are zeroed and never mapped at the guest VA, so aliases only ever
    cover the mm's own frames.
  - This is the policy question the user must decide explicitly.
- **(b) Lifetime.** No stale delta may survive a revocation. Deferred members
  (`projection_invalidation_pending`, W:13935-13950) must also drop
  descriptors.
- **(c) Fault reporting.** A fault inside a redirect sequence must be reported
  at the guest VA, not the alias address (CPU_FAULT path, W:6127-6160).
- **(d) Dirty and writenotify.** Alias W must equal the PTE W exactly, as for
  DIRECT. The pin's `set_page_dirty_lock` no longer runs on the fast path.
- **(e) Atomics.** This is an improvement: the alias is the same `MAP_SHARED`
  backing as every other mm's mapping and LKL's own copy, so `LOCK` RMW is
  coherent. Today's scratch path is **not** atomic across mms: it `pread`s at
  PRE and `pwrite`s the whole write span at POST (W:16352, W:16446-16466). A
  cross-mm shared futex word in a MIXED block can lose updates [INFERENCE,
  latent bug].

**Estimated impact** [INFERENCE]:
- The hole, absent-other, permission-split and noncontiguous classes become
  native after at most one Linux fault per subpage: 90% of PID1 pairs and 82%
  of generator pairs.
- The absent-same class becomes one fault per page instead of one pair per
  access.
- Expect guard events to fall by more than 95%, and owner guard service to fall
  from about 130 s per run (sum of `guard_ns`) to a few seconds.
- With the owner idle, the sweep wait (below) mostly disappears too.
- The generator window should drop from more than 90 s to the order of the
  FreeBSD 6–15 s. The banner should drop from 120 s to tens of seconds.

**Cheapest decisive checks:**
- **Code proof.** It is complete: W:9265-9275, W:16290-16330, W:16509-16516,
  and `0143` eligibility.
- **Run, at most 180 s.** Run the standalone `snapd-env-generator` profile stage
  (5.15 s; 33 calls, 10,007 pairs, `PROFILING_RESULTS.md` umtx table) with
  `LKL_PROCESS_COST=1`, on the `e850284` build that emits `guard_roles` and hot
  blocks. A top hot block within 64 KiB of `fs_base` (role 0), carrying most
  pairs, confirms the TCB-hole mechanism.
- **Prototype acceptance.** K16 `mixed_load` within 2× of K16 DIRECT, and
  generator-stage pairs dropping to faults only.

## Second fundamental mistake: one owner thread sweeps every process serially

**Mechanism.**
- `process->direct_control = false;` is hard-coded for external-user mode,
  with the comment "The perf-dispatch lane enables per-process direct dispatch
  here" (WP:3352-3354). Commit history: it was `!runtime->ext_user && …` before,
  so external-user mode never had per-process dispatch. No lane ever enabled it.
- `driver_can_own_event` (WP:2239-2245) therefore never runs.
- All SHARED_PRE/POST and syscall-entry events are claimed by the runtime loop
  (WP:5394-5530). For each running process it calls
  `guest_worker_wait(worker, &event, 1)` (WP:5479), which blocks on *that one
  process's* page for up to 1–10 ms slices (W:5575-5590). It then services the
  event inline (`handle_event`, WP:5501) and moves on to the next process.
- The runner's umtx WAKE goes to its own page (RT:3277-3297). Nobody waits there
  unless the owner happens to be polling that process. So a published event
  waits for the sweep to come round, twice per pair (PRE and POST).
- This was already diagnosed for FreeBSD (`PERFORMANCE_PLAN.md:73-77`,
  T1 at `:688`). On PS5 it multiplies the MIXED cost by the number of
  concurrently running processes.

**Evidence.**
- PID40 lived 89.95 s, from fork at 136.64 s to exit at 226.60 s.
  `publish_owner_ns` was **83.17 s (92.5%)**, guard service 5.02 s, native
  1.33 s.
- `publish_owner_ns` for the 13 generators grows with their position in the
  sweep, from 29.7 s to 83.2 s.
- The owner was 100% busy during the window, and `owner_idle_ns` was 162.8 s
  of the 390.5 s run (`process_cost_runtime`).

**The LKL CPU.** It is not held across the whole pair. It is re-acquired about
8–10 times per pair: bind and unbind ×2, `set_xstate`, pin, flush, unpin, two
fetches. It *is* held across native round trips inside `flush_projection` →
`guest_worker_vm_project` (W:13979-13989). Every LKL-touching step is
single-flight behind syscalls running on the `kernel_driver` threads.

**Fix class (within the rules).** Do T1/T1′:
- per-process event-driven drivers that own SHARED and ENTRY events, or a
  single doorbell (kqueue/umtx on one word) that the owner blocks on;
- delete the round-robin `guest_worker_wait(…,1)`;
- keep LKL work single-CPU, but take native round trips (COPY, PROJECTION,
  RESUME) out of the owner's serial path.

**Estimated impact.** Alone, it is bounded by owner service time: about 130 s
of guard service still serializes. That is about 2–5× on the generator window
[INFERENCE]. Together with the headline fix, it removes most of the remaining
latency.

**Cheapest decisive check.** It is already decided by the artifact above
(92.5% waiting). The code proof is WP:3354 plus WP:5479.

## Ranked root-cause candidates

| # | Candidate | Expected impact | Evidence | Decisive check (≤180 s or code proof) | Fix class |
|---|---|---|---|---|---|
| 1 | **Per-access supervisor round trip for MIXED** (headline) | Largest: removes about 95% of guard pairs; 10–50× on generator and banner [INFERENCE] | See above. 523k pairs in PID1; 18 requests per pair; 590× vs DIRECT | Code proof; standalone generator stage with `guard_roles` | Native MIXED via descriptor plus alias. Needs explicit amendment of `PROFILING_PLAN.md:27`, `IMPLEMENTATION_PLAN.md:138-150` and `INTEGRATION_16K.md:53-54`. Compatible with AGENTS invariants |
| 2 | **Serial single-owner sweep** | 2–5× alone; multiplicative with #1 | PID40 92.5% waiting; WP:3354, WP:5479 | Artifact already decisive | T1/T1′ doorbell or per-process drivers |
| 3 | **Layout leaves sub-16 KiB anonymous maps in permanent hole blocks** (TCB 12 KiB, rtld 8 KiB) | Explains 52–68% of pairs. Can be fixed only partly by layout without breaking exact VMA lengths | strace lines 6-104; 0145 start alignment; 0143 eligibility | Same generator run (role 0 / hole) | Allocation: own-quartet edge pages (helps #1 safety). Layout: pack small anonymous maps adjacently so Linux `vma_merge` removes interior holes [INFERENCE: partial]. A partial fix only under the current rules |
| 4 | **Per-pair inefficiency.** Two decodes, two COPY_OUTs per event even with the PS5 private code mirror, three mmap/mprotect for scratch, republish of residents, the peer stop held across both owner waits | 2–3× per pair if #1 is not done | Pair trace (W:15800/16420, `translation_worker.c:1394-1400`, W:16166-16221, W:16509-16516) | Ledger `request_ops` per stop kind on the standalone generator | Batch into one PRE and one POST publication; reuse the decode; skip the host transfer when `private_code_copy`. Within the current rules |
| 5 | **Every memory instruction enters the dispatcher twice, with a linear resident scan** of up to 1006 entries. The cap silently drops DIRECT blocks into SHARED_PRE | Next floor after #1/#2 (native PID1 7.99 s) | TE:1673-1676; DS:684-705; W:10763 | Code proof; K16 `mixed_load` vs K4 | Block-indexed table (shared with #1); inline fast check without a dispatcher exit for DIRECT |
| 6 | **Diagnostics in normal builds** | Not a current cause | The normal stage config is empty (`ps5/stages/runtime_stage.c:333-363`). The census is now opt-in (`e850284`). Profile builds add 5 `lkl_ext_user_page_state` LKL calls per guarded block (WP:1600-1608), which inflates `guard_ns` in profile captures | Code proof | Keep profiling off in acceptance runs |
| 7 | **Waits and timers** | Structural, not a missing wake | The runner never spins (RT:2786-2796), so every round trip costs a sleep and a wake. The owner uses fixed 1 ms / 10 ms slices and a 1000 ms idle wait (WP:5627). No HZ or `sched_yield` defect was found in this review | Code proof | Folded into #2 |

## The one or two fundamental mistakes, plainly

1. **MIXED was made a per-access supervisor transaction.** Each access costs
   about 18 control requests, two pins, a scratch mmap and a copy-back, instead
   of a natively resolved, checked memory access. In practice, MIXED means
   "present memory next to a 4 KiB hole", and stock glibc puts its TLS canary in
   exactly such a block. This is a carried-over bringup mechanism frozen by a
   profiling-lane scope rule. It is not an invariant, and the original
   `PS5_PLAN.md:126-130` design specified the native alternative.
2. **All of those transactions, for every process, are serviced by one thread
   that polls processes one at a time** (`direct_control = false`, WP:3354), so
   N concurrent processes queue behind each other twice per access.

## Within the strict current rules

The current rules are "guards plus SHARED_PRE/POST only". Under them, fixes #2,
#3 (partly) and #4 are available. Even a 3× cheaper pair (about 0.1 ms) leaves
about 700k pairs × 0.1 ms ≈ 70 s of serialized work per boot, close to the
stock 90 s generator alarm. Real headroom needs the user to authorize the
native-MIXED path, and that path is compatible with every `AGENTS.md`
invariant.
