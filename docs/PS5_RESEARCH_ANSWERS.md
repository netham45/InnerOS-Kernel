# PS5 research answers (firmware 10.60): facts for the port

**Source: the user's static survey of the retail 10.60 kernel**, recorded in `~/ps5_kernel/research/README.md` and its
per-section files `B1_pmap.md`, `B2_vm.md`, `C1_syscall.md`, `C2_proc.md`, `D_sync.md`, `E_fpu_sig.md`, `F_wine32.md`,
`G_sockfile.md`, `H_loader.md` (cited below as `R:<file> Q<n>`), plus the user's answers relayed by Main on 2026-11-14 (cited
`U`). Nothing here was run or re-derived in this repository. This file copies the survey's results so the port plan
(`docs/PS5_PORT_PLAN.md`) can cite them; the research files are authoritative where they give more detail.

## 0. Conventions

- Image: `kernel_1060.bin`, SHA-256 `fc93309f12ec9c271ee9284d69761514aa4790fea48ad6913a924543185eee01`, linked base
  `0xffffffff9bc50000` (R:README; R:G_sockfile Q32).
- **Every address below is a raw image offset.** Runtime VA = base + raw + slide. The survey's two captures used separate
  executable and DATA slides (R:C1 Q11), so text and data addresses are bound separately.
- Firmware `0x10600006` (regular retail 10.60), SoC `0x00840f80`, 16 CPUs in the loader profile
  (`~/ps5_kernel/byepervisor-module-loader-public/README.md`, "Scope"); CPU is Zen 2 (U).
- "proven" / "inferred" labels are the survey's; inferred items are marked **[inferred]**.

## 1. User answers (U)

| Topic | Answer |
|---|---|
| `pmap_enter`/`pmap_remove`/`kproc_*`/`vm_map_*` | Exist in some form; locate via callers (done in §2). |
| `fpusetregs` | Exists at `0x74d0a0`, 4 args, inline save area (§6). |
| Constants (`VM_ALLOC_NOWAIT`, `EBUSY`, `_ucodesel`, ...) | Read from a kernel use site. |
| 32-bit Wine | **Required.** |
| `ia32_syscall` absent | Decoding the `cd 80` bytes is acceptable **in the PS5 build only**, under the existing decode exception; no IDT patch. |
| Executable kernel memory | Pages made executable by normal page-table updates, or by the user's loader at load time. |
| Kernel base | Offsets are relative to the kernel base; existing tools find the base. |
| `max_threads_per_proc` | **512 at runtime** (image value 1500); writable, but raising it is a console-setting change that needs review. |

## 2. Memory and page tables (R:B1, R:B2)

| Item | Fact |
|---|---|
| `pmap_enter` | `0x8e78f0(pmap, va, m, prot, flags, psind)`: maps one **16 KiB** vm_page (PA at `m+0x30`) as four 4 KiB PTEs at `va & ~0x3fff`; returns 0; failures panic. |
| `pmap_remove` | `0x8e47e0(pmap, sva, eva)`. |
| `pmap_protect` | `0x8e6930(pmap, sva, eva, prot)`: walks in 0x4000 steps and exits only on `cursor == eva`; removal has the same equality-only exit. An end not 16 KiB-aligned **overruns** past `eva`. Always pass `[floor_16K(sva), ceil_16K(eva))`. |
| PTE locate | No fixed `vtopte`. Selector dword at `0x39afd4c`; PTE address = `0xffff800000000000 | sel<<39 | ((va>>9) & 0x7fffffffe0)` + `(va>>12)&3` slot; or walk `pmap+0x20` through the DMAP (base from `0x39b1194/0x39b1198`). |
| TLB | `pmap_invalidate_4k` `0x8e2a40(pmap, va)`; `pmap_invalidate_page` `0x8e2ba0(pmap, va)` (four `invlpg` + IPI 0xf9); `pmap_invalidate_range` `0x8e2d20`; `pmap_invalidate_all` `0x8e2ef0`. |
| PTE bits | V 1, RW 2, U 4, G 0x100, NX bit 63, execute-only (XOTEXT) bit 58, bits 52–55 protection-dependent, wired accounting 0x800. |
| **Per-4 KiB hardware protection** | Possible: the core edits the four PTEs after `pmap_enter` and flushes each with `pmap_invalidate_4k` (U, R:B1 Q7). |
| `vm_map_insert` | `0x317370(map, obj, off, start, end, prot16, max16, cow)` → 0 / 1 (bad range) / 3 (overlap); map lock held. |
| `vm_map_find` | `0x318140(map, obj, off, *addr, len, max_addr, find_space, prot, max, cow, flags)` (11 args). |
| `vmspace_exec` | `0x31f140(p, min, max)`; `pmap_pinit` `0x2bda88(pmap)`; pmap embedded at `vmspace+0x2e8`; no standalone `vmspace_alloc` (recipe in R:B2 Q8). |
| Map lock | SX at `+0x170`, or mutex at `+0x1a8` when mode byte `+0x244` has 0x10; `vm_map_lock_` `0x313460`, unlock `0x3134d0`. |
| `vm_map_entry` | 0x170 bytes: next/prev +0/+8, start/end +0x20/+0x28, object/offset +0x50/+0x58, eflags +0x60, prot/max +0x64/+0x66 (u16), inheritance +0x68, wired +0x6c. |
| Page allocation | `vm_page_alloc` `0xb820f0(obj, pindex, req)`; `vm_page_alloc_contig` `0xb82ca0(obj, pindex, req, npages, low, high, align, boundary, memattr)`. **No `VM_ALLOC_NOWAIT` bit (0x8000 never tested); allocators never sleep**, wake the page daemon, the contig variant may reclaim without sleeping, then return NULL. Descriptor stride 0x78. |
| Page free | `vm_page_unwire` `0xb84a30(m, PQ_NONE=0xff)` then `vm_page_free` `0xb812d0`. |
| KVA | `kva_alloc` `0x52a8b0(size)`, `kva_free` `0x52a910(va, size)`; round to 0x4000; arena at `0x1ac2b60`. |
| `kmem_malloc` | **6 args**: `0x52a940(arena, size, flags, low, high, memattr)` — FreeBSD 12's `kmem_alloc_attr` with an arena in front (research README item 10); ordinary use `(*0x1ac2b60, n, flags, 0, ~0, 6)`; `kmem_free` `0x52b3b0(arena, va, size)`. |
| `malloc`/`free` | `0xc04a50(size, type, flags)`, `0xc04cf0(ptr, type)`; `M_NOWAIT` 1, `M_WAITOK` 2, `M_ZERO` 0x100, 0x8000 = alternate small zone. `malloc_type` 0x20 bytes, magic `0x3454f8e9`; register `0xc04fa0`, unregister `0xc05040`. **All kernel malloc memory is NX.** `M_EXEC`/`malloc_exec` absent; `pmap_enter` with execute permission makes executable mappings (U). |

