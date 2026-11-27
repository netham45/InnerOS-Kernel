# PS5 P3: stage 6, the endpoint-chain ladder (`ps5_epladder`)

Implements the console ladder rungs 1-7 of `docs/ps5_p3/endpoint_readiness.md` section 7 (+ rung 41, a variant of rung 4) as ONE stage of the blob, so the console retires one risk per boot
BEFORE any Linux guest or user mapping runs. Files: `core/target/ps5/ps5_epladder.{h,c}`, hooks in `ps5_stage.c` / `ps5_abi.h` / `core.mk`, tests `tests/ps5_epladder_host.{c,py}` (rung call sequences, failure
injection, 70 mutants) and `tests/ps5_shim_host.c` (`test_ladder_stage`).

Status: **written and host-tested against a recording mock kernel; never run on a console.** Evidence classes in this file: *console-proven* (cited artifact), *disassembly-proven* (raw image offsets of
`kernel_1060.bin`, text-relative, as in the audit), *inferred* ("[I]").
The ring lines quoted below were produced by the host mock (`build/ps5core-p3/epladder_host --ring <rung>`, built like `tests/ps5_epladder_host.py`); **addresses, PTE words, resident counts and refcounts on a
console will differ**: the success criteria named per rung (the invariants) are what matters, not the digits.

## 1. Invocation

The loader's core-mode stage argument (`rdx`, `PS5_UAP_STAGE`) is `stage | MiB << 8 | flags << 20`. For stage 6 the MiB field (bits 8..19) is the **rung number**; flags stay in bits 20..31 (the INIT-time flags such as
BIND / MEMSELF still run before the rung; none is needed). Needs a `PS5_CORE_STAGES=2` build (`PS5_CORE_STAGE_MAX = 6`).

| rung | what | `rdx` (flags 0) |
|---|---|---|
| 1 | read-only probes of the stopped child | `0x106` |
| 2 | + `vmspace_exec`, clear `TDP_EXECVMSPC`, `vmspace_free(old)` | `0x206` |
| 3 | + placeholder `vm_map_lock_`/`vm_map_insert`/`vm_map_unlock_` | `0x306` |
| 4 | + `vmspace_acquire_ref`, one 16 KiB group R/RW/RX/hole, `ps5_mm_remove(0,2^47)`, release BEFORE `exit1` | `0x406` |
| 41 | rung 4 with the release AFTER `exit1` + reap (what `mm_release` does at endpoint exit) | `0x2906` |
| 5 | + 124 x `kern_sigaction` (catch_all_signals) on the exec'd vmspace + readback | `0x506` |
| 6 | first user entry WITHOUT Linux: the child returns into a hand-placed user program, the parent kills and reaps it (section 5); the stage PREPAREs WITH CFI routes for this rung only | `0x606` |
| 7 | + FPU `fpusetregs`/`fpugetregs` round trips | `0x706` |

Each rung includes every step of the lower ones (rung 41 = rung 4's steps with the release moved; rung 6 = rungs 2, 3, 5 plus its own group instead of rung 4's, so it does not include 4 and 7 does not include 6). A suggested order is 1, 2, 3, 4, 41, 5, 7, then 6 (the first rung that runs user code and patches kernel text): stop at the first failure.

Flow of the stage (`ps5_stage.c`): ARGS, BIND, INIT as always; then an **implicit PREPARE without routes** (`ps5_prepare_run(td, &bases, 0)`, skipped when the core is already prepared: the kproc `lkl` and its anchor thread
exist, no guest is booted, no CFI route is patched; **rung 6 PREPAREs WITH routes**, `ps5_prepare_run(td, &bases, rung == 6)`: upcall, ctl and the Linux vector's five CFI routes, removed by the payload's FINI); then the rung; then the call returns with the core **left prepared**: the payload's normal FINI (`PS5_OP_FINI`) HALTs/finalises it exactly as after an
`F_PREPARE` stage-2 run. No BOOT, no HALT inside the stage.

Status word (`td_retval[1]` = `PS5_STATUS(maxs, done, req, code)`, `maxs` = 6):
* success: `PS5_STATUS(6, 6, 6, PS5_E_OK)` = `0x5035 06 06 06 000000`;
* failure: `PS5_STATUS(6, 2, 6, PS5_E_EPLADDER | detail << 8)`, `PS5_E_EPLADDER = 29`, `detail` = the rung's result word `& 0xffff` (low byte = `PS5_EPLADDER_*` code, high byte = step; section 3). The ring line
  `ps5: epladder rung <n> result <8 hex digits>` carries the whole word (`bits 16..` = errno / observed value). Decode with `ps5/core_ring.py decode_status`.

## 2. How a rung runs (every rung)

`ps5_epladder(td, rung)` creates ONE core thread (host `thread_create`, a thread of the kproc `lkl`) exactly like `ps5_proctest.c`, because `fork1`'s parent must be a kproc thread
(console-proven A-S4: `fork1 rc=0`). That thread:

1. rung-1 probes of the kproc, the Linux vector and the kernel globals (read-only);
2. clears `PS_NOCLDWAIT|PS_CLDSIGIGN` of the kproc's sigacts under `sigacts+0xca8+0x18` (A-S4: without it 10.60's `exit1` reparents the child to proc0 and `kern_wait6` answers ECHILD);
3. `fork1(RFPROC|RFCFDG|RFSTOPPED)`; reads the stopped child (rung 1); `endpoint_cred_set(p2, td2, cred)`; `cpu_fork_kthread_handler(td2, child_start, NULL)`; thread lock, `td_state 0 -> CAN_RUN`, `sched_add`,
   `mtx_unlock_spin_flags_` on `td_lock+0x18` (the proctest sequence, A-S4);
4. waits (bounded, 3 s) for the child to start, 5 s for the rung to finish, 3 s for the zombie state; probes the zombie; `kern_wait6(P_PID, WEXITED|WNOHANG)` polling (bounded, 3 s).

The child's start function (`child_start`) runs the rung's steps and **always ends in `exit1(td, 0, 0)`**, also after a failing step (it never returns into the fork trampoline, which would try to iret to a user
context that does not exist). The step that failed cleans up after itself (free what it allocated, unlock the map, drop references) before the child exits; the parent returns the child's result word
after reaping. Parent-side timeouts return a code and leave the child (like `ps5_proctest.c`).

Ring-line budget: `lkl_printf` formats into a 200-byte buffer (`core/host/host_log.c`); every ladder line stays under 190 bytes with 4 extra characters per `%p` (the host test enforces it). All lines have the prefix
`ps5: epladder ` and a rung tag (`r1:` ... `r7:`, `r41:`) for the step lines.

## 3. Result codes (`ps5_epladder.h`)

Result word = `code | step << 8 | detail << 16`; in the status word only `code | step << 8` survives (detail lives in the ring `result` line).

| code | name | step / detail | meaning | next |
|---|---|---|---|---|
| 0 | OK | | every step passed | next rung |
| 1 | NOHOST | step 0: host layer not up / no `thread_create`; step 1: no kproc, or the runner is not a kproc thread | PREPARE did not leave a usable host layer | look at `ps5: PREPARE errno` lines; this is a PREPARE problem, not an endpoint one |
| 2 | THREAD | step 1: `thread_create` failed (detail 12); step 2: the runner did not finish in 20 s | step 2 means the runner thread is stuck inside a kernel call: HALT will refuse (EBUSY); do not retry in the same boot, FINI may be retried | the last `ps5: epladder` line in the ring names the call it is in |
| 3 | FORK | step 1: `fork_req` size; 2: `fork1` failed (detail = errno); 3: `endpoint_cred_set` failed (detail = errno) | nothing of the child ran (step 3: the stopped child is left, as in proctest) | stage 4's `fork1` was console-proven; a new failure means PREPARE's kproc differs (see the `creds` / sigacts lines) |
| 4 | CHILD | step 1: the child never started within 3 s; 2: it never finished its rung within 5 s; 3: it finished but did not become a zombie within 3 s; **4 (rung 6): the child was killed but is no zombie 3 s later: it may still spin in user mode, NOTHING was released** | step 1 = scheduling (CAN_RUN / `sched_add`) problem; step 2 = the child is stuck in the last step logged (a kernel hang inside that call); step 3 = `exit1` never completed (blocked on `p_lock` or a held lock) | read the last `child:`/`rN:` line in the ring |
| 5 | REAP | `kern_wait6` returned detail = errno (10 = ECHILD: the child was reparented, kproc `ps_flag` not cleared) | the zombie exists but the wait failed | the after-exit `r1:` lines show `pptr`, state; ECHILD means NOCLDWAIT again |
| 6 | RUNG | the rung's own step failed; step = `PS5_ELS_*` below, detail = errno / observed value | see below | see below |
| 7 | UNSUPPORTED | step = rung number (low byte), detail = the rung number | not a rung (known: 1 2 3 4 5 6 7 41) | |

`PS5_EPLADDER_RUNG` steps (all child-side unless marked):

