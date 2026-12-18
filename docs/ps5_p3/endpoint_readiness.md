# PS5 P3: endpoint start/exit chain readiness audit (retail 10.60)

Audit of the native endpoint chain of the core for a first Linux user process (PID 1, a static x86-64 ELF) on 10.60. Everything here is OFFLINE:
source reading, host tests and my own disassembly of `~/ps5_kernel/kernel_1060.bin`. Nothing was run on the console and nothing in the tree except two new
host tests (`tests/ps5_p3_*.c`) and this file was changed. Fixes are given as exact patches in section 1; they are NOT applied.

Author: Ps5Core.EpAudit. Tree state audited: `~/lkl-kernel`, branch kernel-lkl, uncommitted, files as of 2026-11-20 ~00:45 (`ps5_tables.c`, `mm_proj_target.inc`
were still being edited by their owners; line numbers below are as read).

## 0. Conventions

* Every kernel address is a RAW image offset of `kernel_1060.bin` (= text base + raw; data offsets are image offsets too, KNOWN_FACTS 55). `dis A-B` =
  `python3 build/ps5core-work/kdis.py A B`. A full-text capstone dump for grep is `build/ps5core-p3/dumpall.py` (writes `text.dis`, ~1 min; used for the
  FSGSBASE / CR4 / xref scans below) and `build/ps5core-p3/xref.py <hex>` (rip-relative xrefs into `text.dis`).
* Evidence class of an import or kabi value, strongest applicable to the way the CHAIN uses it:
  * **C1 console-proven** - a console artifact shows the very call (cited), or the interface ledger (`ps5/iface/results-ledger.json`, status `good`, run id =
    `artifacts/ps5/*-loader-<run_id>`) shows it on the console. The ledger tests the raw kernel entry in the loader's own process with fixtures, so it proves
    the address and the ABI shape, not that our adapter or our caller context works.
  * **C2 disassembly-proven** - I (or a cited adapter note) read the instructions; raw offsets cited.
  * **C3 bound but unaudited** - an address/offset is bound but nothing in the chain was read or run.
  * **C4 refused** - the import table holds the refusal thunk (`ps5_tables.c`: logs `ps5: UNADAPTED import <name> called`, returns ENOSYS).
  * "[I]" = inference, stated as such.
* Console artifacts used: **A-S4** `artifacts/ps5/20261120T054113628496Z-loader-q1-stage4` (stage 4 proctest: `fork1 rc=0`, child thread state 0,
  `endpoint_cred_set rc=0`, child made runnable, `child ran`, `reaped pid 111 status 0 after 20 ms`, tables `raw=72 adapted=36 refused=2`);
  **A-ROUTE** `20261120T065258097809Z-loader-k1-route` (six CFI routes installed/read back/removed, `route test ok`); **A-PREP**
  `20261120T065325323175Z-loader-k1-prep` (`linux vector routed: dispatch=.. fetch=.. retval=.. sendsig=.. trap=..`); **A-P9**
  `20261120T051637031031Z-loader-p9-state` / `...051702917754Z-loader-p9-life` (userland `syscall(210)` through the routed ctl vector);
  **A-BOOT** `20261120T032136031011Z-loader-core3-c1` (BOOT+HALT 64 MiB); MEMSELF/MEMPROJ per `docs/PS5_FIRST_CORE_RUN.md:131,135` (artifacts core4..core8);
  **LEDGER** `ps5/iface/results-ledger.json`; **WIDEN** `ps5/iface/widening-results-2026-11-19.md`.
* Risk = chance of a kernel panic or hang on FIRST USE in the chain (H/M/L); a deterministic non-panic failure is called out separately.

## 1. Findings that need action

### F1 (certain, blocker, no panic): every endpoint start fails with ENOSYS - `kern_sigaction` has no scratch page

* `core/proc/proc_start.c:59-80` `catch_all_signals()` calls `VI->kern_sigaction(td, sig, act, NULL, 0)` for sig 1..126 except 9/17 (124 calls); `ep_start`
  (`proc_start.c:180-182`) turns the first error into `PS_SIGNALS`, `lkl_endpoint_start` (`:258-275`) then takes its failure path (exit1, creator gets the errno).
* On the PS5 `kern_sigaction` is the in-blob adapter `ps5_ki_kern_sigaction` (`core/target/ps5/ps5_ad_signal.c:132-176`): Sony has no kernel-pointer entry,
  the body `0x583680` copies `act` from a USER pointer, so the adapter stages it in a scratch page supplied by the core. With `act != NULL` and no scratch it
  returns `LKL_ENOSYS` (78) at `ps5_ad_signal.c:151-152` and never calls the Sony body.
* `core/target/ps5/ps5_tables.c:225` `ps5_ad_signal_bind(b, 0)` binds with `scratch = NULL`; nothing in `core/` ever calls `ps5_ad_signal_set_scratch()`
  (scanned by the test below). `docs/ps5_ad/signal.md:84-92` names the missing piece ("The scratch page. ... This is Ps5Mem/core-mm work"); no one built it.