## 3. Syscall vector and entry (R:C1)

| Item | Fact |
|---|---|
| Per-process vector | `proc+0xa00`. Static tables `0xe64bd0` (677 entries, vector `0x1a7a850`) and `0xe6d120` (734 entries, vectors `0x1a7a6d8`, `0x27ae240`). **No dynamic registration** (`syscall_helper_*` absent); nothing writes the global tables. |
| sysentvec copy extent | **0x120 bytes**; self-pointer at `+0x108` (rebase it in a clone); `+0x110/+0x118` zero. |
| sysentvec fields | size `+0` (u32), table `+8`, `+0x20` trap-to-signal (NULL), `+0x28` stack fixup, **`+0x30` sendsig**, `+0x38/+0x40` sigcode bytes/size, `+0x60` min sigstack size (dword, **not minuser**), `+0x68` candidate minuser (zero; no typed reader) **[inferred]**, `+0x70` maxuser (`0x800000000000`), `+0x88` exec register reset, **`+0xa0` flags (32-bit)**, **`+0xa8` set retval `(td, error)`**, **`+0xb0` fetch args `(td, sa)`**, `+0xe0` new-thread bootstrap (called after the new thread's start function, `0xcad54e–0xcad565`), `+0xe8` sibling detach (`0xb89f2b–0xb89f91`), **`+0xf0` user trap, page faults only** (`0x42bff7–0x42c037`), `+0x100` policy init. |
| sysent | 48 bytes: `sy_narg` +0 (dword read), `sy_call(td, args)` +8, audit event +0x10, flags +0x28 (4 available bytes, values 0/1; C width not determinable), `sy_thrcnt` +0x2c (static 1, absent 4; slot 210 = 4). |
| Private vector rules | Copy the process's actual vector (0x120) and the whole table; repoint `+8` and `+0x108`; handle fork (inherits) and exec (resets); outlive every user. |
| Fork inheritance | `fork1` bcopies `proc+0x598..+0xb30` parent→child (`0xcac70b–0xcac71f`), including `proc+0xa00`, for every fork. The child's first thread calls the inherited `+0xe0` (`0xcad54f`) **[inferred]**. Exec replaces the pointer with a stock table. |
| Arg fetch | `0x42ce70(td, sa)` (= stock 11.0 two-argument form); dispatcher `0x42cfb0`. `syscall_args` 0x58 bytes: code +0, callp +8, 8 slots +0x10..+0x4f, narg +0x50; **no `original_code`**. Args from frame +0,+8,+0x10,+0x18(R10),+0x20,+0x28; more from user `rsp+8`. Indirect syscalls 0 and 0xc6 take the code from RDI. Raw syscall number at `trapframe+0x30`. |
| Thread fields | frame pointer `td+0x460`; results `td+0x408/+0x410` (`td_retval`). |
| Trapframe | **0x110 bytes**: RDI,RSI,RDX,RCX,R8,R9 +0x00..+0x28; RAX,RBX,RBP,R10–R15 +0x30..+0x70; trapno +0x78; fs/gs +0x7c/+0x7e; addr +0x80; flags +0x88; es/ds +0x8c/+0x8e; ten saved MSRs (0x1dd, 0x1de, 0xc0000110–117) +0x90..+0xd8; err +0xe0; rip +0xe8; cs +0xf0; rflags +0xf8; rsp +0x100; ss +0x108. |

## 4. Processes and threads (R:C2)

| Item | Fact |
|---|---|
| `fork1` | `0xcabc10(td, fr)`. Request **0x30 bytes**: flags +0, pages +4, pidp +8, procp +0x10, pd_fd +0x18, pd_flags +0x20, pd_fcaps +0x28; **no `fr_flags2`**. RF bits: FDG 4, CFDG 0x1000, PROC 0x10, MEM 0x20, NOWAIT 0x40, THREAD 0x2000, SIGSHARE 0x4000, **STOPPED 0x20000**, HIGHPID 0x40000, TSIGZMB 0x80000, PROCDESC 0x10000000. Isolated stopped child: `0x21010`. |
| Kernel threads | `kproc_create` `0x92ae20(fn, arg, newpp, flags, pages, fmt, ...)`; `kproc_kthread_add` `0x92bb00(fn, arg, procp, tdp, flags, pages, procname, fmt, ...)`; `kthread_add` `0x92b300(...)`. |
| Thread construction | `thread_alloc` `0xb88bb0(int pages)` **(one argument)**; `thread_create` `0x477a30(td, rtp, initialize, thunk, name)` **(five arguments)**: checks `proc+0xb40` against the thread limit, allocates through `0xb88c20`, calls `initialize(newtd, thunk)` — **`initialize` passes a CFI range check, so it must be a kernel-text function** — links (`0xb881d0`); `name` is a 32-byte buffer copied into `td_name` (`td+0x294`), or NULL (research README item 15). |
| Scheduling | `sched_prio` `0x6d03d0(td, u16)` (`td+0x3c4`), `sched_user_prio` `0x6d1510`, `sched_bind` `0x6d24d0`, `sched_unbind` `0x6d2570`, `cpuset_setthread` `0x847710`. Thread state `td+0x400`; process thread count `proc+0xb40`. |
| Names | `MAXCOMLEN` **31**; `p_comm` `proc+0x5dc`, `td_name` `td+0x294`, 32 bytes each. |
| Emulator data | `p_emuldata` `proc+0xbb8`; `td_emuldata` **`td+0x518`** (by position, 8 bytes; not zeroed by fork, never freed by the base kernel: **the core frees it**); `td+0x4c0` is a profiling list, not emuldata. |
| `p_handler` | **Absent.** |
| `td_realucred` | One-to-one (U). |
| Limits | `max_threads_per_proc` `0x1a9e1b8` (image 1500, RW sysctl; **512 at runtime** per U); `maxproc` `0x37a402c` (image 1604, boot-recomputed; live value not captured). |
| Unwind-safety counters | critical `td+0x47c`, pinned `td+0x13c`, interrupt nesting `td+0x138`, spin count `td+0x480` (32-bit each). |
| Thread event lists | `thread_ctor`, `thread_dtor` (`0xb88520`, calls handlers `(arg, td)` at `0xb885a0–0xb885a9`), `thread_init`, `thread_fini` exist; **`thread_dtor` runs at reap, not at `thread_exit`**. Register `0x759080(list, name, func, metadata, arg, priority)` → tag; finder `0x759630(name)` returns the locked list; deregister `0x7593d0(list, tag)`. |
| `process_exit` | Global list; `exit1` `0xbd7e10` calls each record's `[record+0x28]` with `[record+0x18]` at `0xbd8153`. Exit/reap never restore `proc+0xa00`. |
| `sv_onexec/onexit/ontdexit` | Absent; `process_exec`/`process_exit` event lists exist. |

## 5. Sleep, locks, timers, entropy (R:D)

| Item | Fact |
|---|---|
| `_sleep` | `0xc020d0(chan, lock, pri, wmesg, sbt, prec, flags)`; **`PCATCH` = 0x1000, `PDROP` = 0x2000** (native 0x100/0x200). `msleep_spin_sbt` `0xc024d0`; `wakeup` `0xc02780`; `wakeup_one` `0xc027c0` picks the **highest-priority** waiter (ties FIFO). |
| Mutex | `struct mtx` 0x20 bytes, **lock word at +0x18**; unowned **4**, destroyed **6**. Functions take the **word pointer**: `__mtx_lock_flags` `0x4eec40`, `__mtx_unlock_flags` `0x4ef1d0`, spin lock `0x4ef3b0`, spin unlock `0x4ef760`, `_mtx_init` `0x4f0060(word, name, type, opts)`, destroy `0x4f00e0`. |
| SX | unlocked 1, destroyed 6; `sx_init_flags` `0xc451c0`, `sx_destroy` `0xc45260`, xlock `0xc45a40`, xunlock `0xc46390`, slock `0xc45280`, sunlock `0xc461e0`, try `0xc460f0`/`0xc45970`. `_sx_assert`/`SA_XLOCKED`: no assertion code → compile out on the PS5 (U). |
| Spin locks | Contended spin mutex or thread lock warns at 45M and **panics at 60M iterations** (`0x4ef3b0`, `0x4efaf0`); never spin on a kernel spin lock. |
| Callouts | `struct callout` 0x40 bytes (arg +0x20, fn +0x28); `callout_init` `0xb92110(c, mpsafe)`; `callout_reset_sbt_on` `0xb91430(c, sbt, prec, fn, arg, cpu, flags)` (flags on the stack); `_callout_stop_safe` `0xb91920(c, flags, drain)`. |
| Time | `binuptime` `0xaccce0`, `nanouptime` `0xaccdb0`; `hz` 1000, `tick_sbt` 4294967 (image values); `CLOCK_MONOTONIC` = uptime + offset, not `nanouptime`. |
| Entropy | `arc4rand` `0x995550(dst, n, reseed)` takes a sleep mutex: thread context only; `arc4random` `0x995760`; entropy source `0x62dd10(dst, n)`. |
| Watchdogs | No general kernel-thread watchdog, no `deadlkres`; suspend monitor 90 s (suspend/resume only); cpumode/GC/AJM monitors are subsystem-specific (R:H Q37). |

## 6. FPU, signals, faults (R:E)

| Item | Fact |
|---|---|
| FPU image | Inline after the PCB: `pcb = *(td+0x3f8)`, save area `pcb+0x1c0`, accessor `0xa505f0(td)` (or `0xa50620(pcb)`); 0x400 bytes reserved (0x200 without XSAVE); 64-byte aligned. |
| PCB flags | `pcb+0x100`: KERNFPU 4, FPUINITDONE 8, USERFPUINITDONE 0x10; **bit 0 = full-iret** (needed to return to 32-bit/LDT code, R:F Q29). |
| `fpugetregs` / `fpusetregs` | `0x74ce40(td)`; `0x74d0a0(td, legacy512, ext, extlen)` → 0/22/45; sanitize MXCSR and header bytes before calling; target thread must not be running elsewhere. |
| `sigaction` | `0x583680(td, uap)` takes **user pointers only**; update logic inlined at `0x583738–0x583b16` under `proc+0x148` then `sigacts+0xcc0`; **no kernel-pointer route exists**. |
| Signal posting | `tdsignal` `0x5877a0(td, sig)`, `tdksignal` `0x587820(td, sig, ksi)`, `pksignal` `0x585dd0(p, sig, ksi)` (two-argument psignal = `0x585dd0(p, sig, NULL)`); call the thread variants with `proc+0x148` held; thread mask `td+0x3b0`, thread queue `td+0xa0`, process queue `p+0x1b8`; ksiginfo 0x70 bytes. |
| Trap routing | `sysentvec+0xf0` is called **only for user page faults** (trapno 12); zero return = handled. #GP (trapno 9 → `0xb24a00(td, frame)`, else SIGBUS code 3), #UD (SIGILL 5), #DE (SIGFPE 2), #BP (SIGTRAP), #NP/#SS (SIGBUS 2), vector 0x1e bypass it. |
| Global trap pre-hook | Qword `0x3a0dfa8`, called `hook(frame, trapno)` from `0x42cd43` before `trap()`; nonzero return claims the trap; CFI range check at `0x42cd26–0x42cd3b`; image value 0, live value unknown (page uncaptured); sees kernel traps; some entries call `trap()` directly. The plan does **not** use it (global hook). |
| `int $0x80` from 64-bit code | Gate 0x80 is DPL0: **#GP with error 0x402, saved RIP points at the `cd 80`**; does not reach `+0xf0`; no i386 syscall table; compat entry is a bare `sysret`. After emulating, advance RIP by 2. |
| sendsig call sites | `sysentvec+0x30` is called at `0x5857a2–0x5857da` and `0x5867b7–0x5867f0` (R:C1 Q11). |

## 7. 32-bit Wine / LDT (R:F)

| Item | Fact |
|---|---|
| Context switch | Reloads LDTR (`0x24b4af`, `lldt 0x58`) from `proc+0xb50/+0xb58`. |
| Allocator | `0x4b9390(p, force)`: installs only on the current CPU, **no IPI** (others pick it up at their next switch). |
| Descriptor store | `0x4b9620(td, start, num, descs)`: **no locking, no checks** → caller validates and holds `dt_lock`. |
| `dt_lock` | `0x3a1c2f0`, a sleep mutex: `0x4eec40(&dt_lock,0,0,0)` / `0x4ef1d0`. |
| Fork/exit | Fork copies descriptors, or shares by refcount with RFMEM 0x20 (`proc+0xb48`); exit/exec free via `0x4b9580`. |
| `max_ldt_segment` | **1024** at `0x1aa2018`, clamped 1..8192; sysctl read-only + NOFETCH (not a tunable). |
| `i386_ldt_args` / sysarch | sysarch refuses the LDT ops; not needed (direct store). |
| Selectors | GDT: `0x33` 32-bit user code, `0x43` 64-bit user code, `0x3b` user data, `0x13/0x1b` FS/GS; `_ucodesel` absent → constant **0x43**. Linux 0x23 is still emulated as on FreeBSD. |
| Returns | `iretq` keeps an LDT CS; `sysretq` forces 0x43 → set PCB `+0x100` bit 0 for 32-bit/LDT returns. |

## 8. Sockets and files (R:G)

| Item | Fact |
|---|---|
| Socket primitives | `socreate` `0x52e500`, `sobind` `0x52f550`, `solisten` `0x52f640`, `soconnect` `0x52fd00`, `soaccept` `0x52fc70`, `sosend` `0x530ac0`, `soreceive` `0x532430`, `soshutdown` `0x5324c0`, `soclose` `0x52f6f0` (raw ABIs in R:G Q32). |
| `kern_*` | bindat, connectat, getsockname, getpeername direct-compatible; socket, listen, setsockopt, shutdown only as `(td, args*)` syscall bodies (setsockopt/getsockopt option engines `0x532790`/`0x533780` take a kernel-segment option record); `kern_accept` 6 args; `kern_sendit` `0x557b00` and `kern_recvit` `0x5581f0` are user-buffer only, but socket-level `sosend` and `soreceive` accept kernel buffers (UIO_SYSSPACE; `kimports.soreceive` one_to_one in the complete JSON) and are called directly. |
| Upcall | No setter. Receive sockbuf `so+0x88`, its mutex word `so+0xf0`, callback/arg `so+0x190/+0x198`, `SB_UPCALL` 0x20 at `so+0x178`; invoked `fn(so, arg, 1)` from `0x924555` under the lock, return 1 clears; clear with `0x534cc0(so, which)` while holding the lock; `SO_RCV` 1, `SO_SND` 2. |
| Files | `fget` `0x749750(td, fd, out, mode)` (different ABI); `fdrop` `0x749240(fp, td)`; `kern_ioctl` `0x514690(td, fd, cmd, kdata)` (one-to-one); `kern_fsync` `0x9009c0(td, fd, full)` **ignores `full`**. `struct file`: data +0, ops +8, cred +0x10, vnode +0x18, type +0x20, flag +0x24, count +0x28. `EBUSY` one-to-one. |

## 9. The user's PS5 loader and lifecycle (R:H, loader source)

See `docs/PS5_PORT_PLAN.md` §2 for the interface. Facts: phase-3 loader is a demo module loader, whole image published
read-execute (including `.data`/`.bss`), image base = retained block + 0x1000, syscalls 500/504, one init per boot cycle,
retained memory never freed (R:H Q35-Q36). Process exit reaps only the process's own vmspace and threads; kprocs, callouts,
event handlers and a private `p_sysent` survive a kill (R:H Q36).

## 10. Complete compatibility JSONs (2026-11-13 17:01)

`~/ps5_kernel/ps5_compat_{import_symbols,kabi_inline_hooks,other_cases}.json` (138 / 274 / 263 records, SHA-256 `867d0f81…`,
`f66f75f5…`, `30bbdedf…`) give a verdict for 675 of the **original 678** interface IDs: 468 `one_to_one`, 179 `present_different`,
28 `doesnt_have_with_building_blocks`, no null. The three original IDs without a record are `loader.max`, `loader.socket`,
and `symbol.version`. The later source inventory adds 25 IDs without legacy PS5 verdicts, including both `cpuset_setthread` routes; they remain unproven, not inherited from older aliases. The copies in `~/lkl-freebsd` are the older snapshot. Breakdown and movement: `docs/PS5_PORT_PLAN.md` §4.3.

## 11. Still open after the survey

| ID | Question | Notes |
|---|---|---|
| **E27** (main open, narrowed) | Do non-page-fault user traps (#GP incl. `int $0x80` error 0x402, #UD, #BP, #DE) go `trap()` → trap-signal producer → the process's `sysentvec+0x30` sendsig, and with which signal/code? | Supervisor-era console runs prove delivery of #PF-derived SIGSEGV/SIGBUS to a `sigaction` handler with `siginfo`/`mcontext` (mcontext at `ucontext+64`), but never exercised #GP/#UD/#BP/#DE (the translator handled guest instructions); details and retirement steps in `docs/PS5_PORT_PLAN.md` §6.2. Static hint: one `+0x30` call site (`0x5867b7–0x5867f0`) lies inside the trap-signal producer `0x586390` **[inferred from address ranges only]**. |
| **CFI census** | Which kernel→core indirect call sites check CFI, and which thunk/landing route can carry each callback type. Known checked: the trap pre-hook and `thread_create`'s `initialize` (kernel-text range). Kernel-heap code (the loader's image, any copy of it) does not pass a kernel-text range check. | List of sites: `docs/PS5_PORT_PLAN.md` §6.3. |
| A | Page size / any remaining 4 KiB API; live `hz`, TSC frequency, cores a payload may use; physical memory a payload can allocate. | Section A of the question list was not in the research index. |
| Live values | `maxproc`; XSAVE mask/size (`0x3805b88`, `0x39f5f08` uncaptured); trap pre-hook value. | Image values are not runtime values. |
| Binding | Rule for applying the separate text and DATA slides to raw offsets. | R:C1 Q11 shows distinct slides. |
| Exact widths | `sy_flags` C width; identity of the `+0x68` minuser candidate. | Operational 4-byte access works. |
| Fork-family slots | Syscall numbers in the 734-entry table that create processes (for denying native fork in core-owned vectors). | |
| Dispatch sites | Call sites of kthread start functions (`fork_exit` equivalent before `0xcad54e`) and callout handlers (softclock equivalent). | Needed for the CFI census. |

## 12. Offline typed binding ledger

`ps5/iface/ps5_bindings.json` records all 716 retained catalog IDs, separately from
their 712 runnable indices. Its validator is `ps5/iface/validate_bindings.py`;
the focused host checks are `python3 tests/ps5_bindings_host.py`.

Addresses are **raw image offsets**, never capture offsets or live virtual
addresses. The executable census uses `[0, 0xcc0000)` in
`~/ps5_kernel/ps5_target_loader_unresolved_followup_evidence.json:157,305`;
`~/ps5_kernel/ps5_target_globals_evidence.json:4` places the DATA capture origin
at `0xcc0000`. Offline `stat` and SHA-256 of the existing authoritative
`~/ps5_kernel/kernel_1060.bin` verified **63,488,000 bytes (`0x3c8c000`)**, with
the exact image hash in section 0. The ledger therefore bounds reviewed text
entries to `[0,0xcc0000)` and reviewed image DATA entries to
`[0xcc0000,0x3c8c000)`. These are **validation envelopes, not ELF section
permissions or CFI type-admission ranges**; each binding needs its own cited
function/object proof. They do not describe all live kernel allocations.

`status=proven` means either the stated raw/numeric binding has static evidence,
or `resolution.operation=compile_local_assert` preserves the catalog's exact
core-owned C11 predicate under the observed amd64 LP64 ABI. Compile-local
predicates have **no fabricated firmware address or scalar operand** and are
reported separately. Neither class establishes console execution or CFI admission.
`adapter_required=true` must be honored before using any raw/native ABI mismatch.
Function aliases share an explicit canonical identity and identical prototype;
different functions may not share an address. Unproved entries retain a reason
and an exact `required_data` list, distinguishing missing firmware evidence from
loader-owned implementation work and source/ISA contracts with no kernel symbol.
Research verdicts are preserved independently: a compatibility verdict is not
automatically a complete typed binding. In particular, the `+0x68` minuser
candidate, exact declared sysentvec size and declared `sy_flags` width remain
unproved despite known operational bounds. Supplemental raw constructors
without a retained catalog ID are separate from the 716-record ledger.

The revised ledger contains **589 proven / 114 unproven** retained IDs:
**538 raw/numeric bindings and 51 compile-local predicates**. By kind:

| Kind | Proven | Unproven |
|---|---:|---:|
| function | 102 | 10 |
| kabi_offset | 115 | 11 |
| constant | 22 | 3 |
| size | 15 | 1 |
| symbol | 22 | 7 |
| loader | 231 | 44 |
| inline | 72 | 35 |
| hook | 10 | 3 |

Both newly inventoried `kimports.cpuset_setthread` and
`loader.cpuset_setthread` remain unproven. Research identifies candidate
raw `0x847710(tid,cpuset_t *)`, but there is no reviewed compatibility verdict
for either new source route or proof of its 256-byte source mask/owned worker
start and restoration contract. Do not manufacture an executable binding from
the candidate address; absent optional import remains NULL/ENOTSUP.

There are 258 addressed typed catalog records and 123 distinct reviewed raw
functions including supplemental constructors. A raw binding can be proven while
its native-shaped adapter or grouped fixture still requires implementation.
For example, `kern_openat` binds seven raw inputs, and `kern_thr_alloc` binds the
one-input current-process-charged pointer-returning allocator; neither is callable
through the unchanged native import signature.

`exec_forbidden=true` is a mandatory **do-not-execute** gate for dangerous
diagnostic/terminal entries and kernel fault-injection cases. Such entries need
an explicit reason; addressed dangerous callables additionally carry a
`disassembly_signature` tied to the immutable image SHA-256 and raw entry offset.
Their tests may compare the address and disassembly bytes **only**, never call
them. The validator also applies the gate to supplemental functions and known
fatal raw addresses so an alias cannot evade it. This is not a general execution
authorization for other records.

`loader.panic` is statically bound at raw `0x7fd7c0`, with a 64-byte signature,
and is forbidden to execute. Both kernel fault-injection inline IDs and the
unbound SX assertion interfaces are also explicitly forbidden. In contrast,
`kimports.kern_shutdown` / `loader.kern_shutdown` at raw `0x558a30` are the
**socket** `sys_shutdown(td, shutdown_args *)`, not machine shutdown.

## 13. Fixture-only helper bindings and callback phase

The same ledger has a separate keyed `helpers` object: **237 helpers,
184 proven / 53 unproven**, without adding catalog or runnable IDs.
Each helper has `name` matching its key, `kind`, `status`, nullable
`address/address_space/offset/value`, structured `prototype`, canonical `function`,
`evidence`, `reason`, `adapter_required`, `required_data`, and `notes`.
`source_id`, when present, identifies the catalog record cited by an alias;
it does not make the helper another catalog ID. Field keys containing dots
are literal keys, e.g. `helpers["vm_map.pmap"]`.

Proven function helpers require an address and complete prototype; DATA helpers
identify the object versus a pointer variable and its type; field helpers carry
an offset and type. Unproven helpers remain explicit, including owned process/
thread lifecycles, private vmspace/map creation, UMA destruction and standalone
`m_get`/`m_extadd` entries. `uma_zcreate` itself is proven at raw `0x47acb0`,
including all four callback signatures, but an owned zone cannot be created
without a proven matched destructor and cache/callback retirement contract.
No guessed C structures or fake owned objects substitute for them.
`helpers.kernel_pmap` is the **object** at raw DATA `0x39b0ef8`, not a pointer
variable. `helpers.M_TEMP` is the carrier-used object at `0x2ad5670`, with native
magic and the image description `temp`; it is not a substitute for registering
the loader-owned `M_LKL`.

Live `DMAP_BASE`, `PHYS_TO_DMAP` and `PTE_FOR_VA` are typed expression recipes,
not function addresses or frozen fallback values. Their dependencies identify
the runtime PML4/PDPT selectors and `ptslot`; DATA relocation remains separate
from text relocation. Helpers can cite immutable binary witnesses using
`{path, image_sha256, offset, bytes}`. The host test compares those bytes against
the existing authoritative image; no console read or execution occurs.

`helpers.runtime_thr_self_tid` is a **user** syscall contract, not a callable
kernel entry: syscall **432**, one writable **8-byte user long** argument.
Both target tables point to thunk raw `0x2b59a8` and handler `0x477ed0`;
the handler loads DWORD `td+0x9c` and invokes the QWORD user store at `0x28e8e0`.
The handler returns zero or EFAULT 14 through native carry/error conventions.
The runtime supplies its own C wrapper/errno convention. This static proof does
not establish the separately unproven runtime-owned 504 worker lifetime ABI.

`helpers.runtime_fsbase_get` and `helpers.runtime_gsbase_get` are also proven
**user syscall** witnesses: target sysarch syscall165, operations `0x80` and
`0x82` respectively, each copies eight bytes to the user pointer in its
second argument from PCB+0x40 or PCB+0x48. Both syscall table slots, thunk
`0x2b6c88`, handler `0x4b8d60`, jump table, and copyout branches are
image-backed. Do not mistake Sony's ten saved trapframe MSRs for these bases.

`helpers.runtime_monotonic_clock_gettime` proves user syscall232, clock ID4,
and a 16-byte user `timespec` output via thunk `0x2b5ec8`, wrapper `0x6d5df0`
and internal `0x6d5e60`. The target monotonic clock adds a resume offset to
bare uptime; do not compare it directly to `nanouptime` or claim this proves
user CPU ticks accounting.

`helpers.runtime_robust_list_register` proves user `_umtx_op` syscall454
operation **27**, not native operation26 (which returns ENOSYS78): a user
24-byte three-pointer list at its fourth argument is copied to thread
`+0x3d8/+0x3e0/+0x3e8`. The record proves registration only, **not** a user
query/preserve/restore API for a pre-existing robust list.

Five other user witnesses remain explicitly unproven: existing robust-list
query/preserve/restore, thread name set/query, process comm/setprogname
set/query, user pending-signal query, and CPU ticks/getrusage. Their kernel
field producers are not user syscall proofs; each helper states the missing
target syscall and safe restoration contract. User FS/GS/CS selectors may be
read with architectural register instructions; target saved Sony MSR slots do
not establish those base registers. Kernel private-vector identity remains
separately typed as `thread.td_proc`, `proc.p_sysent` and
`private_vector_callback_owner`.

Callback admission is now the **experiment**, not a static prerequisite. Sites
previously gated for O9 carry `callback_phase: true` and have no O9-only
`exec_forbidden`. Execute them in a separate final phase after all ordinary
cases report, simplest first. Each case requires its BEGIN acknowledgment before
entry, a bounded callback wait, and completed drain/unregistration before RESULT;
on timeout, callback state must remain alive rather than be freed in flight.
The proven binding/prototype does not promise CFI admission or runtime success.
`kproc_create`, `kthread_add`, callout/eventhandler sites, UMA callbacks,
socket upcalls, mbuf type-253 external free and `loader.sysctl_handle_int` follow
this policy. The process/thread lifecycle helpers remain unproven where bounded
post-callback retirement is not yet established. `fork1` and CHILD private-vector
work remain banned; panic, reboot, halt and fault injection stay static-only.
`exit1` and unqualified current-caller termination are still forbidden.

`helpers.taskqueue_dispatch` remains unproven: no target enqueue/dispatch/drain
address and prototype were identified, so callout addresses are not substituted.

`python3 tests/ps5_bindings_host.py` checks helper/catalog separation, binary
witnesses, live expressions, immutable name identities, callback-phase scheduling
and the unchanged dangerous-entry/CHILD bans. These are host-only checks.
Catalog hook-replacement fixtures, including `hook.sysent.sy_call`, now carry
`callback_phase: true`; a private vector needs owned installation and restoration.

The process-layout helpers bind `thread.td_plist_next=16`,
`thread.td_plist_prev=24` and kernel-GS `pcpu.pc_curpcb=32`.
The TAILQ previous field is a **pointer to the preceding link slot**, not a
previous-thread pointer. The kernel-thread flag operand `0x200000` must not be
called a user-thread marker. Published frame literals are scoped to the observed
fast-SYSCALL writer, not a complete trap-origin test.

`helpers.socket_mbuf_release_nocallback` is still **unproven**: a returned
kernel mbuf pointer does not establish that every destructor is kernel-text or
that every chain has a callback-free release path. That missing provenance does
not ban the separate owned type-253 callback experiment through proven `m_freem`.
Standalone `m_get` and `m_extadd` ABIs remain unproven; the proven target-owned
building blocks are `mbuf_zone` (DATA pointer slot `0x33b2270`),
`uma_zalloc_arg`, `mbuf_external_init` (`0x4696b0`) and `m_freem` (`0x4689c0`).
The initializer's size classifier **panics for 16 bytes**; use proven
`mbuf.ext_supported_size=256` and a persistent owned buffer of at least 256 bytes.
It clears free callback/args, so set callback and type 253 only after
initialization, keep the buffer alive and pair every owned mbuf with a
final-reference release. Typed offsets include `m_next+0`, `m_data+0x10`,
`m_len+0x18`, `m_flags+0x1c` with external bit `0x100`, external refcount
`+0x78`, type/flags `+0x8c`, free callback `+0x90` and arguments
`+0x98/+0xa0`; `mbuf.mt_data=1`, `mbuf.m_nowait=1`.

The I/O observer fields also have typed helper bindings with immutable binary
witnesses: `file.f_type` is 16-bit at `+0x20`, while `file.f_flag` is 32-bit at
`+0x24`. Socket receive/send lock helpers denote the **mutex word**, at
`+0xf0`/`+0x238`, not the mutex-object base. Receive count is 32-bit at `+0x14c`.
Shutdown state helpers are deliberately **low-byte views** at `+0x118`/`+0x260`,
with the observed receive/send masks `0x20`/`0x10`; they do not assert the full
source-declared state-field widths. Observe them under their corresponding locks.
Socket callback bindings are `socket.so_rcv_upcall_state_field+0x178` (byte),
`socket.so_rcv_upcall_function_field+0x190` (qword),
`socket.so_rcv_upcall_argument_field+0x198` (qword), and
`socket.upcall_mask=0x20`. Under the receive lock, publish function/argument
before setting the mask; clear and drain before retiring the callback.
The `nameidata.path/segment/dirfd/thread/rights/flags` helpers bind the actual
initializer stores; rights are two **inline** qwords, not a pointer. Matching
these individual fields does not make a native11 `0xd8`-byte nameidata large
enough for the target initializer, which writes through `+0xe7`.

`helpers.vm_page_zero_flag_producer` remains an explicitly **unproven generic
fixture prerequisite**, pending a qualified ownership/lock/transition contract.
Separately, `helpers.vm_page_allocator_zero_flags_field` is **proven** from an
independently decoded allocator load/store: raw `0xb8305f` reads a 16-bit word at
`page+0x62`, and raw `0xb83073` writes the transformed word there. Its immutable
binary witness is independent of the `inline.struct.vm_page.flags` survey row.
It provides a canonical field for the allocator-based oracle; it does not by
itself qualify the entire fixture or authorize unlocked descriptor writes.
Writing and reading the same candidate field offset still cannot detect that
the candidate offset is wrong.

Six global identity-oracle helpers are now **proven read-only constant-name
recipes**, not mere nonnull checks. The `proctree_lock` name is `proctree` at
`0x1111552`; all 256 64-byte `pa_lock` stripes carry the `vm page` pointer to
`0x1051915`; `M_SONAME` identifies `soname` at `0x10df0b9`;
`sysctl___kern` identifies `kern` at `0x11360cb` with OID number 1 and
CTLTYPE_NODE. The `kernel_arena` inline name is `kernel arena` at `0x1127431`
(offset `vmem.vm_name+0x50`), and `namei_zone` points at `NAMEI` at `0x1138dcf`
(offset `uma_zone.uz_name+0x48`). Pointer-valued names must equal relocated
canonical string addresses **before** reading the string; validate the object
span first. No unsafe candidate mutation, lock acquisition or callback is
needed for identity. These are static recipes, not reports of a live fixture.

`helpers.sysentvec.sendsig_callback` binds cloned vector `+0x30` and the
three-input `void(sig_t, ksiginfo_t *, sigset_t *)` callback. All three
image-backed stock vector objects (`0x1a7a850` for 677, `0x1a7a6d8` and
`0x27ae240` for 734) are typed DATA helpers and must never be modified.
They point at the stock `0x2aea50` thunk; a fixture must still capture its
own live original pointer and chain synchronously while transient signal/stack
arguments remain valid. The private-vector user-pagefault callback is `+0xf0`,
returning zero to claim a contained user #PF; sibling-detach is `+0xe8`.
Neither authorizes a kernel fault-injection test or CHILD vector swap.

The private-vector layout callbacks, four `ksiginfo` fields, three user-#PF
trapframe fields (`tf_addr+0x80`, `tf_r11+0x50`, `tf_trapno+0x78`), both
socket-upcall-clear catalog entries, and three mbuf layout cases with
external-free callbacks carry `callback_phase:true`; this authorizes the final
experiment, not a writable module-global owner. The interface-only loader
patch stamps a distinct 64-byte writable clone extension *after* its 0x200-byte
vector copy: magic `0x3145584543494649` at `+0x200`, typed owned pointer at
`+0x208`, typed active `uint32_t` callback counter at `+0x210`, the captured
nonzero stock sendsig handler from native vector `+0x30` at clone `+0x218`,
and four initially zero original hook slots at `+0x220` sy_call, `+0x228`
fetch, `+0x230` retval-set and `+0x238` trap; full vector extent is `0x240`.
The four hook slots become useful only after their case ARM copies the observed
original *before* publishing a replacement. `helpers.private_vector_callback_owner`,
`helpers.private_vector_callback_active`,
`helpers.private_vector_stock_sendsig_original`,
`helpers.private_vector_original_syscall/fetch/set/trap` and both magic helpers
are proven typed fields for that local patch, not native vector fields.
Inactive/unowned sendsig must chain the captured stock handler; callbacks
must validate private-vector identity/magic and drain active before release.
Five separately unproven owned-thread prerequisites preserve the allocator
charge/unwind, linked-child scheduler handoff, locked link/unlink, isolated
SINGLE_EXIT sibling lifecycle, and native terminal-exit precursor. Proven raw
entry points alone do not authorize executing these grouped fixtures against
the user process.

Image-zero native words `+0x110/+0x118` remain unowned. A different
`helpers.owned_sibling_detach_trigger` is unproven: ordinary user thread exit
cannot dispatch `+0xe8`; only a true isolated SINGLE_EXIT losing sibling can.
`helpers.owned_thread_signal_delivery` remains unproven for a distinct user
sibling with typed 504 thread identity, blocked SIGUSR1, bounded sigtimedwait,
restored signal mask and joined lifetime. Target tdsignal's producer and
thread-local queue are independently proven; a sender self-signal is not the
selected fixture.

`kimports.update_gdt_fsbase` / `kimports.update_gdt_gsbase` (and the native loader providers `loader.update_gdt_*`) are new OPTIONAL kimports (v4, took
`reserved[0..1]`) for the i386 compat TLS bases (GUFS32 / GUGS32 descriptor of the current CPU's GDT). The PS5 survey (`~/ps5_kernel/research`) has no record of
`update_gdt_fsbase` / `update_gdt_gsbase` (no verdict, no candidate address): both bindings stay `unproven`, the slots stay NULL on the PS5, and the core then reports the
i386 TLS base unavailable (ENOSYS/ESRCH to the guest) instead of failing the load. Native 14.4, 11.4 and 11.0 export both as global text (artifacts/hostops-gdt-exports).
