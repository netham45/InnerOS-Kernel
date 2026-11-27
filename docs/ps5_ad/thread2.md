# PS5 10.60 adapters, package thread2: `cpu_copy_thread`, `thread_single`, `endpoint_cred_set`

Files: `core/target/ps5/ps5_ad_thread2.{h,c}`, `tests/ps5_ad_thread2_host.{c,py}`, this note.
Written and host-tested only; nothing here has run on the console. "Dis A-B" is a range of `kernel_1060.bin` (raw image offsets = text-relative, KNOWN_FACTS 55), read
with capstone (`build/ps5core-work/kdis.py`, or `build/ps5ad-thread2/d.py`, which also prints through undecodable bytes). Survey references are
`~/ps5_kernel/ps5_compat_import_symbols.json` (ICS), `ps5_compat_kabi_inline_hooks.json` (KIH) and `ps5/iface/ps5_bindings.json`.

## Verdict

| import | adapted | Sony entry (raw) | shape of the adapter |
|---|---|---|---|
| `cpu_copy_thread(td, td0)` | yes | 0xa50c70 (same two arguments) | proves the thread_alloc layout of both threads, then calls the entry; refuses (void, ring line) otherwise |
| `thread_single(p, mode)` | yes | 0xb89350 (same two arguments, same 0/1 answer) | SINGLE_EXIT only, caller must be a thread of `p` holding the proc lock; refusal answers 1 |
| `endpoint_cred_set(p, td, cred)` | yes | not a kernel entry; thunk over 0x4eec40 / 0x2f7590 / 0x2f57a0 / 0x4ef1d0 / 0x2f57c0 | the FreeBSD 11 thunk in the kernel's own order; refusal answers EINVAL (22) |

Nothing of this package stays refused except what the contract guards below exclude (modes other than SINGLE_EXIT, a running `td` for the credential swap): those are
refusals of requests the core never makes. For each guard the "console question" column says what would lift it.

## Evidence

### cpu_copy_thread (0xa50c70-0xa50d5b)

