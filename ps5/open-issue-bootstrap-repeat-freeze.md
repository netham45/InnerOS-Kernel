# Open issue: loader bootstrap silence and remote connectivity loss (2026-11-20/21)

Status: ROOT CAUSE FOUND (2026-11-21, Ps5Core; fix built, NOT yet console-proven: closes when N loader processes per boot run clean with `PHASE3_SYNC_PMAP`). Workaround until then: ONE resident loader process per boot (session loop `--more`/`--continue-session`, patch 80).

## ROOT CAUSE (disassembly-proven + loader-source-proven; the console symptom is the matching evidence)

Every loader step that must flush TLBs/caches on all CPUs before first executing freshly made-executable kernel pages enters Sony's `pmap_invalidate_all` (text+0x8e2ef0, the loader's `all_core_guest_tlb`) with **rdi = td**, not a pmap:

- the routine's 7 kernel callers (text+0x8e4dc9, 0x8e7378, 0x8ee330, 0x8f0474, 0x8f48c1, 0x8f8014, 0x8f8a5c; checked 2026-11-21 in `kernel_1060.bin`) all load a `pmap_t` into rdi (e.g. `mov rdi,[rbp-0x48]` / `mov rdi,r14` before `call 0x8e2ef0`): its first argument IS the pmap;
- the loader reaches it through a temporary sy_call route (`rdi = td`): three sites passed the thread through unchanged: (A) `loader_sync_before_first_exec` landing in `loader_bootstrap1060.inc` (bootstrap, patch 93 fixed only this one, knob off by default), (B) `build_visibility_handler` in `phase3_runtime1060.c` (install permission sync `permission-sync-before/result`, the cfi sync, and `rp_sync` in `loader_reinit1060.inc` after every FINI/leaf write) and (C) `build_permission_handler` in `loader_runtime_support1060.inc` (no caller in the patched tree today, same bytes);
- with `td` as the pmap the routine reads `pm_type` = low dword of `td+0x48` (`td_lockq.tqe_prev`) and the IPI mask `[td+0x40]` (`td_lockq.tqe_next`, not cleared when a thread struct is reused) and calls `smp_masked_invltlb(mask, pmap)`; a non-NULL stale pointer is a garbage CPU mask (CPUs that do not exist or are not interruptible) and the initiator waits for acknowledgements that never come: a hang whose occurrence depends on what the thread zone handed this process (random; more likely after threads were created and destroyed, i.e. stages 3/4 and the core's kproc threads), with nothing loggable inside the window (patch 97). With a NULL mask it does nothing useful (the other CPUs never got the invalidation).
- each earlier freeze point is one of these sites: `bootstrap-plan` silence (boots A, B, C, G, H, z1, z2 first process) = (A); the core8 run's "first EXECUTION of the scratch pipe page after FINI" (`reinit-fini-after` then silence) = (B) `rp_sync` / the leaf+sync handlers; g22 (m3an, first loader process of the boot, `PHASE3_BOOTSTRAP_HARDEN` ON): last ack `permission-sync-before a=0x8e2ef0 b=0x8e3140`, no `permission-sync-result` = (B) at install time. Patch 93 could not help g22 and only moved the freeze to the next unfixed site in core8.
- boot E / G2 / G2B (FINI of a BOUND core) were the separate event-handler double unlock, fixed in m3r.

FIX: `ps5/loader-patches/standalone-92-sync-pmap-arg.patch`, knob `PHASE3_SYNC_PMAP` (default off; patches the two handler builders to `movabs rdi, kernel_pmap` before the call; the pmap is resolved ONCE by the caller before the temporary route opens and passed in (core12 re-resolved it inside the live route window: that kernel read failed on the console (g23), the guard refused to run stale bytes and the loader quarantined cleanly, status 49); a handler that cannot be built (no kernel_pmap) returns 0 and every caller refuses: rollback / quarantine / -1, never stale bytes; new ack `visibility-handler-built a=size b=pmap`). ELF `build/ps5loader-session-loop-core13/module_loader.elf` (core11's 16 patches + 8 knobs + 92 + PHASE3_SYNC_PMAP). Host test: `tests/ps5_loader_deploy_host.py::SessionHost::test_sync_handlers_pass_kernel_pmap_not_the_thread_to_pmap_invalidate_all` compiles the real builders from the staged patched loader and decodes the emitted bytes with capstone (off: both handlers call 0x8e2ef0 with the entry rdi = the bug; on: kernel_pmap; a stale-`mov rdi,rbx` mutant is caught). The same bug is in the user's stock tree (`~/ps5_module_loader`: `phase3_runtime1060.c` build_visibility_handler, `loader_runtime_support1060.inc` build_permission_handler, `loader_bootstrap1060.inc` loader_sync_before_first_exec): the patch applies to it as the stock fix (replace `restore_rdi` before the `tlb` call by `movabs rdi, kernel_pmap`).
Console proof still needed: ten loader processes on one boot with the knob on, incl. FINI/re-init, and the `permission-sync-result` ack after `permission-sync-before`.
 The artifacts alone do not establish either a whole-console freeze or a network-stack crash.

## Symptom

The loader and its host collector stop communicating. FTP 2121 and Payload Manager 8084 refused connections during some incidents; remote refusal does **not** establish whether the console UI remained responsive or whether its network stack failed. The early-bootstrap incidents' ack logs end at:

    reinit-begin a=7 b=2        (module ACTIVE, router LIVE)
    bootstrap-pmap
    bootstrap-plan a=<0xa..0xc> b=<scratch page VA>
    <silence>                   (never: bootstrap-ptes-applied)

Code (`loader_bootstrap1060.inc:311-352` in the standalone loader): after `bootstrap-plan` the loader writes the planned ~11 kernel page-table words
(`loader_writeq`), then `loader_sync_before_first_exec` runs two Sony all-CPU routines through a temporary syscall route (`all_core_guest_tlb`, `all_core_instruction`).
By design (patch 97) no marker may be sent between the PTE writes and the end of the sync, so the log cannot say which of the two phases hangs. Once it
happened right after `reinit-fini-before` (boot E), i.e. one step later.

## Evidence (every row = one boot; process = loader process number within the boot; times local)

| boot | blob | first process | freeze at | BIND run earlier on the boot? | notes |
|---|---|---|---|---|---|
| A | m3m | core6 loader, `core:4` | process 2 (bootstrap-plan) | no | stage 4 reaped child before |
| B | m3m/m3n | core6, `core:3:keep:bind` | process 2 (bootstrap-plan, before any FINI) | yes (process 1), its FINI had NOT run yet | handler-bound guest before |
| C | m3o | core7, `core:3` | process 6 (bootstrap-plan) | no | 5 clean processes incl. stage 4 |
| D | m3o/m3p | core5, `core:4` | none in 17 processes | no | 8 core5 + 8 core7 plain `core:2` |
| E | m3p | core7, `core:3:keep:bind` | process 2, in FINI (after `reinit-fini-before`) | yes | = the unbind double unlock (below) |
| G | m3p | core7, `core:3` | process 2 (bootstrap-plan) | no | 13 min of read-only polling between 1 and 2: console alive |
| H | m3p | core5, `core:3` | process 5 (bootstrap-plan) | no | processes 2-4 clean (core7) |
| I | m3h | core5, `core:3` | none in 15 processes | no | old blob control |
| J | m3q (m3l-like) | core5, `core:3` | none in the 4 processes run (stopped by Main) | no | |
| K/M/N (m3p) | | one resident loader process | G2/G2B crashes in FINI | yes | = the unbind double unlock |
| O (m3r, unbind fixed) | | one resident loader process | none (G3, G1, G2B, G2A, G2 + FINIs) | yes | |

Before 22:30: about 25 loader processes on three boots (m3e..m3l, core4/core5 ELFs, one stage 4 on m3j) with no freeze.

## Re-examined after Ps5Core's unbind double-unlock finding (2026-11-21)

Ps5Core: FINI of a BIND-ed core unlocked the event-handler list twice (Sony's `eventhandler_deregister` unlocks it itself), corrupting the lock `exit1` uses; fixed in m3r.
That explains the crashes in FINI after a bound controller exited: boot E (`reinit-fini-before` then freeze) and the G2/G2B crashes. It does NOT explain the bootstrap freezes:

- the freezing boots A, C, G, H never ran a BIND (no handler was ever registered),
- boot B ran BIND in process 1 but its process 2 froze in the bootstrap, BEFORE its FINI (and so before the double unlock) ran,
- all of them stop at `bootstrap-plan` (PTE writes + all-CPU sync), not in FINI.

So the bootstrap freeze stays OPEN and independent. With m3r (the unbind fixed) the loader-resident runs (k1, m1, n1, o1: a second loader process on a boot once, then one resident process) have not frozen; sample too small to say the freeze is gone.

## Offline finding (2026-11-21): the sync routine is called with the wrong argument (likely root cause of the randomness)

Disassembly of the two routines the loader's sync calls (`kernel_1060.bin`, text-relative):

- `all_core_guest_tlb_offset` 0x8e2ef0 is `pmap_invalidate_all(pmap_t)`: it reads `pm_type` at +0x48 (1/2 = EPT/RVI guest pmap -> `lock add [pmap+0x70],1` then invept), compares the argument
  with `kernel_pmap` (lea at 0x8e2f32), and otherwise ends in `smp_masked_invltlb(mask=[pmap+0x40], pmap)` (call 0x829db0) after, when PCID is on, zeroing
  `[pmap + cpu*8 + 0x80]` for every CPU in the active mask. For `kernel_pmap` it flushes locally (invpcid / CR4.PGE toggle) and calls `smp_masked_invltlb(all_cpus, kernel_pmap)`.
- `all_core_instruction_offset` 0x8e3140 is `wbinvd_on_all_cpus`-like: critical_enter, `wbinvd`, `call 0x82a000` (all-CPU rendezvous that waits for every CPU), critical_exit.
  No argument.

The loader installs `movabs rax,target; jmp rax` (12 bytes) in the temporary sy_call landing, so the routine is entered with `rdi = td` (the sy_call's first argument), not a pmap.
With `td` as `pmap`: `pm_type` = low 32 bits of `td+0x48` (`td_lockq.tqe_prev`), the IPI mask = `[td+0x40]` (`td_lockq.tqe_next`), and with PCID the routine ZEROES dwords at
`td+0x80+8*cpu`. `td_lockq` is not cleared when a thread struct is reused (it lies before `td_startzero`), so `tqe_next` keeps whatever pointer a previous owner left: a non-NULL
stale pointer is a garbage CPU mask for `smp_masked_invltlb`, which then waits for CPUs that never acknowledge = the observed freeze, at a point that depends on what the thread
zone handed this process (randomness; more likely after threads were created/destroyed: stage 3/4 and the core's kproc threads), with nothing to log (patch 97's no-syscall window).
Correctness side effect: with a NULL mask the other CPUs never got the invalidation the all-core sync is meant to give.

Fix (loader patch `standalone-93-bootstrap-harden.patch`, knob `PHASE3_BOOTSTRAP_HARDEN`, default off; host test `SessionHost.test_bootstrap_harden_*`): the landing becomes
`movabs rdi,kernel_pmap; movabs rax,target; jmp rax` (22 bytes of the 32-byte landing; kernel_pmap from the loader's own `resolve_kernel_pmap`), and PTE entries already in the requested
state (shared upper levels / kernel-text pages changed by an earlier process of the boot) are no longer rewritten. ELF `build/ps5loader-session-loop-core8` (knob on).
Console result (m3r, core8 ELF, stress `core:3` then 10 new loader processes each `core:2`): 7 processes clean (first + n1..n6, all bootstraps incl. the hardened sync completed:
`bootstrap-ptes-applied`, `bootstrap-sync-done`), then process 8 (`p1-n7`) FROZE at a DIFFERENT place: after the bootstrap, after FINI (`reinit-fini-after 0x301060a1f`), at the loader's first
EXECUTION of the scratch pipe page: last acks `rollback-order`, `permission-handler-readback a=<scratch page>`, `temp-landing-readback`, `temp-vector-live`, then silence (the next action is
`raw_syscall(TEMP_SYSCALL)` running the handler code written into the scratch page). So the stale-argument IPI mask was at best one of two failure modes: the hardened sync no longer freezes
in the bootstrap (7 of 7), but a later process still freezes on the first execution of the freshly-made-executable pipe page. Both failure points are 'first kernel execution after the loader
edited kernel PTEs / a scratch page' in a process that is not the first of the boot. The hardened landing also changes what the first routine does (it now really invalidates kernel_pmap
on all CPUs; before it effectively did not): if the HV/EPT layer needs the 'guest TLB' effect the stock call produced, the knob may remove it; the data does not tell (1 freeze in 8 processes
vs about 1 in 4 before; too few). The knob stays OFF by default; use ONE resident loader process per boot.

## Ruled out (each by a run)

- the loader ELF (core5 = the p8..p10 ELF freezes in H; core7 survives 8 processes in D)
- stage 4 / the reaped child, BIND/process_exit (freezes without them; plain `core:2` loops clean)
- a delayed effect of a core boot (G: 13 idle minutes, console alive, then the next loader process froze)
- the ack channel (previously ruled out because the console was thought to be down; **withdrawn**: failed remote connections do not distinguish a broken TCP path from a stopped console).

## Open hypotheses

1. A regression in the core blob between m3l and m3m (BIND/exit handler, stage 5, creds diag, sigacts clear, new pause_sbt body, flags layout). Evidence for: m3h (15) and
   m3q (4, stopped) clean. Evidence against: Ps5Core finds nothing in those paths that runs in a plain `core:2`.
2. Environment / boot-luck: per-process freeze rate of roughly 1 in 4 on m3m..m3p boots versus about 0 in 60 on m3h/m3j-m3l boots (sample sizes small).
3. A race in the two all-CPU sync routines when another CPU is in a state the older blobs never produced.

## Next (offline)

- Ps5Core: bisect variants of m3p with one feature compiled out each (only when a freeze-free single-process path is not enough).
- Ps5Loader: a build-time knob that sends a marker from the sync routine's own temporary route before the sync (needs a syscall-free way to log: use the ack
  channel only AFTER the PTE writes' translation flush is proven, i.e. split the sync into the guest-TLB and instruction halves with a marker between them);
  reviewed before use, compiled out by default.

## Update 2026-11-21: it is NOT only later processes

Boot z1 (m3v): L1c's resident process had ended; the next process (`z1-r1`, rung 1) froze at `reinit-begin`/`bootstrap-plan` (the known pattern).
Boot z2 (m3v, after the user's restart: FTP down 04:55:17, up 04:58:25): the FIRST loader process of the boot (`z2-r1`, `core:6:rung=1`, a fresh install: no `reinit-begin`, `bootstrap-pmap`, `bootstrap-plan a=0xc b=ffffff809909c000`)
froze at the same marker and the console went down again. So the freeze is a bootstrap property, not a later-process one: it can hit the very first bootstrap of a boot (earlier
first-process bootstraps passed in ~15 of ~17 cases). Whatever differs between those boots (time since boot, what the user ran before the loader, the HV payload state) is the variable.
Nothing in the loader or blob runs before this point except the stock preflight (the blob is only opened). Candidate variable: timing relative to the user's restart/jailbreak sequence (z2: loader launched
~1 s after FTP came up).

## Remote-observability reclassification (2026-11-21; offline evidence only)

The latest silent incident was `f1-p`, the second loader **process** on the m3v boot, running `core:2:prepare=1` after the previous resident process ended. Its collector acknowledged 110 markers; `reinit-fini-after` returned `0x301060a1f`, and `temp-vector-live` was acknowledged at 1795178018.931. No subsequent `temp-vector-restored` arrived. At 1795178138.032 the collector logged `ConnectionResetError: [Errno 104] Connection reset by peer`; the result records refused connections during kill/idle checks. Evidence: `artifacts/ps5/20261120T123327933080Z-loader-f1-p/ack-markers.log`, `artifacts/ps5-loader-review/f1-p-result.json`. The next loader action was a temporary raw syscall into its scratch-page handler, not an m3v stage operation.

The loader's ack channel is a console TCP listener on port 9634: `socket`/`bind`/`listen`/`accept`, then `send` of each marker and blocking `recv` for the host's `K`; the collector replies with `sendall`. The TCP socket remains open through re-init in a resident process, but a second loader process opens a new listener/connection. Source: `ps5/loader-patches/standalone-10-ack-channel.patch:48-165`, `ps5/loader_ack_collector.py:73-147`. The last acknowledged marker proves this channel worked up to that acknowledgement. Connection reset and later refused remote connections do not identify whether the failure originated in the ack TCP path, scratch-page syscall, PTE/sync handling, or elsewhere; no network crash or UI state is proved offline.

Earlier silent `z2-r1`, the **first** loader process of its boot, reached `bootstrap-plan` with ack TCP working, then `SILENCE>120.0s`; no core stage had run (`artifacts/ps5/20261120T115825707898Z-loader-z2-r1/ack-markers.log`). The A/B/C/G/H cases also stopped during bootstrap before a core netprobe. The hardened `p1-n7` stopped after `temp-vector-live` in a plain `core:2` stress sequence (RUNS.tsv `p1-n7`; section above). These leave the ack TCP path and bootstrap PTE/sync/scratch execution in scope without locating the failure.

The later m3w g1 netprobe ran **after** these incidents: its separate `soupcall_set` refusal (`thunk 0`, `netprobe 5 upcall.fire FAIL`, `artifacts/ps5/20261120T125649428142Z-loader-g1-np/ack-markers.log`) cannot retroactively explain them. Rung 100's own PREPARE omitted routes on m3w; the preceding route test does not persist routes into a new PREPARE. No prior silent run had reached `kern_socket`, `soupcall` or `m_freem` inside that netprobe. Retain the one-process-per-boot precaution and distinguish lost remote observation from a demonstrated whole-console freeze or network-stack crash.

## m3y g7 P3-9 launch incident (2026-11-20; user reports console crash)

The g7 first loader process, using m3y blob SHA256 `495ca71c69aea10c9d4b93cf6052abb727cde481766cb97249d87a54c3048395`, completed `core:2:prepare=1` cleanly: last ack `attachment-restored`, then `PHASE3_RESULT status=0 pid=106` (`artifacts/ps5/20261120T134422962832Z-loader-g7-faults-p/ack-markers.log`, `artifacts/ps5-loader-review/g7-m3y.log`). The next step uploaded the rebuilt P3-9 app driver SHA256 `ba662eab30cb4543d1850e182cf92cfce2c150ab23bb07653a340916d47478d5` with embedded probe SHA256 `bffb61ec03bcbb9204f32697e762e39b11a8ff4004fa6a282e2beafe9d128cf5`; the driver logged child 109 injected and `diagnostic launch child=109 errno=0`, but there is **no body.log**, no probe attach/BOOT marker and no new guest log. `app_run.py` ended with exit 4 (`driver log has no diagnostic result=0`); the fetched `g7-log-L2f.txt` is the old 221391-byte guest log from g2, not evidence that m3y's guest ran. Evidence: `artifacts/ps5/20261120T134448981066Z-app-g7-l2f/driver.log`, `artifacts/ps5-loader-review/g7-m3y.log`, `artifacts/ps5-loader-review/g7-log-L2f.txt`. The user's contemporaneous report was that the PS5 crashed and later came back. This incident is at app-launch/child startup **after** a successful loader PREPARE; it is not a demonstrated kernel P3-9 fault failure, not a bootstrap failure, and it leaves D3-f4/D2-f4 unrun. The attempted `g7-endx` cleanup was interrupted after the crash; do not infer a clean FINI or guest state from it.
