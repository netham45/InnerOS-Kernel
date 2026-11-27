# PS5 10.60 adapters, package `signal`: `tdsignal`, `kern_sigaction` (+ the `sv_sendsig` facts for core/vec)

Files: `core/target/ps5/ps5_ad_signal.{h,c}`, `tests/ps5_ad_signal_host.{c,py}`, this note.
Notation: every offset is a raw `kernel_1060.bin` offset (text-relative); `dis A-B` = `build/ps5core-work/kdis.py A B`; `Q26`/`Q27` = `~/ps5_kernel/research/E_fpu_sig.md`
(`## Q26` line 21, `## Q27` line 54); `RA` = `docs/PS5_RESEARCH_ANSWERS.md`; `W` = `ps5/iface/widening-results-2026-11-19.md`.
Nothing here has been executed on the console. Host-tested C against a model of the instruction-proven contracts; the model is only as good as the disassembly it quotes.

## 1. Result

| import | Sony entry | status | adapter |
|---|---|---|---|
| `tdsignal(td, sig)` | `0x5877a0(td, sig)` | **adapted** | `ps5_ki_tdsignal`: same call shape; refuses (one ring line, nothing called) a signal outside 1..128, a `td` without proc, and a proc lock word (`proc+0x148`) that does not name curthread as owner |
| `kern_sigaction(td, sig, act, oact, flags)` | `0x583680(td, uap)` = the sigaction SYSCALL body, **user pointers only** | **adapted through the scratch page** (plan 4.2 "sigaction") | `ps5_ki_kern_sigaction`: stages the 0x20-byte action in a core-supplied user-mapped page, builds the 0x18-byte `uap` in its frame, calls the body, copies the old action back |
| kern_sigaction with `flags != 0` | none | **refused** (ENOSYS) | KSA_FREEBSD4 / KSA_OSIGSET select layouts the Sony body does not have; the core always passes 0 |
| kern_sigaction without a scratch page | none | **refused** (ENOSYS) until the core calls `ps5_ad_signal_set_scratch` | |

Written fallback (re-implementing the inlined update under `proc+0x148` + `sigacts+0xcc0`) was **not** built: see section 5. The scratch route executes the kernel's own code
(range checks, EINVAL rules, ignore/SIGCHLD side effects, bitmaps), the fallback would copy about 0x200 bytes of it.

## 2. tdsignal

| fact | evidence |
|---|---|
| `0x5877a0(td, sig)`, returns void; zeroes a 0x70-byte stack `ksiginfo` (`bzero(&ksi, 0x70)` = `0x28e240`), `ksi_signo` (+0x10) = sig, `ksi_code` (+0x18) = `0x10006` (SI_KERNEL), calls `0x586af0([td+8], td, sig, &ksi)` | `dis 0x5877a0-0x5877f3` (`0x5877c5-0x5877f3`); Q26 row "Thread-specific simple signal" (line 29) |
| the producer rejects `sig-1 >= 0x80` (signals 1..128) by returning before touching anything | `dis 0x586b0b-0x586b1d` (`lea r12d,[rdx-1]; cmp r12d,0x80; jae`) |
| thread directed: with `td != NULL` the pending set is the thread's `td+0xa0` | `dis 0x586bc6-0x586bd2`; Q26 line 32 |
| the caller must hold the process lock: the producer edits sigqueue/pending state with no lock of its own; every target caller (`0x4316a1`, `0x514218`, `0x557fed`) holds `proc+0x148` | Q26 line 29; RA 106-107 |
| the lock word is `proc + 0x148` (`p_mtx` 0x130 + `mtx_lock` 0x18), taken with `0x4eec40(word, 0, 0, 0)` | `dis 0x58374c-0x58375a` (`lea rdi,[r15+0x148]; call 0x4eec40`), `dis 0x586408-0x586419`; kabi `proc_p_mtx` 304, `mtx_mtx_lock` 24 (`core/target/ps5/ps5_bound_table.h:134,145`), `vec_proc_lock()` `core/vec/vec_internal.h:164` |
| lock word = owner pointer | flags in the low 3 bits (`and rax,~7; cmp rax,curthread` = "owned by me, recurse"), unowned == 4, fast unlock requires word == curthread | `dis 0x4eed92-0x4eed9e`, `dis 0x4eec6d-0x4eec7b` (CAS 4 -> td), `dis 0x4ef213-0x4ef223` (unlock CAS curthread -> 4), `0x4ef24b` (recursed bit 1 cleared) |
| `td_proc` = `td+8` | `0x5877ef`, `ps5_abi.h PS5_TD_PROC` |
| thread signal mask is `td+0x3b0` (4 x u32) | `dis 0x58683d-0x586859`, `0x585838-0x58585b`; kabi `thread_td_sigmask` 944 |

