# PS5 10.60 binding of `ldt_set` (package ldt, owner Ia32Exec2)

Files: `core/target/ps5/ps5_ad_ldt.{h,c}`, `tests/ps5_ad_ldt_host.{c,py}`.  Status: **written and host-tested against a model transcribed from the disassembly; never run on a console.**  Integration patch for the shared files:
`artifacts/ps5core/i386-integration.patch` (not applied; Ps5Core's call, for the i386 milestone).  Evidence classes **[D]** disassembly (`python3 build/ps5core-work/kdis.py A B`, raw image offsets), **[I]** inferred.
Prior research: `~/ps5_kernel/research/F_wine32.md` Q28-Q30 (`docs/PS5_RESEARCH_ANSWERS.md` section 7); this adapter is the "checked allocate/lock/store adapter" `ps5_bindings.json` says is missing for `kimports.ldt_set`.

## 1. What exists in 10.60

| object | raw | fact |
|---|---|---|
| `user_ldt_alloc(proc, force)` | `0x4b9390` | **dt_lock held on entry and on return** (it unlocks around the allocation, `0x4b93ce`, relocks `0x4b943f`); allocates `max_ldt_segment*8` bytes + a `proc_ldt {base; refcnt}`, publishes `proc+0xb48`, builds the 16-byte LDT system descriptor at `proc+0xb50` (type `0x82`, limit `max*8-1`); when `proc == curproc` it installs it on THIS CPU: critical section, copy to `gs:[0x7c8]`, `mov ax,0x58; lldt ax` (`0x4b9501-0x4b9533`). `force == 0` with an LDT present returns it (`0x4b9541`). [D] |
| `amd64_set_ldt_data` | `0x4b9620` `(td, start, num, kernel descs)` | `dst = [[td+8]+0xb48]->base + start*8`, `bcopy(descs, dst, num*8)`, returns 0.  No lock, no checks. [D] |
| `dt_lock` | data `0x3a1c2f0` | sleep mutex; `0x4eec40(&dt_lock, 0, 0, 0)` / `0x4ef1d0` (the shared `mtx_lock_flags_` / `mtx_unlock_flags_`). [D] |
| `max_ldt_segment` | data `0x1aa2018` | `int`, 1024 in the image, clamped 1..8192, read-only sysctl; read live. [D] |
| `amd64_set_ldt` (the validating front end) | none | sysarch refuses the LDT operations (R:F); the native loader thunk's `amd64_set_ldt` does not exist here. |

## 2. What the adapter does (`ps5_ki_ldt_set(td, start, num, descs)`)

FreeBSD's `amd64_set_ldt` for an explicit range (vendored `sys/amd64/amd64/sys_machdep.c`), on top of the two raw functions:

1. refuse `td == NULL`, `descs == NULL`, `num == 0`, `start >= max`, `num > max - start` (overflow-safe): EINVAL.
2. validate every descriptor before anything is stored: `sd_type` (bits 40-44) 0 = system null (accepted, its present bit is cleared **before** the DPL check, as FreeBSD edits its copy), 1..15 = every other system type EACCES, 28..31 (conforming code) must be present (EACCES), and a *present* descriptor must be DPL 3 (EACCES).  A refused batch stores nothing.
3. `pcb_flags |= PCB_FULL_IRET` (`amd64_set_ldt` does it first; the import contract says so).
4. `dt_lock`; `user_ldt_alloc(proc, 0)`; NULL = unlock, ENOMEM; the descriptors are stored in 64-entry chunks through a private 512-byte copy (the system-null fix-up edits the copy, never the caller's array), all under the lock; unlock.

`ps5_ad_ldt_install` installs `ps5_ki_ldt_set` unconditionally.  It never reads Sony kernel text (a conservative choice, not a requirement: kernel text can be read: ps5/KNOWN_FACTS.md 58; the earlier claim that PS5 text pages are execute-only was an untested inference) and the loader has validated the firmware identity.  The old gate (both raw entries must start with `55 48 89 e5 41 57 41 56` / `55 48 89 e5 48 8b 47 08`, else `ldt_set` stays NULL) survives only behind the host-test define `PS5_LDT_VERIFY_PROLOGUE=1` (default 0); `tests/ps5_ad_ldt_host.py` still checks those bytes against `kernel_1060.bin` offline.
May sleep (M_WAITOK allocation, sleep mutex): the import's contract (called inside the task's entry with the CPU lease held, on the task's own thread) is the same on every tier.

## 3. Known limit (not fixed here)

FreeBSD's allocator ends in `smp_rendezvous(set_user_ldt_rv)`, so every CPU running a thread of the process loads the new LDTR at once.  Sony's allocator does not ([D] Q28: installs on the current CPU only): another CPU running a thread of the same process picks the LDT up at its next switch-in
(the context-switch path reloads LDTR when `proc+0xb48 != 0`, `0x24b4af`).  Entries written into an EXISTING LDT need nothing (the CPU reads the table on every selector load; only LDTR's base/limit are cached).  Consequence: only the FIRST LDT allocation of a multi-threaded process can leave a
sibling thread, already running on another CPU, without an LDT until it is next scheduled.  ELF32 processes allocate at their first publication (before they have siblings); a 64-bit Wine process allocates in the first thread that calls `modify_ldt`, normally the initial one.  A synchronous fix needs `smp_rendezvous` (raw `0xaffa60`,
which CFI-checks its function arguments against the table at `0x2b8120`, so the action needs a routed thunk: a new `ps5_cfi_route` id) - see `docs/ps5_p3/i386.md`.

## 4. Test (`python3 tests/ps5_ad_ldt_host.py`)

`tests/ps5_ad_ldt_host.c` runs the real adapter over a model of the allocator (entered and left with dt_lock held, drops it around the allocation, injectable failure), the store, the mutex, and a fake `td` / `proc` / `pcb`: stored values for valid/null/system-null entries, neighbours untouched, PCB_FULL_IRET, every system type,
DPL 0/1/2, conforming-not-present, a refused batch storing nothing, all range edges (0, max, max-1+2, overflowing start/num, a smaller live max), a 200-entry set in exactly 4 raw calls with system-nulls on the chunk boundary, lock balance on every path, ENOMEM with the lock released, bind offsets, the install in the production build (text mapped PROT_NONE: no read) and the gate on every prologue byte in the `PS5_LDT_VERIFY_PROLOGUE=1` build.
The driver adds the blob-flags compile (no undefined symbols), the doc offsets, 26 instruction facts + 2 data words from the image (when `~/ps5_kernel/kernel_1060.bin` and capstone are present), 5 image-byte flips, and 35 adapter/header mutants that must each fail.