* Reproducer: `tests/ps5_p3_sigaction_scratch.c` (real adapter source + the core's exact loop + a source scan). Result with the tree as is:
  `catch_all_signals: err=78 first failing signal=1 raw Sony body calls=0 (a full run is 124)` / `BUG CONFIRMED (F1)`, exit 0; `--expect-fixed` exits 1.
* Consequence: PID 1 can never be bound; `lkl_endpoint_create` returns 78. No kernel state is touched (the failure is before `lkl_external_task_bind`), so
  this is the cheapest first-run failure, and it hides every later one until fixed.

**Fix (proposed, compile-checked only: `build/ps5core-p3/ps5_sig_scratch.c`, `gcc -O2 -ffreestanding -fPIC -mno-sse -Wall -Wextra -Werror`, clean):**
add `core/target/ps5/ps5_sig_scratch.c` (the file is in `build/ps5core-p3/ps5_sig_scratch.c`; copy it) and call it from the table build:

```diff
--- a/core/target/ps5/ps5_tables.c
+++ b/core/target/ps5/ps5_tables.c
@@ ps5_tables_build
     ps5_ad_signal_bind(b, 0);
+    ps5_sig_scratch_install();            /* ps5_sig_scratch.c: the kern_sigaction scratch page (audit F1) */
     ps5_ad_signal_install(imp);
```
plus `extern`/include of `ps5_sig_scratch_install` (a one-line prototype in `ps5_tables.h` or a local extern), and the source added to the PS5 `CORE_SOURCES`
(`core/build/core.mk`) and to `STAGED_SOURCES` in `tests/ps5_shim_host.py`. What it does: `map` = `page_block_alloc(4, 16 KiB)` (wired, zeroed), `ps5_mm_enter`
(Ps5Mem's wrapper over the same raw `pmap_enter 0x8e78f0` MEMSELF/MEMPROJ ran) into the CALLING thread's pmap (`td->td_proc->p_vmspace + vm_pmap`) at the fixed user
VA `0x7fffffff8000` (16 KiB aligned, inside the placeholder, below the `0x800000000000` copyin limit, nothing of Linux attached yet), read/write; `kva` = the
DMAP address of the group (`ps5_mm_raw_get()->dmap(pa)`, `pa = *(u64 *)(desc + vm_page_phys_addr)`); `unmap` = `ps5_mm_remove` of the group + `page_block_free`.
Per-call state lives in a 256-slot table keyed by `curthread` (the adapter's `ctx` is global and endpoint starts run concurrently). Cost: 124 alloc/map/unmap/free
rounds per endpoint start (a few ms); a later optimisation may keep the mapping for the whole loop as `ps5_ad_signal.h:46-56` allows.
Alternative (no scratch, no user mapping): transcribe the sigaction update under `proc+0x148` + `sigacts+0xcc0` (`docs/ps5_ad/signal.md:127-133`) into a
target function; more code, hard-codes the 128-signal bitmap geometry. I recommend the scratch.
**After F1 a console question remains** (signal.md S1): the Sony copyin/copyout refuse with EFAULT when `[curproc+0x589] != 0` (`0x28e52d-0x28e541`, the
"process gate byte"). Probe `[kproc+0x589]` and `[p2+0x589]` on the stopped child first (ladder rung 1).

### F2 (latent, catastrophic when triggered): the exec placeholder's bounds are not 16 KiB aligned

* `core/proc/proc_start.c:92,108,112-113`: `end = min(LKL_VEC_TASK_SIZE 0x7ffffffff000, sv_maxuser 0x800000000000)`; `vm_map_insert(map, NULL, 0, 0x1000, end, NONE, NONE, 0)`.
  Start `0x1000` and end `0x7ffffffff000` are multiples of 4 KiB, not of the Sony pmap's 16 KiB group.
* The kernel's own vmspace destruction passes the ENTRY bounds to `pmap_remove` (own disassembly): `vmspace_free 0x313180` (last reference) calls
  `vm_map_remove(vm, [vm+0x20], [vm+0x28])` (`0x3131b4-0x3131bf` -> `0x31d7f0`, lock + engine `0x3162d0`); for an object-less entry the engine reaches
  `0x316745-0x316754` and `pmap_remove([map+0x1d8], [rbp-0x60], [rbp-0x58])` with the entry's `+0x20/+0x28` loaded at `0x3169cc-0x3169d8` (`0x8f33e0` is `jmp pmap_remove`).
* `pmap_remove 0x8e47e0` skips empty PML4/PDP/PD levels (`0x8e4a70-0x8e4bb0`, loop exit `jae` at `0x8e4a97`) but for a present PDE sets
  `rbx = min(next 2 MiB boundary, eva)` (`0x8e4c2d-0x8e4c38`) and loops 4 PTEs per group with `add r13, 0x4000; cmp rbx, r13; je done` (`0x8e4c70-0x8e4c81`):
  only `je`, no bound. A cursor that steps over `eva` keeps walking through the page-table page and the memory behind it, clearing "PTEs" (`xchg` in the
  leaf `0x8e5910`). `docs/PS5_RESEARCH_ANSWERS.md:38` and `core/target/ps5/ps5_mm_adapt.h:10-14` already state the rule; the `vm_map_remove` adapter note
  (`docs/ps5_ad/wait.md:99-105`) even names the placeholder but dismisses it with "exit frees the whole vmspace" - that IS the kernel's own `vm_map_remove`.
* It only bites when a page-table page still exists at the final `vmspace_free`: Sony's `pmap_remove` does free emptied page-table pages (leaf tail
  `0x8e5b3e-0x8e5bb6`: `dec [ptpage+0x28]`, on zero `0x8f4600` unwires onto the caller's list, released by `0x8e4e10-0x8e4e5c`), so after the projector's aligned
  `pmap_remove(0, 2^47)` in `mm_release` (`mm_proj.c:382-385`, `mm_proj_target.inc` `granule_remove_all`) the hierarchy is normally empty. It remains a landmine for:
  an unbalanced page-table wire count (Ps5Mem's per-slot PTE editing keeps V set on holes: `mm_pte.c` `ps5_pte_with_access`), a vmspace destroyed without
  `mm_release` having run after a MAP (a start that fails after the first fault), and any future caller of `vm_map_remove`. The last 2 MiB chunk below TASK_SIZE
  holds the Linux stack, so its page-table page exists for every live process.
* Reproducer: `tests/ps5_p3_placeholder_align.c`: `placeholder entry [0x1000, 0x7ffffffff000)`, first and last chunk `OVERRUN`, `BUG CONFIRMED (F2)`, exit 0
  (`--expect-fixed` exits 1). Run against a private copy with the patch below it prints `[0x4000, 0x800000000000) ... FIXED` (checked).

**Fix (exact):** `core/proc/proc_start.c` (add `#include "lkl_target.h"` next to `proc_internal.h`; FreeBSD targets compute the same `0x1000`/`0x7ffffffff000`):

```diff
-    u64 end = LKL_VEC_TASK_SIZE < maxuser ? LKL_VEC_TASK_SIZE : maxuser;
+    /* the pmap granule: the kernel's own teardown hands the ENTRY bounds to pmap_remove (audit F2) */
+    u64 end = (LKL_VEC_TASK_SIZE + LKL_TARGET_PMAP_GRANULE - 1) & ~((u64)LKL_TARGET_PMAP_GRANULE - 1);
+    u64 ph_start = LKL_TARGET_PMAP_GRANULE;
@@
+    if (end > maxuser)
+        end = maxuser & ~((u64)LKL_TARGET_PMAP_GRANULE - 1);
@@
-    err = VI->vm_map_insert(map, NULL, 0, 0x1000, end, 0 /* VM_PROT_NONE */, 0 /* max VM_PROT_NONE */, 0 /* NOT MAP_NOFAULT */);
+    err = VI->vm_map_insert(map, NULL, 0, ph_start, end, 0 /* VM_PROT_NONE */, 0 /* max VM_PROT_NONE */, 0 /* NOT MAP_NOFAULT */);
@@
-    pr->ph_start = 0x1000;
+    pr->ph_start = ph_start;
```
(The `if (end > maxuser)` goes right after `maxuser` is read, i.e. before `vm_map_insert`.) PS5: `[0x4000, 0x800000000000)`; Linux never maps below
`mmap_min_addr` 0x10000 nor above TASK_SIZE, and user faults reach Linux through `sv_trap` before any vm_map lookup, so the placeholder's only job (fail a native
fault cleanly when no ktask exists) is unchanged. `snapshot placeholder_start/end` (`proc_core.c:1929-1930`) report the new values.

### Notes (not bugs of the chain, but they shape the ladder)

* N1 `sv_thread_detach` (`sysentvec +0xe8`, called by `thread_suspend_check` for the losing sibling of a SINGLE_EXIT, `0xb89f2b-0xb89f91`) keeps the NATIVE value on the PS5
  (`ps5_stage.c:227-228`, "first-ELF item"), so `lkl_sv_thread_detach` -> `proc_thread_detach` never runs: Linux tasks of siblings killed by exit1/exec-in-place are not
  detached. Irrelevant for a single-threaded static PID 1; matters at the first multi-threaded program.
* N2 `vec_sync_user_bases` (`vec_internal.h:98-118`) is dead on the PS5: CR4.FSGSBASE is off (section 5.6), so it returns at once; its comment about cpu_switch saving live MSR
  bases is false on 10.60 (the pcb is authoritative: `cpu_switch 0x24b3c7` marks the OLD thread PCB_FULL_IRET on every switch-out).
* N3 `xstate_get` (`proc_xstate.c:61`) ignores the `fpugetregs` result (`0x20001/0x20002` expected; the adapter answers 22 when its premise check fails, leaving the image stale);
  `xstate_set` with `size == 512` on an XSAVE machine passes an all-zero xsave header (`xstate_bv = 0`: XRSTOR loads INIT state, not the image) - `docs/ps5_ad/fpu.md:67-69`.
  Neither is on the first-run path (Linux passes 832-byte images).
* N4 PASID capacity (2026-12-17, the crash of the whole console 47 minutes into a session): EVERY vmspace Sony creates after the GPU driver's process exists is bound to a GPU IOMMU PASID, not only `vmspace_exec`'s: `vmspace_fork`
  (`0x31d950`, the `fork1` child's copy; bind at `0x31dac5-0x31dae4`) does it too, and these two are the only callers of `pmap_pinit`. The allocator's bitmap is 3 qwords (`0x51fff0-0x520047`: 192 PASIDs). With none free
  `sie_iommu_bind_pasid` (`0x51ffc0`) answers `35` and BOTH callers `uma_zfree` the vmspace WITHOUT `pmap_release`: the PML4 page `pmap_pinit` took from domain 0 of Sony's page-table pool is lost for good. A guest `sh` loop forking ~500
  times a second (`created` 7382 -> 28522 in 45 s, `exec` flat) made the old retry loop call `vmspace_exec` up to 11 times per fork: ~2800 failed calls = ~2800 lost pool pages, the pool's free count fell 3495 -> 698, then the console crashed.
  The guest never uses the GPU (the frontend does, through Venus), so a guest vmspace has no use for its PASID: `core/target/ps5/ps5_pasid.c` gives it back at once (`lkl_target_vmspace_pasid_drop`: atomically takes `pmap+0x27c`,
  zeroing it so `pmap_release` finds nothing to unbind, then calls Sony's own `sie_iommu_unbind_pasid` `0x5201f0`, the call `pmap_release` makes at `0x8e42c8`) for both the fork copy and the exec'd vmspace, so a guest process holds no PASID in steady state
  and 192 is not a ceiling on guest processes. Only the transient bind remains: `proc_pasid_wait()` reads the bitmap (`lkl_target_pasid_free`, read-only) before every `fork1` and `vmspace_exec` and, with none free (Sony's own processes hold all of them),
  waits 1..1024 ms (bounded) and then fails the fork with ENOMEM WITHOUT calling into Sony, so nothing is lost. A `vmspace_exec` ENOMEM that gets through anyway (a race for the last PASID) is counted (`leak=`) and NEVER retried.
  Firmware ids `ps5.func.pasid_unbind` / `ps5.off.pasid.pmap` come from one recipe over `pmap_release` (validated on 10.60 and 13.60); host tests: `core/proc/test/run.sh --native-vm-retry` (storm: 400 fork/exit cycles, 60 live
  processes against 8 PASIDs, 0 lost pages, 0 held PASIDs; `--pasid-mutant` = the old behaviour must fail), `tests/ps5_pasid_host.py`. The trail line shows `pasid=<free>/<dropped> leak=<lost> wait=<waits>`.
* N5 `proc_g.cred` is NULL on the PS5 (`entry/boot.c:735`, `LKL_TARGET_ENDPOINT_CRED_FROM_BOOT 0`), so `do_fork` (`proc_core.c:662-663`) never calls `endpoint_cred_set`; endpoints
  keep the kproc's credentials from `fork1` (A-S4 `proctest creds` line: the kproc's ucred differs from the caller's).

## 2. The chain (what runs, in order)

```
Linux (clone/spawn)  -> lkl_endpoint_create            proc_core.c:1646   alloc pr+ep, LKL stack (host), queue, wake lkl-spawn, WAIT ep->done
lkl-spawn kthread    -> do_fork                        proc_core.c:607    fork1(RFPROC|RFCFDG|RFSTOPPED) from the kproc's thread (A-S4 proven)
                        endpoint ids / p_sysent=Linux vec / emuldata    :660-672
                        cpu_fork_kthread_handler(td2, lkl_endpoint_start, ep)   :688  (heap fn: fork_exit 0xcad542 has no CFI check)
                        thread_lock; TDS_INACTIVE -> CAN_RUN; sched_add; unlock :709-722
child thread, kernel -> fork_trampoline 0x24fba0 -> fork_exit 0xcad4e0 -> lkl_endpoint_start(arg, frame)   proc_start.c:220
                        host entry frame -> ep_start :169:
                          proc_new_vmspace :86   vmspace_exec, clear TDP_EXECVMSPC, vmspace_free(old), vm_map_lock/insert/unlock, vmproj create
                          catch_all_signals :59  124 x kern_sigaction                  <-- F1
                          proc_frame_init :34    zero 272-byte trapframe, cs/ss/ds/es, TF_HASSEGS, regs -> tf (vec_regs.c:62)
                          sigmask=0, p_comm
                          proc_publish :138      task bind, attach_vmspace (mm_attach: vmspace_acquire_ref), xstate ops (fpusetregs),
                                                 signal notifier, lifecycle_started (commit)
                        EP_RUNNING, sem_up(done), return
fork_exit tail      -> P_KPROC test (0xcad545, not inherited), [p_sysent+0xe0] hook (NULL), clear TDP_FORKING (0xcad567)
fork_trampoline     -> jmp 0x2524d0: AST loop, PCB_FULL_IRET + TF_HASSEGS segment/base reload, iretq (0x2526ed)  == first user instruction
user #PF            -> trap() -> [p_sysent+0xf0] = routed TRAP thunk -> lkl_sv_trap (vec_trap.c:16) -> vec_handle -> Linux -> mm_project -> pmap_enter
user syscall        -> fast_syscall 0x252940 -> amd64_syscall 0x42cfb0 -> FETCH thunk (vec_syscall.c:41) -> DISPATCH thunk -> lkl_dispatch (vec_dispatch.c:684)
                        -> vec_handle (:525) -> Linux -> regs_to_tf (sets PCB_FULL_IRET) -> iretq
exit                -> Linux EXIT lifecycle -> proc_lifecycle -> endpoint_exit (proc_exit.c:13): unbind, kern_thr_exit (:78), proc_vp_drop, exit1 (:80)
                    -> zombie of the kproc -> lkl-reap: kern_wait6(P_ALL, WEXITED|WNOWAIT) then (P_PID, WEXITED) (proc_core.c:1202,1219)
                    -> Linux mm release (any thread holding the CPU lease): mm_release: pmap_remove(0..2^47), vmspace_free -> destroy
```

## 3. Imports of the chain (each import once)

State = what `ps5_tables_build` leaves in `struct lkl_kimports`: RAW (`ps5_bound_table.h:LINE`, address = text + raw), ADAPTED (in-blob thunk over the raw entry), REFUSED, NULL (optional).
"Retire" = the cheapest offline check (O) or console probe (P).

| # | import | state / raw | class | evidence | risk | retire |
|---|---|---|---|---|---|---|
| 1 | `fork1` | RAW `0xcabc10` (`:33`) | C1+C2 | A-S4 `fork1 rc=0`, same `fr_flags 0x21010` as `do_fork` (`proc_core.c:650`), child `td_state` 0. Child `p_flag` init `0xcac9eb` = P_INMEM, `|=` parent's 0x100/2/0x10 (`0xcacc7c-0xcacd0d`): P_KPROC (4) is NOT inherited, so `fork_exit` does not kill the endpoint after our function returns. Not exercised: the `p_sysent`/`p_emuldata` stores (`proc_core.c:665-666`) before the child runs | L | none |
| 2 | `endpoint_cred_set` | ADAPTED (thread2) over `0x2f57a0/0x2f7590/0x2f57c0/0x4eec40/0x4ef1d0` | C1+C2, NOT on PS5 path | A-S4 `endpoint_cred_set rc=0` (with the caller's cred); `proc_g.cred == NULL` on PS5 (N5), so never called by `do_fork` | L | none |
| 3 | `cpu_fork_kthread_handler` | RAW `0xa509e0` (`:23`) | C1+C2 | A-S4 heap function ran as the child's first code; `0xa509e0` stores fn/arg at `pcb+0x18/+0x30`; `fork_trampoline 0x24fba0` -> `fork_exit` `call r15` at `0xcad542` unchecked (no `lea;sub;ror;cmp;ja`). LEDGER `hook.kimports.cpu_fork_kthread_handler.fn` = crash/timeout is the iface fixture (kthread lifecycle cases "held, cause open", WIDEN), superseded by A-S4 | L | none |
| 4 | `thread_lock_flags_` | ADAPTED forwarder (thread1) -> `0x4efaf0` | C1+C2 | A-S4 uses it with the matching unlock; `thread1.md:99-101` (spin on `*td_lock`+0x18, only RDI used). LEDGER `kimports.thread_lock_flags_` = crash (fixture reads FreeBSD-11 offsets, `thread1.md:22-26`) | L | none |
| 5 | `sched_add` | RAW `0x6d17c0` (`:87`) | C1+C2 | A-S4. Own read: takes/releases the per-CPU run-queue lock itself (`0x6d17fa` ... tail `jmp 0x4ef760` `0x6d18c1`), may switch `td_lock` via `0x4eff20` (`thread_lock_set`); it never consumes the caller's thread lock, and the caller's unlock re-reads `td_lock` AFTER the call (`proc_core.c:722`, `proc_thread.c:96`): balanced. `SRQ_HOLDTD = 0` | L | none |
| 6 | `mtx_unlock_spin_flags_` | RAW reviewed `0x4ef760` (`:77`) | C1 | LEDGER good (batch11/batch20), A-S4; `fork_exit` itself does `mtx_unlock_spin(td_lock+0x18)` at `0xcad537` | L | none |
| 7 | `mtx_init` | RAW reviewed `0x4f0060` | C1 | LEDGER good; BOOT creates `proc_g.lock` (`proc_core.c:57`) | L | none |
| 8 | `mtx_destroy_` | RAW reviewed `0x4f00e0` | C3 | no ledger entry; only `proc_mtx_free` at FINI | L | none |
| 9 | `mtx_lock_flags_` | RAW reviewed `0x4eec40` | C1 | LEDGER good; unowned word is 4, owner = thread pointer (`0x4eec6d-0x4eec7b`); core never interprets a word | L | none |
| 10 | `mtx_unlock_flags_` | RAW reviewed `0x4ef1d0` | C1 | LEDGER good | L | none |
| 11 | `crhold` | RAW `0x2f7590` | C1 | LEDGER good (not called on PS5: `proc_g.cred` NULL) | L | none |
| 12 | `crfree` | RAW `0x2f57c0` | C1 | LEDGER good (same) | L | none |
| 13 | `wakeup` | RAW `0xc02780` | C1 | LEDGER good; `proc_bump_exit_gen` (`proc_core.c:104`) | L | none |
| 14 | `pause_sbt` | ADAPTED (`_sleep(&private,NULL,PCATCH...)`) | C1 | BOOT (A-BOOT, host waits); raw LEDGER good. In the chain only the reaper's 10 ms naps (`proc_core.c:1212`) and `vec_fast.c:79` | L | none |
| 15 | `kern_wait6` | ADAPTED (wait) over `0xbd90b0` | C1 partial + C2 | A-S4 reaped with `(P_PID, WEXITED\|WNOHANG)`. The reaper's real calls are `(P_ALL, WEXITED\|WNOWAIT)` BLOCKING (`proc_core.c:1202`, sleeps on the parent proc, `0xbd93e6`) then `(P_PID, WEXITED)`; the blocking sleep and its wakeup by a child's exit were never run (`wait.md:75-77`). Raw LEDGER = fail (EINVAL where the fixture expected ECHILD, explained `wait.md:60-63`) | M | rung 9 |
| 16 | `tdsignal` | ADAPTED (signal) over `0x5877a0` | C2 | `signal.md:20-38`. First call = `vec_send_kick` (`vec_dispatch.c:315-320`: takes `proc+0x148` in curthread, then the adapter's lock-owner check passes). Never executed | M | rung 6 |
| 17 | `exit1` | RAW `0xbd7e10` (`:29`) | C1+C2 | A-S4 (child `exit1(td,0,0)` -> zombie -> reaped; there with the stock `p_sysent`, a fork-copied vmspace and no exec). Own read: signature `(td, rval=esi, signo=edx)` (`0xbd7e25-0xbd7e28`, stored to `p+0xa24/0xa28` at `0xbd7f11-0xbd7f18`), takes `proc+0x148` itself (`0xbd7edd`), so the caller must hold no proc lock (true at `proc_exit.c:80`, `proc_start.c:275`, `vec_dispatch.c:305,597,629`) | L-M | rung 3 |
| 18 | `kern_thr_exit` | RAW `0x477f50` (`:58`) | C2 | own read: locks `proc+0x148`; returns 0 (lock dropped) iff `p_numthreads (+0xb40) == [p+0x3cc] + 1`, i.e. the last thread (`0x477f76-0x477f98`); otherwise `thread_exit` (`0xb88e60`) never returns. Matches `proc_exit.c:76-78` | L | rung 10 |
| 19 | `vmspace_exec` | RAW `0x31f140` (`:114`) | C2 only | section 5.1. First execution is in our chain | **M-H** | rungs 1-2 |
| 20 | `vmspace_free` | RAW `0x313180` (`:115`) | C1 (ref pair) + C2 | LEDGER good (batch13/24: drop of an extra reference). Our three uses: old vmspace after exec (LAST reference: full destroy: IOMMU unbind `0x40e500`, `vm_map_remove` raw, `pmap_release 0x8e42b0`, zone free - never run); the projector's reference in `mm_release` (`mm_proj.c:386`); both in contexts that may sleep. F2 applies | M | rungs 2-4 |
| 21 | `vmspace_acquire_ref` | RAW `0x3133c0` (`:113`) | C1+C2 | LEDGER good (batch13/24); `0x3133c0-0x313404`: `cmpxchg` increment of `vm_refcnt (+0x2e0)` if > 0, no lock | L | rung 4 |
| 22 | `vm_map_lock_` | RAW `0x313460` (`:110`) | C2 | `(map, file, line)`: `sx_xlock(map+0x170, 0, file, line)` (or mutex `map+0x1a8` when `map+0x244 & 0x10`), `inc [map+0x1c0]`, `lock add [map+0x1c4]`; our map flag byte is 1 (set by `vmspace_exec` `0x31f228`) so the sx path | L | rung 3 |
| 23 | `vm_map_unlock_` | RAW `0x3134d0` (`:112`) | C2 | `0x3134d0-0x31354a`: `sx_xunlock(map+0x170, file, line)`; balanced with 22 | L | rung 3 |
| 24 | `vm_map_insert` | RAW `0x317370` (`:109`) | C2 | wrapper (8 args: `max`/`cow` at `[rbp+0x10/+0x18]`, prot/max are u16) -> `0x3149a0`. NONE/NONE (`max == 0`) takes `test r12w,r12w; je 0x314c4f` (`0x314bc1`): the Sony budget charge `0x312ce0(type, 2, size)` (keyed on the CALLING process `[cur+0x5c8]`) is skipped, so a 128 TiB entry is not billed. The insertion tail `0x314f18-0x3157e1` was only skimmed (calls: entry alloc, `0x8f2b30` x11, `0x315870`, ...). Result 0 / 1 (range) / 3 (overlap). Takes no map lock itself (we hold it) | M | rung 3 |
| 25 | `vm_map_remove` | ADAPTED (wait) over `0x31d7f0` | C2, not called by the chain | only `imports_complete()` non-NULL check (`proc_core.c:1300`) and test builds (`mm_selftest.c`). The kernel's own call inside `vmspace_free` uses the RAW entry, bypassing the adapter's 16 KiB guard: F2 | L (as import) | F2 patch |
| 26 | `kern_sigaction` | ADAPTED (signal) over `0x583680`, no scratch | **C4 in effect** | F1. Body facts `signal.md:42-56` (takes `proc+0x148` then `sigacts+0xcc0` itself: callers hold neither, true at `proc_start.c:75`) | blocker | F1 patch |
| 27 | `fpugetregs` | ADAPTED (fpu) over `0x74ce40` | C1 raw + C2 | WIDEN: raw returns `0x20001` on the console; adapter's premise check `0xa505f0(td) == pcb+0x1c0` never run; `xstate_get` reads `pcb_save` = pointer `0x148` (ps5_tables.c:281) | L-M | rung 7 |
| 28 | `fpusetregs` | ADAPTED (fpu) over `0x74d0a0` | C2 | on EVERY endpoint start: `register_xstate_ops` -> `xstate_set` (`proc_xstate.c:73`, `proc_start.c:155`). Adapter pre-checks Sony's errno cases (45 no XSAVE, 22 `extlen<0x40`/`>cap-0x200`/`xstate_bv & ~xcr0`), masks MXCSR on a private copy, calls `0x74ce40` first. Capacity `[0x39f5f08]` = 0x400 (static), CPUID size 0x340 [I: Zen 2]; live globals never captured (`fpu.md:41`). A bad image would #GP in XRSTOR at the next switch-in | M | rung 7 |
| 29 | `kern_thr_alloc` | ADAPTED (thread1) = `thread_alloc_charged 0xb88c20` + EPROCLIM check | C2 | `thread1.md:30-64`: bills the CURRENT process's uid word `proc+0x5c4`; refuses (EINVAL) when creator/target words differ or a `[proc+0x578]` object has type `0x2000100` (panic stub `0x5ca77b`). NEW_THREAD only | M (threads) | rung 10 |
| 30 | `thread_cow_get` | ADAPTED forwarder over `0xb88d50` | C2 | `thread1.md:91-94`: `td_ucred = crhold(src)`, `td_limit = lim_hold`, `td_cowgen` | L | rung 10 |
| 31 | `cpu_copy_thread` | ADAPTED (thread2) over `0xa50c70` | C2 | `thread2.md:21-50`: layout premise checked, copies pcb (0x1c0), FPU image, trapframe (0x110), sets `pcb+0x18 = fork_return thunk`, `td+0x480 = 1`, `td+0x488 = 0x202`; void, so a refusal leaves a half-built thread (tripwire counter) | M (threads) | rung 10 |
| 32 | `thread_link` | ADAPTED forwarder over `0xb881d0` | C2 | `thread1.md:84-89`; caller holds `proc+0x148` (`proc_thread.c:70-72`) | L | rung 10 |
| 33 | `sched_fork_thread` | RAW `0x6d0140` (`:88`) | C2 | own read: `child->td_lock = &<global>` (`0x6d0162`), copies priority/estcpu, no lock operation; called under `thread_lock(td)` (`proc_thread.c:81-83`) | L | rung 10 |
| 34 | `tidhash_add` | RAW `0xb8a7d0` (`:108`) | C2 | own read: takes/drops its own hash lock (`0x7ecec0` / tail `jmp 0x7ed6d0`) | L | rung 10 |
| 35 | `thread_single` | ADAPTED (thread2) over `0xb89350` | C2 | exec-in-place only (`proc_exec.c retire_siblings`); mode 1 only; polls with `pause_sbt` while siblings leave, caller must hold `proc+0x148` | M (exec) | rung 11 |
| 36 | `copyin` | RAW reviewed `0x28e4d0` | C1 | LEDGER good (batch3). Gate byte `[curproc+0x589]` makes it EFAULT (`signal.md:63`); in the chain only `vec_segemu.c:44,50` | L | rung 1 |
| 37 | `copyout` | RAW reviewed `0x28e420` | C1 | LEDGER good; only `vec_fast.c:363` (a failure just refuses the fast path) | L | rung 1 |
| 38 | `pmap_enter` | RAW `0x8e78f0` (`:81`) | C1 (loader pmap) + C2 | dead through `KI->`: `mm_proj.c:268-269` routes to `granule_op` (16 KiB granule). Real use = Ps5Mem `ps5_mm_enter` -> the same raw address (`mm_proj_target.inc:114-115`, `ps5_ram_enter_pa`). C1: MEMSELF (21 checks), MEMPROJ (24 checks, `core8-b`) on the LOADER's own pmap; LEDGER good. NOT yet on a pmap made by `vmspace_exec` for a never-run process. Sony's page-table pool "panics when empty" (`ps5_mm_adapt.h:7-9`, RA 2); domain 0 pool capacity 0x2031 (`FIRST_CORE_RUN.md:135`) | M | rung 4 |
| 39 | `pmap_remove` | **REFUSED thunk** (verdict 2 + adapter flag, `:85`) | C4 on KI, C1+C2 as raw | never reached: the PS5 projector calls raw `0x8e47e0` via `ps5_mm_remove` (16 KiB-aligned bounds enforced, `ps5_mm_adapt.c:71-81`); `mm_release` uses `granule_remove_all` = `ps5_mm_remove(0, 2^47)` (cheap: empty levels skipped, own read `0x8e4a70-0x8e4bb0`); MEMSELF/MEMPROJ C1. `imports_complete()` only checks non-NULL | L (dead) | none |
| 40 | `pmap_protect` | **REFUSED thunk** (`:82`) | C4 | dead on PS5 (`granule_protect` edits PTEs); no range-protect callee proven (`wait.md:30-33`); raw LEDGER good | L (dead) | none |
| 41 | `ia32_syscall` | NULL (optional) | C4-ish | `vec_entry_is_int80` returns 0 (`vec_syscall.c:30`): `int $0x80` keeps x86-64 semantics; on 10.60 `int $0x80` from 64-bit code is a #GP with error 0x402 (RA 6) | L | none |
| 42 | `update_gdt_fsbase` | NULL (optional) | C4-ish | only ia32/LDT processes (`vec_regs.c:105-123`); `proc_ldt_register` sets `native_tls = 0` | L | none |
| 43 | `update_gdt_gsbase` | NULL (optional) | C4-ish | as 42 | L | none |
| 44 | `ldt_set` | NULL (optional) | C4-ish | `modify_ldt` writes fail ENOSYS (`proc_xstate.c:112`) | L | none |
| 45 | `smp_rendezvous` | NULL (optional) | C4-ish | membarrier reports no command (`proc_xstate.c:195`) | L | none |
| 46 | `cpuset_setthread` | NULL (optional) | C4-ish | affinity recorded, not enforced (`proc_xstate.c:172`) | L | none |
| 47 | `thread_cow_free`, 48 `thread_free`, 49 `copyinstr`, 50 `_sleep` | RAW / ADAPTED | non-NULL check only | `imports_complete()` (`proc_core.c:1298-1305`) lists them; the chain never calls them (`thread_free`/`thread_alloc` have no caller in `core/`, `thread1.md:70-72,81`); `_sleep` is the host layer's (BOOT, A-BOOT) | L | none |

Not imports but on the chain (class): the CFI routes of the Linux vector (SYSCALL/FETCH/DISPATCH/TRAP/RETVAL/SENDSIG thunks `0x2b5aa8/0x2b5b58/0x2b5cf0/0x2bc5c8/0x2b3ba0/0x2aea38`):
install/readback/removal C1 (A-ROUTE, A-PREP); kernel -> hook calls with `rdi/rsi/rdx` unchanged C1 for `sy_call`, `sv_fetch_syscall_args`, `sv_set_syscall_retval`, `sv_trap`, `sv_sendsig`
and the ksiginfo fields on a real #PF (WIDEN "Routed ... cases", LEDGER `hook.*` and `kabi.offset.ksiginfo.*` good) - in a loader fixture process; the ctl vector's slot 210 through
FETCH+SYSCALL thunks end to end C1 (A-P9). Not yet seen with a Linux vector on an endpoint. Ps5Mem's raw entries (`pmap_invalidate_4k 0x8e2a40`, `pmap_invalidate_page 0x8e2ba0`,
`pmap_map_pa 0x8f2d80`, DMAP globals `0x39b1194/0x39b1198`, `kernel_pmap 0x39b0ef8`, pmap lock word `pmap+0x18`, PML4 pointer `pmap+0x20`, PV-free 16 KiB group PTE editing in `mm_pte.c`): C1 on the loader's pmap, C2.

## 4. kabi offsets and constants used by the chain (each once)

Value = `ps5_bound_table.h` unless "hand" (decided in `ps5_tables.c:279-288`). C1 = `kabi.offset.*` / `kabi.constant.*` LEDGER `good` (run id). C2 = I read the instructions that use it (cited). "I" = inference.

| field | value | class | evidence |
|---|---|---|---|
| `thread_td_proc` / `td_tid` / `td_ucred` / `td_state` / `td_pflags` / `td_pcb` / `td_frame` / `td_oncpu` / `td_retval` / `td_sigmask` | 0x8 / 0x9c / 0x140 / 0x400 / 0xec / 0x3f8 / 0x460 / 0x524 / 0x408 / 0x3b0 | C1 | LEDGER good (loop7, batch5/1/1/2/1/loop7/1/99/2) |
| `thread_td_startzero` / `endzero` / `startcopy` / `endcopy` | 0xe4 / 0x3b0 / 0x3b0 / 0x3f8 | C2 | `thread_create`: `bzero(td+0xe4, 0x2cc)` and copy `td+0x3b0, 0x48` (`0x477b3f-0x477b6e`, `thread1.md:40-41`); copy range excludes `td_pcb` |
| `thread_td_rb_list` / `rbp_list` / `rb_inact` | 0x3d8 / 0x3e0 / 0x3e8 | C2 | `RA 12-13` robust-list registration copies to `+0x3d8/+0x3e0/+0x3e8`; zeroed at `proc_thread.c:52-57` |
| `thread_td_name` | 0x294 | C2 | `RA 4` (`td+0x294`, 32 bytes), `sched_fork_thread` copies name at `0x6d020c-0x6d0212` |
| `thread_td_siglist` / `proc_p_siglist` | 0xa0 / 0x1b8 | C2 | `signal.md:26,31`; used by `vec_internal.h:177` |
| `thread_td_uticks` | 0x24c | C3 | read only when `k_UTICK_NS != 0` (it is 0: user-time accounting off) |
| `thread_td_emuldata` | 0x518 (hand) | **I** | positional; not zeroed by fork, never freed by the base kernel (`RA 4`); `thread_ctor` writes `+0x400,+0x524,+0x9c,+0x47c,+0xe0,+0x5a8,+0x5e8` and never `+0x518` (`thread1.md:52-53`), `thread_link` writes `+0x4b8,+0x4c0,+0x528`. First write `proc_core.c:668` on a stopped child. Not proven to be an unused slot |
| `thread_td_sa` | ABSENT | n/a | never dereferenced: `LKL_KABI_CAP_STACK_SYSCALL_ARGS` selects `lkl_fetch_syscall_args_stack(td, sa)` (`vec_build.c:45-47`), `amd64_syscall` passes `sa = [rbp-0x88]` (`0x42d08c-0x42d096`) |
| `proc_p_sysent` / `p_vmspace` / `p_flag` / `p_pid` / `p_mtx` / `p_threads` / `p_sigacts` / `p_numthreads` | 0xa00 / 0x200 / 0xb0 / 0xbc / 0x130 / 0x10 / 0xa8 / 0xb40 | C1 | LEDGER good (batch2/7/2/loop7/0/0/0/0); `vmspace_exec` writes `[p+0x200]` (`0x31f43f`) |
| `proc_p_comm` | 0x5dc | C2 | `RA 4` (31+1 bytes); written under the proc lock (`proc_start.c:188-201`) |
| `proc_p_emuldata` | 0xbb8 (hand) | **I** | FreeBSD-11 tail layout reproduces it: `p_md` 0xb48 (`md_ldt`, `RA 7`) +24 -> `p_itcallout` 0xb60 (0x40) -> `p_acflag` 0xba0 -> `p_peers` 0xba8 -> `p_leader` 0xbb0 -> `p_emuldata` 0xbb8 |
| `sigacts_ps_flag` / `sigacts_ps_mtx` | 0xca0 / 0xca8 (+0x18 lock word = 0xcc0) | C2 / C1 | `exit1` tests `& 5` of the parent's flag (`RA`/A-S4: flag cleared, child reaped); ps_mtx LEDGER good (batch0); `signal.md:105-109` |
| `sigaction_sa_handler` / `sa_flags` / `sizeof_sigaction` | 0 / 8 / 32 | C2 | `signal.md:51` (`0x58370d`, action 0x20: handler +0, flags +8, mask +0xc) |
| `fork_req_fr_flags` / `fr_pages` / `fr_procp` / `sizeof_fork_req` | 0 / 4 / 0x10 / 48 | C1 (use) | A-S4 `fork1 rc=0 child proc=...` used exactly these |
| `sysent_sy_call` / `sy_narg` / `sy_thrcnt`, `sizeof_sysent` | 8 / 0 / 0x2c, 48 | C1 | LEDGER good (loop7); `sy_thrcnt = SY_THR_STATIC (1)` is mandatory: `amd64_syscall` -> `syscall_thread_enter 0x901fa0` PANICS (`ud2`) on a dynamic entry (KNOWN_FACTS m3j; A-P9 proves slot 210) |
| `sysentvec_sv_size` / `sv_table` / `sv_fetch_syscall_args` / `sv_set_syscall_retval` / `sv_maxuser` | 0 / 8 / 0xb0 / 0xa8 / 0x70 | C1 | LEDGER good (loop7) |
| `sysentvec_sv_sendsig` / `sv_trap` | 0x30 / 0xf0 | C1 | LEDGER good (batch91) via routed hooks |
| `sysentvec_sv_thread_detach` | 0xe8 | C2 | `0xb89f2b-0xb89f91`; kept native (N1) |
| `sysentvec_sv_minuser` | 0x68 (hand) | **I** | zero on every stock vector (data `0x1a7a850+0x68`, `0x1a7a6d8`, `0x27ae240`: read from the image); RA 3 "candidate [inferred]". Only feeds `vmspace_exec(p, minuser, maxuser)`; 0 is FreeBSD's value |
| `sizeof_sysentvec` (0x120) | hand | C2 | RA 3 (copy extent, self pointer at `+0x108`); `vec_clone` (`core/entry/vec.c:29`). `+0xe0/+0xe8/+0xf0` are 0 in the three stock images (read), so the clone's `+0xe0` bootstrap hook is NULL |
| `syscall_args_code` / `callp` / `args` / `narg` | 0 / 8 / 0x10 / 0x50 | C1 | LEDGER good (loop7); `original_code` ABSENT |
| `trapframe_tf_*` (rdi 0, rsi 8, rdx 0x10, rcx 0x18, r8 0x20, r9 0x28, rax 0x30, rbx 0x38, rbp 0x40, r10 0x48, r11 0x50, r12..r15 0x58..0x70, trapno 0x78, fs 0x7c, gs 0x7e, addr 0x80, flags 0x88, es 0x8c, ds 0x8e, err 0xe0, rip 0xe8, cs 0xf0, rflags 0xf8, rsp 0x100, ss 0x108), `sizeof_trapframe` 272 | as listed | C1 | LEDGER good for every field (loop7/batch2/3/91). Not a FreeBSD-11 frame: ten saved MSR qwords occupy `0x90-0xd8` (section 5.5) |
| `pcb_pcb_flags` | 0x100 | C2 (not in LEDGER) | `doreti` `test [curpcb+0x100],1` (`0x252512`), syscall entry `and [pcb+0x100], ~1` (`0x252971`), `cpu_switch` `or [oldpcb+0x100], 1` (`0x24b3c7`), RA 6 "bit 0 = full-iret" |
| `k_PCB_FULL_IRET` | 1 | C2 | same three sites |
| `pcb_pcb_fsbase` / `gsbase` | 0x40 / 0x48 | C1 | LEDGER good (batch2); `doreti` loads FSBASE from `[curpcb+0x40]` (`0x252546-0x25254e`) and KGSBASE from `[curpcb+0x48]` (`0x252582-0x25258a`) |
| `pcb_pcb_save` | 0x148 (hand) | C2 | pointer, equal to the inline area `pcb+0x1c0` outside an fpu_kern section (`fpu.md:26`) |
| `k_UCODESEL` / `UDATASEL` / `UFSSEL` / `UGSSEL` | 0x43 / 0x3b / 0x13 / 0x1b | C1 + C2 | LEDGER good (loop7); the syscall stub writes cs `0x43`, ss `0x3b` (`0x252aac`, `0x252aa0`) and the no-segments path ds/es `0x3b`, fs `0x13`, gs `0x1b` (`0x2526ef-0x252703`) |
| `k_TF_HASSEGS` | 1 | C2 | tested at `0x252523`, set at `0x25274b`, `0x252b0d`; clear = default selectors via `0x2526ef` |
| `k_TDP_EXECVMSPC` | 0x40000000 | C2 | `vmspace_exec` `or byte [td+0xef], 0x40` (`0x31f45d`) |
| `k_TDS_CAN_RUN` / `k_SRQ_HOLDTD` | 2 / 0 | C2 + C1 (A-S4) | `choosethread` stores 2 (`0x6bd110-0x6bd151`); `sched_add` stores 3 itself (`0x6d1835`) |
| `k_P_HADTHREADS` | 0x80 | C2 | `thread_single` clears `0x80` (`0xb8941a-0xb894aa`), `exit1` tests it at `0xbd7ef7` |
| `k_PS_NOCLDWAIT` (+ `VEC_BSD_PS_CLDSIGIGN 4`) | 1 (+4) | C1 | A-S4: `kproc sigacts flag 0x1 -> cleared`, child reaped (exit1 reparents on `& 5`, `0xbd8a6d`) |
| `k_SA_NODEFER` / `k_PCATCH` / `k_LKL_KICK_SIG` / `k_T_PAGEFLT` / `k_SYSENT_NARG_SIZE` / `k_SY_THR_STATIC` | 0x10 / 0x1000 / 126 / 12 / 4 / 1 | C2 | signal.md:54,116; `_sleep` `0xc020d0` priority `0x1000` (BOOT answer Q5, A-BOOT); T_PAGEFLT 12 read by LEDGER `ksi_trapno` (batch91) |
| `k_UTICK_NS` / `k_LDT_MAX` | 0 / 0 (hand) | n/a | features off: no user-time accounting; LDT default 512 |
| `pcpu_pc_curthread` | 0 | C1 | LEDGER good (loop7); `vec_curthread` reads `%gs:0` |
| `pmap_pm_stats` / `vmspace_vm_pmap` / `vmspace_vm_map` / `mtx_mtx_lock` | 0x50 / 0x2e8 / 0 / 0x18 | C1 / C2 | LEDGER good (batch8/8/0); `pmap_remove` reads `[pmap+0x50]` (resident groups, `0x8e4819`) and the leaf decrements it per group (`0x8e598f`) |
| `ksiginfo_*` | 0x10 / 0x18 / 0x28 / 0x38 | C1 | LEDGER good (batch91), real #PF through the routed sendsig |
| `capabilities` | `STACK_SYSCALL_ARGS` | C2 | `0x42d08c-0x42d096` |

## 5. Deep dives

### 5.1 `vmspace_exec 0x31f140` (own disassembly, `dis 0x31f140-0x31f484`)

Not the FreeBSD 11 function. In order:
1. `uma_zalloc(vmspace_zone, 0, 2)` (`0x31f182`), `pmap_pinit(vm+0x2e8)` (`0x31f194`); failure frees the vmspace and returns ENOMEM (12).
2. Initialises the map in place: `[vm+0x20] = minuser`, `[vm+0x28] = maxuser`, map flag byte `[vm+0x244] = 1`, `[vm+0x1d8] = pmap`, `[vm+0x2e0] = 1` (refcount). The map's sx lock is not initialised here: the zone's `uminit` does (as FreeBSD `vm_map_zinit`) [I].
3. **GPU IOMMU PASID bind.** `0x31f2bf-0x31f2e6`: if the global at data `0x3424620` (a process pointer) is non-NULL and its `p_vmspace` differs from the new one, call `0x51ffc0(pmap, vm+0x564)` = `sie_iommu_bind_pasid` (string at `0x10c9362`): allocate a PASID from a bitmap in the global at `0x34ed8f0` (`+0x60948..0x60960`), then for every active GPU device (list `[g+0xb8]`, flag `[dev+0x6084] != 0`) `0x5200f0(dev, pasid, pmap+0x28 = CR3)` -> `0xc12c00`/`0xc12b00`. **An error from either is a PANIC** (`0x520165-0x5201a0` -> `0xc951a0`, codes 0x45/0x49, `ud2`); PASID exhaustion only returns 35 (printf, then `vmspace_exec` frees and returns ENOMEM, N4). Every PS5 exec does this; our context differs only in being a kernel-forked process of the `lkl` kproc. `pmap_remove` has a matching tail hook `0x5204a0(pasid, sva, eva)` when `[pmap+0x27c] != 0` (`0x8e4de6-0x8e4df6`) and the destroy path (`0x40e500`) unbinds.
4. Copies `[old_vmspace+0x2a8]` into `[new+0x2a8]` (a Sony per-vmspace field).
5. Runs the event list `process_exec_switched_vmspace` (name at `0x108e5c0`, found by `0x759630`, run count `+0xc`, entries skipped at priority -1, list lock `+0x28` dropped around each call): handlers are called `h(arg, p, newvm, &err)` through a CFI check against the 8-entry table at `0x2ae150`. Two Sony handlers exist (registrars `0xa02700`, `0xc833d0`, priority `0x2710`; thunks `0x2ae168` -> `0xa02740`, `0x2ae178` -> `0xc83410`). `0xa02740` returns at once when `[p+0x570] == NULL`; otherwise it reads a per-process Sony object (`+0x118`, `+0x13c`, `+0x38`, `+0x130`...) and may call `0xa02880`/`0xa03280`. `0xc83410` hashes `p` via `0x9f94b0` and compares against four global slots under a mutex. **`[p+0x570]` of an endpoint (a `fork1` child of the kproc) is unknown**; error from a handler (`[rbp-0x34]`) frees the new vmspace and returns it.
6. Success: `[p+0x200] = newvm` (`0x31f43f`); if `curthread->td_proc == p` -> `pmap_activate(curthread)` (`0x8e4060`, CR3 switch); `td_pflags |= TDP_EXECVMSPC` on the CALLING thread (`0x31f45d`, unconditional). The old vmspace is NOT freed (the core frees it: `proc_start.c:104`) and `TDP_EXECVMSPC` is cleared by the core only when `proc == curproc` (`:102-103`): true for both callers (`lkl_endpoint_start`, `proc_exec_inplace`).
Verdict: **disassembly-proven shape, never executed in the chain; first execution can panic only in the PASID bind (device-specific failure) or through an unknown `[p+0x570]` object.** Retire: ladder rungs 1-2 (read-only probe of `[kproc+0x570]`, `[p2+0x570]`, `[0x3424620]`, the PASID bitmap words and the device list flags; then `vmspace_exec`/`vmspace_free` in the child's own context before returning).

### 5.2 `vm_map_insert` / `vm_map_lock_` / `vm_map_unlock_` / `vm_map_remove`

See rows 22-25 and F2. The placeholder is a PROT_NONE / max NONE object-less entry (`proc_start.c:82-85`: NOT `MAP_NOFAULT`, whose faults panic); with `max == 0` the Sony budget charge is skipped (`0x314bc1`); the sx map lock is the stock Sony wrapper (`vm_map_lock_` signature `(map, file, line)` verified: `0x313460` passes `file`/`line` to `_sx_xlock` as `rdx/ecx`, opts 0). `vm_map_unlock_` mirrors it (`0x3134d0`). The only hazard is the unaligned bounds (F2).

### 5.3 `vmspace_acquire_ref` / `vmspace_free` / process exit

`vmspace_acquire_ref(proc)` `0x3133c0`: `cmpxchg` increment of `[vm+0x2e0]` when > 0, re-check `[p+0x200]`, else drop and return NULL. The projector holds that reference from `mm_attach` (`mm_proj.c:233`) until `mm_release` (`:386`). `exit1` -> `vmspace_exit 0x313280`: with refcount >= 2 it only repoints `p_vmspace` to `vmspace0`, `pmap_activate`s, and decrements (`0x3132b0-0x3132ea`); with 1 it runs the full teardown. The endpoint's vmspace therefore normally dies in `mm_release`, i.e. on whichever core thread holds the CPU lease when Linux releases the mm (not the exiting thread): `pmap_remove(0..2^47)` + `vmspace_free` (destroy: `0xab5d70`, `vm_map_remove` raw, `0x40e500`, `pmap_release 0x8e42b0`, zone free; all sleepable, no lease-dropping needed but the lease stays held across them [I: bounded]). Failure mode to watch: a start that fails after `attach` (the ref survives) - then `exit1` leaves the vmspace to a later `mm_release`.

### 5.4 `pmap_enter` / `pmap_remove` / `pmap_protect`: what the core calls vs Ps5Mem's entries

* `KI->pmap_enter/remove/protect` (`mm_proj.c:301,322,335,337,385`) are the 4 KiB path. On the PS5 `one_op` returns `granule_op(vp, o)` first (`mm_proj.c:268-269`) and `mm_release` calls `granule_remove_all` (`:382-383`), both constant-folded, so `pmap_remove`/`pmap_protect` (REFUSED thunks) are never called; the table counts them as the "2 refused" of A-S4 / A-ROUTE.
* The PS5 projector calls Ps5Mem's wrappers: `ps5_mm_enter` (`ps5_mm_adapt.c:60-69`: 16 KiB-aligned `va`, prot with READ, returns 0/12/22) -> raw `0x8e78f0`; `ps5_mm_remove` (`:71-81`: both bounds 16 KiB aligned else 22 and NOTHING is called) -> raw `0x8e47e0`; `ps5_pte_*` (`mm_pte.c`): walks the page tables through the DMAP formula over `0x39b1194/0x39b1198` under the pmap lock word `pmap+0x18`, rewrites V/U/RW/NX of single PTEs with `cmpxchg`, `pmap_invalidate_4k 0x8e2a40` / `pmap_invalidate_page 0x8e2ba0`. Donated RAM maps through `ps5_ram_enter_pa` with a stack copy of an unmanaged descriptor (`ps5_ram.c:437-486`). MEMSELF/MEMPROJ (C1) ran all of this on the loader's own pmap: PTEs `...25 / ...27 / ...25 (NX clear) / ...21` (R, RW, RX, hole), `resident_count` +1 per group, `memproj done: 24 checks`.
* Own read confirming the semantics the wrappers rely on: `pmap_remove` skips empty PML4/PDP/PD entries (cost of `(0, 2^47)` on an empty hierarchy is 256 PML4 probes), the 4 KiB loop ends only on `cursor == end` (so 16 KiB alignment is mandatory), the leaf clears 4 PTEs and decrements `resident_count` once per group, unmanaged PTEs (no 0x400 bit) skip the `PHYS_TO_VM_PAGE`/pv work, emptied page-table pages are freed.
* What is NOT proven: any of it on a pmap created by `vmspace_exec` for a process that never ran (rung 4); the GPU-PASID TLB hook `0x5204a0` inside `pmap_remove` for such a pmap (`[pmap+0x27c] != 0`).

### 5.5 `thread_cow_get` / `kern_thr_alloc` / `thread_link` and the NEW_THREAD sequence

`proc_thread.c:32-98` follows Sony's `thread_create`/`kthread_add` order (`thread2.md:32`, `thread1.md:123`): `kern_thr_alloc` (charged allocation) -> zero `[0xe4,0x3b0)` -> copy `[0x3b0,0x3f8)` -> `td_proc` -> robust lists 0 -> `thread_cow_get` -> `cpu_copy_thread` (copies parent pcb/frame; sets the child resume context) -> `cpu_fork_kthread_handler(newtd, lkl_thread_start, ep)` (overwrites `pcb+0x18/+0x30`: correct order) -> `thread_link` under `proc+0x148` -> `thread_lock(td)`, `sched_fork_thread`, unlock -> `tidhash_add` -> `thread_lock(newtd)`, `TDS_CAN_RUN`, `sched_add`, unlock. Locks: `proc_plock` outside `thread_lock` (FreeBSD order); each unlock re-reads `td_lock`. Known behavioural differences from Sony's `thread_create` that the core does not reproduce (`thread1.md:124-126`): the stopped/traced-process inheritance bits (`td_flags 0x88`, `td+0x2c1 |= 2`), `0xa36870(newtd, p)`, `vm_domain_policy_copy`. Everything C2/C3; no console run; only multi-threaded programs reach it.

### 5.6 The return to user mode: sysret or iret, selectors, trapframe, fs/gs bases

* **A freshly created thread returns through iret, never sysret.** `fork_trampoline 0x24fba0` calls `fork_exit` and then `jmp 0x2524d0`, the common user-return path: with `cs & 3`, `cli`, AST check (`td_flags (+0xe4) & 0x10800` -> `ast 0x511930`, loop), then `r8 = gs:0x20` (curpcb): if `pcb_flags & 1 (PCB_FULL_IRET)` the segment/base block runs (`0x252512-0x25259e`), if `tf_flags & 8` the ten MSRs are rewritten (`0x2525a5-0x25268c`), GPRs are popped from the frame, `swapgs`, `add rsp, 0xe8`, `iretq` (`0x2526e2-0x2526ed`). `sysretq` only exists at the end of the SYSCALL exit (`0x252c97`, taken when `PCB_FULL_IRET` is clear and no AST is pending; r8-r10 zeroed), and our `lkl_vec_regs_to_tf` sets `PCB_FULL_IRET` on every kernel->user transition it serves (`vec_regs.c:97`; `vec_dispatch.c:697` in the no-task path), so after the first Linux-served entry the return is always `iretq`.
* **Frame written by `proc_frame_init` (`proc_start.c:34-55`):** zero all 272 bytes; `tf_cs = UCODESEL 0x43`, `tf_ss = UDATASEL 0x3b`, `tf_ds = tf_es = 0x3b`, `tf_flags = TF_HASSEGS (1)`; then `lkl_vec_regs_to_tf`: GPRs, `tf_rip`, `tf_rsp`, `tf_rflags = (rflags & 0x40dd5) | 0x202` (IF forced on, IOPL/NT/RF/VM dropped; `LKL_VEC_RFLAGS_USER/FIXED`, `lkl_vec.h:71-72`), cs/ss kept when Linux hands its own `0x33/0x2b` (counted in `sel_rejects`), `PCB_FULL_IRET` set BEFORE the bases (`vec_regs.c:97`), `pcb_fsbase/pcb_gsbase` (`+0x40/+0x48`) from `regs.fs_base/gs_base` when they differ and are `< 0x7ffffffff000`, `tf_fs = 0x13`, `tf_gs = 0x1b` for a 64-bit task (0 selector = base-driven). Offsets: `tf_rip 0xe8`, `tf_rsp 0x100`, `tf_rflags 0xf8`, `tf_cs 0xf0`, `tf_ss 0x108`, `tf_fs 0x7c`, `tf_gs 0x7e`, `tf_es 0x8c`, `tf_ds 0x8e`, `tf_flags 0x88`: all C1 (LEDGER) and consistent with the instructions above.
* **Why `tf_flags` must carry TF_HASSEGS and not bit 8:** with HASSEGS clear `doreti` rewrites ds/es `0x3b`, fs `0x13`, gs `0x1b` over the frame (`0x2526ef`), and with bit 8 set it would `wrmsr` `0xc0000110-0xc0000117` from the zeroed `0x90-0xd8` area (they are saved by the syscall stub at `0x252988-0x252a88` and restored only if bit 8 is set; the stub itself writes `tf_flags = 1` at `0x252b0d`). Our frames never set 8, which is also what the syscall path produces.
* **fs/gs:** the doreti block does `mov fs, [tf_fs]`; only if the selector is exactly `0x13` it `wrmsr`s `FSBASE` from `[curpcb+0x40]`; for `gs` it loads the selector and writes `KGSBASE` from `[curpcb+0x48]` only if the selector is `0x1b`. `update_gdt_fsbase/gsbase` (32-bit TLS descriptors) are NULL on the PS5 (rows 42-43), so ia32 TLS is unavailable.
* **wrfsbase/rdfsbase:** the 10.60 kernel image has none (byte scan of `[0, 0xcc0000)` for `F3 [REX.W] 0F AE /0..3` = 0 hits) and no `mov cr4` sets bit 16 (`cr4` writes at `0x1b27b7`, `0x24bcd6`, `0x60f77a`, `0x74c8bc` OSXSAVE, `0x829167` PGE, `0x82917c` PCIDE, `0x82a05f/62` PGE toggle, `initializecpu 0x8532d0-0x85332a`: OSFXSR/OSXMMEXCPT 0x600, SMEP/SMAP, UMIP). CR4.FSGSBASE is therefore off (static image; the live CR4 was not read [I]): `vec_fsgsbase_enabled()` is 0, `vec_sync_user_bases` is a no-op, a user `wrfsbase` raises #UD, and the pcb is the single authority for the bases (every switch-out marks the old pcb FULL_IRET, `cpu_switch 0x24b3c7`). A static glibc/musl uses `arch_prctl(ARCH_SET_FS)`, which Linux turns into `regs.fs_base` -> `pcb_fsbase`. The LKL guest advertises no FSGSBASE hwcap (no `HWCAP2` in `kernel/arch/lkl`).
* **The two 5.0 s early double faults executed `rdfsbase`** (pf86 rip `ffffff8023d2ec30`, pf105 rip `ffffff801ce55b60`, crash records in `collect-pf95b`; the pf105 release `lkl-core.elf` symbolises it: base `ffffff801cdbd000`, rip = `lkl_vec_regs_from_tf+0x1e0`, the unique `je` at `+0x156` -> `+0x1e0` matching the record's last-branch pair, `rdfsbase %rdx` as the target instruction; the stack words resolve to `lkl_sv_trap+0x84/+0xe0` and `lkl_pf_active`, i.e. the first user trap of a pf-active window).  That path only runs when `vec_fsgsbase_cache` is positive, i.e. when `mov %cr4` returned bit 16 on the CPU that initialised the cache, which the static image says nothing sets [I]; the live CR4 is still unread.  What is not known: why the cache was positive in those two sessions (a CPU whose CR4 differs, a CR4 the hypervisor shows differently, or a clobbered cache word), and whether the fault was a kernel #UD whose fatal path then double-faulted (the record is written at the first fault, `panicstr` stays 0) or something else at that instruction.  `vec_sync_user_bases` now reads FSBASE with `rdmsr 0xC0000100`, as Sony's own `cpu_switch` does (`0x24baa8`; the image has no `rdfsbase` at all): valid at CPL0 whatever CR4.FSGSBASE is, which removes the fault if it was a #UD [I].  Never run on the console.
* **First user page fault** (the entry's first instruction fetch): `trap()` calls `[p_sysent+0xf0]` at `0x42c032` behind the CFI range check `0x42c011-0x42c029` (table `[0x2bc580, +0x686*8)`, our TRAP thunk `0x2bc5c8` is inside) with `rdi = td`; return 0 jumps to `0x42c347`, SKIPPING `userret` (`0x42c33c-0x42c342`), so pending ASTs are served by the doreti loop. #GP/#UD/#BP/#DE do not reach `sv_trap` (RA 6): they go `trap()` -> `trapsignal` -> `sv_sendsig` (E27, unobserved).
* **Syscall entry for the Linux vector:** `amd64_syscall 0x42cfb0` -> fetch at `0x42d096` (CFI range `0x42d068-0x42d086`, `rdi = td`, `rsi = &sa`), then the dispatcher via `sy_call` (CFI range, `sy_thrcnt` static). `lkl_dispatch` (`vec_dispatch.c:684`) writes every register and returns EJUSTRETURN; `lkl_set_syscall_retval` (`vec_syscall.c:99`) ignores it.
* Residual risk: low. The frame, selectors and bases are the same values the kernel's own entry stubs write; the open items are C1-by-analogy only (never executed for an endpoint).

### 5.7 Exit path: what can sleep, what locks it takes

`endpoint_exit` (`proc_exit.c:13-81`) runs on the endpoint's own thread, on its kernel stack, inside a host entry frame (`vec_dispatch.c:612-625`), holding no BSD lock. Order and blocking behaviour:
`lkl_ext_user_take_lifecycle`/`lifecycle_started`/`set_signal_notifier`/`unbind` (Linux API: take the CPU lease through DEAD-aware host waits; sleeping is expected) -> `proc_lock` (BSD MTX_DEF `proc_g.lock`, short) -> `proc_bump_exit_gen` (`wait_mtx` + `wakeup`) -> `proc_ep_release_resources` (LKL stack back to the pool) -> `kern_thr_exit` (locks `proc+0x148` itself, row 18) -> `proc_vp_drop` (`proc_call_nounwind`: host mutex of the vmproj; when Linux still holds the projection it leaves the destroy to the reaper) -> `exit1` (row 17: takes `proc+0x148`, `thread_single`, sleeps in `_sleep(..., 0x5c, ...)` waiting for `p_lock`, runs the `process_exit` event list incl. the core's BIND handler, which returns immediately for any proc but the controller, `ps5_exit.c:117-123`, called without a CFI check `0xbd8153`).
* No lock is taken by us across a Sony call that consumes it. Reviewed pairs (the `eventhandler_deregister` class): `thread_single` (drops and retakes the proc lock; adapter requires the caller to hold it); `kern_sigaction` (takes both locks itself; callers hold none); `tdsignal` (needs the proc lock held, keeps it); `sched_add` (own run-queue lock only, row 5); `sched_fork_thread`/`tidhash_add`/`thread_link` (no caller lock consumed); `vm_map_lock_/unlock_` (balanced pair, `vm_map_insert` does not unlock); `kern_thr_exit`, `exit1` (lock internally; callers hold none); `vmspace_exec` (only the event-list lock, dropped around each handler: a handler that sleeps is allowed). `ps5_exit.c:ps5_exit_unbind` already carries the fix for the one double unlock found earlier.
* Sleeps that matter: `exit1` and the reaper's `kern_wait6` sleep interruptibly with `PCATCH` (`_sleep` priority `0x105c`, `0xbd93e6`), the Linux projection release runs `vmspace_free` (sleepable) under the CPU lease of a lease-holding kthread (stalls Linux for the duration, never deadlocks with the exiting thread: the exiting thread no longer needs the lease after `lifecycle_started`).
* The one hazard in this stage is F2 (a destroyed vmspace whose page-table pages were not emptied).

## 6. The 10 most likely first-run failures (ranked)

| # | failure | trigger | symptom | likelihood | retire |
|---|---|---|---|---|---|
| 1 | **F1** `kern_sigaction` ENOSYS | first `lkl_endpoint_start` | `lkl_endpoint_create` returns 78; ring `ps5: kern_sigaction refused sig=1: no scratch page supplied by the core`; PID 1 never starts; no panic | certain | F1 patch; `tests/ps5_p3_sigaction_scratch.c --expect-fixed`; rung 5 |
| 2 | `[curproc+0x589]` gate byte: Sony copyin/copyout answer EFAULT | first scratch-based `kern_sigaction` after F1 (and every `vec_segemu`/`vec_fast` user copy) | `kern_sigaction` returns 14; endpoint start fails; fast path refuses silently | medium | rung 1 probe of `[kproc+0x589]`/`[p2+0x589]`; if set, the scratch route is unusable and the sigacts transcription (F1 alternative) is required |
| 3 | `vmspace_exec`: GPU IOMMU PASID bind panic or unknown `[p+0x570]` handler object | first `proc_new_vmspace` | kernel panic (`0xc951a0` codes 0x45/0x49) or `vmspace_exec` ENOMEM/handler error -> `PS_VM` | low-medium, severity high | rungs 1-2 |
| 4 | F2 placeholder bounds at final `vmspace_free` | first process whose pmap still has page-table pages at destroy (mm_release skipped, unbalanced page-table counts, vm_map_remove ever called on it) | kernel hang or memory corruption in `pmap_remove` | low-medium, severity catastrophic | F2 patch; `tests/ps5_p3_placeholder_align.c --expect-fixed`; rung 3 (aligned) |
| 5 | first `pmap_enter` into an exec'd, never-run pmap (page-table pool, `ps5_ram_enter_pa` descriptor, PASID TLB hook `0x5204a0` inside later removes) | first user page fault (entry instruction fetch) -> `lkl_sv_trap` -> Linux -> `mm_project` | `pmap_enter` panics when the page-table pool is empty (`0x8f7460`); otherwise `-ENOMEM` loops | low (pool 0x2031 pages), severity high | rung 4 |
| 6 | `fpusetregs`/`fpugetregs` at publish | every endpoint start (`proc_publish`) | start fails `PS_XSTATE` (22/45) or XRSTOR #GP at the first switch-in (kernel panic) if the image is malformed | low-medium | rung 7 (round trip in the child with MXCSR garbage, `fpu.md` Q4) |
| 7 | Routed hooks first called with a Linux endpoint vector: TRAP/FETCH/DISPATCH/RETVAL/SENDSIG thunks | first user fault/syscall | CFI miss = `0x48e100` + `ud2` if a slot ever holds a non-thunk (the F-checks in `ps5_attach_run`/route install prevent it); #GP/#UD signal path (E27) unobserved | low (C1 for the same routes on a fixture process) | rung 6 |
| 8 | reaper `kern_wait6(P_ALL, WEXITED\|WNOWAIT)` blocking + wakeup | first endpoint exit | zombie never reported (reaper asleep on the parent-proc channel), `FINI` EBUSY, `nlive` leak | medium | rung 9 |
| 9 | `td_emuldata 0x518` / `p_emuldata 0xbb8` inferred slots | `do_fork` stores (`proc_core.c:665-668`) before the child runs | silent corruption of a Sony field if the slot is not free; `vec_ktask_of` guards readers | low | rung 1 read-back on a stopped child |
| 10 | NEW_THREAD adapters and `sv_thread_detach` (N1) | first multi-threaded program | `kern_thr_alloc` EINVAL (pairing/special-type refusal) or EPROCLIM 67, `cpu_copy_thread` refusal tripwire (half-built thread started), sibling Linux tasks not detached at exit | medium for threaded programs only | rungs 10-11 |

Also watched (no rank): `vm_map_insert` tail path (row 24), PASID ceiling (N4), `kstack_pages` default for endpoint threads running Linux start code on their kernel stack (probe `td2->td_kstack_pages`, LEDGER good offset 1144), Linux `rdfsbase/wrfsbase` use by a program that reads CPUID (#UD).

## 7. Console ladder (smallest first)

Every rung = one boot, bounded, a ring dump; the child runs in the `lkl` kproc as in stage 4 (`ps5_proctest.c`) so no Linux is needed until rung 8. "New code" = a proposed extension of `ps5_proctest` (flags in the stage argument); none exists yet.

| rung | what runs | imports newly exercised | expected ring evidence | failure = |
|---|---|---|---|---|
| 0 | stage 4 as is (done: A-S4) | fork1, cpu_fork_kthread_handler, thread_lock_flags_, sched_add, mtx_unlock_spin_flags_, exit1, kern_wait6 (P_PID), mtx*, wakeup, pause_sbt | `reaped pid N status 0` | - |
| 1 | read-only probes on the stopped child (no new import): `[kproc+0x589]`, `[p2+0x589]`, `[p2+0x570]`, `[p2+0x3c0]` (proc descriptor: P_ALL skips children with one, `wait.md:76`), `td2+0x518`, `p2+0xbb8` before/after our stores, `[p2+0xa00]`, `td2->td_kstack_pages`, data `[0x3424620]`, `[0x34ed8f0]+0x60948..0x60960`, device list flags `[dev+0x6084]`, `[0x1a9e1b8]` | none (copyin/copyout gate byte) | values on the ring | decides F1 route (2), rung 2 safety (3), N4 |
| 2 | in the child's start function: `vmspace_exec(p2, 0, 0x800000000000)`, clear TDP_EXECVMSPC, `vmspace_free(old)`, then `exit1` | vmspace_exec, vmspace_free (destroy of a fork vmspace) | child reaped; PASID bitmap and domain-0 free counters back to baseline | panic -> section 5.1 |
| 3 | + `vm_map_lock_`, `vm_map_insert(NONE/NONE, [0x4000, 0x800000000000))` (the F2-fixed bounds), `vm_map_unlock_`, then `exit1` (vmspace destroyed with the entry, EMPTY pmap) | vm_map_lock_, vm_map_insert, vm_map_unlock_, vm_map_remove (kernel-internal) | `vm_map_insert` rc 0; reaped | hang/panic -> F2 shape wrong |
| 4 | + `vmspace_acquire_ref`, `ps5_mm_enter` of one donated/page-block granule at a stack-chunk VA of the exec'd pmap, `ps5_pte_set` R/RW/RX/hole, `ps5_mm_remove(0, 2^47)`, `vmspace_free(ref)`; run in BOTH orders (release before `exit1`, after `exit1`); read `resident_count` (`pmap+0x50`) before/after | vmspace_acquire_ref, pmap_enter/remove (raw) on an exec'd pmap, mm_release ordering | `resident` back to baseline, page-table pages freed (domain-0 free count) | panic/hang -> pool, PASID TLB hook, F2 landmine |
| 5 | F1 scratch: `catch_all_signals` (124 x `kern_sigaction`) in the child on the exec'd vmspace, then read `sigacts` caught bits | kern_sigaction (adapter + scratch), copyin | `sigaction_calls 124`, no refusals | F1 route wrong / gate byte |
| 6 | first user entry WITHOUT Linux: child returns from its start function into a hand-placed 1-page user program (`syscall; jmp .-2`) with `p_sysent = Linux vector` (PREPARE routes) and no ktask (`vec_usable` false: `lkl_dispatch` answers `-ENOSYS` with FULL_IRET, `vec_dispatch.c:694-699`); the runner then `tdsignal(td2, SIGKILL)` under the proc lock and reaps | fork_exit tail, doreti iret, selectors/bases, FETCH/DISPATCH/RETVAL thunks, tdsignal, exit via AST | `vec_stats.syscalls > 0`, `no_task > 0`, child reaped | #GP on iret (selectors), CFI miss, hang in doreti |
| 7 | `xstate_set`/`xstate_get` round trip on the child (`fpusetregs` with the Linux default image, MXCSR with reserved bits, zero header) | fpugetregs, fpusetregs | `copy_refused 0`, masked MXCSR read back | `PS_XSTATE`, XRSTOR #GP |
| 8 | Linux booted; PID 1 = a static ELF that does `write(1, ..)` and `exit_group(0)` (stage 3 + disk, `LKL_BOOT_F_TRACE`) | the whole chain incl. first user #PF -> `sv_trap` -> Linux -> `mm_project`, `mm_attach`, publish, EXIT lifecycle, reaper `kern_wait6(P_ALL, WNOWAIT)` blocking (row 15) | endpoint RUNNING, trace `syscall write`, exit 0, `reaped`, FINI 0 | rung-6/4 findings reappear here |
| 9 | reaper variants: two children exiting while the reaper blocks; child exit with a Linux parent | kern_wait6 blocking path, wakeup by exit | all reaped in order | EBUSY at FINI |
| 10 | NEW_THREAD: in the proctest child create a sibling with the proc_thread.c sequence (no Linux): sibling returns, `kern_thr_exit`; then the child `exit1`s | kern_thr_alloc, thread_cow_get, cpu_copy_thread, thread_link, sched_fork_thread, tidhash_add, kern_thr_exit (non-last) | stats `copy_refused 0`, EPROCLIM boundary at `max_threads_per_proc` | refusal lines, hang at exit |
| 11 | exec in place with a sibling: `thread_single(SINGLE_EXIT)` then a second `vmspace_exec` + old-vmspace destroy through the projector retire path | thread_single, vmspace_exec (second), F2 landmine in its real setting | exec returns, siblings gone | EBUSY/hang |

Import order, smallest first (cumulative): mtx*/wakeup/crhold/crfree/pause_sbt (BOOT) -> fork1, cpu_fork_kthread_handler, thread_lock_flags_, sched_add, mtx_unlock_spin_flags_, exit1, kern_wait6(P_PID) (stage 4) -> copyin/copyout gate probe -> vmspace_exec + vmspace_free -> vm_map_lock_/insert/unlock_ -> vmspace_acquire_ref + pmap_enter/remove on an exec'd pmap -> kern_sigaction -> fpugetregs/fpusetregs -> tdsignal + first user return/syscall via the routed thunks -> kern_wait6 blocking -> kern_thr_alloc/thread_cow_get/cpu_copy_thread/thread_link/sched_fork_thread/tidhash_add/kern_thr_exit -> thread_single.

## 8. Open questions (cannot be answered offline)

1. `[kproc+0x589]` / `[endpoint+0x589]` (copyin gate), `[endpoint+0x570]`, `[0x3424620]`, PASID bitmap/device list state (rung 1).
2. Live CR4 (FSGSBASE), live `xcr0`/`[0x39f5f08]`/`[0x39f5f04]` (fpu.md Q1).
3. Whether `vm_map_insert`'s insertion tail (`0x314f18-0x3157e1`) has any side effect for a NONE/NONE 128 TiB entry beyond what I read (rung 3).
4. Whether page-table wire counts stay exact under Ps5Mem's per-slot PTE editing across a full map/unmap/release cycle (decides how real F2 is; rung 4 measures `resident_count` and the domain-0 free count).
5. E27: #GP/#UD/#BP/#DE through `trap()` -> `trapsignal` -> our routed `sv_sendsig` (`signal.md:121`).

## 9. Reproduction

```
cd ~/lkl-kernel
# F1
nice -n 19 gcc -O1 -std=gnu11 -Wall -Wextra -Werror -DPS5_HOST_TEST=1 -DLKL_TARGET_PS5=1 -fno-builtin-printf -Icore/include -Icore/entry -Icore/host -Icore/target/ps5 \
    -Ikernel/arch/lkl/include core/target/ps5/ps5_ad_signal.c tests/ps5_p3_sigaction_scratch.c -o build/ps5core-p3/sigaction_scratch
build/ps5core-p3/sigaction_scratch            # exit 0 = bug present (current tree); --expect-fixed exits 1 until F1 is applied
# F2
nice -n 19 gcc -O1 -std=gnu11 -Wall -Wextra -Werror tests/ps5_p3_placeholder_align.c -o build/ps5core-p3/placeholder_align
build/ps5core-p3/placeholder_align            # exit 0 = bug present; --expect-fixed exits 1 until F2 is applied
# disassembly
python3 build/ps5core-work/kdis.py 0x31f140 0x31f484          # vmspace_exec
python3 build/ps5core-work/kdis.py 0x2524d0 0x2526f0          # return to user (iret path)
python3 build/ps5core-work/kdis.py 0x252940 0x252cb0          # syscall entry/exit (PCB_FULL_IRET, sysretq)
python3 build/ps5core-p3/dumpall.py && python3 build/ps5core-p3/xref.py 108e5c0     # text.dis + string xrefs
```
Results when written (2026-11-20): F1 test exit 0 / `--expect-fixed` exit 1; F2 test exit 0 / `--expect-fixed` exit 1 (and exit 0 with the F2 diff applied to a private copy, `build/ps5core-p3/patched/`).