Adapter behaviour (`ps5_ki_tdsignal`): refuse (ring line, at most 16 lines per kind, no call) when `td == NULL`, `sig < 1 || sig > 128`, `[td+8] == NULL`, or
`([proc+0x148] & ~7) != curthread` (`%gs:0`); otherwise call `0x5877a0(td, sig)`. The two core callers hold the lock (`core/vec/vec_dispatch.c:315-320`, `core/proc/proc_core.c:1233-1236`); the adapter turns
a caller that does not into a logged no-op instead of a racing queue edit. Not checked (callers' business, as in FreeBSD): `P_WEXIT`, thread liveness. `tdksignal` `0x587820`
and `pksignal` `0x585dd0` (`dis 0x587820-0x587831`, `0x585dd0-0x585ddc`) are not imports of the core and are not bound.

Mask semantics the core relies on stay true: the signal is queued on `td+0xa0` and is delivered by `postsig` (`0x5855c0`) through `sv_sendsig`.

## 3. kern_sigaction through the scratch page

### 3.1 What the Sony body is (all `dis 0x583680-0x583b72`)

| fact | evidence |
|---|---|
| `0x583680(rdi = td, rsi = uap)`; reads `sig = (u32)[uap+0]`, `act = [uap+8]`, `oact = [uap+0x10]` and uses `uap` again at the end (`mov rbx,[rbx+0x10]`): the record must stay valid for the whole call (adapter frame) | `0x5836b4-0x5836bc`, `0x5836f8`, `0x583b28` |
| `act != NULL`: `copyin(act, &local, 0x20)` (`0x28e4d0(user, kernel, len)`); error -> returned | `0x5836df-0x5836f2` |
| signal check: `sig-1 > 0x7f` -> EINVAL (22), both with and without `act` (without: `sig-1 >= 0x80`) | `0x583700-0x583707`, `0x583728-0x583732` |
| with `act` and handler >= 2: `flags > 0x7f` -> EINVAL | `0x58370d-0x583718` |
| SIGKILL (9) / SIGSTOP (17) with a nonzero handler -> EINVAL, no copyout | `0x583873-0x583892` (`r14b = 1` skips the copyout at `0x583b23`) |
| action layout 0x20 bytes: handler +0 (8), flags +8 (u32), mask +0xc (16 bytes); kabi `sizeof_sigaction` 32, `sigaction_sa_handler` 0, `sa_flags` 8, `sa_mask` 12 | `0x58370d` (`[rbp-0x50]`), `0x58370d-0x583714` (`[rbp-0x48]`), `0x5838a3-0x5838b5` (mask from `[rbp-0x44]`/`[rbp-0x3c]`); bound table lines 154-156, 245 |
| mask scrub: `and edx,0xfffefeff` clears SIGKILL (bit 8) and SIGSTOP (bit 16) in the first mask word | `0x5838bd`, `0x5838d0` |
| it locks `proc+0x148` (`call 0x4eec40`) then `[proc+0xa8]+0xcc0`, unlocks both before the copyout: the contract is that the caller holds NEITHER (an owned lock would be taken again as a recursion, `0x4eed92-0x4eeda8`; whether that is harmless here is not proven, so the test model treats it as a violation) | `0x58374c-0x58375a`, `0x583766-0x58377e`, `0x583aff-0x583b11` |
| writes sigacts: handler `sigacts+8*(sig-1)`, mask `+0x400+0x10*(sig-1)`, flag bitmaps `+0xc00` ONSTACK, `+0xc10` !RESTART, `+0xc20` RESETHAND, `+0xc30` NODEFER (flags 0x10), `+0xc40` SIGINFO | `0x5838e4`, `0x5838b5-0x5838d0`, `0x5838f9-0x5839e7` |
| old action: built in a zeroed 0x20-byte local (`bzero(rbp-0x70, 0x20)` at `0x5836af`), copied out `copyout(&old, oact, 0x20)` (`0x28e420(kernel, user, len)`) only when `oact != NULL` and no EINVAL | `0x58369e-0x5836af`, `0x583b16-0x583b54` |
| returns `eax` = errno (0, EINVAL 22, or the copyin/copyout error) | `0x583b20`, `0x583b56-0x583b59` |

### 3.2 What copyin / copyout require of the user address (`dis 0x28e4d0-0x28e5ae`, `dis 0x28e420-0x28e4b0`)

| fact | evidence |
|---|---|
| `uaddr + len` must not wrap and must be `<= 0x800000000000` | `0x28e519-0x28e52b` (copyin), `0x28e440-0x28e455` (copyout) |
| refused with EFAULT (14) when the byte `[curproc + 0x589]` is nonzero (`curproc = [gs:0 + 8]`): the "PS5-only process gate byte" (`core/target/ps5/ps5_tables.c` reviewed_raw `copyin`) | `0x28e52d-0x28e541`, `0x28e457-0x28e46b` |
| the copy runs through the CURRENT thread's address space (`rep movs` under `stac`, fault recovery via `pcb+0x108`) | `0x28e55c-0x28e592` |
| a warning helper `0xc16230(curthread, str, 0)` runs first (td_locks `[td+0x10a]` > 0 or interrupt nesting `[td+0x138]` != 0: prints, never panics) | `dis 0xc16230-0xc162c7`; `0x4eec66` (`inc word [td+0x10a]` in mtx_lock) |

Consequences, all implemented: the scratch must be mapped **in the calling thread's vmspace** (not td's); it must be resident (a fault inside copyin with the process mutex path in play is
avoided by wiring); its user address must lie below `0x800000000000`; the `act` and `oact` areas must be inside the page.

