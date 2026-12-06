# Linux user-segment ABI for endpoint processes: design review (v16.2, 32-bit Windows under Wine)

Status: **Stage 1 (LDT + selector carry, below) is implemented and VM-proven on both tiers; route (c) in its patched-Wine form was SUPERSEDED on 2026-11-13 by the user ruling that stock Wine must work: section 11 is the current design (narrow decode exception, `int $0x80` by entry-stub identity).** Older text: route (c) approved by Main (2026-11-13); stage 1 (sections 6.1, 6.2 and the proof plan) is implemented, host-tested and built; its 14.4 VM proof passed (all 14 `fixtures/ldt_cs32.c` scenarios, `artifacts/contract-segabi/vm14-1/`); the same proof passed on 11.4 (`artifacts/contract-segabi/vm11-1/`); the PS5 is not exercised.** Author: Contract. Evidence supplier: CoreSkeleton (reproducer
`fixtures/far_transition_cs32.c`, Wine strace/banked artifacts `artifacts/wine-hold-20261113T132216/`). Requested by Main: the
user ruled 32-bit Windows programs under Wine mandatory; this note finds a correct, reviewed resolution.

Every claim below is tagged: **[src]** read from source (file:line), **[doc]** from our plan/AGENTS, **[inf]** inference not yet
tested, **[probe]** needs a measurement (section 8 lists them). FreeBSD 14.4 is `vendor/freebsd-src` (`~/lkl-freebsd/vendor/freebsd-src/sys`),
FreeBSD 11.4-RELEASE-p13 is `kvmhost:/root/klkl/src-11.4/sys`. The PS5 kernel is FreeBSD-11-based; its source is not available, every PS5 statement
is therefore **[inf]** until the kernel dump is read (section 9).

## 0. Summary

1. **Nothing can make the Linux GDT selectors real.** `__USER32_CS` 0x23 and `__USER_DS` 0x2b are GDT indices 4 and 5, which in every
   FreeBSD amd64 GDT (11.4, 14.4, [inf] PS5) are the *kernel* code and data descriptors; the CPU reads index 4 on every interrupt/exception entry through
   the IDT gates (selector 0x20). A loader cannot repurpose them for user mode, not even temporarily, and no per-thread hook exists to do it "only while
   the endpoint is on CPU" (and an interrupt can arrive at any instruction of user mode). Section 4 is the proof. Options (a) and (d-GDT) are therefore
   **infeasible**, not merely forbidden.
2. **Correction to the reproducer's framing.** Wine 11 does *not* hard-code 0x33 or 0x2b. It reads `cs64_sel`/`ds64_sel` from `%cs`/`%ss` at runtime
   (`signal_x86_64.c:2772-2773`; `wow64cpu/cpu.c:330-349` builds the 32->64 thunk with that runtime value, 0x43 on FreeBSD, a valid 64-bit user code selector),
   so the silent "ljmp $0x33 stays 32-bit" case is a property of the synthetic reproducer, not of Wine. Wine hard-codes exactly two Linux-isms on x86-64 Linux:
   **(i)** `cs32_sel = 0x23` (`signal_x86_64.c:2853`) and **(ii)** the 32-bit `%fs` selector, obtained with **`int $0x80` (i386 `set_thread_area`, eax=0xf3) executed from
   64-bit code on a 32-bit stack**, then turned into a selector as `3 + 8*entry` (GDT form; `signal_x86_64.c:105-125`; `ldt_set_entry`'s `modify_ldt` wrapper at :144-160
   also uses `int $0x80`). Linux's `int $0x80` from a 64-bit process is our plan's Q8 "unsupported": on LKL it reaches vec as x86-64 syscall 0xf3 (mq_timedreceive) with garbage arguments,
   which is why Wine's `fs32_sel` becomes 0xfffb and everything built on it fails. The SIGBUS loop is the first symptom; `int $0x80` is the second wall behind it.