| step | name | detail | meaning / next |
|---|---|---|---|
| 10 | EXEC | `vmspace_exec` errno | 12 = ENOMEM from `uma_zalloc` or PASID exhaustion (audit N4: bitmap in `[0x33ed8f0]+0x60948`, 192 slots); other = the `process_exec_switched_vmspace` handler's error (audit 5.1: `[p+0x570]`). Compare with the rung-1 PASID line. The map/vmspace of the child is untouched; the child exits |
| 11 | EXEC_VM | 22 | `vmspace_exec` returned 0 but `p_vmspace` did not change: `proc_p_vmspace` offset wrong. The old vmspace is NOT freed (the process still uses it) |
| 12 | EXEC_BOUNDS | 22 | the vector's `sv_maxuser` is below two granules: `sysentvec_sv_maxuser` offset wrong or the Linux vector is not built. `vmspace_exec` was not called |
| 20 | MAP_INSERT | `vm_map_insert` rc (1 = range, 3 = overlap) | the map was unlocked again. The placeholder bounds are `[0x4000, 0x800000000000)` (the F2-fixed values of `proc_new_vmspace`); rc 1 = the bounds are outside the vmspace's min/max printed by the `r2:` line |
| 21 | MAP_RANGE | 22 | placeholder empty / below the rung-4 group (`sv_maxuser` too small for `0x7fffffff0000`) |
| 30 | PMAP_ALLOC | 12 | `page_block_alloc(4, 16 KiB)` returned NULL |
| 31 | PMAP_REF | 22 NULL / 1 other vmspace | `vmspace_acquire_ref` returned NULL (refcount 0 or `p_vmspace` race) or a vmspace that is not `p_vmspace` |
| 32 | PMAP_ENTER | `ps5_mm_enter` rc (22 refused by the wrapper, 12 = the raw `pmap_enter` returned nonzero) | the group is NOT freed (it may be mapped); the reference is dropped |
| 33 | PMAP_PTE | errno of `ps5_pte_set` / `ps5_pte_read` (2 = no leaf path / PTE0 not V) | the PTE walk (`mm_pte.c`) does not find the group `pmap_enter` made |
| 36 | PMAP_ACCESS | `phase << 8 | slot << 4 | observed access` (phase 1 R, 2 RW, 3 RX, 4 hole; access bits R=1 W=2 X=4) | a PTE grants another access than asked: the PTE edit did not take effect |
| 38 | PMAP_REMOVE | `ps5_mm_remove` rc (22 = bounds refused) | the group is NOT freed |
| 39 | PMAP_RESIDENT | `(after - baseline) & 0xffff` | after `ps5_mm_remove(0, 2^47)` the pmap's resident count (`pmap+0x50`) is not back at the baseline read before the enter: leaked page-table page / wrong per-group decrement (audit F2 landmine, open question 4). The group is freed (the remove returned 0) |
| 41 | REL_REMOVE | as 38 | rung 41, parent side, after the reap |
| 42 | REL_RESIDENT | as 39 | rung 41, parent side |
| 50 | SIG_ACT | the first `kern_sigaction` errno (78 = ENOSYS: no scratch page, audit F1 not applied; 14 = EFAULT: gate byte `[proc+0x589]` set, audit S1; 22) | the loop stops after 8 refusals (ring: `N refused`) |
| 51 | SIG_CAUGHT | number of mismatches | `sigacts+0xc60` caught bits or an `oact` readback differ from the registered set |
| 70 | FPU_SET | `fpusetregs` rc | the default Linux image was refused (45 = no XSAVE with an extension, 22 = size/xstate_bv) |
| 71 | FPU_GET | `fpugetregs` rc (22 = the adapter's premise `0xa505f0(td) == pcb+0x1c0` failed; 14 = `pcb_save` pointer NULL) | neither `0x20001` nor `0x20002` |
| 72 | FPU_COMPARE | `case << 8 | what` (case 1: default image, what = first differing part 1 FCW 2 FTW 3 MXCSR 4 xmm 5 ymm 6 xstate_bv; case 2: the restore of the default image) | the image read back differs from the one set |
| 73 | FPU_MXCSR | set/get rc, or `0x100 | low byte of the MXCSR read back` | the reserved-bit MXCSR was refused or NOT masked (an unmasked MXCSR is an XRSTOR #GP at the next switch-in) |
| 74 | FPU_ZERO | rc | the zero-header image was refused |
| 75 | FPU_SIZE | image size | CPUID.(0xD,0).EBX size does not fit `[0x39f5f08]` (kernel save capacity) or the MXCSR mask is 0: no FPU call was made |
| 80 | USER_VEC | 1 no Linux vector, 2 dispatcher slot, 3 fetch, 4 retval, 5 sendsig, 6 trap | rung 6: that handler slot does not hold its CFI route's thunk (the kernel would call the violation handler `0x48e100` and `ud2`): PREPARE ran without routes, or a route is missing. Nothing was started: `p_sysent` unchanged, the child exits |
| 81 | USER_MAP | `ps5_mm_enter` rc, 14 = no DMAP alias for the group, 5 = the program did not read back | rung 6: the program group could not be mapped RW / written. The parent releases the group after the reap |
| 82 | USER_FRAME | 1 cs, 2 ss, 3 rip, 4 rsp, 5 rflags, 6 PCB_FULL_IRET, 7 a base refused | rung 6: the first trapframe does not read back as built by `lkl_vec_regs_to_tf`; the child exits |
| 83 | USER_ENTRIES | dispatcher entries counted | rung 6, parent: fewer than 2 `lkl_dispatch` entries, or none without a ktask, in ~200 ms of user mode. The child was still killed and reaped, the group released |
| 84 | USER_STATUS | wait status | rung 6, parent: the reaped child did not die of SIGKILL (a fault killed it, e.g. SIGSEGV/SIGBUS = the program or a selector is wrong) |

## 4. Rungs: what runs, the expected ring lines, what failure means

All rungs print the **rung-1 block** first (the parent side, read-only). Disassembly-proven offsets used (audit sections 1, 4, 5.1): `proc+0x589` (the `copyin`/`copyout` gate byte, `0x28e52d-0x28e541`),
`proc+0x570`, `proc+0x3c0`, `td+0x518`, `proc+0xbb8`, `proc+0xa00`, `td_kstack` `0x470`, `td_kstack_pages` `0x478`, `vmspace+0x2e0` (refcount), `vmspace+0x20/+0x28` (map min/max), `pmap+0x50` (resident),
`sigacts+0xc60` (caught set), kernel globals `0x3424620` (PASID-bind process, `0x31f2bf`), `0x33ed8f0` (PASID allocator state: bitmap `+0x60948..+0x60960`, device list head `+0xb8`, per-device flag
`+0x6084`, `0x51ffce-0x5200b9`), `0x1a9e1b8` (`max_threads_per_proc`). The reads are guarded by a kernel-pointer check; a global that does not hold a kernel pointer prints "not a kernel pointer" and is skipped.

### Rung 1 (`0x106`): read-only probes, the child only exits

```
ps5: epladder rung 1 (level 1)
ps5: epladder r1: kproc proc=<P> pid=90 p_flag=0x204 gate[+0x589]=0x5a [+0x570]=(nil) [+0x3c0]=(nil) p_sysent=<P> ucred=<P>
ps5: epladder r1: kproc vector <P> sv_minuser=0 sv_maxuser=0
ps5: epladder r1: linux64 vector <P> sv_minuser=0 sv_maxuser=0x800000000000
ps5: epladder r1: [0x3424620] PASID-bind process=<P> pid=4321
ps5: epladder r1: [0x33ed8f0] PASID state=<P> bitmap=000000000000001f 0000000000000003 0000000000000000 used=7 of 192 devices=2 active=1
ps5: epladder r1: [0x1a9e1b8] max_threads_per_proc=512
ps5: epladder kproc sigacts flag 0x5 -> cleared
ps5: epladder fork1 rc=0 child proc=<P>
ps5: epladder child pid=111 thread=<P> state=0
ps5: epladder r1: before-run child proc=<P> pid=111 state=0 p_flag=0x1 gate[+0x589]=0
ps5: epladder r1: before-run child [+0x570]=(nil) [+0x3c0]=(nil) emuldata[+0xbb8]=(nil)
ps5: epladder r1: before-run child p_sysent=<P> vmspace=<P> sigacts=<P>
ps5: epladder r1: before-run child vmspace <P> refcnt=1 map [0, 0) pmap=<P> resident=1
ps5: epladder r1: before-run child sigacts caught[+0xc60]=0000000000000000 0000000000000000 ps_flag=0
ps5: epladder r1: before-run child thread=<P> tid=100112 state=0 td_pflags=0 emuldata[+0x518]=(nil)
ps5: epladder r1: before-run child lock=<P> pcb=<P> frame=<P>
ps5: epladder r1: before-run child kstack=<P> pages=4 (65536 bytes) top=<P>
ps5: epladder r1: before-run child pcb is inside the stack, pcb+0x1c0 (fpu save) is inside the stack
ps5: epladder endpoint_cred_set rc=0
ps5: epladder child: rung 1 level 1 running on td=<P> proc=<P> pid=111
ps5: epladder child: rung 1 finished with result 00000000; exit1
ps5: epladder child made runnable
ps5: epladder child ran
ps5: epladder r1: after-exit child ...      (the same 9 lines with "after-exit", state=2 for the proc and the thread)
ps5: epladder reaped pid 111 status 0 after 0 ms
ps5: epladder rung 1 result 00000000
```
Read the values as the audit asks (open question 1, F1 route, N4):
* `gate[+0x589]` of the kproc and of the child. **Nonzero => Sony's copyin/copyout refuse with EFAULT in that process** (audit 6 row 2): the F1 scratch route is unusable there and the sigacts transcription
  (F1 alternative) is required. Zero in the child is the pass condition for rungs 4-5.
* `[+0x570]` of the stopped child. Nonzero => `vmspace_exec`'s event handler `0xa02740` reads a per-process object (audit 5.1): rung 2 must not be run until it is understood. NULL is the expected value.
* `[+0x3c0]`: the proc descriptor (P_ALL waits skip children carrying one, `wait.md:76`).
* `emuldata[+0xbb8]` / `emuldata[+0x518]` printed BEFORE any store by the core (audit rows 224/228: inferred slots): they must read NULL, i.e. unused by the base kernel. A nonzero value falsifies the `p_emuldata`/`td_emuldata`
  offsets (`do_fork` stores there before the child runs).
* `kstack ... pcb is inside the stack, pcb+0x1c0 (fpu save) is inside the stack`: the kernel stack geometry the FPU adapter and the Linux start code assume. "OUTSIDE" falsifies `td_kstack`/`td_kstack_pages`/`td_pcb`.
* PASID: `used=` of 192 and the active devices (N4); a `PASID-bind process` that is not a kernel pointer is printed as such. `max_threads_per_proc` (survey: 512).
* `sigacts ... ps_flag` before/after, `kproc sigacts flag 0x5 -> cleared`: A-S4 console-proven behaviour (kproc ps_flag `0x1` there).
* After-exit lines: the zombie's `state=2`, its `vmspace` already `vmspace0` (the process reference was dropped by `exit1`) and `resident=0`.
Failures: codes 1-5 of section 3 only (nothing of rung 1 can fail a step). A hang here is in `fork1` or the scheduling sequence, both console-proven in A-S4: report the last line.

### Rung 2 (`0x206`): `vmspace_exec` + `vmspace_free(old)` in the child

New lines (between `child: ... running` and `child: ... finished`):
```
ps5: epladder r2: vmspace_exec(proc=<P>, minuser=0, maxuser=0x800000000000) from the linux64 vector <P> (the child's own p_sysent <P>)
ps5: epladder r2: vmspace_exec rc=0 p_vmspace old=<P> new=<P> td_pflags=0x40000000
ps5: epladder r2: td_pflags 0x40000000 -> 0; old vmspace <P> refcnt=1 (1 = ours: vmspace_free destroys it), new vmspace <P> refcnt=1 map [0, 0x800000000000)
ps5: epladder r2: vmspace_free(old <P>) returned
```
Values come from the core's Linux vector (`lkl_keep.linux64_vec`, what `proc_new_vmspace` reads from the vector the process will carry; the child's own `p_sysent` is the kproc's and is printed for comparison; if the Linux
vector is not built the child's own is used). Pass: `rc=0`, `old != new`, `td_pflags` carries `0x40000000` after the exec and is cleared by us, the old vmspace's `refcnt=1`, the call returns, the child is reaped.
**First execution of `vmspace_exec`; it can panic only in the PASID bind or in the unknown `[p+0x570]` handler object (audit 5.1)**; a panic here = read the rung-1 PASID / `[+0x570]` lines of the previous boot. Also the first
destroy of a fork vmspace by `vmspace_free` (full teardown: IOMMU unbind `0x40e500`, `vm_map_remove` raw, `pmap_release`, zone free). After the reap compare the PASID bitmap with the rung-1 value (a leaked PASID shows as a
higher `used=` on the next boot's rung 1 only if the core stayed up: run rung 1 again in the same payload session is not possible, so check the `used=` of the NEXT boot's rung 1 against the previous).
Failures: step 10/11/12 (section 3). Next on failure 10: the errno decides (12 = PASID/zalloc).

### Rung 3 (`0x306`): + the placeholder entry

```
ps5: epladder r3: vm_map_insert(map=<P>, NONE/NONE, [0x4000, 0x800000000000)) under vm_map_lock_
ps5: epladder r3: vm_map_insert rc=0 (0 = inserted); map unlocked
```
Bounds: start `LKL_TARGET_PMAP_GRANULE` (16384), end `(0x7ffffffff000 + 16383) & ~16383 = 0x800000000000` clamped to `sv_maxuser` rounded DOWN to a granule (the F2 arithmetic of `proc_new_vmspace`, not a call of it: it needs an
endpoint record). NONE/NONE, object-less, NOT `MAP_NOFAULT`. The child then exits **with the entry in the map: the kernel's own `exit1 -> vmspace_exit -> vmspace_free -> vm_map_remove` destroys the vmspace** and hands the
entry bounds to `pmap_remove` (an EMPTY pmap here). Pass: `rc=0`, the child is reaped, no hang. Failure: step 20 (rc 1/3) or a hang/panic in the destroy (F2 shape wrong: the entry bounds must stay 16 KiB aligned).
Disassembly-proven: `vm_map_lock_ 0x313460`, `vm_map_unlock_ 0x3134d0`, `vm_map_insert 0x317370 -> 0x3149a0` (audit rows 22-24).

### Rung 4 (`0x406`) and rung 41 (`0x2906`): + the projector's pmap operations on the exec'd pmap

```
ps5: epladder r4: vmspace_acquire_ref(proc <P>) = <P> (p_vmspace <P>) refcnt=2
ps5: epladder r4: pmap=<P> resident baseline=1
ps5: epladder r4: page_block_alloc(4 pages, align 16384) = <P>
ps5: epladder r4: ps5_mm_enter(va 0x7fffffff0000, R) rc=0 resident=5
ps5: epladder r4: R: PTEs <4 words> accessible=0xf
ps5: epladder r4: ps5_pte_set(RW, mask 0xf) rc=4 accessible=0xf
ps5: epladder r4: RW: PTEs <4 words> accessible=0xf
ps5: epladder r4: ps5_pte_set(RX, mask 0xf) rc=4 accessible=0xf
ps5: epladder r4: RX: PTEs <4 words> accessible=0xf
ps5: epladder r4: ps5_pte_set(hole in slot 3, mask 0x8) rc=1 accessible=0x7
ps5: epladder r4: RX+hole: PTEs <4 words> accessible=0x7
rung 4 :  ps5: epladder r4: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=1 baseline=1
          ps5: epladder r4: page_block_free(<P>) returned
          ps5: epladder r4: vmspace_free(<P>) (the projector's reference) returned
rung 41:  ps5: epladder r4: release deferred to after exit1 (rung 41): ref=<P> group=<P>
          ... child: ... exit1, reaped ...
          ps5: epladder r41: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=1 baseline=1
          ps5: epladder r41: page_block_free(<P>) returned
          ps5: epladder r41: vmspace_free(<P>) (the projector's reference) returned
```
One `page_block_alloc`'d 16 KiB group (wired, zeroed; Ps5Mem's `ps5_sig_scratch.c` uses the same call) is mapped at user VA `0x7fffffff0000` (16 KiB aligned, inside the placeholder, away from the scratch page at
`0x7fffffff8000`) with `ps5_mm_enter(R)`, then `ps5_pte_set` makes all four slots RW, then RX, then slot 3 a hole (`V` kept set, `U`/`RW` clear, `NX` set; the access check `ps5_pte_access` of every slot after every
step must equal the request), then `ps5_mm_remove(pmap, 0, 2^47)` (the exact call `mm_release` makes), then the group goes back to the allocator, then the reference from `vmspace_acquire_ref` is dropped. Numbers
(`resident=5`, PTE words) in the quote are the mock's; on the console the pass criteria are:
* `rc=0` for every call; `PTEs`: every slot's access equals the step's request (decoded by `ps5_pte_access`; the line prints the raw words so the encoding can be checked by hand against PTE bit semantics V=bit 0, RW=1, U=2, NX=63);
* `resident` after `ps5_mm_remove` **equals the baseline** read before the enter (the pmap of a fresh vmspace already counts its top-level page; Sony's leaf helper decrements once per group, page-table pages are freed
  when emptied, audit F2 text). Not equal => step 39 / 42 (audit open question 4: the page-table wire counts under per-slot PTE editing);
* rung 4 vs rung 41: rung 4 releases while the process still owns the vmspace (`p_vmspace` references = 2 during the remove); rung 41 lets `exit1 -> vmspace_exit` drop the process reference first (refcount 2 -> 1, only
  `p_vmspace` is repointed to `vmspace0`) and the PARENT does `ps5_mm_remove` + `vmspace_free` last, which is the **order Linux's `mm_release` has at endpoint exit** (the last reference dies in whichever thread
  releases the mm: full teardown with `pmap_release`). Rung 41 is the one that matches production; rung 4 isolates the pmap operations from the process exit. The group is mapped (its PTEs live) while the child exits in 41;
  `exit1` does not touch it (refcount >= 2 only repoints). Run 4 first, then 41.
