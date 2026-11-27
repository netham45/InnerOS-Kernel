# Return to user mode and register state on 10.60 (P3 piece, owner Ia32Exec2)

Scope: everything between "Linux says: enter user mode with these registers" and "the CPU is in user mode", and back, for a Linux endpoint on retail 10.60:
`lkl_endpoint_start` -> `proc_frame_init` -> `lkl_vec_regs_to_tf` -> Sony's return path; the write-back at every syscall / fault / signal return; the
trapframe and pcb fields; segment selectors, RFLAGS, FS/GS bases, the FPU image at first entry.  Offline: host model + disassembly of `~/ps5_kernel/kernel_1060.bin`,
no console run.

Evidence classes: **[C]** console-proven (cited run), **[D]** disassembly-proven (raw image offsets, `python3 build/ps5core-work/kdis.py START END`),
**[I]** inferred (reason given).  Every [D] fact below is re-derived by `python3 tests/ps5_p3_return_host.py` (109 instruction facts + censuses; SKIP without the
image); nothing here was executed on a console.  Companion documents: `docs/ps5_ad/e27.md` (trap/sendsig delivery, not redone), `docs/ps5_ad/fpu.md` (FPU adapters,
not redone), `docs/ps5_ad/signal.md`.

## 1. Answer in one page

1. **No defect found in the register write-back or the first-entry frame for 10.60.**  Every trapframe / pcb / thread offset the core uses (31 fields) equals the
   disassembly; the selector values (cs 0x43, ss/ds/es 0x3b, fs 0x13, gs 0x1b), PCB_FULL_IRET = 1, TF_HASSEGS = 1 equal the values Sony's code uses.  [D]
2. **A fresh endpoint thread always leaves the kernel by `iretq`, never `sysretq`.**  `fork_trampoline` (`0x24fba0`) ends in `jmp 0x2524d0`; the only `sysretq` in the
   text is `0x252c97` in the syscall exit stub, reachable only with PCB_FULL_IRET clear; `cpu_fork` ORs PCB_FULL_IRET into the child pcb (`0xa508d8`); and the core's
   write-back sets it before it stores any base.  So rcx/r11/r8-r10 and every GPR come from the frame, and non-canonical RIPs go through the iretq fixup. [D]
3. **Sony's return path validates nothing.**  `iretq` pops rip/cs/rflags/rsp/ss exactly as the frame holds them; from CPL 0 that can load IOPL/NT/VM/AC/ID.  The mask
   in `lkl_vec_regs_to_tf` (CF PF AF ZF SF TF DF OF AC; IF and bit 1 forced) and the cs/ss/fs/gs selector whitelist are the ONLY guard, and they hold on the host model
   under 4000 fuzzed register images. [D for the path, host model for the core]
4. **A Linux context with TF set returns normally and single-steps.**  TF is kept; the first user instruction executes, then #DB (trapno 10) takes the e27 route
   (`trap()` clears TF in the saved flags, SIGTRAP/TRAP_TRACE, `lkl_sv_sendsig`); Linux's ptrace single-step sets TF again for each step. [D for the route, I for the hardware step]
5. **A non-canonical RIP is survivable.**  `iretq` faults in ring 0; `trap()`'s kernel branch (`0x42be54-0x42be86`) recognises the faulting `rip == iretq` through the CFI
   thunk `0x2b0db0` and re-enters as a user #GP (`doreti_iret_fault`, `0x252720`: trapno 9, tf_err 0) with the user frame intact; it reaches `lkl_sv_sendsig` as SIGBUS/code 3,
   which the core remaps to Linux SIGSEGV/SI_KERNEL (e27 row 5).  Same recovery exists for a faulting `mov fs/gs/es/ds` and the base `wrmsr`s (seven thunk pairs, section 2.4). [D]
6. **FS/GS bases reach the CPU only through the pcb, and only with PCB_FULL_IRET set and the standard selector loaded** (`cmp ax,0x13 -> wrmsr FSBASE <- pcb+0x40`;
   `cmp si,0x1b -> KERNEL_GS_BASE <- pcb+0x48`).  The core stores them in exactly that order (flag first, then the base). [D]  CR4.FSGSBASE is never set by the kernel (no
   `rdfsbase`/`wrfsbase` in the text, no `mov cr4` that ORs 0x10000), so `vec_sync_user_bases` is a no-op and the pcb is authoritative. [D for the instructions, I for the live CR4]
