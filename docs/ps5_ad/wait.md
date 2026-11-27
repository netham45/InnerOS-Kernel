# PS5 adapters, package `wait`: `kern_wait6`, `vm_map_remove` (retail 10.60)

Files: `core/target/ps5/ps5_ad_wait.{h,c}`, `tests/ps5_ad_wait_host.{c,py}`. All raw offsets are `kernel_1060.bin` image offsets (= TEXT base + offset);
`dis A-B` = `build/ps5core-work/kdis.py A B`. Everything below is static (disassembly + the survey records); nothing was run on the console.
Test: `python3 tests/ps5_ad_wait_host.py` (builds the test with `gcc -O1 -std=gnu11 -Wall -Wextra -Werror`, runs it, then runs 26 mutants of the adapter that must all fail the test).
Result of this session: 116 checks, 0 failures; 26 of 26 mutants killed (a build error does not count as a kill). The adapter object also compiles with
`-O2 -fPIC -fno-builtin -fvisibility=hidden` with only PC-relative relocations and one external symbol (`lkl_printf`).

## Which imports are left (`ps5_tables_refused`)

`python3 tests/ps5_shim_host.py` prints only the counts (`required=110 raw=72 adapted=7 refused=31`); the names follow from the table rule in `ps5_tables.c`
(raw if survey verdict 1 without adapter flag or `reviewed_raw`; adapted = the seven in-blob thunks; else refused), reproduced from `lkl_kimports.h` + `ps5_bound_table.h`
(31 names, same count as the harness):

| name | owner |
|---|---|
| `kern_wait6`, `vm_map_remove` | **wait** (this package) |
| `thread_alloc`, `thread_free`, `thread_link`, `kern_thr_alloc`, `thread_lock_flags_`, `thread_cow_get` | thread1 |
| `cpu_copy_thread`, `thread_single`, `endpoint_cred_set` | thread2 |
| `tdsignal`, `kern_sigaction` | signal |
| `fpugetregs`, `fpusetregs` | fpu |
| `fget`, `kern_openat`, `kern_fsync`, `kern_socket`, `kern_listen`, `kern_accept`, `kern_sendit`, `kern_recvit`, `kern_setsockopt`, `kern_getsockopt`, `kern_shutdown`, `soupcall_set`, `soupcall_clear`, `solisten_upcall_set` | fdnet |
| `pmap_remove`, `pmap_protect` | nobody in the package list (see below) |

Every import that `core/proc/proc_exit.c` and `proc_core.c` call (`VI->`: cpu_fork_kthread_handler, crfree, crhold, endpoint_cred_set, exit1, fork1, kern_thr_exit, kern_wait6,
mtx_*, pause_sbt, sched_add, tdsignal, thread_lock_flags_, wakeup) is raw/adapted or owned by another package, except `kern_wait6`. So `kern_wait6` is the only
process-exit-path import this package has; `vm_map_remove` is not called by `core/proc` at all (only by `core/mm/mm_selftest.c`, test builds, and as a non-NULL check in
`proc_core.c:1280`).

`pmap_remove` / `pmap_protect` stay refused and are **not on any PS5 path**: the only callers are `core/mm/mm_proj.c:322,335,337,385` (common 4 KiB code) which the
PS5 build replaces with `mm_proj_target.inc` (`one_op` routes every operation to `ps5_mm_remove`/`mm_pte.c`, owner Ps5Mem; `granule_remove_all` replaces the `USER_MAX` call). If a
non-NULL, harmless table entry is wanted, Ps5Core can bind `pmap_remove` to a thin whole-group wrapper (`ps5_mm_remove` has the exact contract); `pmap_protect` has no proven
range-protect callee (`~/ps5_kernel/ps5_target_pmap_import_evidence.json`, `needs_evidence`), so it must stay refused. I did not touch either.

## `kern_wait6`  (raw `0xbd90b0`)

Sony shape: seven direct arguments `(td=rdi, idtype=esi, id=rdx, status=rcx, options=r8d, wrusage=r9, siginfo=[stack])` (`dis 0xbd90b0-0xbd90d3`: r9 -> `[rbp-0x70]`, rcx -> `[rbp-0x58]`,
rdx -> `[rbp-0x40]`, r8d -> r15d, esi -> r14d, rdi -> r12; siginfo is `[rbp+0x10]`). The match call at `0xbd9260-0xbd927c` re-passes (td, p, idtype, id, status, options, wrusage, siginfo, 0).
That is the FreeBSD 11 signature in `lkl_kimports.h:183`, so the adapter is a pass-through with the checks below. The success value is not the return value: the pid
goes to `td+0x408` as a 64-bit store (`0xbd959e-0xbd95a5`, `0xbd96c9-0xbd96cd`; matches kabi `thread_td_retval = 1032`, `ps5_bound_table.h:190`, which `reap_main` already reads through
`FLD64(td, VK->thread_td_retval)`, `proc_core.c:1196`): **no caller change is needed**.

