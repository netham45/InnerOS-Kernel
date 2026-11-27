# PS5 10.60 binding of `update_gdt_fsbase` / `update_gdt_gsbase` (package gdt, owner Ia32Exec2)

Files: `core/target/ps5/ps5_ad_gdt.{h,c}`, `tests/ps5_ad_gdt_host.{c,py}`.  Status: **written and host-tested against a model transcribed from the disassembly; never run on a console.**  Integration patch for the shared
files (`ps5_tables.c`, `core.mk`, `tests/ps5_ad_host.py`): `artifacts/ps5core/i386-integration.patch` (not applied; Ps5Core's call, for the i386 milestone).
Notation: `dis A-B` = `python3 build/ps5core-work/kdis.py A B` on `~/ps5_kernel/kernel_1060.bin` (raw image offsets, text-relative).  Evidence classes: **[D]** disassembly, **[I]** inferred.

## 1. Result

| import | Sony entry | status |
|---|---|---|
| `update_gdt_fsbase(td, u32 base)` | `0x4b8cf0` | adapted: NULL `td` refused, installed unconditionally (no Sony text read) |
| `update_gdt_gsbase(td, u32 base)` | `0x4b8c80` | same |

The survey has no record of either (`ps5_bindings.json`: status unproven, no address), so both slots were NULL and an i386 guest's TLS base reported unavailable.  Both functions exist in the 10.60 image and are FreeBSD 11.4's `sys_machdep.c`
helpers instruction for instruction in shape.  This binding closes only that gap: i386 guests also need `ldt_set` (modify_ldt, the TLS stand-ins), which is not mapped.

## 2. Evidence

`dis 0x4b8cf0-0x4b8d57` (fsbase; gsbase `0x4b8c80-0x4b8ce7` is the same code with the other descriptor): [D]

```
4b8cf0  mov rax, gs:[0] ; cmp rax, rdi ; je 4b8cff ; ret              td != curthread: nothing
4b8cff  push rbp; mov rbp,rsp; push rbx; push rax
4b8d05  mov rax,[rdi+0x3f8] ; or dword [rax+0x100], 1                  td_pcb->pcb_flags |= PCB_FULL_IRET
4b8d13  mov ebx, esi ; call 0x6bd160                                   critical_enter (0x6bd160: inc dword [curthread+0x47c])
4b8d1a  mov rax, gs:[0x7b8]                                             the per-CPU GDT descriptor of GUFS32 (gsbase: gs:[0x7c0], GUGS32)
4b8d23  rdx = [rax] & 0x00ffff000000ffff                               keep limit, access, flags, limit-high
        rcx = (ebx & 0xffffff) << 16 ; rbx = (ebx >> 24) << 56         base[23:0] -> bits 16..39, base[31:24] -> bits 56..63
        [rax] = rbx | rdx | rcx
4b8d4c  add rsp,8; pop rbx; pop rbp; jmp 0x6bd180                      critical_exit (tail call)
```

Cross-evidence that `gs:0x7b8` / `gs:0x7c0` are the GUFS32 / GUGS32 slots and that `pcb_fsbase`/`pcb_gsbase` are the values they hold: `cpu_switch` (`0x24b4c7-0x24b4fe`) writes the same two descriptors from `pcb+0x40` / `pcb+0x48` with the same
byte-wise encoding, and the user return loads `fs = 0x13` / `gs = 0x1b` (docs/ps5_p3/return_path.md section 2.2).  Only `td == curthread` acts: FreeBSD's function has the same early return.

## 3. What the adapter does

* `ps5_ki_update_gdt_fsbase/gsbase(td, base)`: a NULL `td` is refused (counted, no call); otherwise the raw entry is called with `(td, base)`.  The raw entry sleeps never (a critical section only) and is the contract of the import (`lkl_kimports.h`).
* `ps5_ad_gdt_install(imp)`: installs both adapters unconditionally.  It never reads Sony kernel text (a conservative choice, not a requirement: kernel text can be read: ps5/KNOWN_FACTS.md 58; the earlier claim that PS5 text pages are execute-only was an untested inference) and the loader has already validated the firmware identity before any adapter is bound.  The old install gate (the first 14 bytes of each raw entry must be `65 48 8b 04 25 00 00 00 00 48 39 f8 74 01`, `mov rax,gs:[0]; cmp rax,rdi; je +1`, else the slot stays NULL and `stats.prologue_mismatch` says which) survives only behind the host-test define `PS5_GDT_VERIFY_PROLOGUE=1` (default 0); the image check of `tests/ps5_ad_gdt_host.py` still compares those 14 bytes of both entries against `kernel_1060.bin` offline.

## 4. Test (`python3 tests/ps5_ad_gdt_host.py`)

`tests/ps5_ad_gdt_host.c`: a model of the two Sony entries (the descriptor arithmetic of `0x4b8d23-0x4b8d49`, the pcb flag, the critical section) over 2000 random bases: each call changes exactly its own descriptor to the FreeBSD encoding and sets PCB_FULL_IRET; a non-current
thread changes nothing; NULL is refused without a call; critical-section depth balanced; `bind` = text + `0x4b8cf0` / `0x4b8c80`; `install`: in the production build (no define; the text block is mapped PROT_NONE, so any read of it faults) both slots are set; in the `PS5_GDT_VERIFY_PROLOGUE=1` build it gates on every one of the 14 prologue bytes.  The driver adds the blob-flags compile, the doc offsets, the image facts (every instruction above,
both functions, `critical_enter/exit`, the `cpu_switch` descriptor writers) and the mutants of the adapter/header (including the production build's) that must each fail.
