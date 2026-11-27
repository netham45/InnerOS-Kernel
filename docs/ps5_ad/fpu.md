# PS5 10.60 adapters: `fpugetregs`, `fpusetregs` (package `fpu`, owner AdFpu)

Files: `core/target/ps5/ps5_ad_fpu.{h,c}`, `tests/ps5_ad_fpu_host.{c,py}`.
Status: **written and host-tested against a model transcribed from the disassembly; never run on a console.**
Notation: `dis A-B` = `python3 build/ps5core-work/kdis.py A B` on `~/ps5_kernel/kernel_1060.bin` (raw image offsets, relative to the TEXT base for code AND data,
KNOWN_FACTS 55). `E25` = `~/ps5_kernel/research/E_fpu_sig.md` Q25; `RA` = `docs/PS5_RESEARCH_ANSWERS.md`; `PLAN` = `docs/PS5_PORT_PLAN.md` (4.2 row "FPU image").

## 1. Result

| import | adapter | Sony entry | status |
|---|---|---|---|
| `fpugetregs(td)` | `ps5_ki_fpugetregs` | `0x74ce40(td)` | adapted (checks the save-area premise, then the raw call, result passed through) |
| `fpusetregs(td, addr, xfpustate, size)` | `ps5_ki_fpusetregs` | `0x74d0a0(td, legacy512, ext, extlen)` after `0x74ce40(td)` | adapted (MXCSR masked on a private copy, image materialised first, errno pre-checks) |
| accessor (not an import) | `ps5_ad_fpu_user_save(td)` | `0xa505f0(td)` | provided in the header (Sony accessor, premise `== pcb+0x1c0` checked) |
| image parameters (not an import) | `ps5_ad_fpu_info()` | globals `0x3805b80`, `0x3805b88`, `0x39f5f04`, `0x39f5f08` | provided (read-only) |

Nothing is refused wholesale. The adapters refuse a request only in the cases of section 5 (each: one ring line, no Sony call, return 22).

## 2. Evidence table