| fact | proof | adapter behaviour |
|---|---|---|
| `td` must be curthread | the proc is `td+8` (`0xbd9113`, kabi `td_proc = 8`), the sleep is `_sleep(q, q+0x130, 0x105c, ..., flags 0x100)` on the calling thread with the mutex of `td->td_proc` (`dis 0xbd93e6-0xbd940e`; kabi `p_mtx = 304`, lock word `+0x148` is the `+0x18` word `0xbd9129/0xbd9139`), the retval is stored into `td` | `td == NULL` or `td != %gs:0` -> refused, EINVAL |
| option bits | `test r15d, 0x7fffffc0; jne -> 22` (`0xbd916b`), `and eax, 0x36; je -> 22` (`0xbd917b`): bits outside 0x3f, or none of WUNTRACED(2)/WCONTINUED(4)/WEXITED(0x10)/WTRAPPED(0x20), answer EINVAL before any lock. WNOHANG = 1 (`0xbd9388`), WNOWAIT = 8 (`0xbd952f`), WEXITED = 0x10 (zombie eligibility `0xbd9de8`) | only `WEXITED [\| WNOHANG \| WNOWAIT]` pass; everything else (including the stop/continue/trace events, whose paths `0xbd9300-0xbd9370`, `0xbd95bf-0xbd9685` were not followed to the end) is refused with EINVAL without entering Sony. For invalid bits this is exactly Sony's own answer |
| idtype | match function `0xbd9cf0`: `cmp r13d, 0xc; ja` + jump table at `0x1a1dbf0` (read from the image): 0 -> `0xbd9d4b` (`p_pid` at `proc+0xbc` == low 32 bits of id; kabi `p_pid = 188`), 7 -> `0xbd9d57` (`proc+0x3c0 == 0`, i.e. a child without a process descriptor), 2/3/5/6/12 -> pgrp/session/uid/gid/jail compares, 1/4/8-11 -> never match | only P_PID (0) and P_ALL (7), the two idtypes `proc_core.c:1182,1199` use (`P_WALL_IDTYPE 7`, `P_PID_IDTYPE 0`, `proc_internal.h:20-21`); others refused |
| P_PID with id 0 | `0xbd9118-0xbd915b`: idtype in {0,2} and `id == 0` (32-bit test) is rewritten to P_PGID of the own group (`proc+0xb30`) | P_PID with `id <= 0` or `id > 0x7fffffff` refused (the compare uses 32 bits, so a larger id would alias another pid) |
| `wrusage` | filled by `0xbd9e97-0xbd9ee3` (0x90-byte copy from `proc+0x230` plus a second helper `0x4cab90`): `struct __wrusage` layout not proven | non-NULL refused; the core passes NULL |
| `siginfo` | `0xbd9e13-0xbd9e93`: 0x50 bytes zeroed (`0x28e240`), `si_signo = 0x14` (SIGCHLD, qword store at +0), `si_code` +8 (1/3 = CLD_EXITED/KILLED), `si_pid` +0xc, `si_uid` +0x10, `si_status` +0x14 = FreeBSD `siginfo_t` | passed through (kernel buffer of 0x50 bytes) |
| status | int store at `0xbd9741`/`0xbd9581`/`0xbd9605`, only when the pointer is non-NULL | passed through |
| no matching child | `0xbd94ac-0xbd9514`: after the child scan and the debuggee list (`proc+0xc38`) found nothing and `proc+0x1f8` is 0, `r13d = 0xa` | passes ECHILD (10) through. **The core's dead-mode reconcile depends on exactly 10** (`proc_core.c:1190`) |
| `WNOHANG`, children but none zombie | `0xbd9388-0xbd938c` -> `0xbd96d9-0xbd96ec`: returns 0 and stores 0 at `td+0x408` | passed through |
| blocking | `_sleep` priority `0x105c` (PCATCH = 0x1000 set), result is the function's return value (`0xbd940e`, `0xbd948c-0xbd9495`) | EINTR (4) / ERESTART (-1) pass through; `reap_main` retries on both (`proc_core.c:1183`) |
| zombie, WNOWAIT | `0xbd952f test r15b, 8; jne 0xbd9569`: skips the final free; `0xbd959e` stores the pid | the reaper's poll leaves the zombie, its second call (P_PID, WEXITED) frees it (`0xbd9700+` reap helper) |