Failures: 30-39, 41, 42 (section 3). A panic in `ps5_mm_enter` = the page-table pool is empty (audit 6 row 5, `0x8f7460`); a hang in `ps5_mm_remove` = the F2 shape (unbalanced page-table counts). **Never free the group
after a failed remove/enter** (the ladder does not): a mapped frame returned to the allocator is worse than a leak.

### Rung 5 (`0x506`): + catch_all_signals

```
ps5: epladder r5: catch_all_signals: kern_sigaction(td=<P>, 1..126 without 9 and 17, handler <P>, SA_NODEFER 0x10)
ps5: epladder r5: sigacts caught[+0xc60] before 0000000000000000 0000000000000000
ps5: epladder r5: 124 kern_sigaction calls, 0 refused, first errno 0
ps5: epladder r5: sigacts caught[+0xc60] after fffffffffffefeff 3fffffffffffffff: 0 of 124 registered signals missing, 0 unexpected new bits
ps5: epladder r5: oact readback sig 1 rc=0 handler=<P> flags=0x10      (also 2, 15, 20, 64, 65, 126)
```
`proc_start.c catch_all_signals` run in the child on its exec'd vmspace through `lkl_core_imports.kern_sigaction` (the installed adapter + the scratch page of `ps5_sig_scratch.c`: this is where the F1 fix is exercised;
the scratch lives at `0x7fffffff8000` inside the placeholder). Pass: 124 calls, 0 refused, every one of the 124 caught bits set (`sigacts+0xc60`, handler >= 2 per `0x583a8c-0x583ae7`; the printed words are the 128-bit
set; the "unexpected" count compares with the bits set before the loop), the `oact` readback of 7 sample signals returns our handler and `SA_NODEFER`. SIGCHLD (20) is part of the loop as in `proc_start.c`; it rewrites flag bits of the CHILD's own sigacts (`+0xca0`, `0x5839ec-0x583a3d`), never the kproc's. Failure step 50 with detail 78 = the scratch is not installed (audit F1), 14 = the gate byte (audit 6 row 2; the
rung-1 `gate[+0x589]` already said so). Without the scratch page the `oact` readbacks fail too (they use the same page).