| fact | value | proof |
|---|---|---|
| `fpugetregs` entry, 1 arg | `0x74ce40(td)`; result `0x20002` (_MC_FPOWNED_PCB) or `0x20001` (_MC_FPOWNED_FPU) | `dis 0x74ce40-0x74cfd1`: `mov r14,[rdi+0x3f8]` (0x74ce4e); `mov ebx,0x20002` (0x74ceac, 0x74cebb, 0x74cf06); `mov ebx,0x20001` (0x74cf13); `mov eax,ebx; ret` (0x74cfc1-0x74cfd1). Same two values as FreeBSD 11, so the result is passed through unchanged. E25 row "Flags and return codes" |
| `fpusetregs` entry, 4 args | `0x74d0a0(td, legacy512, ext, extlen)` -> 0 / 22 / 45 | `dis 0x74d0a0-0x74d296`: 0x74d0ae-0x74d0be `r13=[rdi+0x3f8]; r15=rcx; r12=rdx; r14=rsi; rbx=rdi`; returns `0x16` (0x74d0f8,0x74d1c1), `0x2d` (0x74d266, 0x74d256), `xor eax,eax` (0x74d286). PLAN 4.2 "FPU image"; RA section 6 |
| user save area S is inline, not a pointer | `pcb = *(td+0x3f8)`, `S = pcb+0x1c0 = 0xa505f0(td)` | `dis 0xa505f0-0xa50616` (`eax=[rdi+0x478]; shl 14; +[rdi+0x470]; -((u32[0x39f5f08]+0x3f)&~0x3f)`); `dis 0xa50620-0xa5062c` (`lea rax,[rdi+0x1c0]`); constructors `dis 0xa50b07-0xa50b15` (`rbx = S-0x1c0 -> [rdi+0x3f8]`) and `dis 0xa5078b-0xa50793` (same for the forked child). Both pcb constructors give `pcb+0x1c0 == 0xa505f0(td)`; the adapters check it per call |
| `pcb_save` pointer is at pcb+0x148 and equals S | `[pcb+0x148] = S` | `dis 0xa507a9` and `0xa50b23` (`mov [S-0x78], S`; S-0x78 == pcb+0x148), `dis 0xa50c9b-0xa50caa` (cpu_copy_thread: `[r14+0x148] = r14+0x1c0`), `dis 0x24b42f-0x24b469` (cpu_switch: if `gs:0x10 == old td`, `xsaveopt/fxsave [pcb_save]`, set CR0.TS, owner = NULL), `dis 0x74d3b9-0x74d3d2` / `0x74d4b4-0x74d4c3` (fpu_kern enter/leave swap it; leave compares with `0xa50620(pcb)`). So `pcb+0x148` is FreeBSD 11's `pcb_save`; E25's "different pointer" is the same pointer outside a fpu_kern section (flag 4) |
| save capacity | u32 `[0x39f5f08]` = 0x400 (XSAVE) / 0x200 | `dis 0x74c8f0` (`mov [0x39f5f08],0x400`), `0x74c909` (`0x200`). The CPUID EBX result is discarded (E25). Used by every size check (`0x74d02b`, `0x74d107`, `0x74d1d0`) |
| XSAVE enabled flag | u32 `[0x3805b80]` | `0x74d017`/`0x74d0eb`/`0x74d1b4`: `cmp [rip+..],0; je -> 45` (target `0x3805b80` by rip arithmetic) |
| enabled feature mask | u64 `[0x3805b88]` | `0x74d121-0x74d12d`: `andn rcx,[mask],[ext]; jne -> 22` (xstate_bv outside the mask is EINVAL); `0x74d194-0x74d1a2`: `xrstor` with it as EDX:EAX; `0x74c8bf-0x74c8cf`: `xsetbv` with it |
| Sony's setter validation | 45 (no XSAVE) / 22 (`extlen < 0x40`) / 22 (`extlen > cap-0x200`, 64-bit unsigned) / 22 (`xstate_bv & ~mask`) | `dis 0x74d0eb-0x74d12d` (live branch), `0x74d1b4-0x74d1f6` (foreign branch); the adapter repeats these four conditions BEFORE touching state |
| the setter copies only `xstate_bv` and the bytes behind the header | `S+0x200 = *(u64*)ext`; `S+0x240 .. = ext+0x40 .. (extlen-0x40)`; legacy 0x200 bytes verbatim to S | `dis 0x74d13a-0x74d15f`, `0x74d1ff-0x74d220` (ext), `0x74d167-0x74d177`, `0x74d225-0x74d238` (legacy `mov edx,0x200`). Header bytes 8..63 of `ext` are never read, so nothing to sanitise there; the header bytes of S itself are only ever written by `xsave` (writes xstate_bv only), the template and these copies |
| **the setter does not touch MXCSR** | MXCSR = u32 at legacy+0x18, copied unmasked | no reference to +0x18/+0x1c anywhere in `dis 0x74d0a0-0x74d296`; FreeBSD 11 masks `en_mxcsr &= cpu_mxcsr_mask` in this function |
| Sony's own callers mask first | `and [fpstate+0x18], u32[0x39f5f04]` immediately before `call 0x74d0a0` | `dis 0xa08b23-0xa08b3c` (`eax=[0x39f5f04]; rsi=rbx+0x1e0; and [rbx+0x1f8],eax; call 0x74d0a0`), `dis 0xa0c7a4-0xa0c7ca` (`r9d=[0x39f5f04]; rsi=rax=rsi+0x100; and [rsi+0x118],r9d; call 0x74d0a0`); a third reader `0xa0c172` (mask & `[r14+0x1c]`, the ia32 conversion) |
| `cpu_mxcsr_mask` | u32 `[0x39f5f04]` = template MXCSR_MASK, else 0xffbf; never 0 | `dis 0x74d5a4-0x74d5c1` (`ecx=0xffbf; eax=[tmpl+0x1c]; test; cmovne ecx,eax; mov [0x39f5f04],ecx`, inside fpuinitstate 0x74d550) |
| template (initial image) | `[0x3805b90]`, `[0x39f5f08]` bytes, header reserved bytes zero | `dis 0x74d55a-0x74d59c` (`malloc(cap, edx=0x102)`, `xsave`/`fxsave` into it); 0x102 = M_ZERO\|M_WAITOK is **inferred** from the FreeBSD values; `xsave` writes xstate_bv only (x86 SDM). The getter copies it into S for a thread without `USERFPUINITDONE`: `dis 0x74ce62-0x74ce7d` (`call 0x28ed50(tmpl -> S, cap)`) and `0x74ce82-0x74ce92` (FCW from pcb+0x104) |
| pcb flags | `pcb+0x100`: KERNFPU 4, FPUINITDONE 8, USERFPUINITDONE 0x10 | `dis 0x74ce58` (test 0x10), `0x74cea5` (`or 0x18`), `0x74ceff` (`or 8`), `0x74d23d-0x74d264`, `0x74d27e`. E25 |
| fpugetregs makes the image complete | for an initialised thread: live owner -> `xsave` (0x74cefa); then every enabled xstate component absent from `S.xstate_bv` is filled from the template and its bit set | `dis 0x74cf1d-0x74cfbf` (component offsets from the table `[0x3805b98]`). Needed because cpu_switch saves with `xsaveopt` (0x24b458), which leaves init-state components unwritten |
| live path | `gs:0x10 == td && !(flags&4)`: image copied, then `xrstor` with the global mask (or `fxrstor`) inside `critical_enter/exit` (0x6bd160/0x6bd180) | `dis 0x74d0c1-0x74d0e0`, `0x74d17c-0x74d1a5`, `0x74d276-0x74d286`. A bad MXCSR makes this `xrstor` fault in the kernel; for any other thread the same fault happens at its next switch-in |
| `0x28ed50` = bcopy(src, dst, len) | with a stack-frame overlap panic check on dst | `dis 0x28ed50-0x28ed7d`: `xchg rsi,rdi` after the checks. The private 512-byte copy lives on our stack as the SOURCE, which is not checked |