Every refusal returns **EINVAL (22), never ECHILD**, writes one ring line (`ps5: kern_wait6 refused: <reason> (idtype=.. id=.. options=..)`), and calls nothing. ECHILD is
reserved for the real "no child" answer because `reap_main` reconciles the live list on it under DEAD/HALT.

Interface-run observation (`ps5/iface/widening-results-2026-11-19.md:18`: "no-child wait returns EINVAL (22), not ECHILD"): the loader fixture `kmod/lkl_ifacetest/iface_loader.c:461`
calls `kern_wait6(td, P_PID, INT_MAX, &status, WNOHANG, ...)` and expects ECHILD. WNOHANG alone has no event bit, so `0xbd917b` answers 22 before any lookup; on FreeBSD 11.4/14.4 the same
call answers ECHILD. This explains the loader variant; the `kimports` variant (`iface_imports_a.c:3357`, `WEXITED|WNOHANG|WNOWAIT`, self pid) should reach `0xbd9514` and answer 10, and its second
call (`WNOHANG` only, expected EINVAL) matches. The record carries one `observed` value (0x16) and cannot tell which check produced it.

Verified against the model: the core's reaper replay (two calls through the installed import table) reaps zombies in order, sees ECHILD at the end, and EINTR/ERESTART are not failures.

### Still refused / open, and the console question that would lift it

| refused request | why | console question |
|---|---|---|
| `kern_wait6` from a thread other than the owner of `td` | sleeping and retval would disagree | none needed: the core never does it |
| WUNTRACED / WCONTINUED / WTRAPPED / missing WEXITED | stop-continue-trace paths not read to the end | run `kern_wait6` with each option on a child that is stopped (SIGSTOP) and observe return, status word (`0x7f | sig<<8`, `0x13` for continued) and `td+0x408` |
| non-NULL `wrusage` | layout of `struct __wrusage` as filled by `0xbd9e97-0xbd9ee3`/`0x4cab90` not proven | pass a zeroed 0x120-byte buffer with a child that has run for a measured time; read back the two 0x90-byte rusage blocks |
| P_PID with id 0 or id above INT_MAX, idtypes other than 0/7 | semantic change (own process group) or 32-bit aliasing | none (the core does not need them) |
| (not refused, to observe) `proc+0x1f8` non-zero branch `0xbd94d5-0xbd9501` | with no matching child Sony returns success and the stored pid instead of ECHILD; unknown what sets it | on the console: after a P_ALL poll answered 0, check that a zombie exists (`kern_wait6` P_PID of the same pid answers 0, not ECHILD). `reap_main` already tolerates the answer (`reap_detach` returns NULL for an unknown pid) |
| (not refused, to observe) children with a process descriptor | P_ALL skips them (`0xbd9d57`) | read `proc+0x3c0` of an endpoint process created by `fork1` without RFPROCDESC: it must be 0, else P_ALL never reports the endpoint and `reap_main` never reaps it |
| (not refused, to observe) the sleep's wakeup | the wait sleeps on the *parent proc* as channel (`_sleep(q, ...)`, `0xbd93e6`) and relies on the child's exit path waking `p_pptr`; not exercised | one real exit of a `fork1` child while the reaper blocks: the poll must return 0 with the pid in `td+0x408` |