### 3.3 Scratch contract (`struct ps5_sig_scratch`, header) and adapter behaviour

`map(ctx, &kva, &uva)`: one 16 KiB, read/write, resident+wired page in the calling thread's vmspace; `kva` the adapter's writable alias of the first byte; `uva` the user address of the same byte.
Adapter geometry gate (any miss: `unmap`, refuse, call nothing): `kva != 0`, `uva != 0`, same offset in the 16 KiB page, offset 8-aligned, offset + 0x40 inside the page, `uva + 0x40 <= 0x800000000000` without wrap.
Layout used: action in at +0 (0x20 bytes), old action out at +0x20 (0x20 bytes); the rest is never touched.

`ps5_ki_kern_sigaction(td, sig, act, oact, flags)`:
1. `td == NULL` or `flags != 0` -> ENOSYS, nothing called (one ring line, 16 per kind).
2. `act == NULL && oact == NULL` -> `0x583680(td, {sig, 0, 0})` with no page (the body then touches no user memory and validates the signal only).
3. no scratch supplied -> ENOSYS. `map` fails -> its errno is returned unchanged, nothing called.
4. geometry gate; copy `*act` (32 bytes) to `kva+0`; `uap = {sig, 0, uva+0 (or 0), uva+0x20 (or 0)}`; call the body; on result 0 and `oact != NULL` copy `kva+0x20` to `*oact` (32 bytes);
   `unmap` always; return the body's errno (EINVAL cases and EFAULT pass through; `oact` is not written on error: the Sony body does not copy out either).
The `u64 act[8]` the core passes (`core/proc/proc_start.c:61-75`: handler `proc_sig_dummy` >= 2, flags `SA_NODEFER` 0x10 <= 0x7f, mask 0) satisfies every body check; 124 calls (sig 1..126 minus 9, 17).

### 3.4 What the core must provide / change (integration, nothing was edited outside the package)

* `ps5_tables.c`: after the table fill, call `ps5_ad_signal_bind(b, NULL)` and `ps5_ad_signal_install(imp)` (both `tdsignal` and `kern_sigaction` are refused today: the survey verdict of `tdsignal` is `present_different`,
  `kern_sigaction` is `unproven`, `ps5/iface/ps5_bindings.json` records 49 and 108). Before the first `kern_sigaction` the core calls `ps5_ad_signal_set_scratch(&ops)`.