| fact | proof |
|---|---|
| arguments `rdi = td` (child), `rsi = td0` (parent); `td_pcb = [td+0x3f8]` | Dis 0xa50c7a-0xa50c84, 0xa50c8b; ICS:227-246 (`target_evidence`: "SysV RDI=child, RSI=parent") |
| pcb is `bcopy(src = td0 pcb, dst = td pcb, 0x1c0)` (bcopy = 0x28ed50 takes (src, dst, len): same convention as every other copy in the image, e.g. 0x477b55-0x477b69) | Dis 0xa50c8e-0xa50c96 |
| flags `+0x100 &= ~0x1c`, `pcb_save (+0x148) = pcb + 0x1c0` | Dis 0xa50ca2-0xa50caa |
| user FPU image: `bcopy(src = A(td0), dst = pcb(td) + 0x1c0, ext)` (the length register `edx` keeps the unrounded `ext`; only the source address uses the rounded value), `A(t) = [t+0x470] + (u32 [t+0x478] << 14, sign-extended) - ((ext + 0x3f) & ~0x3f)`, `ext = u32 at text + 0x39f5f08` (rip-relative: 0xa50cbe + 0x2fa524a) | Dis 0xa50cb1-0xa50cd4; the same global and arithmetic in `cpu_thread_alloc` 0xa50aec-0xa50b04 |
| `+0x100 \|= 1` after the copy, trapframe `bcopy(td0->td_frame (+0x460), td->td_frame, 0x110)`, `tf_rflags (+0xf8) &= ~0x100` (PSL_T) | Dis 0xa50cd9-0xa50d0e; `sizeof(trapframe) = 272 = 0x110` is the kabi value (`ps5_bound_table.h`) |
| child resume context: `pcb+0x18 = fork_return thunk (0x2b1438)`, `+0x20 = 0`, `+0x28 = frame - 8`, `+0x30 = td`, `+0x38 = fork_trampoline thunk 0x2b0fd0`; `td+0x480 = 1` (spinlock count), `td+0x488 = 0x202` (saved flags) | Dis 0xa50d07-0xa50d46 (lea targets: 0xa50d07 - 0x79f8cf and 0xa50d0e - 0x79fd3e); the thunk 0x2b0fd0 jumps to 0x24fba0, which passes `r12` (= `pcb+0x18`), `rbx` (= `pcb+0x30`), `rsp` (= frame) to fork_exit 0xcad4e0 (Dis 0x24fba0-0x24fbae, 0xcad4e0-0xcad542); `cpu_fork_kthread_handler` 0xa509e0 overwrites +0x18/+0x30 (ICS:248-262) |
| the thread layout the entry presumes: `td_pcb = A - 0x1c0`, `td_frame = A - 0x2d0` (so pcb + 0x1c0 == A, frame = pcb - 0x110) for every thread | `cpu_thread_alloc` Dis 0xa50ae0-0xa50b23: `[rdi+0x3f8] = A - 0x1c0`, `[rdi+0x460] = A - 0x2d0`; called by `thread_alloc` 0xb88bb0 (0xb88be7) and 0xb88c20 (0xb88c87) |
| call order in the kernel's own thread constructors: `thread_alloc`, `cpu_copy_thread(new, parent)`, zero `td+0xe4..0x3b0`, copy `td+0x3b0..0x3f8`, `td_proc`, cred inherit (0xb88d50), ... then `cpu_fork_kthread_handler` | thread_create Dis 0x477b13-0x477ba1 (caller of the entry at 0x477b3a); kthread_add helper Dis 0x92b342-0x92b40e (callers 0x92b400, then 0xa509e0 at 0x92b40e) |
| entry writes only pcb (`td_pcb` region incl. its FPU area), frame, `td+0x480/0x488`; it reads only `td+0x3f8/0x460/0x470/0x478` of both threads: the core's `range_zero`/`range_copy` of `td+0xe4..0x3f8` (core/proc/proc_thread.c) before the call do not overlap, so their relative order is free | Dis 0xa50c70-0xa50d5b (every memory operand listed above) |

Adapter behaviour: both pointers kernel-canonical and distinct; `ext` read from `text + 0x39f5f08`; for BOTH threads `kstack` canonical, `pages != 0`, `pcb == A - 0x1c0`,
`frame == A - 0x2d0` recomputed with the entry's own 32-bit arithmetic. Any failure: one ring line, nothing called. Why check at all: the entry copies `ext` bytes
to `pcb(td) + 0x1c0` and `0x1c0` bytes to `td_pcb`; a thread that was not built by `cpu_thread_alloc` (or an `ext` that changed after it was built) would make those copies
overrun. A genuine `thread_alloc` thread passes trivially.