No defensive critical-section/spin-count check is made before a blocking call (the core's reaper is a kthread with none held; adding one would be a guess about the caller).

## `vm_map_remove`  (raw `0x31d7f0`)

Shape `(map, start, end) -> KERN_*`, the FreeBSD 11 shape. `dis 0x31d7f0-0x31d898`: the map lock is taken inside (`map+0x244 & 0x10`: mutex word `map+0x1a8` via `0x4eec40`,
else `sx_xlock` of `map+0x170` via `0xc45a40`; with bit 8 a counter at `td+0x5a8` is bumped), timestamps `map+0x1c0/+0x1c4` incremented, the bounds are clamped to `[map+0x20, map+0x28]`
(`0x31d85a-0x31d87d`), the deletion engine `0x3162d0(map, start, end)` runs, the lock is released by `0x3134d0(map, 0, 0)` and its result returned. The caller therefore **must not hold the
map lock** (the core's `mm_selftest.c:184,190,252` calls it after `vm_map_unlock_`).

| fact | proof | adapter behaviour |
|---|---|---|
| bounds must be 16 KiB aligned | the deletion engine collects the removed entries' byte bounds (`entry+0x20/+0x28`, `0x3169cc-0x3169d8`) and calls `0x8f33e0` (`dis 0x8f33e0`: `jmp 0x8e47e0` = `pmap_remove`) with them (`0x31647a-0x316489`, `0x31658d`, `0x316754`, `0x31693c`...). `pmap_remove`/`pmap_protect` end their loop only on `cursor == eva` in 0x4000 steps, so an unaligned bound overruns (RA 2, `docs/PS5_RESEARCH_ANSWERS.md:37-38`; `core/target/ps5/ps5_mm_adapt.h:10`). Clipping at an unaligned request bound also builds the split object with `(end-start) >> 14` pages = 0 for a < 16 KiB part (`0x318523-0x31853f`, `~/ps5_kernel/ps5_compat_verdicts.json` `kimports.vm_map_remove`) | `map == NULL` or `(start \| end) & 0x3fff` -> refused, KERN_INVALID_ARGUMENT (4), one ring line, nothing called |
| empty range | `0x3162fa: cmp rsi, rdx; je` returns 0 (eax cleared at `0x3162ef`) before any entry is touched; the clamp (`cmova/cmovb/cmovae`) makes `start >= end` empty as well | aligned `start >= end`: returns 0 without entering Sony (no lock, no timestamp bump: the only observable differences) |
| failure value | the engine's own errors are 4 (`0x31634f`, `0x316375`, `0x3163dd`: clip of a forbidden object or a misaligned object offset) | passed through; 4 is also what a refusal returns |
| success | 0 | passed through (`mm_selftest.c:252` requires 0) |

The core's only real request, the selftest window `[0x300000000000 + role*0x10000000, + 64*4096)`, is 16 KiB aligned (256 KiB long), so it passes unchanged.

### Still refused / open

* **Entries with unaligned bounds are not detected.** The adapter only sees the request. An entry created with an unaligned start or end (the exec placeholder of `proc_start.c:108`
  is inserted at `0x1000`..`end`) is removed with `pmap_remove` over its own bounds (`0x3169cc`) even when the request is aligned, which is the overrun above. No current caller removes
  such an entry with `vm_map_remove` (exit frees the whole vmspace, `vmspace_exec` replaces it). A caller that ever does must first prove the entry layout. *Console question:* build one entry
  at `[0x1000, 0x40000)` in a private vmspace (as `proc_start.c` does), then `vm_map_remove(map, 0, 0x40000)` and read back whether `pmap_remove` ran past `0x40000`
  (resident count of the pmap, a mapped page at `0x40000` surviving). Until then treat that removal as unsupported. If the guard is wanted in the adapter instead, it needs
  `0x313c00(map, addr, &entry)` (lookup, byte bounds, header sentinel is the map itself, next at `+8`: `0x316310-0x316324`, `0x316390-0x316399`) under `vm_map_lock_` and a walk of the entries intersecting the
  range checking `+0x20/+0x28`; that is a second set of kernel calls and was not added.
* Splitting a NULL-object entry (a remove that does not cover whole entries) creates a shared anonymous object sized `(entry.end - entry.start) >> 14` pages (`0x318523-0x31853f`, Sony's 16 KiB page
  count, not the 4 KiB count the FreeBSD fixtures expect: `ps5_compat_verdicts.json` `kimports.vm_map_remove` `verdict_scope`). With 16 KiB-aligned entries this is a correct count; the
  adapter does not rely on it.
* The clamp to the map bounds (`map+0x20/+0x28`) means a request beyond them silently removes less; not an issue for the selftest.

## Not covered by this package (for Ps5Core)

* `pmap_remove` / `pmap_protect` (above): unreached on the PS5 build.
* Core callers needing change: none. The adapters rely on `VK->thread_td_retval == 0x408` (already bound), `P_WALL_IDTYPE == 7`, `P_PID_IDTYPE == 0`, `P_WEXITED == 16`, `P_WNOWAIT == 8`.
* Integration (yours): call `ps5_ad_wait_bind(b)` then `ps5_ad_wait_install(imp)` in `ps5_tables_build`, add `ps5_ki_kern_wait6`/`ps5_ki_vm_map_remove` to `is_adapter()`, add
  `core/target/ps5/ps5_ad_wait.c` to `core.mk` and `STAGED_SOURCES` in `tests/ps5_shim_host.py`. `ps5_tables_build` binds `kern_wait6` and `vm_map_remove` raw otherwise only through `reviewed_raw`;
  they are refusal thunks today, and `ps5_shim_host.c:CHECK_EQ(st.adapted, 7)` will need to become 9.