7. **Two things need an owner decision, neither a bug today** (section 8): `sv_schedtail` (`+0xe0` of the cloned vector, called raw by `fork_exit`) is inherited from the donor vector;
   `xstate_get` ignores the result of `fpugetregs`, which on the PS5 adapter is 22 when the premise check refuses.  And one **binding gap for i386 on the PS5**: Sony has FreeBSD 11's
   `update_gdt_fsbase`/`update_gdt_gsbase` at `0x4b8cf0` / `0x4b8c80` (1:1 signature `(td, u32 base)`); the optional imports are unbound.

## 2. The path

### 2.1 First entry of an endpoint thread [D]

| step | where | what |
|---|---|---|
| `cpu_fork` (`0xa506c0`) | `0xa50793` pcb = `S - 0x1c0` (`S` = kstack top - xsave area); `0xa507a9` `[S-0x78] = S` (pcb_save pointer = pcb+0x148) | the child pcb is a **bcopy of the creator's** (`0x1c0` bytes, `0xa5079d-0xa507a4`): creator's fsbase/gsbase/flags are in it |
| | `0xa507fe-0xa50811` `td_frame = pcb - 0x110`; `0xa5080c-0xa5081f` bcopy of the creator's `0x110`-byte frame | the first frame is the creator's (a kernel thread's) frame: `proc_frame_init` zeroes all of it |
| | `0xa50895-0xa5089d` `pcb_rsp = td_frame - 8`; `0xa508d8` `or [pcb+0x100], 1` (PCB_FULL_IRET) | |
| `fork_trampoline` `0x24fba0` | `mov rdi,r12; mov rsi,rbx; mov rdx,rsp; call fork_exit; jmp 0x2524d0` | `rsp == td_frame`, so the `frame` argument and `TD_FRAME(td)` are the same address |
| `fork_exit` `0xcad4e0` | `0xcad542` `call r15` (= `lkl_endpoint_start(arg, frame)`); `0xcad54f-0xcad565` `if ((sysent = [p+0xa00])->[+0xe0]) call it(td)` (**raw `call rax`, no CFI check**); `0xcad567` `td_pflags &= ~TDP_FORKING` | `userret` is NOT called (it is `fork_return`'s job, which the core replaces; plan 3.1, PS5_TABLE_CHECK `fork_exit` row) |
| common return `0x2524d0` | section 2.2 | the AST loop (`td_flags & 0x10800` -> `ast(frame)`, `0x2524e4-0x2524f9`) runs `userret` work whenever an AST is pending, so nothing is lost |

The thread's first `cpu_switch` (before any of the above) loaded the per-CPU GDT descriptors GUFS32/GUGS32 (`gs:0x7b8` / `gs:0x7c0`) from the COPIED pcb_fsbase/gsbase (`0x24b4c7-0x24b4fe`);
the MSR write at return (2.2) supersedes the base for the base-driven selectors, so the junk descriptor base matters only to a 32-bit program that reloads %fs/%gs itself (section 7).

### 2.2 The common user return `0x2524d0-0x2526ed` [D]

```
2524d0  test byte [rsp+0xf0],3 ; je ring0      cs&3: user return
2524da  cli ; if (td_flags & 0x10800) { sti; ast(frame); goto 2524da }       (td_flags = [curthread+0xe4])
2524fb  r8 = curpcb (gs:0x20)
        if (pcb_flags(+0x100) & 1 /*PCB_FULL_IRET*/) {
          if (!(tf_flags(+0x88) & 1 /*HASSEGS*/)) { ds=es=0x3b; fs=0x13; gs=0x1b }          (0x2526ef)
          mov fs, tf_fs(+0x7c) ; if (tf_fs == 0x13) wrmsr FSBASE <- pcb+0x40                  (0x252534-0x25254e)
          pushfq; cli; save GS_BASE; mov gs, tf_gs(+0x7e); restore GS_BASE; popfq
          KERNEL_GS_BASE <- (tf_gs == 0x1b) ? pcb+0x48 : the base the selector loaded         (0x252550-0x252595)
          mov es, tf_es(+0x8c) ; mov ds, tf_ds(+0x8e)                                          (0x252597-0x2525a5)
        }
        if (tf_flags & 8) wrmsr 0xc0000110..0xc0000117 <- frame+0xa0..0xd8                      (0x2525a5-0x25268c)
        load rdi rsi rdx rcx r8 r9 rax rbx rbp r10 r11 r12 r13 r14 r15 from the frame          (0x25268e-0x2526d3)
        cli ; swapgs ; add rsp,0xe8 ; iretq                                                    (0x2526e3-0x2526ed)
```

* With PCB_FULL_IRET **clear** nothing of fs/gs/bases is reloaded (`je 0x2525a5`): the live state is used.  That is the path an untouched frame takes after a trap entry (`0x24ee0a` clears the flag).
* `tf_flags & 8` is set only by a Sony helper (`0x42db70`: `td->td_frame->tf_flags |= 8`); the syscall entry saves the MSRs `0x1dd 0x1de 0xc0000110-117` into `frame+0x90..0xd8` on **every** syscall
  (`0x2529b8-0x252a88`: ten `rdmsr`s; a cost of the stock kernel, not of the core) and restores them only with that flag.  `proc_frame_init` zeroes the frame and writes `tf_flags = TF_HASSEGS` only, so the block is never restored. [D]
* There is no RIP/RSP/RFLAGS/selector validation anywhere on this path. [D]

### 2.3 Syscall entry and exit, and why the core always iret's [D]

* Entry `0x252910`: `swapgs`; user rsp -> `gs:0x7a8`; `rsp = gs:0x7a0` (the TSS rsp0 = pcb address, `0x24b530-0x24b539`); `sub rsp,0x110` (so the syscall frame is at `pcb - 0x110`, the same address as `td_frame`
  from `cpu_fork`); rflags (CF cleared, `btr r11,0`) -> `+0xf8`, rcx -> `+0xe8`, user rsp -> `+0x100`, `cs = 0x43` (`+0xf0`), `ss = 0x3b` (`+0x108`), `tf_err = 2`, args `rdi rsi rdx` -> `+0 +8 +0x10`, **r10 -> `+0x18` (tf_rcx)**,
  r8 r9 -> `+0x20 +0x28`, **`tf_r10 = 0x515ca11` (a poison constant, `0x252ae1`)**, `tf_flags = 1` (`0x252b0d`), PCB_FULL_IRET cleared (`0x252971`), `td_frame = rsp` (`0x252b2b`).
  The core already undoes the poison: `vec_syscall.c` sets `tf_r10 = tf_rcx; tf_rcx = tf_rip; tf_r11 = tf_rflags` before building the Linux image; an `int $0x80` frame (no such rewrite) never reaches it.
* Exit `0x252b44`: `if (pcb_flags & 1) goto 0x2524d0` (iretq); else AST check; else `sysretq` with `rcx = rip`, `r11 = rflags`, `r8 = r9 = r10 = 0` and **no canonical-RIP test**.
  `lkl_vec_regs_to_tf` sets PCB_FULL_IRET on every write-back (`vec_regs.c:97`), so the sysret exit is never taken for an endpoint; the raw-time fast table and the no-task `-ENOSYS` path set it too (`vec_fast`, `vec_dispatch.c:697`).  An endpoint frame that was NOT rewritten (a resume without register change) takes sysret with the Linux-visible r8-r10 zeroed, exactly as for any FreeBSD process. [D]

### 2.4 Fault fixups of the return itself [D]

`trap()` kernel branch, T_PROTFLT/T_SEGNPFLT/T_STKFLT arm, `0x42be54`: `if ([curthread+0x138] == 0 /* FreeBSD's td_intr_nesting_level [I] */) { if (tf_rip == thunk(iretq 0x2526ed)) tf_rip = thunk(0x252720) ... }`, then the chain `0x42c37a-0x42c541` for the other sites.  Pairs (thunk of the faulting
instruction -> thunk of the handler): `iretq 0x2526ed -> 0x252720` (doreti_iret_fault: rebuild a user frame, trapno 9, `jmp 0x24eecf`), `mov ds 0x25259e -> 0x2527d0`, `mov es 0x252597 -> 0x252800`, `mov fs 0x252539 -> 0x252830`,
`mov gs 0x252564 -> 0x252860`, `wrmsr FSBASE 0x25254e -> 0x252890`, `wrmsr KGSBASE 0x252595 -> 0x2528d0` (seven pairs; the thunks are in the CFI jump table at `0x2b0b60-0x2b0fb8`).  Each fixup lands in `trap()`'s user branch as a #GP with the user frame, i.e. e27's row 5 route.  The two base-`wrmsr` fixups also reset `pcb_fsbase` (`0x2528be`) / `pcb_gsbase` (`0x2528fe`) to 0.

## 3. Frame and pcb offsets (kabi table vs disassembly) [D]

| field | kabi | disassembly | | field | kabi | disassembly |
|---|---|---|---|---|---|---|
| tf_rdi..tf_r15 (15 GPRs) | 0x00..0x70 | `0x25268e-0x2526d3` loads, `0x252ac4-0x252b08` stores | | tf_flags | 0x88 | `0x252523`, `0x252b0d` |
| tf_trapno | 0x78 | `0x2527a0` | | tf_es / tf_ds | 0x8c / 0x8e | `0x252597`, `0x25259e` |
| tf_fs / tf_gs | 0x7c / 0x7e | `0x252534`, `0x252550` | | tf_err | 0xe0 | `0x252ab8`, e27 |
| tf_addr | 0x80 | `0x2527b4` | | tf_rip / tf_cs | 0xe8 / 0xf0 | `0x252c7b`, `0x2524d0` |
| tf_rflags / tf_rsp / tf_ss | 0xf8 / 0x100 / 0x108 | `0x252c73`, `0x252c83`, `0x252aa0` | | sizeof(trapframe) | 0x110 | `0xa5080c`, `add rsp,0xe8` + 5-word iret frame |
| pcb_flags | 0x100 | `0x252512`, `0xa508d8` | | pcb_fsbase / pcb_gsbase | 0x40 / 0x48 | `0x252546`, `0x252582` |
| pcb_save (pointer) | 0x148 | `0xa507a9` | | td_frame (pointer) / td_pcb | 0x460 / 0x3f8 | `0x252b2b`, `0xa50793` |

`frame+0x90..0xdf` (MSR snapshot, section 2.2) and `0x78..0x80` are not touched by the core.  `td_frame` is a POINTER (`TD_FRAME` dereferences it), set per kernel entry (`0x252b2b`, `0x42bced`).

## 4. Selectors, RFLAGS, TF

* **Selectors for a 64-bit process:** cs `0x43` (GDT 8), ss/ds/es `0x3b` (GDT 7), fs `0x13` (GDT 2 = the per-CPU GUFS32 slot), gs `0x1b` (GDT 3).  The values come from Sony's own frame builders (`0x252aa0`, `0x252aac`, the defaults at `0x2526ef`, sendsig `0xa08779`).
* The core accepts a Linux cs/ss only if it equals the user selector or is an LDT selector (TI=1, RPL 3, index < `lkl_vec_ldt_entries()`); anything else keeps the entry's selector and counts `sel_rejects`.  On the PS5 `k_LDT_MAX = 0` (unknown), so the bound is 512; **Sony's `max_ldt_segment` was never read**.
* **RFLAGS:** `(linux & 0x40dd5) | 0x202`.  IOPL, NT, RF, VM, VIF, VIP and ID cannot reach `iretq`; IF is always set; AC is allowed (the guest can set it itself with `popf`).  Whether Sony's kernel runs with SMAP and honours user AC across `syscall` is
  outside the core (the syscall mask is the kernel's).
* **TF:** kept (item 4 of section 1).  `#DB` is delivered through the e27 path; nothing in the return path touches TF.

## 5. FS/GS bases

Order in `lkl_vec_regs_to_tf`: (1) `pcb_flags |= PCB_FULL_IRET` (atomic, seq-cst), (2) `pcb_fsbase`/`pcb_gsbase` stores (only for a changed value `< 0x7ffffffff000`; a refused value is counted and makes `proc_frame_init` fail the start), (3) `tf_fs`/`tf_gs`
(0 or the standard selector -> 0x13/0x1b; an LDT selector as is; a 64-bit process never gets a null FS).  10.60's `cpu_switch` (`0x24b3c7`) ORs PCB_FULL_IRET into the OUTGOING pcb unconditionally and never reads the FS/GS base MSRs (the only MSRs it touches are AMD `0xc0010200-0xc001020b` and `0xc0011019-0xc0011030`, a census of its `rdmsr`/`wrmsr` operands), so the
race the comment in `vec_regs.c` describes for 11.4/14.4 (a switch-out saving a stale live base) does not exist on 10.60, and the ordering is harmless there.  [D]  `arch_prctl(ARCH_SET_FS)` and `clone(CLONE_SETTLS)` results therefore reach the CPU at the very next
return (host model: FS base = the Linux `fs_base`, GS base 0 unless set, the creator's pcb bases never leak).

## 6. FPU/xstate at first entry

`proc_publish` registers `proc_xstate_ops` and Linux installs the default image (`lkl_ext_init_xstate`, a 512-byte FXSAVE image = the architectural init state) through `ops->set` -> `ps5_ki_fpusetregs` with a zero 64-byte header:
`xstate_bv = 0` means every component loads its init configuration, which equals that image, so nothing is lost.  (A real FXSAVE-only image on an XSAVE machine cannot occur later: `lkl_fpregs_set` pulls the full-size image first.)  `pcb_pcb_save = 0x148`
(the pointer) matches `cpu_fork` (`0xa507a9`: pointer = inline area at `pcb+0x1c0`), and the adapters check that premise per call.  `fpugetregs`/`fpusetregs` and their MXCSR/size checks are `docs/ps5_ad/fpu.md`; not redone.

## 7. i386 guests on the PS5 (what this path says, not a claim that they work)

The return path itself would carry an i386 frame (cs/ss LDT selectors load by `mov` / `iretq`), but two optional imports are unbound on the PS5: `update_gdt_fsbase`, `update_gdt_gsbase` (Sony has them: `0x4b8cf0` writes the `gs:0x7b8` descriptor, `0x4b8c80` the `gs:0x7c0` one, both
`if (td == curthread) { pcb_flags |= FULL_IRET; critical_enter; patch base; critical_exit }`, i.e. FreeBSD 11.4's functions) and `ldt_set` (no Sony function was mapped).  Without them an i386 program's own `mov %fs` reload sees a stale GDT base, and the LDT
(Linux `modify_ldt`, TLS stand-ins) cannot be installed.  Binding the two `update_gdt_*` is a two-line addition to `ps5/iface/ps5_bindings.json` (survey verdict 1, `(td, u32)`).

## 8. Findings

| # | finding | class | action |
|---|---|---|---|
| 1 | no wrong offset, selector or flag value in the first-entry frame or the write-back | [D] + host model, 12 kabi + 15 source mutants killed | none |
| 2 | **Decided (Ps5Core): leave as inherited**: it IS the native function that Sony's own fork children use; no kabi field, no change.  `sv_schedtail` (`+0xe0`) of the cloned vector is inherited from the donor and called raw (`0xcad55d-0xcad565`) at every endpoint's first run | [D] call site, [I] donor value | **owner decision**: log the donor's `+0xe0` once at BOOT, or clear it in `vec_build` (needs a kabi field `sysentvec_sv_schedtail` = 224 for the PS5, absent elsewhere); hunk below |
| 3 | **Applied** in `core/proc/proc_xstate.c` (accepts 0 or 0x20000-0x20002, else `-LKL_EINVAL`; the mock returns 0): `xstate_get` ignored the `fpugetregs` result; the PS5 adapter answers 22 when its premise check refuses, leaving a stale image that is reported as good | [D] adapter, [I] reachability | optional hunk below (host mocks must return 0x20002) |
| 4 | `update_gdt_fsbase/gsbase` unbound on the PS5 | [D] functions exist | bind (section 7) before any i386 work |
| 5 | the syscall entry does ten `rdmsr` per syscall (stock) | [D] | none for correctness; a PS5 syscall-rate cost to remember when reading perf numbers |
| 6 | PS5 `td_frame` is only valid while the thread is in the kernel, as everywhere: `frame` (fork_exit argument) == `TD_FRAME(td)` for a new thread | [D] | none |

Hunks (not applied; `core/vec`, `core/proc` are not mine to edit for non-certain changes):

```diff
--- a/core/proc/proc_xstate.c   (finding 3)
-    (void)VI->fpugetregs(td);
+    {
+        int r = VI->fpugetregs(td);     /* FreeBSD 11.4/14.4 and the PS5 adapter: 0x20000 NONE, 0x20001 FPU, 0x20002 PCB; anything else = refused */
+        if (r < 0x20000 || r > 0x20002)
+            return -LKL_EIO;
+    }
```
(finding 2) in `core/vec/vec_build.c` after the `sv_thread_detach` block: `if (k->sysentvec_sv_schedtail != LKL_KABI_ABSENT) FLDPTR(vec, k->sysentvec_sv_schedtail) = NULL;` plus the kabi field in `lkl_kabi.h` (optional) and
`abi->sysentvec_sv_schedtail = 224` in `ps5_tables.c`; the PS5 `fork_exit` then finds NULL.  Both change shared files: Ps5Core decides.

## 9. Tests

`python3 tests/ps5_p3_return_host.py [kernel_1060.bin] [--no-mutation]`:

1. `tests/ps5_p3_return_host.c` builds the REAL `core/vec/vec_regs.c` and `core/proc/proc_start.c` over the kabi filled from `ps5_bound_table.h` exactly as `ps5_tables.c` does, runs `proc_frame_init` on a frame full of junk and a pcb copied from a "creator"
   (fsbase/gsbase junk, flag set and clear), 4000 fuzzed Linux register images through `lkl_vec_regs_to_tf`, and fixed cases (TF, IOPL/NT/RF/VM/ID, non-canonical RIP, LDT FS, kernel-range base), against `exit_model`: a transcription of `0x2524d0-0x2526ed` and `0x252b44` with LITERAL offsets
   independent of the table; asserts the CPU-visible state (cs/ss/fs/gs/es/ds, bases, rflags, every GPR, iretq vs sysretq, fixup entry) and a canary behind the frame.
2. The image step re-derives the literals (109 instruction facts, the `sysretq` census (exactly one), the `jmp 0x2524d0` census (27, no calls), the `fork_trampoline` bytes).
3. Mutation: 12 kabi mutants (wrong tf_rip/cs/rflags/rsp/flags/fs offsets, UCODESEL, UDATASEL, FULL_IRET value, pcb_fsbase, sizeof, pcb_flags), 15 source mutants (rflags unmasked, IOPL allowed, FULL_IRET dropped, FS/GS base unchecked, rip dropped, null FS selector, any cs/ss/gs accepted,
   junk frame kept, MSR flag set, wrong cs, no HASSEGS, registers not written) and 5 image-byte flips must each fail the test.

## 10. Console questions that would lift the [I] items

| id | question | how | lifts |
|---|---|---|---|
| R1 | the donor vector's `+0xe0` (sv_schedtail) | one read of the cloned vector at BOOT, logged | finding 2 |
| R2 | CR4 bit 16 (FSGSBASE) at runtime | `mov %cr4` read once, logged (or the existing CPUID/CR4 probe) | section 1 item 6 |
| R3 | `max_ldt_segment` (`k_LDT_MAX`) | one data read at the survey offset | section 4 |
| R4 | first-entry round trip: a `hello` whose first instruction is `ud2` (SIGILL at the Linux RIP proves cs/ss/rip/rflags reached user mode) and a `wrfsbase`-free TLS read through `%fs:0` after `arch_prctl(SET_FS)` | the existing K2 hello + fixture | sections 1.2, 5 |