KNOWN gap: the live values of the four globals were never captured (E25: both capture `.pages` indexes mark them invalid); the table values above come from instructions only.

## 3. What the adapters do

`ps5_ki_fpugetregs(td)`
1. premise check (`ps5_ad_fpu_user_save`): `td != NULL` and `0xa505f0(td) == pcb+0x1c0` (the address Sony's getter fills and the core reads equals the address Sony's setter writes). Mismatch: one ring line, return 22, no Sony call.
2. Under `critical_enter`, if `gs:0x10 == td`, `!KERNFPU`, and `USERINIT`, sample the owner's real MXCSR with Sony's native `0xac11d0` environment helper (`fnstenv; stmxcsr; fldcw`, no blob FP/SIMD). Otherwise retain S's pre-get MXCSR. Call `0x74ce40(td)`; if its x87 init-component gap fill has overwritten S+0x18, put only the saved MXCSR word back into S. Return Sony's `0x20001` / `0x20002` unchanged. See `docs/ps5_p3/fpu_restore_ps5.md` for the syscall-signal failure and disassembly.

`ps5_ki_fpusetregs(td, addr, ext, extlen)`
1. refuse (22, one ring line, nothing called): `addr == NULL`; premise check fails; `cpu_mxcsr_mask == 0`.
2. if `ext != NULL`, Sony's own errno cases before any state changes (so a failing call changes nothing and calls nothing): XSAVE absent -> 45; `extlen < 0x40` -> 22; `extlen > cap-0x200` -> 22; `*(u64*)ext & ~xcr0` -> 22.
3. copy the 512 legacy bytes to a private stack buffer; `mxcsr &= cpu_mxcsr_mask` there (never in the caller's buffer: `proc_xstate.c` passes `in->data`, a `const` object). MXCSR is masked unconditionally (safe whatever XRSTOR does with it when xstate_bv is 0).
4. `0x74ce40(td)` to make the thread's image current (template + pcb fcw for a thread that never used the FPU, `xsave` of the live registers for the owner, gap fill): without it Sony's setter writes only legacy + xstate_bv + the bytes behind the header over whatever the (uninitialised) save area holds, and XRSTOR #GPs on a garbage header.
5. `return 0x74d0a0(td, private_copy, ext, extlen)`. `ext` and `extlen` are forwarded unchanged and unread beyond the pre-checks.

Stack: one 512-byte private image plus one 32-byte native environment. No sleeping (the Sony entries only `critical_enter`). Position independent, no libc (compiled with `-ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns`: only `lkl_printf` is undefined).

Precondition (as in FreeBSD ptrace, and E25 implication 2): when `td` is not the caller it must be stopped and not running on any CPU. cpu_switch saves the outgoing thread's FPU and clears the owner (`dis 0x24b424-0x24b469`), so a switched-out thread has no live state elsewhere; a thread that is running is not covered.

## 4. What must change in `core/` (reported, not edited)

`core/proc/proc_xstate.c:61-64` reads `src = FLDPTR(TD_PCB(td), VK->pcb_pcb_save)`; `ps5_tables.c:228` sets `pcb_pcb_save = 0x1c0`, which is the INLINE area itself, so the core would take the first 8 bytes of the FXSAVE image (FCW, FSW, ...) as a pointer and copy 832 bytes from there. Two ways out; either is a few lines and not needed by the adapters:

* **A, zero core code:** `abi->pcb_pcb_save = 0x148`. Proven above to be FreeBSD 11's `pcb_save` pointer, equal to S for every thread outside a `fpu_kern` section (pcb flag 4). Caveat: inside such a section the pointer addresses the kernel's buffer and the user image is in S; an endpoint stopped in the core's syscall vector is not in one unless something on that path calls `fpu_kern_enter`.
* **B, robust:** a kabi capability (e.g. `LKL_KABI_CAP_PCB_SAVE_INLINE`, `LKL_KABI_CAP_ALL` extended, kabi pins updated) and in `xstate_get`: `src = (cap & INLINE) ? (const u8 *)TD_PCB(td) + VK->pcb_pcb_save : FLDPTR(...)` with `pcb_pcb_save = 0x1c0`. Or a new optional kimport returning `ps5_ad_fpu_user_save(td)` (heavier: `LKL_KIMPORTS_VERSION` bump, as PLAN 4.2 foresaw).

Both: `xstate_get` ignores the `fpugetregs` result today (`(void)VI->fpugetregs(td)`); it must accept only `0x20001`/`0x20002` and fail (e.g. `-LKL_EIO`) on anything else, since a refused call (22) leaves the area stale. `probe()` (CPUID/XGETBV) should be cross-checked once at BOOT with `ps5_ad_fpu_info()`: `size <= save_capacity` (a larger copy would run past the kernel stack top) and `xcr0 == xfeatures`; `ps5_ad_fpu_info.xsave == 0` means 512-byte images.

Observation on `xstate_set` (lines 83-91), outside the adapters: for `size == 512` on an XSAVE machine the core passes an all-zero 64-byte header, i.e. `xstate_bv = 0`; XRSTOR then puts x87 and SSE state in the INIT state and ignores the legacy registers in the image it was given (only MXCSR is loaded). If the intent is to load the 512-byte image, the header must carry `xstate_bv = 3 & xcr0`. The adapter keeps Sony's semantics and does not change the header.

Integration into the shared files (Ps5Core): `ps5_tables.c`: include `ps5_ad_fpu.h`, call `ps5_ad_fpu_bind(b)` and `ps5_ad_fpu_install(imp)` before the refusal pass, add `ps5_ki_fpugetregs`/`ps5_ki_fpusetregs` to `is_adapter()`; `core.mk`: add `core/target/ps5/ps5_ad_fpu.c`; the `pcb_pcb_save` value/comment per above.

## 5. What stays refused, and what would lift it

| refusal (return 22, one ring line, no Sony call) | why | what a console run must observe to lift it |
|---|---|---|
| `td == NULL` | nothing to act on | n/a (caller bug) |
| `0xa505f0(td) != pcb+0x1c0` | the core and Sony would use different areas; both pcb constructors are proven to agree, other constructors are not | for an endpoint thread made by `fork1`/`thread_create`, read-only: `ps5_ad_fpu_user_save(td) != NULL` (ring silent) |
| `addr == NULL` (fpusetregs) | Sony would copy from NULL | n/a |
| `cpu_mxcsr_mask == 0` | masking with 0 would clear every exception mask; Sony's init never stores 0 | at BOOT: `ps5_ad_fpu_info()` shows 0xffbf (or the CPU's own nonzero MXCSR_MASK) and `xsave=1` |