* The scratch page. `catch_all_signals` runs on the endpoint thread itself, in its own fresh vmspace, before `proc_publish` attaches the Linux mm (`proc_start.c:172-180`, `start_body` runs on `td == curthread`), so
  "the calling thread's vmspace" is the endpoint's. The Linux range is `[0x1000, 0x7ffffffff000)` (a PROT_NONE placeholder entry, `proc_new_vmspace`) and only **4 KiB** of user VA remain above it
  (`[0x7ffffffff000, 0x800000000000)`), less than the 16 KiB the Sony pmap works in. The page therefore has to be a 16 KiB mapping that either replaces part of the placeholder
  for the duration of `catch_all_signals` (nothing of Linux is attached yet) and is removed/re-placeholdered afterwards, or sits above the placeholder if the core shrinks it. `unmap` may keep the mapping for the whole
  loop (header comment). This is Ps5Mem/core-mm work: the map callback needs the user-pmap entries (`ps5_mm_adapt`), `vm_map_insert`/`vm_map_remove` (16 KiB granularity, see the `wait` package) and a wired page.
* Concurrency: one call at a time per scratch page (the core serialises; the endpoint start has one thread per vmspace).
* The calling thread must not hold the proc lock or sigacts lock (the body takes them) and must be allowed to take a sleepable mutex.

## 4. sv_sendsig, ksiginfo and trap facts for `lkl_sv_sendsig` on 10.60 (core/vec/vec_sig.c, vec_build.c)

Proven statically unless marked; console-proven items cite W.

1. **Slot and CFI.** `sv_sendsig` is `[sysentvec + 0x30]` read through `p_sysent = [proc + 0xa00]` (`0x5857a2-0x5857ad`, `0x5867b7-0x5867be`; kabi `sysentvec_sv_sendsig` 48). Both call sites range-check the pointer
   before `call r12/r8`: `(ptr - 0x2ae950) ror 3 <= 0x40` (`lea rax,[rip-0x2d6e68]` at `0x5857b1`, `[rip-0x2d7e79]` at `0x5867c2`; results `0x2ae950`), i.e. the slot must hold an **8-aligned address inside the 0x41-entry CFI table
   `[0x2ae950, 0x2aeb58)`** (stock value: thunk `0x2aea50`, RA 394-412). A miss goes to `0x585986` / `0x586aab` -> `0x48e100` (logs and `ud2` at `0x48e181`, W line 41; Ps5Loader's census of the same table). `vec_build.c:49` stores `&lkl_sv_sendsig` (blob text, outside the table): on the PS5 the
   slot must instead hold a thunk the loader routes to the blob (free, unreferenced thunks of this table: `0x2aea38 0x2aea78 0x2aea80 0x2aeaa8 0x2aeac8 0x2aead0 0x2aead8`, `0x2ae988` is the one Ps5Loader's fixtures use;
   `ps5/iface/cfi_thunk_census.json:1358-1400`, `ps5/iface/runtime/cfi_route.h:34-40`; the routed handler receives the unchanged `rdi, rsi, rdx`). `lkl_sv_sendsig` itself needs no change, the vector clone needs the routed address and the loader needs an op for it.
2. **Argument and lock contract equals FreeBSD 11** (`vec_sig.c:3-9`): `sendsig(catcher, ksi, mask)`, returns void, called with `proc+0x148` AND `sigacts+0xcc0` held.
   * `trapsignal` `0x586390(td, ksi)`: takes `proc+0x148` (`0x586419` or `0x58655c`) then `sigacts+0xcc0` (`0x58642c-0x586436` / `0x58656f`); the call at `0x5867f0` is `rdi = sigacts->handler[sig-1]` (`[r13+r15*8]`), `rsi = ksi` (the argument), `rdx = &td->td_sigmask` (`td+0x3b0`, `r12`); after it
     the kernel ORs the action's mask (+0x400+0x10*(sig-1)) and, unless NODEFER (+0xc30), the signal into `td+0x3b0..0x3bf`, handles RESETHAND (+0xc20), unlocks sigacts then the proc lock (`dis 0x5867f3-0x586947`, `0x5869b2`).
   * `postsig` `0x5855c0(sig)`: `rdi = handler`, `rsi = &ksi` (stack copy, dequeued from `td+0xa0` then `proc+0x1b8`), `rdx = &returnmask` (stack copy of `td+0x3b0..`, or of `td+0x254` when `td_pflags & 1`) (`0x5857cc-0x5857da`); both callers hold `proc+0x148` and
     `sigacts+0xcc0` (`dis 0x511b92-0x511bde`: `mtx_lock(0x148)`, `mtx_lock(0xcc0)`, loop `cursig 0x582f10` / `postsig 0x5855c0`; second caller `0x585522` likewise). The unlock order ps-then-proc and retake order proc-then-ps in `lkl_sv_sendsig` is the one the epilogues expect.
   * Because `catcher` and `mask` are unused by the core, only the three ksi fields below and `TD_FRAME` matter.
3. **ksiginfo layout (0x70 bytes)**: `ksi_signo` +0x10, `ksi_code` +0x18, `ksi_addr` +0x28, `ksi_trapno` +0x38 (56), `ksi_flags` +0x60 (KSI_TRAP = 1). Proof: the trap code builds it at `0x42c177-0x42c1b1`
   (`bzero 0x70`, `or byte [rbp-0x40],1`, signo `[rbp-0x90]`, code `[rbp-0x88]`, trapno `[rbp-0x68] = r15d = [frame+0x78]` (`0x42bc08`), addr `[rbp-0x78]`); these equal the kabi values (`ps5_bound_table.h:127-130`).
   Console (W line 50, 56-59): `ksi_addr`, `ksi_code`, `ksi_signo` PASS on a real #PF through a routed `sv_sendsig`; `ksi_trapno` read **12 (T_PAGEFLT) for SIGSEGV** in the kernel (the failing check compared the user-side
   `mc_trapno` oracle, `0xffe9` low bits, so the kernel field is right: the core reads the kernel ksi, not mcontext). `lkl_sv_sendsig` reads exactly these four offsets from the VK table: unchanged.
