# Callback phase wedge: `kimports.soupcall_clear` (2026-11-19, 17:36)

Case 425 (`function_socket.h`, callback-phase socket upcall fixture) installed the module's own function `ps5_io_upcall` as `so_rcv.sb_upcall` of a private socket and sent a datagram.
BEGIN was acknowledged, no RESULT followed, FTP/ps went down: kernel hang. Preceding cases in the same loader: 7 callout cases and 3 wakeup cases passed (handlers run from callout_process,
which has no CFI range check per the disassembly), so the module can run callbacks from callouts. sowakeup's upcall call site is [INFERENCE] CFI-checked.
Follow-up: give socket-upcall (and any non-callout indirect-call hook) cases a CFI-valid landing, or run them last in their own boot.

## Second wedge, same class (18:25)
Batch 91 on the next boot wedged on `kabi.offset.mbuf.m_data` (case 193, layout_file_net mbuf fixture: an mbuf whose external free callback is a module function, called from m_freem).
Two data points now: kernel indirect calls into a module function wedge the console unless the call site is callout_process (or fork_exit); socket upcall and mbuf ext_free sites do not accept it.
Those cases (soupcall, mbuf, m_freem) are run last (batch 95) from now on; everything else in batches 91-94 first.

## Settled by disassembly of kernel_1060.bin (~/ps5_kernel), 2026-11-19 (no console needed)
Both wedging call sites are CFI range-checked, and a violation ends in `ud2`:
* **Socket upcall**, soupcall wake path `0x924528-0x924555`: `rax=0x2b7670; rcx=(r15-rax) ror 3; cmp rcx,0xa4; ja 0x9245ed` then `call r15` (`0x924555`). Valid targets are the 0xa5 eight-byte
  jump-table thunks `[TEXT+0x2b7670, +0x2b7b98)`. The failure path calls `0x48e100(str, target)` and falls back to the call.
* **mbuf ext_free**, `mb_free_ext` (`0x4680b0`...): `rax=0x2ae950; (r15-rax) ror 3; cmp rcx,0x40; ja` then `call r15` at `0x468164`/`0x4681ab` (and a 2-entry check at `0x46831c` for the other free type).
  Valid targets: 0x41 thunks `[TEXT+0x2ae950, +0x2aeb58)`.
* **`0x48e100`** is the CFI-violation handler: it logs through `0xc951a0` and executes `ud2` (`0x48e181`) -> kernel trap: that is the wedge.
* **callout_process** `0xb90f5e` `call [rbp-0x98]` has no check (matches the passing callout/wakeup cases).
The loader's own thunks (`0x2b5a30, 0x2b5d20, 0x2b6e70, 0x2b7318`) lie outside both tables (each CFI type has its own jump table), so the existing landings cannot serve these sites. Making these cases
pass needs a free thunk of the right type table (0x2b7670 / 0x2ae950 families) whose int3 landing is rewritten to jump to the module fn, as the loader does for its four routes: that rewrites kernel text
beyond the loader's four pairs, so it is a separate piece of work. Until then `soupcall_*` and the mbuf/m_freem fixtures are CFI-incompatible and run last (batch 95) only as a deliberate crash test.

## Lifecycle (kthread/kproc) wedge: first case of batch 91, 18:35 (`hook.kimports.cpu_fork_kthread_handler.fn`)
Offline, `kernel_1060.bin`: the thread-creation paths the fixture goes through contain CFI range checks that end in `0x48e100` (log + `ud2`):
* kproc/kthread creation `0x92ae20-0x92c1e2`: `r14=[td+0x3c8]`, `(r14-0x2add00) ror 3 <= 0x15` before the indirect call (`0x92c022`, `0x92c0e9`); failure -> `call 0x48e100` (`0x92c1c9`, `0x92c1dd`).
* `thread_create` `initialize` call: `(r13-0x2b5980) ror 3 <= 0x39b` (`0x477bb4`); failure target `0x477d71`.
* The final start call in `fork_exit` (`0xcad542`, `call r15`) and the eventhandler dispatch calls (`0xb885a9`, `0xbd8153`) have no check.
So the module function the fixture hands to `kthread_add`/`kproc_create` reaches a checked site before it can be started; a heap function pointer fails the range test. Same remedy as the socket/mbuf cases (type-table thunk + landing).

## Syscall/sysentvec hook cases (19:10 wedge on `hook.sysent.sy_call`)
The syscall dispatcher's `sy_call` call (`0x42d3cb-0x42d400`) loads `r12 = sysent.sy_call`, computes `(r12 - 0x2b5980)` with a rotate (shrx/shlx/or), `cmp rax,0x39b; ja 0x42d728`, then `call r12`.
Valid targets are the 0x39c jump-table thunks `[TEXT+0x2b5980, +0x39c*8)` (the loader's four thunks lie inside; the module function itself does not). The `hook.*` fixtures that install a module
function directly as `sy_call` / `sv_fetch_syscall_args` / `sv_set_syscall_retval` / `sv_trap` hit this check and trap (`0x42d728` -> `ud2` path), so they need a thunk+landing like the loader's routes and are not run.
Held: `hook.sysent.sy_call`, `hook.sysentvec.sv_fetch_syscall_args`, `hook.sysentvec.sv_set_syscall_retval`, `hook.sysentvec.sv_trap` (ids in cfi-checked-cases-not-run.txt).

## Remaining callback cases checked against kernel_1060.bin (before the next boot)
* `kabi.offset.ksiginfo.*`, `kabi.offset.trapframe.*`, `kabi.offset.sysentvec.sv_sendsig`, `kabi.offset.sysentvec.sv_trap` (9 cases; witnesses clone_private_vector + fault_sibling + callback_reentry: a private
  sysentvec clone whose handlers are module functions, entered by a sibling fault): the kernel calls them at CFI-checked sites. `sv_trap` call `0x42c032 (call r13)`: `(r13-0x2bc580) ror 3 <= 0x685`
  (`0x42c011-0x42c029`, violation `0x42c5ab`). `sv_sendsig` call `0x5857da (call r12)` and `0x5867f0 (call r8)`: `(x-0x2ae950) ror 3 <= 0x40` (`0x5857b1-0x5857c6`, `0x5867c2-0x5867db`, violations `0x585986`, `0x586aab`).
* `kimports.kproc_exit`, `kimports.kthread_exit`, `loader.kproc_exit`, `loader.kthread_exit`: run a module worker as a kernel thread (same fixture family as `thread_lock_flags_`/`kproc_create`, which wedged
  the console twice); not isolated, held.
None of the 13 passes the check, so none runs. All held ids: artifacts/ps5-loader-review/cfi-checked-cases-not-run.txt and lifecycle-cases-held.txt.