Console questions (all read-only except Q4; none has been asked of a console):
1. Q1: the four globals: `[0x3805b80]` (expect 1), `[0x3805b88]` (expect 7 on this CPU; E25 only derives 0x340 bytes for it), `[0x39f5f04]` (nonzero), `[0x39f5f08]` (0x400): log `ps5_ad_fpu_info()` once at BOOT, and `CPUID(0xD,0).EBX <= capacity`.
2. Q2: on a stopped endpoint thread, `pcb+0x148 == pcb+0x1c0 == 0xa505f0(td)` (decides whether core option A is safe; option B does not depend on it).
3. Q3: whether the endpoint path ever runs with pcb flag 4 set (fpu_kern section).
4. Q4 (the only one that executes the adapters): on a stopped endpoint thread, `fpugetregs` -> copy -> `fpusetregs` with an MXCSR carrying reserved bits and with a zero header: expect 0, no panic, the next `fpugetregs` returning the masked MXCSR.
5. Q5: the template's `xstate_bv` (decides what a legacy-only `fpusetregs` with `ext == NULL` on a never-used thread loads; the core never passes NULL on an XSAVE machine).

## 6. Test (`python3 tests/ps5_ad_fpu_host.py`)

`tests/ps5_ad_fpu_host.c` runs the real adapter over Sony getter/setter/accessor, native MXCSR environment helper, and PCB models. Its 126 passing assertions include raw offset binding; owner/foreign/uninitialized/KERNFPU and MXCSR masking cases; a console-matching `xstate_bv=2` case where Sony gap-fills x87 bytes `0..0x9f` (overwriting MXCSR with the native `0x9fc0` template); and a complete delivered-signal/handler-clobber/rt_sigreturn round trip restoring MXCSR, XMM0 and x87.
Mutation check (`python3 tests/ps5_ad_fpu_host.py`): 38/38 adapter/header mutants killed, including disabling MXCSR repair, reading stale S instead of native owner registers, and binding the wrong native environment-helper address. Compile flags: `gcc -O1 -std=gnu11 -Wall -Wextra -Werror -DPS5_HOST_TEST=1 -DLKL_TARGET_PS5=1`.
Model assumptions that are not instruction-proven: MXCSR is checked by XRSTOR whenever x87/SSE/AVX is in the requested mask (the adapter's unconditional mask is safe either way); the template's header reserved bytes are zero (item 0x102 above); `xsave`'s header write is xstate_bv only.