4. **The kick route works with `tdsignal`**: `tdsignal(td, LKL_KICK_SIG = 126)` queues SI_KERNEL (`code 0x10006`), signal 126 is valid (<= 128), so `postsig` reaches `sendsig` with `signo == 126` and `code 0x10006` (`is_hardware` excludes it, `vec_sig.c:73`). It reaches
   `sendsig` only while the FreeBSD mask `td+0x3b0` does not block 126 and `sigacts` marks it caught: the registration of `catch_all_signals` (handler >= 2, NODEFER, empty mask, `+0xc60` caught bit set by `0x583a8c-0x583ae7`) provides that; **keep `td+0x3b0..0x3bf` zero while user code runs**
   (`proc_start.c:188-190` does): a blocked synchronous trap signal does not reach `sendsig` in `trapsignal` (`0x586615-0x586628` then `0x58662e-0x586680`, re-queued instead) exactly as in FreeBSD.
5. **Trap signals reach `sendsig` through `trapsignal`** (`0x42c32d`, `trap()` `0x42bbc0`): ksi is built once at `0x42c177` for every user trap except #PF-with-handled-fault; #GP (trapno 9) -> SIGBUS code 3 after `0xb24a00(td, frame)` returned < 0 (`0x42bfbc-0x42bff2`),
   #UD (trapno 1) SIGILL code 5, #DE (18) SIGFPE code 2 (`0x42c0fc-0x42c112`), SIGTRAP for #BP; `sv_transtrap` (`[vec+0x20]`, NULL in the stock vector) is skipped when NULL (`0x42c145-0x42c14c`) and is CFI-checked against a 5-entry table when set
   (`0x42c14e-0x42c163`): **`vec_build` must leave `+0x20` NULL**. The core's trapno constants match the frame numbers (PAGEFLT 12, PROTFLT 9, BPTFLT 3, RA Q27 table). #GP is passed through `0xb24a00` first: a nonnegative result swallows it (no signal); what `0xb24a00` does is not analysed here (E27, plan 6.2).
   Instruction-level path from trap to `sendsig` exists for non-#PF traps; **console observation of a delivered #GP/#UD/#BP/#DE through our sendsig is still missing (E27)**.
6. **trapsignal sx lock (inference).** `0x5863af` tests the global word `0x3246f80` (a pid: compared with `[proc+0xbc]`, `0x5863ed-0x5863f8`). When it is nonzero `trapsignal` takes `sx_xlock(0x3225d30)` (`0x5863db-0x5863e8`),
   looks the process up with `0x5624b0` and releases the sx only at its tail (`0x586a0d-0x586a26`), after the `sendsig` call at `0x5867f0`: `lkl_sv_sendsig` would then run (and may sleep for Linux page faults) with an exclusive sx held; a second fault of another process
   would block on it. The image bytes at both addresses are zero (bss), the runtime value is not known. [INFERENCE from control flow]
7. **Mask pointer / frame**: `TD_FRAME(td)` = `[td+0x460]` (`0x42bced`, Q27), `tf_err` `0xe0`, `tf_trapno` `0x78`, `tf_addr` `0x80` (bound table 178, 199-226); not part of this package.

## 5. Why the scratch page and not the written fallback