Differences against FreeBSD 11.4 `cpu_copy_thread`: none in what the core consumes. The survey verdict `present_different` (ICS:227-246) is about the native interface fixture
reading native struct offsets (td_pcb +0x3b0, td_frame +0x418, kstack +0x428), not about a different call shape. What the child gets: td0's pcb, td0's last saved user FPU image
(not the live registers: the core sets the Linux task's FPU state itself through the fpu package), td0's trapframe with TF single-step cleared.

Refusal problem the caller cannot see: the import is `void`. A refusal leaves the new thread's pcb/frame as `thread_alloc` left them, and the core then calls
`cpu_fork_kthread_handler` and `sched_add`s it. By construction the refusal cannot happen for threads from `thread_alloc` (the checks are the entry's own layout), so it is a
tripwire: the ring line `ps5: cpu_copy_thread refused: ... new thread left uninitialised` and `ps5_ad_thread2_stats().copy_refused` are the observable. If the integrator wants it
non-fatal, `bsd_thread_create` (core/proc/proc_thread.c) would have to check the counter before `cpu_fork_kthread_handler` and fail the thread; that is a caller change I did not make.

Console question (Q-T2-1): none needed to bind. To lift "tripwire never fires": boot, create one NEW_THREAD, expect no `cpu_copy_thread refused` line; for completeness dump
`*(u32 *)(text + 0x39f5f08)` (the static image holds 0x400 there; the value is set at boot from CPUID and is only used live).

### thread_single (0xb89350-0xb89956)

| fact | proof |
|---|---|
| `thread_single(rdi = p, esi = mode)`, curthread = `%gs:0` | Dis 0xb89361, 0xb89370-0xb89373 |
| modes `1` = SINGLE_EXIT (`p_flag += 0x400`), `2` = SINGLE_BOUNDARY (`0x400000`), `3` = SINGLE_ALLPROC (`0x2000000`, PS5/newer-FreeBSD only), `0` = SINGLE_NO_EXIT; `0x80000` (P_STOPPED_SINGLE) is set for all | Dis 0xb893ac-0xb893e4; `ps5_bindings.json:29985-29991` / ICS:2440 name `thread_single 0xb89350(p, SINGLE_EXIT=1)` |
| mode != 3 and `!(p_flag (+0xb0) & 0x80 = P_HADTHREADS)`: returns 0 without touching anything | Dis 0xb8937b-0xb89386, 0xb89945-0xb89956 |
| `p_singlethread (+0x398)` set by someone else: returns 1 | Dis 0xb8938c-0xb893a1 (`r15d = 1`, `jne 0xb89945`) |
| remaining-thread count `p_numthreads (+0xb40)` (- `p_suspcount +0x3a0` for modes 0, 2) and target 1 | Dis 0xb89960-0xb8998b, `cmp eax, r15d` at 0xb89411; ICS:2440-2462 |
| after the siblings are gone (mode 1): `p_singlethread = 0`, `p_flag &= ~(0x80000 \| 0x400 \| 0x80)` (P_HADTHREADS cleared: the process is unthreaded), then waits until `p_exitthreads (+0x334) == 0` yielding with the proc lock dropped (`0x6d1ea0(curthread)` = sched_relinquish), returns 0 | Dis 0xb8941a-0xb894aa (mask `0xfff7fb7f`), 0xb89934-0xb89956 |
| the proc lock is the mutex word at `p + 0x148`: the function drops it (`0x4ef1d0`) and retakes it (`0x4eec40`) around its waits, i.e. the caller must hold it | Dis 0xb8946e-0xb8948d, 0xb89882-0xb898bf; `0x148` = kabi `proc_p_mtx 0x130` + `mtx_mtx_lock 0x18` (KIH:2703: "lock routines at 0x4eecd9 / 0x4ef1f9 subtract 0x18") |
| mutex word encoding (owner check): unowned = 4, owned = thread pointer (| MTX_RECURSED 1 \| MTX_CONTESTED 2) | lock fast path Dis 0x4eec6d-0x4eec7b (`cmp rax, 4`, `cmpxchg [rdi], curthread`); unlock fast path Dis 0x4ef213-0x4ef223 (`cmpxchg [rdi], 4` expecting curthread) |
| while the siblings have not retired, mode 1 does NOT sleep on a wakeup: it unlocks the sched spinlock (`p+0x38`) and the proc lock and polls with `0xc026a0` (pause_sbt, wmesg at 0xb8989c, `100 * [0x37a3fc0]` sbintime [INFERENCE: tick_sbt], flags 0x100), retakes the locks and re-evaluates | Dis 0xb89866-0xb898d6. The core's comment ("thread_exit wakes the waiter") describes FreeBSD; on 10.60 the poll finds the siblings gone. Latency of the exec: up to one poll period; the pause is the non-interruptible Sony `pause_sbt` (BOOT answer Q5), so a sibling that never exits blocks the exec thread forever, as in FreeBSD |
| siblings: `thread_suspend_check` (0xb89c10-0xb89f91) calls the process vector's optional hook at `vector + 0xe8` for the losing sibling of a SINGLE_EXIT; NULL in every sampled vector | `~/ps5_kernel/research/C1_syscall.md:28`, `ps5_bindings.json:29735` |

Adapter behaviour: refuses (ring line, answer 1, nothing called) unless `mode == 1`, `p` and curthread are kernel pointers, `td_proc(curthread) == p` and
`(word at p+0x148) & ~7 == curthread`. These are exactly the preconditions the entry relies on without checking: a thread outside `p` is never counted by the
remaining-thread loop (the wait could not end); a lock the caller does not hold makes the entry's own unlock/relock panic. The raw answer is returned unchanged
(0 = single-threaded now or never threaded, 1 = someone else is single-threading), which is the contract the core documents (`lkl_kimports.h`) and `retire_siblings` maps to EBUSY.
`core/proc/proc_exec.c retire_siblings` already holds `proc_plock(proc)` (= `p + 0x148`) with `proc = TD_PROC(td)` of the calling endpoint thread: it meets the contract unchanged.

Modes 0, 2 and 3 are refused because the core never asks for them and only mode 1 has been traced to its end here (0xb898db-0xb89934 handles 2 differently again).

Console questions: (Q-T2-2) with an endpoint process holding sibling threads, an exec: expect the ring line-free return 0, then `p+0xb0 & 0x80 == 0`, `u32 p+0xb40 == 1`,
`u32 p+0x334 == 0`. (Q-T2-3) dump `u64 *(p+0xa00)` (the clone's `p_sysent`) `+ 0xe8` once at INIT: the sibling hook is NULL in the cloned vector; if it is not, the siblings
run Sony's hook at retirement, which nothing here proves harmless for an endpoint.

### endpoint_cred_set (thunk; 0x2f57a0, 0x2f7590, 0x2f57c0, 0x4eec40, 0x4ef1d0)

| fact | proof |
|---|---|
| `proc_set_cred(rdi = p, rsi = new)`: `old = p+0x40; p+0x40 = new; if (new) ++u32 [p+0x20c]; return old`. `p+0x40` = kabi `proc_p_ucred` (64) | Dis 0x2f57a0-0x2f57b8; KIH:2820 |
| `crhold(cred)`: `lock add [cred], 1; return cred` | Dis 0x2f7590-0x2f759c |
| `crfree(cred)`: `lock xadd [cred], -1`; the previous value 1 destroys it (releases +0x20/+0x28/+0x30/+0x38 objects, `free`); no lock is needed | Dis 0x2f57c0-0x2f5846 |
| thread credential is `td+0x140` (kabi `thread_td_ucred` 320, one-to-one: KIH:3841); a second thread object `td+0x148` (= `proc+0x60`, refcount at `+0xf0`) and the thread's credential generation `td+0x418` exist and are NOT part of the credential swap | thread constructor Dis 0xb88d10-0xb88d4e (`td+0x140 = crhold(p+0x40)`, `td+0x148 = hold(p+0x60)`, `td+0x418 = p+0x20c`); destructor 0xb88ad0-0xb88b03 |
| the kernel's own credential replacement: lock `p+0x148` (0x4eec40, args esi = edx = ecx = 0), `proc_set_cred(p, new)`, then `crfree(old td+0x140)`, `td+0x140 = crhold(p+0x40)`, unlock (0x4ef1d0, args 0) | Dis 0x55d73e-0x55d747, 0x55d7b8-0x55d7c2, 0x55d7d2-0x55d7ee, 0x55d7fb-0x55d805 (the kernel frees the old thread credential under the lock; the FreeBSD thunk, which the adapter follows, frees both old references after the unlock) |
| userret refresh when `td+0x418 != p+0x20c`: `0xb88da0` (under `p+0x148`: `td+0x140` vs `p+0x40`, `td+0x148` vs `p+0x60`, then `td+0x418 = p+0x20c`); so leaving `td+0x418` stale after the swap is harmless | Dis 0xb88da0-0xb88e5e; checks at 0x42bd02-0x42bd13, 0x42cff8-0x42d00a, 0x5119a8-0x5119bb |
| the FreeBSD 11 loader thunk this replaces | `kmod/lkl_loader/lkl_tables.c native_endpoint_cred_set` (11.x branch); ICS:365-390 (`verdict one_to_one`, "target-aware adapter can implement exact pinned stopped-child ownership") |

Adapter behaviour (success): `mtx_lock(p+0x148, 0, 0, 0)`, `held = crhold(cred)`, `old = proc_set_cred(p, held)`, `oldtd = td_ucred`, `td_ucred = crhold(p_ucred)`,
`mtx_unlock(p+0x148, 0, 0, 0)`, `crfree(oldtd)` and `crfree(old)` (each only when non-NULL; the Sony destructor tests, the kernel setup does not), returns 0. Reference counts
afterwards: the core's own +1 stays, `p_ucred` +1, `td_ucred` +1; both old references are dropped. Refusal (EINVAL 22, nothing called, one ring line): a non-canonical `p`, `td`
or `cred`; `td_proc(td) != p`; `td == curthread` (only the stopped, never-run fork child is proven; swapping a running thread's credential under it is not).

Caller note: `core/proc/proc_core.c:643` casts the result to `void`. A refusal would leave the child with the credential `fork1` gave it (the kproc `lkl` thread's); the guards
cannot trip for `fork1(RFSTOPPED)` children (`td2 = FIRST_THREAD_IN_PROC(p2)`, `td_proc == p2`, never current), so this is a tripwire (counter `cred_refused`, ring line).

Console question (Q-T2-4): none to bind. To confirm the credential state of an endpoint after `endpoint_cred_set`: read `u64 p+0x40` and `u64 td+0x140` (both equal to the core's
`proc_g.cred`), `u32 *(cred)` (refcount = core + proc + thread + whatever else), after the child's first userret `u32 td+0x418 == u32 p+0x20c`.

## Binding / integration (for the owner; shared files NOT edited)

* `ps5_tables.c ps5_tables_build`: `#include "ps5_ad_thread2.h"`; after the `wait` block add `ps5_ad_thread2_bind(b); ps5_ad_thread2_install(imp);`. Both calls are pure over the
  bases (no kernel read). The adapters are stored before the refusal pass, so `cpu_copy_thread`, `thread_single`, `endpoint_cred_set` stop being refused.
* `is_adapter()` must list `ps5_ki_cpu_copy_thread`, `ps5_ki_thread_single`, `ps5_ki_endpoint_cred_set` for the `adapted` statistic.
* Build: add `core/target/ps5/ps5_ad_thread2.c` to the PS5 `CORE_SOURCES` (the file compiles clean with the blob flags: `-O2 -ffreestanding -fPIC -mno-red-zone -mno-sse`...,
  undefined symbol: `lkl_printf` only, no GOT, no absolute relocation). `ps5_shim_host.py`'s staged sources need the same line.
* The `ps5_bound_table.h` entry `endpoint_cred_set 0x2f57a0` (verdict one_to_one, adapter 1) is `proc_set_cred`, not the import; it is only a building block and must never be bound raw (the table rule already excludes it).
* `crhold`/`crfree` remain bound raw by the table (0x2f7590/0x2f57c0): the same entries the adapter calls.

## Test

`python3 tests/ps5_ad_thread2_host.py` (builds `tests/ps5_ad_thread2_host.c` with `gcc -O1 -std=gnu11 -Wall -Wextra -Werror -DPS5_HOST_TEST=1 -DLKL_TARGET_PS5=1`, runs it, then
mutation-checks 38 mutants of the adapter and header). The model implements the three Sony entries from the disassembly above (pcb/FPU/frame copies at the thread_alloc layout,
the thread_single flag algebra, the mutex-word protocol, credential refcounts) and counts a violation for every contract break (layout, unheld lock, wrong mode, double free, NULL free).
The test checks: constants against `ps5_bound_table.h` (kabi offsets, raw offsets, trapframe size); `bind` = text + raw; `install`; every success path with its effects and call
order (`LHSHUFF`); every refusal path with "raw not called, one ring line, the import's failure value"; counters; zero model violations.
