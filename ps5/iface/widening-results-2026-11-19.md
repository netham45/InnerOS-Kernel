# Interface-test widening on the console (10.60), 2026-11-19

Loader: standalone session-loop ELF `de7221fa…` (patches 10,30,40,60,70,80,90), callback ELF `37d20204…` (same + PHASE3_IFACE_CALLBACKS), harness `04d2f873` (+ WIP).
One boot, five loader processes (batches 0-5; 99,6-14; 15-25 + rerun; rerun with the callback ELF; callback batch 90). Records: `artifacts/ps5-loader-review/batch*/records`,
merged in `artifacts/ps5-loader-review/widening-results.json`. Every class ran (memory, fork/proc, shm/vm, user copy, vfs/fd, net, locking, credentials).

Result: 258 widening cases, **231 pass, 27 fail** (td_retval passes on rerun), no wedge, no console restart caused by any case. The 55 base cases passed earlier (55/55).

## Failures: fixture assumptions that disagree with 10.60 (no kernel crash)

| group (cases) | what 10.60 shows | evidence |
|---|---|---|
| nameidata/vnode fixture (9: `ni_vp`, `vnode.v_type`, `NDINIT`, `NDINIT_ALL`, `NDFREE`, `NDFREE_PNBUF`, `vn_open`, `vn_close`, `vn_rdwr`) | `vn_open("/dev/null")` succeeds, v_type=4 (VCHR), the child path returns ENOTDIR (20) as expected; `cn_flags` after the open is `0xc144`: **HASBUF (0x400) is not set** (check 8). A second check also fails (not isolated). Case 129 (wedged the first session) ran 6 times without wedging. | observed `0x140004c144` |
| vm_page PG_ZERO (5: `vm_page.flags`, `PG_ZERO`, `PAGE_SIZE`, `VM_ALLOC_WIRED`, `VM_ALLOC_ZERO`) | A page allocated with VM_ALLOC_ZERO has flags word `0x0`: **the allocator does not set PG_ZERO** (check 5). Other vm_page cases pass (wire_count, qenter, pmap_*, free, lock). | `VM_ALLOC_ZERO` observed `0x0` |
| `fpugetregs` x2 | returns **0x20001** (the fixture assumed 0) | observed `0x20001` |
| `loader.pause` | returned after **0.475 ms** (`0x7402b` ns); fixture requires >= 1 native tick. `pause_sbt` passes. | observed `0x7402b` |
| `kern_clock_gettime` x2 | CLOCK_MONOTONIC (id 4) differs from the raw uptime bracket by **8 s** | loader variant observed `0x8` |
| `kern_wait6` x2 | the no-child wait returns **EINVAL (22)**, not ECHILD (10); status word untouched | observed `0x6ac542170016` |
| `_sleep` x2 (check 6), `kern_recvit` x2 / `soreceive` x2 (check 53 of 58) | not yet isolated (no observation channel on these fixtures) | – |

`td_retval`: the first run failed because the module itself zeroed td_retval[1] on dispatch entry (my bug); fixed, rerun passes 3/3.

## Callback phase (callback ELF, same boot)
First callback case `hook.kimports.callout_reset_sbt_on.fn` (callout_reset_sbt_on, 1 ms, module function as handler) ended with a stage-2 callback timeout
(record `checks=2`): **the handler fired** (stage 1 would mean it never ran), but the fixture then required the callout's ACTIVE flag (c_flags & 2) to be clear. FreeBSD does not
clear CALLOUT_ACTIVE when a callout fires; the handler must call callout_deactivate. Our handler only counted, so ACTIVE stayed set and the fixture reported a timeout.
By design a timeout stops the suite (other 9 cases of batch 90 NOT_RUN), quarantines the retained pages (`PHASE3_RESULT status=52 router_state=5 module_state=7 quarantined=1`)
and the loader exits cleanly; console stayed up (80 procs). Fix: `ps5_time_callout_fire` deactivates the owning timer before completing; stage-2 timeouts now report
`flags | iflags<<8 | fires<<16`. Disassembly (Ps5Core): callout_process's handler call has no CFI range check, so CFI was not the cause.
The other 49 callback cases did not run; they need a fresh (non-quarantined) boot.

## Instrumentation added during the run
`iface_observe()` (tag 0x0b5e, low 48 bits) reports a failed fixture's observed value through td_retval[1]; the gateway relays it as `observed`.
Used by td_retval, nameidata, vm_page (PG_ZERO), wait6, fpugetregs, pause, clock_gettime, callout. Still missing: `_sleep`, `recvit`, `soreceive`.

## Next
Fresh boot: all 50 callback cases on the callback ELF (callout handler fixed); observation channel for `_sleep`/`recvit`/`soreceive`.