The plan (4.2) allows re-implementing the inlined update. Everything it needs is in the listing above (`0x583738-0x583b16`), and a transcription for the one request the core makes (handler >= 2, flags 0x10, empty mask, `oact` NULL) would be, under
`mtx_lock(proc+0x148)` then `mtx_lock([proc+0xa8]+0xcc0)`: `handler[sig-1] = h; mask[sig-1] = 0` (`+0x400+0x10*(sig-1)`, 16 bytes cleared, mask word 0 scrubbed of bits 8/16); `+0xc40 &= ~bit` (no SIGINFO); `+0xc10 |= bit` (no SA_RESTART);
`+0xc00 &= ~bit`, `+0xc20 &= ~bit`, `+0xc30 |= bit` (NODEFER); `+0xc50 &= ~bit` (not ignored), `+0xc60 |= bit` (caught) for handler >= 2 (`0x583a8c-0x583ae7`); SIGCHLD (20) additionally rewrites `sigacts+0xca0` flag bits (`0x5839ec-0x583a3d`).
It would hard-code 128-signal bitmap geometry and the SIGCHLD flag word in blob code and be unable to share the kernel's ignore handling (`0x582e10`, `0x583a5e-0x583a6c`, pending-signal deletion). The scratch route reuses the kernel's code, so a firmware difference in any
of those is not ours to get wrong, at the price of one core-owned mapping. If review rejects the page, the transcription above is the fallback; it is **not implemented** (no evidence for the 0xca0 word semantics beyond the listing, nothing on the console).

## 6. Console questions (what would lift the remaining uncertainty)

| # | question | lifts |
|---|---|---|
| S1 | With the scratch page mapped in an endpoint thread's vmspace, does `0x583680` return 0 and round-trip an action (set handler 0x...; read it back with `oact`)? Any EFAULT (14) means the `[proc+0x589]` gate byte (`0x28e52d-0x28e541`) is set for the endpoint process or the mapping is not resident. Log `[curproc+0x589]` once in the same run. | the whole `kern_sigaction` adapter (statically complete, never executed) |
| S2 | `tdsignal(td, 126)` under `proc+0x148` on an owned endpoint thread: is signal 126 pending in the thread set (`td+0xa0`, bit 125) and does the next AST reach the routed `sv_sendsig` with `ksi_signo` 126, `ksi_code` 0x10006? (`helpers.owned_thread_signal_delivery`, RA 430-436, is still unproven.) | tdsignal + kick route |
| S3 | Value of the word at `TEXT+0x3246f80` (read-only, same class as the `0x3395140` dmem read the stage already does). Nonzero means `trapsignal` runs `sendsig` under an exclusive sx (section 4.6). | the sx inference |
| S4 | E27: ud2 / int3 / `idiv` by zero / `int $0x80` executed by a test process on the stock vector: caught signal, `si_code`, `mc_trapno`, and the result of `0xb24a00` for #GP (plan 6.2). | trap -> sendsig for non-#PF |
| S5 | A user-visible check that a sigaction `flags` value above 0x7f with a handler returns EINVAL (the body's rule, `0x583714-0x583718`); the core never sends one. | only matters if a caller passes flags beyond 0x7f |

## 7. Test

`python3 tests/ps5_ad_signal_host.py` (host `gcc -O1 -std=gnu11 -Wall -Wextra -Werror -DPS5_HOST_TEST=1 -DLKL_TARGET_PS5=1`, include dirs `core/include core/entry core/host core/target/ps5 kernel/arch/lkl/include`; `--no-mutants` skips the mutation pass).
It runs `tests/ps5_ad_signal_host.c` over a model that enforces the section 2/3 contracts and counts violations (kernel pointer or unmapped page handed to the "user" ABI, proc lock owned on body entry, tdsignal without the lock or with a bad signal, double map, unmap without map),
then builds 31 mutants of the adapter (one deliberate break each: flags/geometry/limit/alignment checks removed, unmap forgotten, old slot swapped, kernel pointers in the uap, wrong signal, oact copied on error, lock check removed or weakened, wrong raw offsets, wrong lock offset, tdsignal not installed, ...) and requires every one to fail.
Result when written: 452 checks, 0 failures, 0 violations; 31/31 mutants killed (26 by behaviour, 5 by the test's literal pins of the evidence constants). Also compiled with the production flags of `core/build/core.mk` (`-ffreestanding -fPIC -mno-sse ...`, `-Werror`): clean, only external symbol `lkl_printf`.