### Rung 7 (`0x706`): + xstate round trip (`fpusetregs` / `fpugetregs`)

```
ps5: epladder r7: kernel: xsave=1 xcr0=0x7 cpu_mxcsr_mask=0xffbf save_capacity=1024; the Linux image is 832 bytes (xstate_bv 0x7)
ps5: epladder r7: default: fpusetregs rc=0
ps5: epladder r7: default: fpugetregs rc=0x20001 (0x20001 owned by the FPU, 0x20002 in the pcb); pcb_save=<P> (pcb <P>, +0x1c0)
ps5: epladder r7: default: image read back identical (first difference code 0: 1 FCW 2 FTW 3 MXCSR 4 xmm 5 ymm 6 xstate_bv); FCW=0x37f MXCSR=0x1f80 xstate_bv=0x7
ps5: epladder r7: reserved-MXCSR: fpusetregs rc=0 / fpugetregs rc=0x20001 ...
ps5: epladder r7: reserved-MXCSR: set 0x80011f80, read back 0x1f80, expected 0x1f80 (set & cpu_mxcsr_mask 0xffbf)
ps5: epladder r7: zero-header: fpusetregs rc=0 / fpugetregs rc=0x20001 ...
ps5: epladder r7: zero-header: read back FCW=0x37f MXCSR=0x1f80 xmm0[0..3]=00000000 xstate_bv=0x7
ps5: epladder r7: zero-header: the legacy image differs from the one passed (XRSTOR with xstate_bv 0 loads INIT state, docs/ps5_ad/fpu.md)
ps5: epladder r7: restore-default: fpusetregs rc=0 / fpugetregs rc=0x20001 ...
ps5: epladder r7: round trips ok
```
Image: size from `CPUID.(0xD,0).EBX` (as `proc_xstate.c probe()`; 512 without XSAVE), xstate_bv `xcr0 & 7` (x87|SSE|AVX), FCW `0x37f`, a byte pattern in xmm0..15 and the high ymm halves. Cases: (A) default image,
`fpusetregs(td, legacy, ext, size-512)` then `fpugetregs`, compared field by field with `pcb_save` (the pointer at `pcb+0x148`, equal to the inline area `pcb+0x1c0`: the line prints the distance); (B) MXCSR `0x80011f80`
(reserved bits 16 and 31): the adapter masks it with `cpu_mxcsr_mask`, an unmasked value would #GP in XRSTOR at the next switch-in (kernel panic, `fpu.md`); the readback must be `set & mask`; (C) a zero 64-byte xsave header
(`xstate_bv = 0`, the 512-byte-image path of `xstate_set`): must be accepted (rc 0, getregs `0x2000x`), what it loads is only reported (`docs/ps5_ad/fpu.md:69`, audit N3: XRSTOR loads the INIT state); the thread is then
restored to the default image (D) so it leaves the rung with an ordinary FPU state. Without XSAVE (`xsave=0`) a 512-byte image with a NULL extension is used and C is skipped.
Pass: no refusal, `0x20001`/`0x20002` every time, A identical, B masked. Failures 70-75. A panic here = XRSTOR #GP: the last logged line names the image. The check that the child exits cleanly afterwards matters: the
FPU state is loaded for real at its next switch-in (it leaves the CPU through `exit1`).