## CFI-checked call sites (not run): `needs a type-table landing`
Cases `kimports.soupcall_clear`, `loader.soupcall_clear` (socket upcall site `0x924555`, table `TEXT+0x2b7670`, 0xa5 entries) and `kabi.offset.mbuf.m_data`, `kabi.offset.mbuf.m_len`,
`kabi.offset.mbuf.m_next`, `kimports.m_freem`, `loader.m_freem` (mb_free_ext `call r15` at `0x468164`/`0x4681ab`, table `TEXT+0x2ae950`, 0x41 entries). Both sites range-check the callee and a miss calls
`0x48e100`, which logs and executes `ud2` (`0x48e181`). The first two attempts wedged the console (soupcall_clear at 17:36, mbuf.m_data at 18:25). They are not run again until a free thunk of the matching
type table carries a rewritten int3 landing to the module function (see ps5/iface/session2-soupcall-wedge.md). Callout, wakeup and fork_exit-style sites (`0xb90f5e`) are unchecked and pass.

## CFI routes installed by the module itself (`ps5/iface/runtime/cfi_route.h`, host test `tests/ps5_iface_cfi_route_host.py`)
The module, at the case's entry, rewrites the int3 landing of a free jump-table thunk (verified stock bytes, page-table entries opened
writable/NX-XOTEXT-free, TLB + all-core instruction sync, landing -> `movabs rax, handler; jmp rax`) and hands the kernel the THUNK; it restores the landing and the
entries after the case. Free, unreferenced thunks used: ext_free/sendsig table 0x2ae988, soupcall 0x2b76e8, sysent 0x2b5a60, sv_trap 0x2bc5b8, set_retval 0x2b3b90.
Console results (session-loop callback ELF 83a8f20e): PASS mbuf.m_data/m_len/m_next, kimports.m_freem, loader.m_freem (ext_free site), kimports/loader.soupcall_clear
(socket upcall site), hook.sysent.sy_call, hook.sysentvec.sv_fetch_syscall_args, ksiginfo.ksi_addr/ksi_code/ksi_signo (real #PF, routed sv_sendsig).
Open: ksiginfo.ksi_trapno fails check 8 (observed trapno differs); trapframe.tf_addr (routed sv_trap) fails the 'private vector owns this fault callback exchange' check at TRIGGER/FINISH
(stage-4 timeout) and stops the callback phase; hook.sysentvec.sv_set_syscall_retval, hook.sysentvec.sv_trap, layout sv_sendsig/sv_trap, trapframe.tf_r11/tf_trapno not yet run past that stop.
The kthread/kproc lifecycle cases stay held (cause open).

## Routed signal cases: ksi_trapno (20:31 console run)
`kabi.offset.ksiginfo.ksi_trapno` fails its final comparison with observed `0xb02ffe9000c`: the kernel's `ksi_trapno` (typed offset) = **12** (T_PAGEFLT, correct), signal 11 (SIGSEGV), hook invoked once,
but the user-side oracle (`exchange.trapno`, the mcontext trapno the user runtime reads from the signal's ucontext) is **0xffe9 (low 16 bits)**, not 12. The kernel field is right; the user-side
mcontext offset/encoding the runtime assumes for `mc_trapno` is what disagrees on 10.60. `kabi.offset.trapframe.tf_addr` (routed sv_trap) still ends in the stage-4 'private vector owns the exchange' check
(ordinal 8) and stops the callback phase; tf_r11/tf_trapno/sv_trap/sv_sendsig layout and the sv_set_syscall_retval/sv_trap hooks stay unrun behind it.
Core stage 3 (Ps5Core blob 458694cf): stages 0-2 pass; BOOT reaches the host shmem init (4096 x 16 KiB blocks + kva ok) and fails at the core's 128 MiB headroom rule (59 of 128 MiB available): status 0x5035030203000c0e.

## Routed sv_sendsig / sv_trap cases (callback ELF, console, 21:10-21:20)

- PASS: `hook.sysentvec.sv_set_syscall_retval`, `hook.sysentvec.sv_trap`, `kabi.offset.sysentvec.sv_trap`,
  `kabi.offset.sysentvec.sv_sendsig`, `kabi.offset.ksiginfo.ksi_trapno`, `kabi.offset.trapframe.tf_addr`,
  `tf_r11`, `tf_trapno` (all through the module-installed CFI routes).
- The earlier `ksi_trapno` / `tf_*` / `sv_sendsig` failures were the fixtures' user-side oracle, not the kernel
  hooks: the SDK's user `ucontext` slot named `mc_trapno` reads 0xffe9 on 10.60 (kernel `ksi_trapno` / `tf_trapno` = 12 = T_PAGEFLT).
  The kernel `tf_r11` low 16 bits were also 0xffe9 in both runs, while the slot named `mc_r11` read 0x18; the fixture
  therefore expects 12 for the trapno cases and compares `tf_r11` with the user `mc_trapno` slot (low 32 bits).
  This slot mapping is an inference from two matching samples, not a documented layout.
- `iface_observe` now also reports the kernel value / expected value / frame_valid / foreign thread / signal in the
  trapframe finish check (kernel value in the low 16 bits, expected in bits 16..31).
- Route landing: `ps5_cfi_route_install` takes over our own `movabs rax; jmp rax` stub left by an earlier module
  instance (timed-out cases keep their route) and still refuses any other non-int3 landing.
