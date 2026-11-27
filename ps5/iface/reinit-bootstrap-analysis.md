# What the loader's bootstrap leaves behind, and why re-init must not repeat it (offline analysis, 2026-11-19)

Trigger: run55k (RUNS.tsv `20261119T152909117346Z`) wedged the console in the 5th re-init of one boot, after `bootstrap-ptes-applied`
(11 PTE changes written), before `bootstrap-sync-done`. Four identical re-inits had succeeded on the same boot. No kernel evidence exists
(klog off), so this is a static reading of `loader_bootstrap1060.inc` and `phase3_runtime1060.c` (user's tree, our patches 60/70), not a diagnosis.

## One bootstrap = what it does (`loader_prepare_exec_page`)
1. `pipe2` + one write: the pipe's kernel buffer page becomes the loader's "executable scratch page" (per process, per run).
2. Plans, then writes, EVERY level of the page-table walk of: the pipe page, the temporary CFI thunk and landing text pages, and each reserved
   CFI text page: PML4E, PDPE, PDE (2 MiB large pages for text) and PTE are rewritten `W=1, NX=0, XOTEXT=0` (`loader_plan_rwx`, `loader_writeq`).
   Up to 64 entries; run55k: 11.
3. Verifies the leaves, records the reservation contracts, then `loader_sync_before_first_exec`: patches the temporary landing twice with
   `movabs rax,X; jmp rax` (the firmware's all-core guest-TLB and instruction-sync routines), switches `proc->p_sysent` to a cave clone vector, issues the
   temporary syscall twice (IPIs to every core), switches back, restores the landing bytes.

## What persists after a SUCCESSFUL bootstrap (nothing is rolled back; rollback exists only for failure)
- Kernel text: the PML4E/PDPE/PDE/PTE entries covering the thunk, landing and reserved CFI pages stay writable and executable with XOTEXT cleared
  (a 2 MiB PDE covers 2 MiB of text). This is required by the design: the router later rewrites CFI landings. Re-applying is idempotent (second bootstrap records
  the already-modified value as `original`, so `requested == original`), i.e. no growth.
- The pipe buffer page: its PTE hierarchy was made RWX; when the process exits the kernel frees the buffer but nothing restores the entries
  (they are cleared by the kernel's own unmap of that VA, but the upper-level entries of that kernel-heap region stay W+X). Every run touches a NEW pipe page, i.e. a
  new region of the heap's page-table hierarchy per run (accumulates).
- The cave clone vector/table (`TEMP_*` in the kernel data cave) is overwritten each run (no growth).
- Counters: router `calls`, module `hello_calls`/`init_calls` (re-init resets the module's), `generation` unchanged. No allocations: the 3 retained blocks are created
  once (install); `loader_run_allocations` is not part of re-init.

## What is executed in the risky window, and how often
Per bootstrap: 11 PTE writes, 2 landing rewrites in kernel text, 2 vector switches, 2 all-core IPI syncs. A stock boot runs this ONCE (the user's design: one loader run per boot).
Our re-init ran it once per run: 1 (install) + 5 = 6 times on that boot; the 6th wedged between the PTE writes and the sync. The static reading shows no counter or
allocation that grows; what grows is the number of times the all-core sync routines and the text landing rewrite run, and the W+X footprint in the pipe regions. That is
consistent with a rare race/limit in the firmware sync path but is NOT proven.

## Why re-init needs the exec page at all
`reinit_run` needs kernel execution for (a) the leaf-table write handler (`rp_leaves`: restore/publish all code-page leaves) and (b) the all-core sync after landing and
leaf changes (`rp_sync`). Both go through `temporary_route_open(page, ...)`, i.e. the per-process pipe scratch page prepared by the bootstrap.

## Re-init without a second bootstrap: two options
A. **Keep the loader process alive between modules (recommended).** One bootstrap per boot, exactly as the user's loader does. After a module's run (state ACTIVE, process detached,
   RESULT sent) the loader keeps its `loader_bootstrap_t` (scratch page, pmap, dmap) and the retained-block pointers, closes the collector socket, listens again on 9634 (bounded
   accept, status 20 style), re-reads `session.cfg` and the blob, then runs FINI -> drain -> restore leaves -> rewrite image -> publish -> PREPARED -> attach/run with the SAME scratch page.
   `loader_run.py --continue` uploads blob+cfg (FTP only, no Payload Manager launch), connects the gateway, and finally ends the session (loader exits on `session-end` or accept timeout).
   The loader stays killable by exact PID the whole time; a hung FINI is the one case it cannot time out in-kernel (unchanged).
B. Persistent scratch inside the retained blocks: not possible without changing the router/clone permission contracts (`verify_router_permissions` requires every clone page W+NX).

## Second wedge, same place (2026-11-19 17:39, batch0)
The bootstrap wedged again at `bootstrap-ptes-applied` (12 entries) - as the 8th loader PROCESS (bootstrap) on that boot (loop1, loop3-end..loop7: each new process bootstraps once). Two data points now: runs 1-5 fine, 6th wedged (run55k); runs ~1-7 fine, 8th wedged (batch0). The bootstrap's page-table/sync phase fails after several executions per boot. Rule: ONE loader process per boot (one bootstrap); all steps through the session loop in that process, ended only when the boot is done.

## Status
Option A is implemented as `standalone-80-session-loop.patch` (knob `PHASE3_SESSION_LOOP`; receipt `session-loop`) with runner support (`--more`, `--continue-session`, `--session end`); host/builder tests only, the loop is unproven on the console.

## Interim rule (Main, 2026-11-19)
At most 2 loader runs per boot (one install + one re-init) until option A exists and is proven.