## 5. Rung 6 (`0x606`): first user entry WITHOUT Linux

Evidence base: `docs/ps5_p3/return_path.md` (own disassembly of 10.60's return path, host model with literal offsets). Chain: the rung-1 probes, `vmspace_exec`, the placeholder, the 124 `kern_sigaction` calls (rung 5; they need the exec'd vmspace), then:

1. **vector check (`vec_routed`)**: the core's Linux vector must carry the routed CFI thunks in the dispatcher slot (`sy_call` of table slot 0), `sv_fetch_syscall_args`, `sv_set_syscall_retval`, `sv_sendsig`, `sv_trap` (what `ps5_linux_vec_route` stores). Otherwise `USER_VEC` (80) before anything is changed: a syscall through an unrouted slot is a CFI violation + `ud2`.
2. **the program group**: `vmspace_acquire_ref`, one `page_block_alloc(4, 16 KiB)` group `ps5_mm_enter`ed RW at `0x7fffffff0000`, the 9-byte program written through the DMAP alias (`mov eax, 0x2a; syscall; jmp .-9` = `b8 2a 00 00 00 0f 05 eb f7`), then `ps5_pte_set` RX and a PTE read-back (every 4 KiB slot grants exactly R|X). The group and the reference are recorded for the PARENT (released after the reap, like rung 41).
3. **`p_sysent` = the Linux vector** under the proc lock (`proc+p_mtx+0x18` = `proc+0x148`).
4. **the first trapframe**, built exactly as `proc_frame_init` does (zeroed frame, `tf_cs/ss/ds/es` = 0x43/0x3b/0x3b/0x3b, `tf_flags = TF_HASSEGS`, then the real `lkl_vec_regs_to_tf` with rip = the program, rsp inside the group, rflags 0x202): fields read back, `PCB_FULL_IRET` must be set (the write-back sets it before any base is stored; `cpu_fork` already ORs it into the child's pcb, `return_path.md` 2.1).
5. **the start function RETURNS** (the only rung whose child does not `exit1`): `fork_exit`'s tail, `fork_trampoline`'s `jmp 0x2524d0` and the `iretq` of the common return take the thread to the program. Each `syscall` enters `lkl_dispatch` through the routed slots; the thread has no ktask (`vec_usable` false): it answers -ENOSYS, sets `PCB_FULL_IRET` and returns `LKL_VEC_EJUSTRETURN` (`core/vec/vec_dispatch.c`), the program loops.
6. **parent**: lets it run `EL_RUN_MS` = 200 ms, reads the `lkl_vec_stats` delta (`syscalls`, `no_task`; the counters were read before the child could run), then ALWAYS `tdsignal(td2, SIGKILL)` under the proc lock, waits up to 3 s for the zombie (`CHILD` step 4 and NOTHING released when it does not come), reaps (`kern_wait6`), requires `WTERMSIG == 9`, releases the group after the reap (`ps5_mm_remove(0, 2^47)`, resident back to the baseline, `page_block_free`, `vmspace_free(ref)`).

The stage must not run after a BOOT (the dispatcher counters must see only this child) and needs the routes (the stage's PREPARE installs them for rung 6; a core prepared earlier without routes ends in `USER_VEC` with the ring hint).
Not covered (rung 7's business or later): the FPU state of the user thread (it keeps the copy of the creating thread's), signals other than the kill, a user fault (it would be SIGSEGV/SIGBUS, status 11/10 -> `USER_STATUS`).

Success ring tail (host mock; addresses differ on a console; entries = 4 per mock step, a console counts what 200 ms of a tight syscall loop is, typically thousands):

```
ps5: epladder r6: vmspace_acquire_ref(proc <P>) = <P> (p_vmspace <P>)
ps5: epladder r6: page_block_alloc(4 pages, align 16384) = <P>; resident baseline=1
ps5: epladder r6: ps5_mm_enter(va 0x7fffffff0000, RW) rc=0 resident=5
ps5: epladder r6: program written through the DMAP alias <P> (pa 0x...): b8 2a 00 00 00 0f 05 eb f7
ps5: epladder r6: ps5_pte_set(RX, mask 0xf) rc=4 accessible=0xf
ps5: epladder r6: RX: PTEs 2500000000000001 ... accessible=0xf
ps5: epladder r6: p_sysent = the Linux vector <P>
ps5: epladder r6: first frame: rip=0x7fffffff0000 rsp=0x7fffffff3f00 cs=0x43 ss=0x3b rflags=0x202 tf_flags=0x1 pcb_flags=0x1 fs=0x13 gs=0x1b (bases refused 0)
ps5: epladder child: rung 6 ready; returning into user mode at 0x7fffffff0000
ps5: epladder child made runnable
ps5: epladder child ran
ps5: epladder r6: after 200 ms in user mode: dispatcher entries=40 no_task=40; tdsignal(<P>, SIGKILL) under the proc lock
ps5: epladder r1: after-exit child proc=<P> pid=111 state=2 ...
ps5: epladder reaped pid 111 status 0x9 after 0 ms
ps5: epladder r6: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=1 baseline=1
ps5: epladder r6: page_block_free(<P>) returned
ps5: epladder r6: vmspace_free(<P>) (the projector's reference) returned
ps5: epladder r6: user mode entered: dispatcher entries=40 (no_task=40), killed, reaped
```

What a failure means: `USER_VEC` = routes missing (PREPARE order); a hang with no `child: rung 6 ready` line = a step before the return; **no ring line after `returning into user mode` and a frozen console = the user entry itself** (selectors/`iretq`: `return_path.md` 2.2; the last line names it); `USER_ENTRIES 0` = the program ran but never reached `lkl_dispatch` (the fetch/dispatcher thunks, `p_sysent`) or never ran (RX mapping, TLB); `USER_STATUS` 11/10 = the child faulted instead of looping; `CHILD 4` = SIGKILL did not take effect (the thread is stuck in user mode or in the kernel: the console may need a restart; the group is deliberately NOT released).

## 6. Host tests

* `python3 tests/ps5_epladder_host.py`: builds `ps5_epladder.c` against a recording mock kernel (`tests/ps5_epladder_host.c`): per rung the exact call sequence (including `release BEFORE exit1` for rung 4 and
  `AFTER the reap` for rung 41), the arguments the kernel gets (the placeholder `[0x4000, 0x800000000000)` and its clamp to a 16 KiB boundary, flags `RFPROC|RFCFDG|RFSTOPPED`, the MXCSR/xstate_bv/length handed to
  `fpusetregs`, the 124 signals), the result word of every injected failure (the child must still `exit1` once, locks and references balanced, nothing leaked), the ring lines and their length, and the kernel rules the
  mock enforces as VIOLATIONs (map lock discipline, F2 unaligned placeholder at destroy, a mapped group freed, `exit1` with `TDP_EXECVMSPC` set, a vmspace destroyed with pages mapped, ...). Rung 6 adds a model of the user-mode run (the first frame checked against Sony's return path with literal offsets, the program bytes behind a RX mapping, `p_sysent` = a Linux vector with routed handlers, `syscall` entries into a ktask-less dispatcher, the SIGKILL under the proc lock, exit status 9) and links the REAL `core/vec/vec_regs.c` for the frame. Then 70 mutants of the
  ladder (a missing `vmspace_free`, a skipped unlock, release after `exit1` in rung 4, a child that returns instead of `exit1`, wrong selectors / rip / rsp / no `PCB_FULL_IRET` / no kill / kill without the proc lock / no RX / a wrong program byte in rung 6, ...) must each make it fail.
* `python3 tests/ps5_shim_host.py` (`test_ladder_stage`): stage 6 = INIT + implicit PREPARE + rung (faked) + the core left prepared + the payload's FINI; status words for success and failure; rung numbers 1..7, 41, 4095.
* `build/ps5core-p3/epladder_host --ring <rung>` (after building as in the test) prints the ring of one successful rung from the mock.