3. **Recommendation (section 6): implement the Linux LDT ABI faithfully (x86-64 `modify_ldt`, nr 154, over FreeBSD's per-process LDT), fix the register/signal image so compat-mode
   selectors survive (cs/ss/fs/gs), and adapt Wine in a ~15-line, upstream-style way to *probe* selector validity (`lar`) and use the LDT path it already contains for macOS.**
   This is the only option that is complete for Wine, needs no BSD kernel patch and no instruction decoding in the core, and is a strict prerequisite of the alternative
   (trap translation) anyway. A trap-translation exception (option b) is specified in section 5.2 so Main can decide, but I do not recommend it, and it still cannot supply
   0x33 or `int $0x80`.
4. **Hard blockers to settle with data first** (section 8): LDT-selector `%fs` base survival across context switches on 14.4/11.4 with and without FSGSBASE; the PS5 kernel's
   LDT KPI and GDT layout.

## 1. What "the Linux user-segment ABI" is, and who depends on which part

| Piece | Linux x86-64 value | Who uses it |
|---|---|---|
| `__USER_CS` | 0x33 (GDT 6, 64-bit code, DPL3) | every 64-bit process's `%cs`; sigcontext/ptrace; Wine reads it at runtime (OK on FreeBSD); heaven's-gate style `ljmp $0x33` (hard-coded constant) |
| `__USER_DS` | 0x2b (GDT 5) | `%ss/%ds/%es`; Wine reads at runtime |
| `__USER32_CS` | 0x23 (GDT 4, compat code, DPL3) | Wine hard-codes it for WoW64 on Linux; ia32 trampolines; JIT/emulators |
| TLS GDT slots | GDT 12-14 = 0x63/0x6b/0x73 via i386 `set_thread_area` | Wine fs32 (WoW64 TEB32), 32-bit glibc |
| LDT | TI=1 selectors via `modify_ldt` (x86-64 nr 154 or i386 nr 123) | Wine macOS-style path, DOSEMU/win16, NaCl-style sandboxes, `ldt_alloc_entry` |
| `int $0x80` from 64-bit | i386 syscall table with ia32 args | Wine `alloc_fs_sel`/`modify_ldt` wrappers; 32-bit code reaching 64-bit via heaven's gate |
| `%fs`/`%gs` bases | `arch_prctl`, `wrfsbase` | Wine unix side restores glibc's FS base on every kernel entry (`signal_x86_64.c:3117-3130`, :3406-3418) |

Wine's Linux x86-64 WoW64 sequence **[src]** (`dlls/ntdll/unix/signal_x86_64.c`, `dlls/wow64cpu/cpu.c`, wine-11.0):
64-bit -> 32-bit is `ljmp *(%r14)` (m16:32 operand `{eip, cs32_sel}`, `cpu.c:214,274`) or `iretq` (`cpu.c:233`, `signal_x86_64.c:3261-3289`) after `mov %ax,%ds; mov %ax,%es; mov SegFs,%fs`;
32 -> 64 is a thunk `ljmp *abs32` to the runtime `cs64_sel` (`cpu.c:339-349`). Linux signal contexts are compared against `cs64_sel` to tell 32-bit contexts apart
(`signal_x86_64.c:2039,2121,2310,2563,2677`), so the sigcontext must carry the *real* `%cs` of the interrupted code.

## 2. What FreeBSD gives us (source facts)

**GDT layout, identical on 11.4 and 14.4 [src]** (`sys/amd64/include/segments.h:259-272` on 14.4; the same block at :263-272 on 11.4; `NGDT` 13):
0 null, 1 null, **2 `GUFS32`** (0x13), **3 `GUGS32`** (0x1b), **4 `GCODE` kernel** (0x20), **5 `GDATA` kernel** (0x28), **6 `GUCODE32`** (0x33, 32-bit compat code), **7 `GUDATA`** (0x3b),
**8 `GUCODE`** (0x43, 64-bit user code), 9/10 TSS, 11/12 per-process LDT descriptor. The GDT is per CPU (`PCPU(FS32P)`, `PCPU(GS32P)`, `PCPU(LDT)`).

**Per-thread machinery that already rewrites GDT/LDT on context switch [src]** (`amd64/amd64/cpu_switch.S` 14.4: :151-182; 11.4: :170-190): `cpu_switch` (a) loads `LDTR` from the process LDT
(`P_MD+MD_LDT_SD` copied into the per-CPU `GUSERLDT` descriptor, `do_ldt` :285-291) and (b) rewrites **the bases of GDT slots 2 and 3** from `PCB_FSBASE`/`PCB_GSBASE` (`movw %ax,2(%rdx)` ...).
Those are the only per-thread GDT writes; they exist so 32-bit FreeBSD processes get `%fs`/`%gs` bases. There is **no context-switch callback** a module can register (no `EVENTHANDLER`, no function pointer in `cpu_switch`/`mi_switch`; DTrace sched probes and
hwpmc `PMC_SWITCH_CONTEXT` are conditional on `KDTRACE_HOOKS`/per-process PMC use and are not available on the PS5 [inf]).

**FS/GS handling on return to user (this decides whether LDT-based `%fs` works) [src]:**
- 14.4 `exception.S:1134-1201` (`doreti_exit`, `do_segs`): with `PCB_FULL_IRET` set, `movw TF_FS,%fs`, then **unconditionally** `wrmsr(FSBASE, PCB_FSBASE)`. Consistency relies on `cpu_switch.S:86-102` and the trap-entry paths
  (`exception.S:480-490, 723-731, 831-839`) saving the live FS base with `rdfsbase` into `PCB_FSBASE` when CR4.FSGSBASE is on.
- 11.4 `exception.S:1159-1171`: `movw %ax,%fs; cmpw $KUF32SEL,%ax; jne 1f` - **the FSBASE MSR is rewritten only when the selector is the standard 0x13**; any other selector keeps the descriptor's base.
  11.4 `cpu_switch.S:92-107` likewise saves the FS base only when `%fs == KUF32SEL`. FSGSBASE is enabled on 11.4-p13 (`initcpu.c:231-232`).
- Consequence **[inf, probe P1]**: a thread running compat code with `%fs` = an LDT selector keeps its base across switches on both tiers; on 14.4 only while FSGSBASE tracking holds (CPU feature present; the PS5's Zen 2 has it, whether Sony's kernel enables CR4.FSGSBASE is unknown).

**LDT API [src]:** `sysarch(I386_GET_LDT/I386_SET_LDT)` and `amd64_set_ldt()` work for **64-bit** processes (14.4 `sys_machdep.c:100-137, 666-812`; 11.4 :118-131, :590): `LDT_AUTO_ALLOC` (scan from slot 16), accepted types are memory
segments (data, code incl. execute/read, conforming), DPL must be 3, system descriptors rejected, up to `max_ldt_segment` (boot tunable `machdep.max_ldt_segment`, DEFAULT 512 on 11.4 and 14.4: `int max_ldt_segment = 512` in `sys_machdep.c`, measured by `sysctl` on both VMs) slots. `user_ldt_alloc()` rendezvouses all CPUs so a running thread sees new entries (`:526-575`). The comment at :782 names Wine explicitly.
Per-process, shared by all threads of the FreeBSD process; freed at FreeBSD exec (`exec_machdep.c:383`, never used by our endpoints), shared or copied by `cpu_fork` (`vm_machdep.c:237-284`).

**Traps [src]:** a user `#GP` (selector not usable: `lretq/iretq/ljmp/lcall/mov %sreg`) is `T_PROTFLT` -> `SIGBUS`, `BUS_OBJERR` (14.4 `trap.c:364`; 11.4 :316), `tf_err` = the offending selector (or 0), `tf_rip` = the faulting instruction (matches CoreSkeleton's strace). Faults inside compat code push the normal 64-bit frame; FreeBSD i386
processes already run this way. `int $0x80` is the SDT_SYSIGT DPL3 gate installed by the SYSINIT `ia32_syscall_enable` of the ia32 compat code (14.4 `ia32_syscall.c:239-252`; `ia32_syscall_disable` makes it a DPL0 reserved gate again, so `int $0x80` then raises `#GP` with `tf_err = 0x80*8+2`; 11.4 :239-247): it lands in `ia32_syscall()` -> `syscallenter()` -> the process's `sv_fetch_syscall_args`; `tf_err=2`, `TF_HASSEGS` in both entries
(`ia32_exception.S:33-70`, `exception.S:525-570`), and for a 64-bit caller the CS/SS are the same 0x43/0x3b. **[src]** there is no field that distinguishes `int $0x80` from `syscall` for a 64-bit caller (this is the plan's Q8 reasoning, confirmed). Compat-mode `syscall` goes to `MSR_CSTAR` = `fast_syscall32`
(`machdep.c:1187`); STAR holds `GUCODE32_SEL` as the sysret base (:1188-1190).

**Our core today [src]:** `core/vec/vec_regs.c` copies `tf_cs/tf_ss` into the Linux register image but **never writes cs/ss back** ("stay the selectors the process entered with") and forces `tf_fs=UFSSEL`, `tf_gs=UGSSEL` (0x13/0x1b = base-driven mode) on every write-back; the register image
`struct lkl_vec_regs`/`lkl_ext_user_regs` has no `fs/gs/ds/es` selector fields. `kernel/arch/lkl/kernel/ext_user/signal.c:417` sets the handler's `regs->cs = 0x33` (ignored by vec) and :580 accepts `sc->cs|3` on sigreturn (also ignored by vec). `modify_ldt` is `lkl_x64_unsupported` (`ext_user/entry.c`). So even before any selector question,
**a signal taken in compat-mode code would run its 64-bit handler under the compat `tf_cs`, and a sigreturn could not return to compat code**; this must be fixed in every option.

## 3. What our rules say (exactly)

- `docs/KERNEL_LKL_PLAN.md:437` (3.3, after the #GP/#UD/... route): **"The kernel only reports what the CPU reported. There is no byte scanning and no emulation."** Rationale (same section and 3.1): all synchronous faults are caught and handed to Linux as signals; Linux
  builds frames; the core is a transport, so the hardware-fault path is identical on the PS5 and natively and contains no instruction-set knowledge.
- Plan 3.6 (`:506-507`), about `int $0x80` from 64-bit code: **"An IDT stub would be a kernel patch (excluded, Q4), and decoding instruction bytes is forbidden."** Plan Q4 (`:1165`): "Patching. None." Separation rule (`:140-146`): no BSD kernel code or data is patched.
- Plan 1047/1061: the old userland `x86_decoder*` and `lkl_ext_user_fetch_instruction*` are *deleted* from the kernel-resident design.
- AGENTS.md: no kernel diagnostics bursts, nothing runs on the PS5 until Main says so, evidence rules; "fix the code, not the symptom: no signal special-casing".

## 4. Why numeric GDT selectors cannot be provided (hardware argument)

1. Interrupt/exception delivery from CPL3 loads `CS` from the IDT gate's selector (FreeBSD: 0x20 = GDT[4]) **by reading the descriptor from the current GDT at delivery time** (SDM vol.3 6.14.1). If GDT[4] held a DPL3 compat code descriptor, the CPU would treat the gate target as DPL3 code at CPL3
   (no privilege change, no stack switch) and run the kernel handler in user mode, or #GP/triple-fault. GDT[4] must be the kernel code descriptor *at every instant user mode can be interrupted*. User mode runs with interrupts enabled, so "install only while the endpoint thread runs" does not exist as a state.
2. Likewise `SS`/`DS` 0x28 = GDT[5] kernel data is the SS of every ring-0 `iretq`; making it DPL3 faults the first kernel-mode `iretq`.
3. GDTR/IDTR are per-CPU registers the kernel owns; swapping in a loader-owned GDT on return to user does not help for the same reason as (1) (the descriptor read at the next interrupt must be the kernel's), and there is no return-to-user hook anyway (`doreti`, `fast_syscall` are stock asm).
4. GDT[6] (0x33) could technically be rewritten to a 64-bit user code descriptor (it is only used by FreeBSD i386 processes), but that is a data patch of the BSD kernel's GDT (Q4), breaks every FreeBSD ia32 process on the box, and buys only the `ljmp $0x33` constant, which Wine does not use.
5. GDT indices 12-14 (the Linux TLS slots) are beyond `NGDT`*8-1 (the GDT limit): selectors 0x63/0x6b/0x73 always #GP on FreeBSD.

Therefore every design that keeps *"hardware resolves 0x23/0x2b/0x63 through the GDT"* is out. What remains is to (A) provide the Linux **semantics** through TI=1 (LDT) selectors, which the hardware can resolve, and (B) either change the consumer so it asks for them, or translate the constants when the guest uses them.

## 5. Options

### 5.1 (a) Per-CPU GDT entries rewritten while the endpoint thread is on CPU, restored otherwise

- Hooks: none (section 2). The only stock per-thread GDT rewrite is `cpu_switch.S` slots 2/3 bases; `cpu_throw/cpu_switch` are asm in the kernel image; no function pointers. Patching them is forbidden (Q4) and cannot exist on the PS5 as a loader.
- Even with a perfect hook, section 4 (1)(2) proves the target slots cannot be reused. Feasibility: **14.4 no, 11.4 no, PS5 no.** Safety: would wedge the machine (interrupt at the wrong moment). Not pursued.
- Slots 2/3: usable for a per-thread *base* (`GUFS32`: base = low 32 bits of `pcb_fsbase`, rewritten every switch) but that value is *the same* `pcb_fsbase` the 64-bit FS base glibc needs in the same process (Wine restores it with `arch_prctl(ARCH_SET_FS)` on every kernel entry), so it cannot hold a distinct TEB32 base (TEB32 = TEB64+0x2000 vs glibc's TLS block). A returned `entry_number` of 2 would make Wine's `3+8*entry` = 0x13 reachable, but the base would be wrong or glibc's would be. `GUGS32` is the same story for `%gs` (Wine's TEB64 base). Rejected.

### 5.2 (b) Trap-based translation in the core of the far transfers

*What the rule says:* see section 3. The core never reads instruction bytes. An exception, *if* adopted, would be a documented amendment to 3.3 and 3.6, scoped as follows (the smallest sound specification I can write):

- Trigger: user `#GP` (`T_PROTFLT`) whose `tf_err` selector is one of {0x23, 0x2b, 0x63, 0x6b, 0x73} (a closed set of Linux GDT constants with no FreeBSD meaning), in a task whose Linux mm has a compat LDT (see 6.1). Anything else: delivered as SIGBUS exactly as today (fail closed).
- Decode: read <= 16 bytes at `tf_rip` through Linux uaccess (page faults handled by Linux) and accept only: `CB/CA` (`lret`, `lret imm16`, with/without REX.W), `CF` (`iret/iretq`), `FF /5` and `FF /3` (`ljmp/lcall m16:32 | m16:64`, memory forms only; ModRM + SIB + disp8/32 + RIP-relative; reject 0x66/0x67 and segment prefixes), `8E /r` (`mov sreg,r/m16`, ES/DS/FS/GS targets), `0F B4/B5` (`lfs/lgs`). Verify the decoded selector equals `tf_err` (closes the TOCTOU where another thread rewrites the code between fault and decode).
- Effect: the architectural transfer with the **real** selector substituted (the LDT code selector for 0x23, `UCODESEL` for 0x33 is *not* reachable, see below), updating `tf_cs/tf_rip/tf_rsp/tf_rflags` (and `tf_fs`/`tf_fsbase` for `mov %fs`).
- Soundness: sound for the listed forms provided the emulation reproduces privilege/limit/`RF`/`TF` semantics; **not sound or complete for**: `0x33` from compat mode (GDT[6] *is* a valid code descriptor on FreeBSD, `ljmp $0x33` silently stays in 32-bit mode, no trap exists to intercept: unfixable), `int $0x80` from 64-bit code (no trap at all, see 2), `mov %fs,%ax` reads (they read the real selector), `push %cs`/`mov %cs`, `sysenter`/`syscall` in compat mode. Each guest-visible disagreement needs another translation point (signal frames, ptrace regs, sigreturn).
- Cost/risk: a new x86 decoder/emulator in a kernel-resident, never-printing, PS5-run component; every bug is on the hot fault path of a console that must stay killable; tests cannot prove PS5 behavior ("code the PS5 alone executes is never natively proven"). **Not recommended.** It also *requires* everything in 6.1 (real LDT descriptors to substitute) and the register/signal fixes, so it is a strict superset of the recommendation, not an alternative to it.
- Feasibility: 14.4/11.4 yes (same trap data), PS5 [inf] yes if `sv_trap`/sendsig paths exist as for other faults; the PS5 adds no new hardware obstacle but the largest unverified surface.

### 5.3 (c) `modify_ldt` in the core over `AMD64_SET_LDT` + Wine runtime-selector patch

This is the recommendation; details in section 6. It does **not** claim ABI-faithful *numbers* (impossible); it provides the faithful *LDT semantics* (the part of the Linux ABI the hardware can express) and removes the consumer's dependency on the unavailable numbers.
Feasibility: **14.4 yes**, **11.4 yes** (both have `I386_SET_LDT`/`amd64_set_ldt` for 64-bit processes, same GDT, same trap path); **PS5 [inf]**: the KPI is stock `sys_machdep.c` code but its presence, the `user_ldt_alloc`/`dt_lock`/`md_ldt` offsets and `max_ldt_segment` must be read from the dump (section 9).

### 5.4 (d) Anything else

- **Loader-owned GDT/IDT activated on return to user:** rejected, section 4 (3). An IDT change is a kernel data patch (Q4).
- **FreeBSD's own ia32 machinery** (run endpoints as `P_32BIT`/`PCB_32BIT` i386 processes with `GUCODE32/GUFS32/GUGS32`): FreeBSD's 32-bit user CS is **0x33**, the inverse of Linux (0x23=compat, 0x33=64-bit), its `%fs`/`%gs` bases come from `pcb_fsbase/gsbase` low 32 bits (no distinct TEB32 base), and the 32-bit sysentvec/signal frame is the BSD one: it supplies none of the Linux numbers and would replace the 64-bit LKL vector we need for the 64-bit half of every WoW64 process. Rejected.
- **VMX/SVM guest mode per endpoint (own GDT):** not available on the PS5 [inf] and out of every rule (new hypervisor). Rejected.
- **Wine-side only, no kernel work** (e.g. force `modify_ldt` via the existing i386-path `int $0x80`): needs `int $0x80` from 64-bit code, which cannot be told apart from `syscall` (section 2). Rejected on its own; subsumed by (c) which changes those two call sites to the 64-bit `syscall` instruction.
- **Making `int $0x80` an attributable fault:** with the vector a DPL0 gate (what `ia32_syscall_disable` installs, or what a kernel without ia32 compat has [inf for the PS5]) `int $0x80` raises `#GP` with `tf_err = 0x402`, which *is* distinguishable from `syscall` with no decoding. Doing that to a live GENERIC kernel is an IDT data patch (Q4) and the loader cannot call the static `ia32_syscall_disable`; on a PS5 kernel without the gate it may already be the behavior (P4 on that target). Noted for a future K8 decision, not needed by the recommendation.
- **Distinguishing `int $0x80` by reading `rip-2`** (2 bytes `cd 80`) on every syscall: a byte read on the hot path, same rule class as (b), and only needed if Wine stays unpatched. Held in reserve as part of (b).

## 6. Recommendation

**Provide the Linux LDT ABI faithfully; give the register/signal layer the real compat selectors; adapt Wine to probe instead of assuming.** Staged so the no-regret part comes first.

### 6.1 Core and kernel (no rule change)

1. **x86-64 `modify_ldt` (nr 154, funcs 0/1/2/0x11)** in the LKL arch layer with Linux's own validation (`ldt.c`: `struct user_desc`, `LDT_empty`, contents/limit/`seg_32bit`/`limit_in_pages`, `allow_16bit_segments`, DPL forced 3, `fill_ldt`). Authoritative storage: the Linux `mm` (`mm->context.ldt`, array, per-mm; copied by `dup_mm`/fork, dropped by exec, shared by CLONE_VM) - this is the Linux-state-is-authoritative rule. `set_thread_area`/`get_thread_area` (x86-64 nr 205/211) stay `-ENOSYS` as on real x86-64 Linux.
2. **Projection** to the FreeBSD process: a new host op `ldt_project(endpoint, descs, gen)` calling the kimports `amd64_set_ldt` (11.4/14.4; the PS5 loader supplies the address) on the endpoint's own thread inside its entry (so `td == curthread`), driven by the same projector set that carries page mappings (`lkl_kmm[mm_id].projectors`); one FreeBSD process per Linux thread group means all threads of a group see it at once, FreeBSD's `user_ldt_alloc` rendezvous covers other CPUs. For CLONE_VM sharing across thread groups the projection is applied to each projector at the writer's entry and lazily at the other's next entry (a documented window; Wine does not use it). Failures reject the Linux write (`-ENOMEM`/`-ENOSPC`), never leaving Linux and BSD divergent. Counters only; no printing.
3. **Register image carries the selectors (as built):** `lkl_ext_user_regs`/`lkl_vec_regs` gain `fs`, `gs` (25 words); `cs`/`ss` are the REAL native selectors. Mapping at the native boundary (`core/vec/vec_regs.c`): FreeBSD's base-driven `UFSSEL`/`UGSSEL` and the null selector <-> Linux `fs=0/gs=0`; any other value is a real LDT selector (TI=1, RPL=3, index < 512 = FreeBSD's default `max_ldt_segment`). `vec_regs_to_tf` writes back `cs`/`ss` only if they are `UCODESEL`/`UDATASEL` or an LDT selector (otherwise the entry's selector stays and `vec_sel_rejects` counts it: the hardware always holds a valid selector) and `fs`/`gs` likewise; the Linux side validates every selector against the mm's LDT before it can reach the image (`ext_user/ldt.c lkl_ldt_sel_check`, used by sigreturn and ptrace SETREGS) and makes `fs_base`/`gs_base` the descriptor's base whenever the selector is nonzero (so FreeBSD 14.4's unconditional `wrmsr(FSBASE)` after the selector load writes the same value, with or without FSGSBASE tracking). **Signals follow arch/x86 signal_64.c exactly (corrected from the first draft of this note):** the frame holds `cs`/`ss` (real) and `fs=gs=0` (Linux never saves them); the handler starts on the native 64-bit `cs`/`ss` with `fs`/`gs` UNTOUCHED (a handler interrupting compat code starts with the compat `%fs`, as on Linux; Wine's handler sets its own); sigreturn restores `cs`/`ss` from the frame after validation (invalid -> SIGSEGV) and never touches `fs`/`gs` (task state). ptrace `GETREGS/SETREGS` carry `cs/ss/fs/gs` with the same validation (EIO); `ds/es` have no storage. `arch_prctl(ARCH_SET_FS/GS)` resets the selector to base-driven (Linux `fsindex = 0`). This is needed even for 64-bit-only guests that ever touch `%fs`/`%gs` selectors; today a signal in compat code is mis-executed (section 2).
4. **`arch_prctl`/FS-base:** unchanged; setting FS base resets the selector to base-driven (Linux semantics `fsindex=0`).
5. **`int $0x80`:** unchanged, still unsupported for 64-bit callers (Q8). Document that i386 `set_thread_area` is not provided.
6. **Compat-mode `syscall`/`sysenter`/`int $0x80`** executed by guest 32-bit code: probe P3 on native FreeBSD 14.4 (CoreSkeleton, `artifacts/wine-hold-20261113T132216/seg/`) shows `int $0x80` runs FreeBSD's ia32 syscall path, `syscall` returns through `fast_syscall32` without a fault and `sysenter` is SIGILL (T_PRIVINFLT): all safe and killable. As built, `lkl_dispatch` additionally answers any syscall entered with a CS other than `UCODESEL` with `-ENOSYS` in eax before Linux sees it (`vec_compat_syscalls`), so an i386 `int $0x80` can never run as an x86-64 call. P3 on 11.4 is still required before any 11.4 compat run.

### 6.2 Wine (guest build, not the kernel): SUPERSEDED

The patched-Wine route of this section was withdrawn by the user ruling of 2026-11-13 (stock, unmodified Wine must run 32-bit Windows programs; the fix lives in the core). The patch file was removed from the tree. The LDT layer of 6.1 stays: it is what the core maps Linux's selectors onto (section 11).

### 6.3 What stays unsupported (documented limitations)

Numeric Linux GDT constants in *other* guest software (0x23, 0x2b-as-constant, 0x63-0x73 TLS, `ljmp $0x33` from compat code); i386 `set_thread_area`; `int $0x80` from 64-bit code; compat-mode (32-bit) syscalls until K8. Consumers that read selectors at runtime (`lar`, `mov %cs`, sigcontext, the LDT) work unmodified. If the user later requires the constants for other software, option (b) is the incremental path on top of this design, with the exception specified in 5.2.

## 7. What changes in our rules

Recommended path: **none** (no kernel patch, no decoding; the new kimport is `amd64_set_ldt`, same class as the existing `sysarch`-level KPIs; the core still never prints; new ops are KPI-doc'd). Plan updates: 3.6 gets a "Wine WoW64 (LDT-based)" subsection and Q8 keeps its status; the register image in 3.2/KPI gains the segment selectors; the K8 milestone's i386 vector is unaffected. Option (b) would amend plan 3.3 ("no byte scanning and no emulation") and 3.6 ("decoding instruction bytes is forbidden") and needs an explicit user decision.

## 8. Proof plan (evidence before any implementation commit)

Probes run natively on FreeBSD (no LKL): requested from CoreSkeleton, results to be banked and folded in.
- **P1** (14.4 native: PASSED, CoreSkeleton `seg/p1-freebsd14-native.txt`; 11.4 pending) LDT hardware path from a 64-bit FreeBSD process on 14.4 and 11.4: `I386_SET_LDT` compat code/data/fs-data; `lretq`, `ljmp *m16:32`, `iretq` into compat; compat loop reading `%fs:0` for seconds with a competing process pinned to the same CPU and a 1 ms `SIGALRM`; return with `ljmp` to the runtime `%cs`. Pass = `%fs` base survives every switch/signal, CS stays compat after sigreturn. Also record whether CR4.FSGSBASE is on.
- **P2** `#GP` data (`tf_err`, `rip`, cs) for `lretq/iretq/ljmp/mov %ds/mov %fs` to 0x23/0x2b/0x63 (confirms section 2, needed only for (b)).
- **P3** safety of compat-mode `syscall`, `sysenter`, `int $0x80` and a bad `iretq` CS on 14.4 and 11.4: every outcome must be a killable signal or a clean error, never a hang/panic.
- **P4** (LKL) what vec sees for `int $0x80` (confirms nothing distinguishes it).

LKL tests once implemented (fixtures + host tests, `LKL_CORE_TEST` where kernel-only):
- `fixtures/ldt_cs32.c`: `modify_ldt(154)` three descriptors; 64->32 `lretq`/`ljmp`/`iretq`; compat `%fs` TEB32 loop; 32->64 `ljmp` to runtime `%cs`; with competing CPU load and SIGALRM/SIGUSR1 storms; ptrace regs round-trip; fork inherits, exec clears, `clone(CLONE_VM)` shares, thread exit; invalid descriptors (system types, DPL0, non-canonical, oversize, `seg_not_present`) rejected with Linux's errnos; 1000 slots; kill -9 while in compat mode.
- Host tests (`core/vec/test`): selector mapping both directions, validation table, `vec_regs_to_tf` cs/ss/fs/gs matrix, mutation harness over the validators (a mutant that writes an unvalidated selector must be killed).
- Guest checks: Wine 11 WoW64 `wineboot`, `rundll32.exe` (32-bit), a 32-bit console program, two threads each with its own TEB32, exception in 32-bit code, 32-bit -> 64-bit -> 32-bit call storm.
- Safety (PS5 gate before any console run): nothing new runs on the PS5 without Main; the PS5 prerequisites below must be read from the dump first; compat CS validation is closed-fail (default off boot flag until section 8 passes on both VM tiers).

## 9. Open items and PS5 constraints

- **PS5 [inf]:** GDT layout and `_ucodesel`-style constants (`docs/PS5_TABLE_CHECK.md` already requires `UCODESEL/UDATASEL/UFSSEL/UGSSEL`); presence/addresses of `amd64_set_ldt`, `user_ldt_alloc`, `user_ldt_free`, `dt_lock`, `max_ldt_segment`, `md_ldt` offset in `struct mdproc`; whether CR4.FSGSBASE is on; whether `ia32_syscall_enable` ever ran (affects only compat-mode `int $0x80` behavior, probe P3's PS5 analog). Until read from the dump the recommendation is **conditional** on the PS5 having the stock LDT code; if it does not, the PS5 loader reports `modify_ldt` as `-ENOSYS` and WoW64 is unavailable there (not wedged).
- 14.4-only unconditional `wrmsr(FSBASE)` (`exception.S:1167-1168`) is safe only while FSGSBASE tracking is on; on a 14.4 host without FSGSBASE compat `%fs` would be clobbered: gate WoW64 on `cpu_stdext_feature & FSGSBASE` (kabi readable) or fix by probe P1 data.
- Decision requested from Main: approve 6.1 (core/kernel, no rule change) and the Wine patch of 6.2 (guest build only), or decide whether to request the (b) exception from the user.

## 10. Measured: 14.4 VM proof (blob `ldtabi2` sha `d417b0fd1babfa48abd37371a748f031fa9792bf32bbf0a4ef7d01836e8fb1ba`, slot 4, 2026-11-13)

Receipts: `artifacts/contract-segabi/vm14-1/` (`*.json` raw harness output, `*.decoded.txt` console lines decoded from `lklctl console read-out`). The kernel module thunk
`native_ldt_set` (`amd64_set_ldt`) compiled with `-Werror` on 14.4 and the six new interface ids plus the two layout hashes and `thread_unwind_safe` passed in the
native ifacetest (`ifacetest4.json`, 9/9, exit 0).

`fixtures/ldt_cs32.c all` on LKL 14.4: **14 scenarios, 0 failed**: `api` (entry 1024 and a 16-bit segment are `-EINVAL` (the limits then were 1024 entries in the Linux table; the native table has always been FreeBSD's 512, see section 11); stock Linux accepts both: the two documented
deviations), `compat` lretq/ljmp/iretq (500 signals in compat code per mode, frames matched; the 40 s run: 3 x 10000 signals taken in compat code, 0 bad loops, 0 frame
mismatches), `sigret` (sigreturn into compat), `ptrace` (compat cs `0x87`, LDT fs `0x97`, fs_base follows the descriptor; SETREGS with Linux's GDT constants 0x23/0x63/0x2b is
`-EIO` and the tracee is unharmed), `fs64` (LDT %fs in 64-bit mode across 40 syscalls, a signal and the return to base-driven mode), `badframe`, `inherit-fork/-thread/-exec`,
`compatsys` (`int $0x80` from compat code returns `-ENOSYS` and bumps `vec_compat_syscalls`, `syscall` returns, `sysenter` is SIGILL). The same fixture passes all modes
on stock Linux (WSL2, the reference run). One early `fs64` failure (runs a-e) was a fixture bug (the selector was read before `setup_selectors()`), not a core defect.

**11.4 (slot 4, 11.4-RELEASE, same blob and loader source):** native ifacetest 9/9 (`vm11-1/ifacetest1.json`), `ldt_cs32 all` 14 scenarios 0 failed (`ldt-all.decoded.txt`;
`vec_compat_syscalls` 1), the 40 s compat run 3 x 10000 signals in compat code, 0 bad loops, 0 frame mismatches (`ldt-compat40.decoded.txt`).

Not yet proven: Wine itself (the patched guest Wine, CoreSkeleton), the PS5 (inference only: section 9).

## 11. Stock, unmodified Wine (user ruling, 2026-11-13)

**Ruling.** Stock Wine (Ubuntu's and WineHQ's WoW64 builds) must run 32-bit Windows programs under LKL on both tiers; no Wine patch; the fix lives in the core. Main authorised (same day) exactly this decode exception: `ff /5` far jmp m16:32 and `iret(q)` (`cf`, `48 cf`) whose target CS is 0x23; `8e /4` mov to %fs whose value is 0x63; `int $0x80` as the i386 ABI for 243 (`set_thread_area`) and 123 (`modify_ldt`) only; each decoded only at the single faulting instruction and only for those selector values; anything else takes the normal fault path; no general decoder, no scanning. Narrowing made while writing it (all are subsets of the authorised set): `iretd`/`66 cf` and `lcall`/`lretq` are not accepted (Wine does not use them); `ff /5` needs no legacy prefix and REX without W and R; the instruction must be in 64-bit mode (`tf_cs` = native user code selector).

**What stock Wine uses (wine-11.0, Linux branch; cs64/ds64 are read from %cs/%ss at run time and are real on LKL).**

| need | instruction | source |
|---|---|---|
| 64->32 transfer, cs=cs32_sel=0x23 | `ljmp *(%r14)` (`41 ff 2e`, m16:32) | `dlls/wow64cpu/cpu.c` `unix_call_32to64` (~:274), `__wine_syscall_dispatcher` 32to64 return (~:214), `BTCpuSimulate` |
| context restore into 32-bit code | `iretq` with the frame {rip, cs=0x23, rflags, rsp, ss} | `dlls/wow64cpu/cpu.c` (~:237-241, `movq %rax,0x8(%rsp)` .. `iretq`) |
| 32-bit TEB selector 0x63 | `movw %ax,%fs`, `movw %dx,%fs`, `movw fs32_sel,%fs` (`8e /4`, register) | `dlls/ntdll/unix/signal_x86_64.c:1798, 3175, 3443` (syscall dispatcher / return), `:935` (`leave_handler`) |
| same, memory source | `mov 0x90(%r13),%fs` (`41 8e a5 90 00 00 00`) | `dlls/wow64cpu/cpu.c:223` |
| 0x63 itself | `int $0x80`, eax=243 `set_thread_area` (entry_number -1, then `fs32_sel >> 3` per thread), selector = `entry*8+3` | `dlls/ntdll/unix/signal_x86_64.c:105-130` `alloc_fs_sel`, `:2847`, `:2908` |
| LDT API | `int $0x80`, eax=123 `modify_ldt` (`ldt_set_entry`) | `dlls/ntdll/unix/signal_x86_64.c` ~:2720 |

**Mechanism A: the faulting far transfers (`#GP`, `lkl_sv_sendsig`, locks dropped).** Pure decoder `core/vec/vec_segemu_decode.h` (host-tested against an assembler oracle, an independent grammar model and mutations) classifies the single instruction at `tf_rip` (bytes copied in at most two chunks so a page-crossing instruction works; unreadable or truncated = decline). The core resolves the operands (the m16:32, the 16-bit value, the iret frame) with `copyin` and passes the resolved request to the Linux side (`lkl_ext_user_segemu`, a new ext_user entry run in a normal entry frame). Linux maps selector 0x23 to the process's 32-bit-code alias, 0x63 to the thread's TLS alias, validates the rest (iret `ss` must be the native data selector or an LDT selector), updates the register image, and the core resumes at the new state. A decline (no TLS entry installed, alias allocation refused, bad frame) falls through to the normal `#GP` -> SIGSEGV path.

**Aliases (the only emulation).** Linux mm LDT entries reserved by the core: index N-1 = flat 32-bit code (DPL 3, D=1, limit 4 GiB, execute/read), one per process, written on first use; indices 64..N-2 = per-thread TLS aliases (the descriptor the thread installed with `set_thread_area`, DPL 3, 32-bit data), allocated at `set_thread_area` and freed at thread exit/exec; user `modify_ldt` writes grow up from 0 below the aliases (indices up to N-2; a write that would reach a live alias is `-ENOMEM`; N = FreeBSD's `machdep.max_ldt_segment`, 512 by default; the aliases are taken from N-2 downwards, up to N-1 of a process's threads, section 12.2). N is a read-only boot tunable (up to 8192) that the loader READS (kabi `LDT_MAX`, never sets): the core's layout follows it. Everything else (limit 512 entries, no 16-bit segments, projection protocol) is stage 1.

**Linux-visible `cs` and the `#GP` signal.** The native code segment of compat code is the alias; signal frames, sigreturn and ptrace show/accept `0x23` (`lkl_cs_to_linux`/`lkl_cs_from_linux`), as a real kernel does (a Windows program may read it; Wine copies it). A user `#GP` is reported as SIGSEGV with `si_code` SI_KERNEL (0x80) and address 0 (arch/x86 `do_general_protection`), not as FreeBSD's SIGBUS/BUS_OBJERR: found by `wine32_sim negative` on 11.4 (first VM run of stock-Wine sequences, `artifacts/contract-segabi/stock-1/w32-11-a.json`: alloc, ljmp, iretq (1M loops each) and the three `mov %fs` forms passed, the three negative cases saw SIGBUS).

**Wine 9 i386 signal return (vc_redist.x86, 2026-12-04).** Wine reads the native flat `%gs` selector (0x1b on FreeBSD) into the i386 signal context when preparing `KiUserExceptionDispatcher`. The i386 signal return must accept that selector as the flat GS stand-in without clearing its base; otherwise it rejects the frame *after* restoring EIP, generates a software SIGSEGV (SI_KERNEL) at the dispatcher, and the cache worker exits without sending the BurnPipe cache completion message. The same rule applies to the native flat `%fs` selector (0x13). Run `fixtures/ia32.sh native-gs` on LKL (not native Linux, whose GDT assigns 0x1b differently); it exercises the exact sigcontext selector write and checks that TLS survives.

**`set_thread_area` (i386 ABI via `int $0x80`).** Linux semantics for the GDT TLS slots 12..14 (`entry_number` -1 picks the lowest free one; ESRCH when all three are taken), per-thread, inherited by fork/clone as in Linux, cleared by exec. Returned `entry_number` 12 makes Wine form selector 0x63. The descriptor is also written into the thread's alias.  **Update (TLS rework, docs/IA32_COMPAT.md): the same array, the same validation (`tls_desc_okay`), `get_thread_area` and the three slots now serve ELF32 tasks too; `mov` to %fs and %gs of a TLS selector (0x63 / 0x6b / 0x73) is emulated in compat-mode code as well (`8e /4`, `8e /5`), an ELF32 task's flat descriptor is stood in for by the native flat FS / GS (no alias), everything else by an alias per (thread, slot).**

**Mechanism B: telling `int $0x80` from `syscall` (probe P5, `artifacts/contract-segabi/p5-1/`, 14.4 `p5-14b.json`, 11.4 `p5-11.json`).** The trapframe cannot: both stubs set `tf_err = 2`, `tf_flags = TF_HASSEGS`, constant `tf_cs/tf_ss` for a 64-bit process, leave `tf_trapno` stale, `td_frame` is the same, and `rcx/r11` are forgeable (probe tag 4: `int $0x80` with `rcx = rip`, `r11 = rflags` is bit-identical to a `syscall` frame). What is exact is which stub called the C handler: both stubs `call` it with the trapframe at `rsp`, so the return address is the qword at `tf - 8`, and the instruction before it is `e8 rel32`; the target is `amd64_syscall` for `fast_syscall` and `ia32_syscall` for `int0x80_syscall`. Observed on 14.4 (`ia32_syscall` 0xffffffff8110c140, `amd64_syscall` 0xffffffff8105b590) and 11.4 (0xffffffff810b65f0 / 0xffffffff80f76610): tags 1/3 (`syscall`) -> `amd64_syscall`, tags 2/4 (`int $0x80`, incl. the forged one) -> `ia32_syscall`; 8 of 8 on each tier. It needs no instruction decoding (kernel text, not user bytes), no symbol sizes, no IDT change and no FreeBSD state change; the PTI stubs jump into the same `*_common` code that makes the call. It needs one new optional kimport, the address of `ia32_syscall` (`kimports.ia32_syscall`); without it the core keeps the old behaviour (`int $0x80` = x86-64 syscall). The user-byte check (`cd 80` at `rip - 2`) is NOT used: the structural check is exact and needs no user-memory read; it stays available as a last resort only if a kernel's stubs ever stop matching.

**Dispatch.** With the import present, a 64-bit-mode `int $0x80` is converted by the vec before Linux sees it: eax=243 -> private x86-64 number `LKL_NR_IA32_set_thread_area`, eax=123 -> `modify_ldt` (154) with ebx/ecx/edx zero-extended into rdi/rsi/rdx, result in rax (the int-0x80 return path is `iretq`, all other registers preserved as on Linux); every other eax -> `-ENOSYS`. The private number is generated only by the vec (a normal `syscall` with a rax above 32 bits is rewritten to an invalid number before it reaches Linux). Compat-mode `int $0x80` keeps the `-ENOSYS` guard of stage 1.

**Proof plan.** (1) host tests of the decoder (every accepted encoding, rejection matrix, truncation/page-crossing, mutations); (2) vec tests (the request resolution against a mock user memory, every decline reason, `int $0x80` classification with mock stubs); (3) kernel LDT alias/TLS tests; (4) a Wine-shaped guest fixture that executes the exact stock sequences (`alloc_fs_sel` via `int $0x80`, `ljmp` and `iretq` to 0x23 on a 32-bit stack, `mov %fs` 0x63 forms, return by `ljmp` to the runtime cs64, signals inside compat code, threads) on both tiers; (5) stock Wine (distro and WineHQ builds) running the 32-bit Firefox installer `/S`.

### 11.1 Measured: stock-Wine sequences in the VMs (blob `stockwine3` sha `3505231097f73b52118184fb00bc2d6578631f06b0611f82df44a2825e4696c9`, slot 4, 2026-11-13)

Receipts `artifacts/contract-segabi/stock-1/` (`w32-11-sw3*.{json,decoded.txt}` 11.4, `w32-14-sw3.*` 14.4). `fixtures/wine32_sim.c` (the exact instruction sequences of stock wine-11.0: `alloc_fs_sel` through `int $0x80` eax 243 on a 32-bit stack, `ljmp *(%r14)` and `iretq` to cs 0x23, the three `mov %fs` forms with 0x63, return by `ljmp` to the run-time cs64, SIGALRM storm inside compat code with a Wine-style handler, 4 threads with their own TEB32 selectors/bases, negative checks): on **both tiers** `alloc`, `ljmp` and `iretq` (1,000,000 loops each, 0 mismatches), `fsload` (ax/dx/memory forms), `negative` (a wrong %fs value, a far jmp to 0x1b and an iretq to 0x1b raise SIGSEGV), `signals` (997 signals taken in compat code, interrupted cs reported as 0x23, 0 frame mismatches), `threads` (8,000,000 loops, never another thread's TEB), `all` (12 scenarios) and `compat 30` (30 s storm): 0 failed. `ldt_cs32 all` (regression of stage 1): 14/14 on both tiers. Counters after the 30 s compat run on 11.4: `vec_segemu_done` 31097, `vec_segemu_declined` 3 (the negatives), `vec_int80_served` 7. Earlier runs of the previous blobs found and are the evidence for: `machdep.max_ldt_segment` default 512 (alloc: EINVAL at LDT index 512 on both tiers: `stock-1/w32-11-alloc.json`), a user #GP being SIGBUS instead of SIGSEGV (`w32-11-a.json`) and the `signals` scenario never ending because the alias selector was shown as cs (`w32-11-b.json`, killed by `down`).

## 12. The concurrent-thread limit of the TLS aliases (options 1, 2 and 6 implemented in v16.2; the analysis below is the original write-up)

**Implemented (Main's approval 2026-11-13):** (1) the table is split 64 user entries / TLS aliases 64..N-2 / cs32 alias N-1; (2) N is the loader-read `machdep.max_ldt_segment` (kabi constant `LDT_MAX`, carried to the Linux side with the LDT ops; `lkl_ldt_entries`, `lkl_vec_ldt_entries()`; 0 = unknown = 512, clamped 4..8192); we only READ the tunable, never set it. PS5 prerequisite: read `max_ldt_segment` (or its absence) from the PS5 kernel dump before any PS5 claim; without it the loader leaves `LDT_MAX` 0 and the core assumes 512. (6) exhaustion is counted (`SNAPSHOT ext-user` `ldt_tls_exhausted`, last tgid, aliases then held) instead of a ring record (the fault_log ring is the fault reporter's; a counter plus the last tgid is what the pool needs). Capacity is N-65 threads per process: 447 at 512, 8127 at 8192.


**The limit.** Stock Wine gives every thread of a WoW64 process its own 32-bit `%fs` base (the TEB32) through `set_thread_area`, always selector 0x63. The core cannot make 0x63 real (section 4), so each thread that did `set_thread_area` holds one LDT alias entry (section 11). The native LDT of a FreeBSD process has `machdep.max_ldt_segment` entries: **512 by default on 11.4 and 14.4** (`int max_ldt_segment = 512` in `sys_machdep.c`, a `RDTUN` boot tunable, clamped to `MAX_LD` 8192, allocated at that size, zeroed, on a process's first LDT use: 8 bytes/entry, 4 KiB by default, 64 KiB at 8192, plus an all-CPU `smp_rendezvous` when it is allocated). Our layout (`ldt_desc.h`) spends it as 0..255 for `modify_ldt` users, 256..510 for the per-thread aliases, 511 for the cs32 alias: **at most 255 threads of one process can have a TLS alias at the same time** (not 255 over the process's life: the pick in `lkl_tls_alias_pick` reuses any index no live thread of the group holds, so exited threads are already recycled). Exhaustion makes `set_thread_area` return `-ENOSPC`; stock Wine's `alloc_fs_sel` does not check the result, builds selector `entry*8+3` from the unchanged `entry_number` (-1) and loads it: the thread dies with SIGSEGV at start (the decode declines a value other than 0x63).

**What Linux does.** No such limit: x86-64 Linux keeps three TLS descriptors per thread in the task and writes them into the per-CPU GDT slots 12..14 on every context switch (`load_TLS`), so any number of threads share selector 0x63 with different bases; the LDT is a separate 8192-entry per-mm table. Wine on Linux therefore never uses the LDT for WoW64 threads.

**Who is affected.** 32-bit Windows programs that run more than 255 threads at once (big servers, some IDEs, test harnesses); the installer `/S` and ordinary desktop programs use tens.

**Options within our rules** (no FreeBSD kernel patch, no hook in the FreeBSD scheduler):
1. *Re-split the table (zero cost, immediate).* Wine's own LDT users (Win16, `NtSetInformationProcess(ProcessLdtInformation)`) start at entry 32 and are rare; giving `modify_ldt` 0..63 and the aliases 64..510 raises the limit to 447 threads. A constant change in `ldt_desc.h` + the host test/mutation constants; documented deviation (user entries < 64).
2. *Raise the native table where we control the boot.* `max_ldt_segment` can be set in `/boot/loader.conf` on the VM tiers (and on any GENERIC host). The loader would read the kernel's `max_ldt_segment` (a global int; one more optional kimport or a value in the existing kimports data block) and the core/Linux constants (`LKL_LDT_ENTRIES`, `LKL_VEC_LDT_ENTRIES`, the alias ranges) become runtime values: 8192 gives ~8000 threads. Cost: ~150 lines (runtime limit in `ldt.c`/`vec_regs.c`, tests), 64 KiB per LDT-using process (one allocation + rendezvous at first use, as today), and the Linux-side table would have to stop being copy-on-write per entry write (8 KiB..64 KiB memcpy per `set_thread_area`/`modify_ldt`: switch alias writes to in-place stores under the mm lock, publish by serial). **PS5: unknown [inf]**: the loader tunable cannot be set by us, and whether the PS5 kernel has `max_ldt_segment` at all (introduced in the 11.x line) is to be read from the dump; there the limit stays what its default allows.
3. *Share one alias between threads and repoint its base.* Not safe: the descriptor base is only read when a selector is loaded; a thread preempted by FreeBSD and resumed reloads `%fs` from the table as it is NOW, so another thread's base would be live. Repointing at every LKL entry covers only the moments we run; it cannot cover a context switch without a scheduler hook (a kernel patch, excluded by Q4). Rejected.
4. *One FreeBSD process per Linux thread* (per-thread LDT): breaks the plan's endpoint model (one process per thread group). Rejected.
5. *Allocate lazily* (first `mov %fs,0x63` instead of `set_thread_area`): saves nothing for WoW64 threads (each loads fs at once), and it only matters for threads that never run 32-bit code, which Wine does not have. Not worth it.
6. *Fail better at the limit* (independent of 1/2): return `-ESRCH`/succeed and let the first `mov` decline would still kill the thread; a counter (`vec_tls_alias_exhausted`) and a log-ring record at least make it diagnosable.

**Recommendation.** Do (1) now with (6) (tiny), (2) as the real fix for the VM tiers with the PS5 value read from the dump before any PS5 claim. Impact tiers: after (1) 447 concurrent threads on every tier including the PS5 default; after (2) up to ~8000 where `loader.conf` is under our control.

### 12.1 Measured (blob `stockwine4` sha `51e64d484df3b9c3c667b95cc64bcc197594c432a0deeb03de630ef13f05e142`, slot 4, both tiers; `artifacts/contract-segabi/tls-1/`)
`fixtures/tls_threads.c` (every thread: `int $0x80` 243 with its own TEB32 base, `mov $0x63,%fs`, read its own marker, hold) with the test VM's `machdep.max_ldt_segment` set in the VM's `loader.conf` (the product only reads it; `SNAPSHOT ext-user` shows `ldt_entries`, `ldt_tls_capacity`, `ldt_tls_exhausted`, `..._tgid`, `..._live`): **tunable 256 (capacity 191), both tiers:** 231 threads: 191 succeed, 40 get `-ENOSPC` (-28), 0 marker mismatches, `ldt_tls_exhausted` 41, the last freed alias is reused at once, 191 again after everything exited. **1024 (14.4): capacity 959 reported, 300 concurrent holders ok. Default 512, both tiers: capacity 447, 300 holders ok.** Regressions on the same blob and both tiers (default 512): `wine32_sim all` 12/0, `compat`, `ldt_cs32 all` 14/0. The reference run on stock Linux: 600 holders. A separate product limit stopped the 959/447-thread runs: a guest process cannot create more than ~317 threads (`pthread_create` EAGAIN at thread 317 with 512 MiB and 2 GiB of RAM; Linux `threads-max` 16100+, so it is a core-side cap, see proc.c's "thread-cap reservations (360)"): the alias pool is not what limits real programs below ~317 threads today.
**Emulation cost** (`wine32_sim bench`, round trip 64-bit -> compat -> back, 20000 calls): 14.4: ljmp 2.4 us / iretq 3.3 us (each two emulated #GP) / %fs load 1.5 us (one); 11.4: 59 / 74 / 50 us: the core's own entry is 2-3 us per emulation (`--perf` snapshot), so ~25 us per #GP on 11.4 is spent in FreeBSD 11.4's trap/signal path (cause not yet found; Wine's 128881 emulations during prefix creation would be ~4 s on 11.4, ~0.2 s on 14.4).

## 13. Cost of an emulated #GP on 11.4: resolution path (user direction, 2026-11-13)

**Decision.** The core-side emulation (sections 11-12) stays as the compatibility path for **stock, unmodified Wine**; that is the goal for our code. The emulation cost is NOT chased inside the core. It is solved later on the Wine side by a **performance patch that we plan to try to submit upstream**: Wine detects at run time that Linux's selector 0x23 is not usable (the non-faulting `lar` probe of section 6.2's withdrawn patch is the natural form; the sketch is in git history, `fixtures/wine/0001-*.patch`, removed from the tree) and uses its own LDT path (`ldt_alloc_entry(ldt_make_cs32_entry())` and a per-thread `ldt_make_fs32_entry` through the native `modify_ldt`, as it already does on macOS), so the #GP round trips disappear. A patched Wine is then fast; stock Wine keeps working through the emulation. No Wine patch work is scheduled now.

**Why it matters (measured, kept as the baseline for that patch; `artifacts/contract-segabi/tls-1/`, `wine32_sim bench`, 20000 round trips 64-bit -> compat -> back, blob `stockwine4`):**

| tier | ljmp (2 emulated #GP) | iretq (2) | `%fs` load (1) |
|---|---|---|---|
| stock Linux (real GDT) | 0.22 us | 0.23 us | 0.19 us |
| 14.4 | 2.4 us | 3.3 us | 1.5 us |
| 11.4 | 59 us | 74 us | 50 us |

The core's own entry is ~2-3 us per emulation (`--perf`); the extra ~25 us per #GP on 11.4 is in FreeBSD 11.4's exception path (cause not investigated, and not planned: the upstream Wine patch removes the traps instead). Stock Wine creating a prefix does ~129k emulations: ~0.2 s on 14.4, ~4 s on 11.4; each 32-bit Windows NT syscall or unix call costs TWO emulations on its normal path (the dispatcher's `movw %dx,%fs` and wow64cpu's `ljmp *(%r14)`; the `iretq` is only the RESET_STATE path), see section 14. The PS5 kernel is the 11.x line [inf], so the 11.4 figure is the relevant one there.  (2026-12-04 remeasurement on current HEAD: about 1.4-1.6 us per emulated #GP unloaded on BOTH tiers; 12-28 us under a lease load, section 14.)

### 12.2 ELF32 tasks and the pool (TLS rework)

Pool scope: the alias entries live in the native LDT of ONE FreeBSD process (= one mm / thread group, plus CLONE_VM children), `machdep.max_ldt_segment` entries (512 by default; read, never set), split
guest `modify_ldt` entries growing up from 0, the TLS aliases taken from N-2 downwards (never below the guest's table size), N-1 the 32-bit code alias.  Consumers: a 64-bit task's TLS descriptors (stock Wine's TEB32: 1 per thread) and the non-flat descriptors of an ELF32 task (stock Wine's
i386 TEB: 1 per thread); the flat descriptors of an ELF32 task (glibc: 1 per thread, the common case) use FreeBSD's per-thread flat FS / GS and consume nothing.  Measured (`ia32_tls3 threads-teb`): 300 threads
each with a glibc TLS and a byte-granular TEB-shaped descriptor alive at once, plus guest `modify_ldt` entries from 32 up, all load their own base.  With an empty guest table 511 aliases fit at the default; when the table is full
`set_thread_area` fails ENOSPC (counted, `ldt_tls_exhausted`).  Guest `modify_ldt` writes go up to N-2 (Linux: 8191; 8192 less the code alias; N is the native table, 512 by default): a write that would reach a live alias is ENOMEM; aliases, the 32-bit code alias and the guest entries never collide, and
`modify_ldt(0)` shows only what the guest wrote (a process that never wrote one reads 0 bytes, as on Linux).

Entry numbers named by a register read: `mov %fs,%ax` / `mov %gs,%ax` return the native stand-in (no trap on a read), and glibc's i386 `clone()` (%gs) and stock Wine's ntdll (%fs, kept
process-wide, used by every thread it starts) pass that value's index back as the `entry_number` of `CLONE_SETTLS` / `set_thread_area`.  `lkl_tls_slot_of_native_index` maps an entry number outside
12..14 that is the index of the flat FS / GS stand-in (2 / 3) or of the register's current native selector to the slot that register holds in the calling thread; otherwise EINVAL as on
Linux.  `lkl_ldt_import` keeps a thread's slot when the program reloads the flat stand-in it read (the stand-in's base is exported equal to the slot's, whatever the limit).

## 14. Stock-Wine transition patch (user ruling 2026-12-04; boot parameter `lkl_wine_patch=1`, default off)

**Why.** Under stock WoW64 Wine every 32-bit NT syscall and every 32-bit unix call (each GL / Vulkan thunk) pays two emulated `#GP`s on its normal path: the dispatcher's
`movw %dx,%fs` with 0x63 (`dlls/ntdll/unix/signal_x86_64.c:3176-3180`, `:3444-3448`; the callback entry `:1805-1809` with `%ax`) and wow64cpu's `ljmp *(%r14)` to 0x23
(`dlls/wow64cpu/cpu.c:208-214`, `:268-274`).  Each is a full Linux entry on the CPU lease: ~1.5 us unloaded, 12-28 us per emulation under a lease load (measured below).
The review behind this design: the selector is never in the faulting instruction, so "patch the instruction" means patching the DATA or CODE it came from.

**What is patched (exactly two things; `kernel/arch/lkl/kernel/wine_patch.h` pure templates, `ext_user/ldt.c` `lkl_wine_patch_fs` / `lkl_wine_patch_cs`):**
- **P-FS (data, per thread).** When the emulation completes a register-form `movw %dx|%ax,%fs` of 0x63 in 64-bit mode and the 13 bytes before it are exactly
  `66 41 8b 95|85 <disp32> 66 85 d2|c0 74 02` (Wine's `movw disp32(%r13),%dx|%ax; testw; jz +2`), r13 is the thread's GS base with NT_TIB.Self (TEB+0x30) pointing to
  itself, disp32 lies in the TEB's GdiTebBatch (0x2f0..0x7d7, 4-aligned; 0x338 in Wine 11) and the resulting address is aligned and still holds 0x63: that DWORD
  (`amd64_thread_data()->fs`) becomes the thread's own TLS alias selector. Only the thread itself reads it (through `%r13` / `%gs`), and Wine reinitializes it
  (zeroed TEB, `fs = fs32_sel`) before a reused TEB serves another thread (`dlls/ntdll/unix/virtual.c:4080-4107`, `signal_x86_64.c:2792`).
- **P-CS (code, once per process and site).** When the emulation completes an `ljmp *(%r14)` (`41 ff 2e`) to 0x23 whose m16:32 is at r14, the 31 bytes before it are
  exactly wow64cpu's tail `movl 0xb8(%r13),%edx; movl %edx,(%rsp); movl 0xbc(%r13),%edx; movl %edx,4(%rsp); movl 0xc4(%r13),%r14d; xchgq %r14,%rsp` (either xchg
  encoding), r13 is TEB `TlsSlots[WOW64_TLS_CPURESERVED]` + 4 and the CPU area's SegCs is 0x23: the 7-byte `movl 0xbc(%r13),%edx` (rip-21) becomes `mov $alias,%edx`
  + `xchg %ax,%ax` (`ba imm32 66 90`, same boundaries).  On that path SegCs is always the `cs32_sel` the entry just stored (a changed context takes the RESET_STATE
  `iretq` path, `cpu.c:206-207`), so the constant is what the load gave, mapped; Wine-visible state (CPU-area SegCs, `GetThreadContext`) stays 0x23.  Only a private,
  executable, non-device mapping is patched (VM_EXEC, VM_MAYWRITE, none of VM_SHARED/VM_MAYSHARE/VM_IO/VM_PFNMAP/VM_MIXEDMAP/VM_HUGETLB): the file on disk and other
  processes never change. Under the mmap write lock, recheck the full template and CPU-area identity before taking a private anonymous page with GUP
  (FOLL_FORCE | FOLL_WRITE | FOLL_SPLIT_PMD). The MMU notifier synchronously revokes every native projection of the page, and the PTE remains clear
  while the 7 bytes change. The next native fetch faults and projects the complete updated page. The alias is LDT index N-1 of the mm, installed for
  its lifetime (fork copies the table and page; exec drops both).
- **Linux's view stays Linux's.** A native load of a thread's own TLS alias maps back to the slot's selector (0x63) in `lkl_ldt_import` (`lkl_wine_alias_slot`), exactly
  as after an emulated load; signal frames / ptrace keep showing cs 0x23 (`lkl_cs_to_linux`).
- **Stale-copy guard.** With the parameter, a cleared TLS slot keeps its (now null) alias index until the thread exits or execs (`lkl_tls_install`), so a stale copy of
  the alias selector faults like Linux's cleared GDT slot instead of reaching a descriptor another thread was given later (`wine32_sim w11stale`).

**Not patched:** the RESET_STATE `iretq` (`cpu.c:225-233`: its CS legitimately varies, e.g. Win16 selectors), `leave_handler`'s `mov fs32_sel,%fs` (one process-wide global,
per-thread aliases), any other byte sequence, selector or instruction, 32-bit code.  All of those keep the emulation, which remains the complete fallback: an unmatched
template, a refused write, a read-only TEB or a shared mapping changes nothing and completes the instruction as before.  Counters (`SNAPSHOT ext-user`):
`wine_patch_enabled`, `wine_patch_fs`, `wine_patch_cs`, `wine_patch_declined`, `wine_patch_failed`, `wine_tls_reserved`.

**Compatibility limits.** Wine can report the native TLS alias in 32-bit `SegFs`, causing `GetThreadSelectorEntry` to take its LDT path. A `CLONE_VM` child in
a different native process must enter Linux before executing patched compat transitions so its native LDT is projected. Neither patch removes the need for a
working initial `#GP` delivery (unverified on PS5).

**Template coverage of shipped Wine (byte scan of the binaries, `artifacts/wine32-transit/template-scan.txt`):** WineHQ `wine-stable-amd64_11.0.0.0~noble-1`, Arch
`wine-11.23-1` and Kron4ek `wine-11.0-amd64-wow64` each carry exactly 3 FS sites in `x86_64-unix/ntdll.so` (disp32 0x338) and 2 CS sites in `x86_64-windows/wow64cpu.dll`
(xchg `4c 87 f4`); the remaining `movw %dx|%ax,%fs` sites (`leave_handler`) do not match.  WineHQ's amd64 package ships no `i386-windows` DLLs, so 32-bit programs
there run with its separate i386 (ELF32) build [inf: from the package layout]; the patch matters for pure-WoW64 builds (Arch, Kron4ek and similar).

**Tests.** Host: `tests/core_wine_patch_host.py` (the templates against the host assembler's encoding of Wine's source text, every single-byte mutation, the disp32
range, the replacement bytes for every table size) + `tests/core_wine_patch_mutation.py` (33 mutants, 0 survivors); `tests/core_entry_host.py` (the snapshot group).
VM: `scripts/core-segemu.py` runs `fixtures/wine32_sim.c` w11* modes (Wine's byte-exact sequences on a Wine-shaped TEB / CPU area: patch bounds, 8 concurrent threads
on the first code patch, 32 threads reusing one TEB, fork, signals inside patched compat code, the four negative cases tmpl / shared / private / read-only TEB, the
stale-copy guard) and the bench / benchload rows; `scripts/core-segemu-wine.py` runs the unmodified Kron4ek WoW64 Wine 11.0 (prefix creation and a 32-bit NT-syscall
program).

### 14.1 Measured (slot 6, production blobs, 2026-12-04; ledgers `artifacts/wine32-transit/`)

`wine32_sim bench`: one round trip = Wine's byte-exact `%fs` load + far jump into compat code, back by `ljmp` to the runtime cs64, plus the raw `arch_prctl(ARCH_SET_FS)`
Wine's dispatcher entry makes without FSGSBASE; 20000 timed round trips; "load" = 4 threads of another process entering Linux back to back (`uname`).  Baseline =
HEAD 95439d31 (blob f06cf77e..), off/on = the patch blob 9c51b5ec.. without / with `lkl_wine_patch=1`.  us per round trip (emulated #GPs per round trip):

| tier | baseline | patch off | **patch on** | baseline under load | patch on under load | w11neg (one byte off, never patched) on / on under load |
|---|---|---|---|---|---|---|
| 14.4 | 2.82 (2.0) | 3.91 (2.0) | **0.84 (0.0002)** | 37.1 | **11.9** | 3.33 / 37.5 |
| 11.4 | 2.93 (2.0) | 3.15 (2.0) | **0.90 (0.0002)** | 77.4 | **15.2** | 3.91 / 95.1 |

Per emulated #GP the core's own service (TSC around `vec_handle`, `vec_segemu_redirect_cycles`) is 0.6-0.9 us unloaded and 12-28 us under the load (the CPU lease);
what is left with this patch alone is the one `arch_prctl` Linux entry per round trip. Gates, both tiers, patch on: `w11` 2 emulations
in 100000 round trips (`wine_patch_fs` 1, `wine_patch_cs` 1, TEB DWORD = the alias 0xff7, the code imm = the cs32 alias 0xfff, the executable on disk unchanged); 8
threads racing the first code patch + 32 threads reusing one TEB: 0 bad loops, 8 distinct aliases, 46-48 emulations (= 2 x 8 + 32, the expected maximum); fork child 0
new emulations; tmpl never patched (2 per round, code unchanged); shared executable mapping never patched (code unchanged, only the TEB DWORD); private anonymous copy
patched; read-only TEB not patched (`wine_patch_failed` per round, emulated each time, still correct); 1983 / 1994 SIGALRMs (14.4 / 11.4) inside patched compat code,
0 frame mismatches, frames showing cs 0x23; stale-copy probe faults (`wine_tls_reserved` 1); `wine32_sim all` and `ldt_cs32 all` unchanged.  Patch off: every counter 0,
every row as baseline.

