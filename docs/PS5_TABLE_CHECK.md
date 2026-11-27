# PS5 P0 table check (offline)

Plan section 6, step **P0**: the PS5 loader passes **raw kernel addresses** (`struct lkl_kimports`) and **structure offsets /
sizes / constants** (`struct lkl_kabi`) taken from the user's kernel dump. Nothing runs on a console. This checker validates
the table you extract against the *current* contract headers before any PS5 step:

```
python3 tools/ps5-table-check.py my-ps5-table.json            # human report
python3 tools/ps5-table-check.py my-ps5-table.json --json     # machine-readable
python3 tools/ps5-table-check.py my-ps5-table.json --strict   # warnings fail too
```

Exit status: `0` no errors, `1` errors (or warnings with `--strict`), `2` unreadable input. The headers are parsed, not
copied: `core/include/lkl_kimports.h` (`LKL_KIMPORTS_VERSION`, `LKL_KIMPORTS_REQUIRED`/`_OPTIONAL`) and
`core/include/lkl_kabi.h` (`LKL_KABI_VERSION`, `LKL_KABI_OFFSETS`, `_OPTIONAL_OFFSETS`, `_SIZES`, `_CONSTS`). A contract change
shows up as new gaps in your table; no checker edit is needed. Use `--headers DIR` to check against another header snapshot
(a published bundle's `core/include`).

## Input format

One JSON object. Numbers may be JSON integers or strings (`"0xffffffff82345678"`, `"512"`).

```json
{
  "target": "ps5",
  "kimports_version": 4,
  "kabi_version": 10,
  "kernel_range": ["0xffffffff80000000", "0xffffffffffffffff"],
  "kimports": { "copyin": "0xffffffff82111111", "malloc": "0x...", "...": "..." },
  "kabi": {
    "offsets": { "proc.p_vmspace": 512, "proc.p_sysent": 2560, "thread.td_proc": 8, "...": 0 },
    "sizes":   { "sysentvec": 1232, "trapframe": 192, "...": 0 },
    "consts":  { "T_PAGEFLT": 12, "PCATCH": 256, "...": 0 }
  }
}
```

| key | meaning |
|---|---|
| `target` | `"ps5"` (default) enables the known-PS5 value checks; `"native"` is for a table dumped from a stock FreeBSD kernel. |
| `kimports_version`, `kabi_version` | must equal the header versions (the checker prints them); a mismatch means the table was made for an older contract. |
| `kernel_range` | optional `[lo, hi]`; default `[0xffffffff80000000, 0xffffffffffffffff]` (amd64 kernel text/data). Set it to the dump's real kernel image bounds to catch stray addresses. |
| `kimports` | `{field name: address}` for every field of `struct lkl_kimports` (function entry points; data imports such as `ticks`, `hz`, `mp_ncpus`, `kernel_arena` are the **address of the variable**). Field names and signatures: `core/include/lkl_kimports.h`; real-symbol mapping per FreeBSD 11.4/14.4: `docs/KERNEL_LKL_KPI.md`. |
| `kabi.offsets` | `{"struct.member": byte offset}` for every `LKL_KABI_OFFSETS` entry; the optional ones (`sv_onexit`, `sv_ontdexit`, `sv_onexec`, `sv_thread_detach`, `syscall_args.narg`/`original_code`, `td_rb_*`, `td_uticks`, `proc.p_handler`) may be missing, `null` or `4294967295` (ABSENT) when the PS5 kernel lacks the member. |
| `kabi.sizes` | `{"struct": sizeof}` for each `LKL_KABI_SIZES` entry (used to bound the offsets of that struct). |
| `kabi.consts` | `{"NAME": value}` for each `LKL_KABI_CONSTS` entry (flag bits, selectors, enum values, `MAXCOMLEN`, ...). `LKL_KICK_SIG` is the signal number the loader reserves; `UTICK_NS` is nanoseconds per `td_uticks` count (0 = utime accounting off). `LDT_MAX` (kabi 10) is the value of the kernel variable `max_ldt_segment` (`machdep.max_ldt_segment`, a read-only boot tunable: 512 by default on stock 11.4 and 14.4); 0 = unknown (the PS5 value must come from the dump or the console, it is not assumed). |

## What is checked

Errors (the table cannot be used):

* version mismatch; missing / `null` / unparseable required field in any section;
* a required import with address `0`, or outside `kernel_range` (loader-supplied objects are exempt and only warn: `m_lkl`,
  `page_block_alloc`, `page_block_free`, `free_soname`, `solisten_upcall_set` are not kernel symbols; they live in the loader image);
* a required offset that is `ABSENT`, `> 0xffff`, `>= sizeof(struct)` when the table gives that struct's size, or
  implausibly large (`> 0x4000`) for structs without a size (`proc`, `thread`, `pcb`, ...); a pointer-valued field whose offset is
  not 8-byte aligned (`p_sysent`, `p_vmspace`, `td_frame`, `td_pcb`, `tf_r*`, `tf_rip`, `sv_table`, ...);
* a size of `0` or `> 0x10000`; a constant that is `0` (only `M_EXEC`, `SRQ_HOLDTD`, `UTICK_NS`, `SO_RCV` may be 0),
  or not a 32-bit value; `LKL_KICK_SIG` outside 1..127.

Warnings (confirm against the dump; `--strict` makes them fail):

* two imports with the same address; two members of one struct at the same offset (except the `td_endzero`/`td_startcopy`,
  `td_endcopy`/`td_pcb` and `mtx` markers);
* a constant that differs from what **both** FreeBSD 11.4 and 14.4 have (`T_PAGEFLT` 12, `SY_THR_STATIC` 1, `TF_HASSEGS` 1,
  `PS_NOCLDWAIT` 1, `SA_NODEFER` 0x10, `P_HADTHREADS` 0x80, `PCATCH` 0x100, `MAXCOMLEN` 19, `UIO_SYSSPACE` 1,
  `TDP_EXECVMSPC` 0x40000000); a user selector constant (`UFSSEL`, `UGSSEL`, `UCODESEL`, `UDATASEL`) whose low two bits are not 3;
* `target: ps5` only: `proc.p_vmspace` != `0x200` or `proc.p_sysent` != `0xa00` (the values plan section 6 lists as known);
* offsets above `0x1800` in structs without a size; entries in your table that are not in the current headers (stale).

## Template

`tools/ps5-table-check.template-11.4.json` is a **real table dumped from the native loader on FreeBSD 11.4** (module
`tools/ps5-table-dump`: it runs the loader's own `lkl_native_tables()` and prints the result as this JSON through
`sysctl -n debug.lkl_table_dump`). It exists to show the format and the kind of values; its numbers are native 11.4 values, **not**
PS5 values (the checker accepts it with `--target native`: 0 errors, 0 warnings). Regenerate it after a contract change:

```
python3 scripts/kvm-kmod.py up --slot N --tier 11
python3 scripts/kvm-kmod.py sync --slot N tools/ps5-table-dump kmod/lkl_loader core
python3 scripts/kvm-kmod.py run --slot N -- 'cd .../tools/ps5-table-dump && make && kldload ./lkl_table_dump.ko && sysctl -n debug.lkl_table_dump'
```

`tests/ps5_table_check_host.py` (28 checks) exercises every defect class against the template.

## P0 data checklist: what the kernel dump must answer (FreeBSD 11.4 source reference)

Everything below is derived from the **FreeBSD 11.4 sources** (`kvmhost:/root/klkl/src-11.4`, line numbers cited) and from
the stock 11.4 kernel binary built from them. **Nothing here was observed on a PS5.** Statements about what Sony changed are
marked **(inference)**; they are questions for the dump, not facts. No PS5 address or offset is guessed anywhere: the only
PS5 values that exist in the project are `proc.p_vmspace = 0x200` and `proc.p_sysent = 0xa00` (user-supplied, plan section 6 P0);
the 11.4 numbers quoted below are the native 11.4 table's (`tools/ps5-table-check.template-11.4.json`), for comparison only.

### 1. Does Sony's `trap()` call `p_sysent->sv_trap` on a user #PF? (plan section 10, Q3 remainder)

Why it matters: if yes, the core installs `lkl_sv_trap` in its cloned Linux vector and page faults reach Linux directly
(plan section 3.3 main path). If no, page faults use the caught-SIGSEGV route through `sv_sendsig` (the same route the native
builds already test, plan "one path rule"); either way no kernel patch is needed, but the dump decides which of the two runs
on the console.

Stock 11.4 source (`sys/amd64/amd64/trap.c:340-345`):

```c
case T_PAGEFLT:		/* page fault */
	/* Emulator can take care about this trap? */
	if (*p->p_sysent->sv_trap != NULL &&
	    (*p->p_sysent->sv_trap)(td) == 0)
		return;
	addr = frame->tf_addr;
	signo = trap_pfault(frame, TRUE);
```

How to find it in the dump:

1. **Locate `trap()`.** It is the C function the page-fault IDT stub reaches through `alltraps` (`sys/amd64/amd64/exception.S`:
   `IDTVEC(page)` pushes `T_PAGEFLT` (= 12, kabi const `T_PAGEFLT`), jumps to `alltraps`, which does `movq %rsp,%rdi; call trap`).
   Cross-check: it is the only caller of `trap_pfault`.
2. **Find the user-mode `trap_pfault(frame, TRUE)` call** inside it: two arguments, the second is the constant `1`:
   `mov rdi, <frame>` / `mov esi, 1` / `call trap_pfault`, followed by `cmp eax, -1` (`trap_pfault` returns -1 when it already
   handled the fault) and, in the stock build, immediately **preceded** by `mov rax, [<frame> + tf_addr]` (`addr = frame->tf_addr`,
   kabi `trapframe.tf_addr`; 0x80 on 11.4).
3. **Look at the instructions just before that load.** The stock 11.4 binary (compiled from the source above, `trap+0x3e4`) has
   exactly this shape (AT&T syntax, `r12` = `p`, `r15` = `td`, `r14` = `frame`; registers differ per build):

   ```
   mov    0x3e8(%r12),%rax      # rax = p->p_sysent          (11.4 offset 0x3e8; PS5: 0xa00, known)
   mov    0x108(%rax),%rax      # rax = p_sysent->sv_trap    (11.4 offset 0x108; PS5: from the dump, see below)
   test   %rax,%rax
   je     <skip>                # sv_trap == NULL: fall through to trap_pfault
   mov    %r15,%rdi             # arg = td
   callq  *%rax                 # (*sv_trap)(td)
   test   %eax,%eax
   je     <return-from-trap>    # returned 0: handled, `return`
   <skip>: mov 0x80(%r14),%rax  # addr = frame->tf_addr ... call trap_pfault
   ```

   **What to report:** (a) yes/no that a load from `[p + 0xa00]` followed by a load from `[that + K]`, a NULL test, and an indirect
   `call` of the loaded pointer sits on the path to the user `trap_pfault` call; (b) the value `K` (this must equal the PS5
   `sysentvec.sv_trap` offset in the table; the checker cannot verify it, it only range-checks it); (c) the address of the `call`
   and of the `trap_pfault` call; (d) what follows a zero return (a plain return to `alltraps`/`doreti` is the stock behaviour; a
   different epilogue changes what `lkl_sv_trap` must do and is worth a disassembly excerpt).
   The compiler may fold the first load into the second (`mov 0xK(%rax)` from a register that already holds `p_sysent`) or emit
   `call *0xK(%rax)` directly; the invariant is: a pointer loaded from the `sysentvec` is NULL-tested and called with `td`.
4. **Independent cross-check of `K` without `trap()`:** `struct sysentvec` ends with the function-pointer run
   `... sv_schedtail, sv_thread_detach, sv_trap, sv_hwcap, sv_hwcap2` on 11.4 (`sys/sys/sysent.h:130-133`, offsets
   `0xf8, 0x100, 0x108` on 11.4). Find the PS5 vector instance (the `p_sysent` of any user process; its `sv_name` slot points to
   a "FreeBSD ELF64"-like string; stock `elf64_freebsd_sysvec` has `sv_trap = NULL`): the slot after `sv_thread_detach` (also
   called from `thread_suspend_check`) should be NULL in the native vector and is `K`. **(inference):** the PS5 vector is a
   FreeBSD 11-era copy of this struct possibly with Sony additions; if the member order differs, `K` must come from step 3, not
   from this layout.
5. **If there is no such load/call** (the page-fault branch goes straight to `trap_pfault`) the answer is "no": report that, the
   core takes the caught-SIGSEGV route. Also report whether `sv_sendsig` is called through `p_sysent` in `sendsig`/`trapsignal`
   (the dispatcher claim in plan section 10 Q3 says the syscall dispatcher matches stock BSD; the signal route needs the same of
   `trapsignal`).

Version caveat **(inference):** `sv_trap` exists in FreeBSD 10/11 (it was added for the Linux emulator); a PS5 kernel based on an
early 11.0 tree should have it in the struct. Whether Sony's `trap()` still *calls* it is exactly the open question.

### 2. What a kernel-created user process needs on GameOS (plan section 10, Q13)

The core creates every endpoint with `fork1` from its own kernel process `lkl`, flags `RFPROC|RFCFDG|RFSTOPPED`, then edits the
stopped child and starts it itself (`core/proc/proc_core.c do_fork`). The stock 11.4 path that sequence relies on, and the places
where Sony may add state **(inference: none of these is confirmed; each is a question for the dump)**:

| stock 11.4 step | what it does | what to look for in the PS5 dump |
|---|---|---|
| `fork1` -> `do_fork` (`kern/kern_fork.c:395-830`) | initialises the new `proc`/`thread` (`bzero(&td2->td_startzero..)`, `bcopy(&td->td_startcopy..)` at `:476-490`, `p2->p_state = PRS_NEW`, pid from `fork_findpid`, `allproc`/`pidhash` insert), `sched_fork`, `vm_forkproc(td, p2, td2, vm2, flags)` at `:694`, `cpu_fork` | Which **extra per-process state Sony's fork allocates or initialises**: the Q1 per-process handler handle (zeroed by Sony's fork, cause unknown), any budget / dynlib / sandbox / authentication-id context hung off `struct proc` **(inference)**, any list the process must be on before it can run user code. Compare the PS5 `do_fork` against `:395-830` and list every field written for `p2` that has no 11.4 counterpart, and which of them a *kernel* parent (our `lkl` kproc) leaves zero/NULL. |
| `RFCFDG` (fresh descriptor table), `fd_cdir/fd_rdir` inherited from the parent | child has no descriptors; cwd/root = the parent's root vnode (`procstat -f` shows `cwd /`, `root /`; seen on 11.4 and 14.4) | Does GameOS need a **sandbox root / jail / per-title directory** on `fd_rdir`/`pr_*` or a ucred field for user processes **(inference)**? Our endpoints do no native filesystem access, so only a *mandatory* check on process start matters. |
| `vm_forkproc` + our `vmspace_exec(p, minuser, maxuser)` (`vm/vm_map.c:3960-3990`, `kern_exec.c:326-331` cleanup) | fresh empty vmspace (`vmspace_alloc` + `pmap_pinit`), then one NONE/NONE placeholder entry; Linux pages are installed only through `pmap_enter` | Sony's `vmspace_alloc`/`pmap_pinit` may add per-vmspace state (budget/dmem accounting, extra pmap fields, shadow page tables) **(inference)**; confirm `vmspace_exec`'s address is the PS5 function and that a `pmap_enter` of an *unmanaged*, user-flagged frame needs no extra bookkeeping (that is P0 question 1 in plan section 10). |
| `cpu_fork` (`amd64/vm_machdep.c:142-225`) | copies the parent's `trapframe` into the child (`td2->td_frame = (struct trapframe *)td2->td_pcb - 1`, `bcopy`, `tf_rax = 0`), and sets `pcb_r12 = fork_return`, `pcb_rbx = td2`, `pcb_rip = fork_trampoline`, `pcb_rsp = td_frame - 8` | The child's `pcb` field offsets (`pcb_r12`, `pcb_rbx`, `pcb_rip`, `pcb_rsp`, `pcb_flags`, `pcb_save`) and whether Sony's `cpu_fork` still uses the `r12`/`rbx` convention. **The parent's frame is a kernel thread's**: `lkl_endpoint_start` and the Linux register image overwrite the segment selectors (kabi consts `UCODESEL`, `UDATASEL`, `UFSSEL`, `UGSSEL`), `rip/rsp/rflags`, so a Sony `cpu_fork` that stores something extra per thread in the pcb/frame (shadow stacks, PS5 CET-like state, per-thread authentication) **(inference)** would need the same treatment. |
| `cpu_fork_kthread_handler(td, func, arg)` (`vm_machdep.c:276-284`): `pcb_r12 = func; pcb_rbx = arg` | makes `fork_trampoline` call `func(arg, frame)` instead of `fork_return` | `fork_trampoline` (`amd64/exception.S:1055-1061`: `movq %r12,%rdi; movq %rbx,%rsi; movq %rsp,%rdx; call fork_exit; jmp doreti`) must pass `r12`/`rbx`/frame the same way in the PS5 kernel; the PS5 needs the address of its own `cpu_fork_kthread_handler` or the equivalent two `pcb` stores. |
| `fork_exit` (`kern_fork.c:1054-1100`), stock callout `fork_return` (`:1111-1160`: ptrace stops, `PR_REMOVE` check, `userret(td, frame)`) | `fork_exit` asserts `p_state == PRS_NORMAL`, runs the callout, then `sv_schedtail` (if set) and `~TDP_FORKING`; `fork_return` ends in `userret` (AST/signal delivery) | Our callout replaces `fork_return`, so the **unconditional `userret` and the ptrace/PR_REMOVE steps are skipped for the first return** (by design: the Linux register image is written back and `fork_trampoline`'s `jmp doreti` returns to user mode). Pending ASTs and signals are not lost: `doreti_ast` calls `ast()` (which ends in `userret`) whenever an AST flag is set (docs/KERNEL_LKL_KPI.md, "First entry to user mode and `userret`"); the PS5 `doreti`/`ast` must behave the same **(inference, check in the dump)**. Does Sony's `fork_return`/`fork_exit` do any **mandatory per-process "now visible to the system" step** (registering the process with a scheduler/GPU/IPC service, setting the handler handle) before the first user instruction **(inference)**? That is what Q13 asks. |
| `sched_add(td2, SRQ_BORING)` with `td_state = TDS_CAN_RUN` under `thread_lock` | what `RFSTOPPED` leaves to the caller (`kern_fork.c:812-831`) | whether `fork1` on the PS5 accepts `RFSTOPPED` and the same `fork_req`/flags layout (kabi `fork_req.*`, the checker asserts the `fork_req` offsets exist but not their meaning). |

What to report for Q13: the list of writes Sony's fork path makes to the new `proc`/`thread` that have no stock counterpart, with the
offset and the value written, and for each whether it depends on the *parent* being a user process (read from `td_proc` of the
caller) so that a kernel-process parent yields a different result.

### 3. The per-process handler-handle offset (plan section 2.0 / Q1)

Plan section 2.0 lists, next to `p_sysent`, `p_vmspace`, `p_emuldata` and `p_comm`, **the per-process handler handle**: a handle on the process's
entry in the process list that Sony's fork zeroes; the core must write it on every endpoint after `fork1` and before the child
first runs (`do_fork` has the spot: between `fork1` returning the stopped child and `sched_add`). It is the optional kabi field
`proc.p_handler` (`LKL_KABI_OPTIONAL_OFFSETS`, `core/include/lkl_kabi.h`; `ABSENT` on native kernels, which have no such member;
the checker accepts it missing). The core does **not** use it yet (nothing reads `p_handler`); P0 needs:

1. **The byte offset of the handle in `struct proc`** (and whether it is a pointer or a 32-bit/64-bit id; the table field is a `u32` offset).
2. **What value to write.** (a) The value the *parent* (kproc `lkl`) holds, or (b) a fresh entry the kernel allocates (name the
   allocator function and its address, it would become a new import), or (c) a fixed default. **(inference)** the plan says "writes it"; the
   source of the value is not stated.
3. **Where Sony's fork zeroes it** (the store, to confirm it happens before the point where we can write, i.e. inside `fork1`) and **which code
   reads it** (the syscall entry / signal / exit paths that would fault or kill the process on a NULL handle), so that a missing or
   wrong value shows up in the first PS5 run (P3) as a recognisable failure rather than a silent hang.
4. Whether `exec`/`vmspace_exec` or `exit1` touch it (the in-place exec reset keeps the same `proc`; `exit1` + reap by the kproc must release
   whatever the value refers to).

Once the user supplies (1) the offset goes into `kabi.offsets["proc.p_handler"]` of the PS5 table; (2)-(4) are the design input for the single
store the core will add in `do_fork` (and `proc_thread.c` for new threads of the same process need nothing: the handle is per process).

## Changes to the P0 requirements since the first checklist (headers: KIMPORTS 3 / KABI 8, 262 required fields; v13 adds only optional entries, see the last subsection: KIMPORTS 4 / KABI 9)

Checked with `tools/ps5-table-check.py` against the current headers (kimports v3, kabi v8, 262 required fields: 110 imports, 112 offsets, 16 sizes, 24 consts); `tools/ps5-table-check.template-11.4.json` was regenerated from the native 11.4 table with `tools/ps5-table-dump` and passes with `--target native` (0 errors, 0 warnings; with the default `--target ps5` it only warns that the native `p_sysent`/`p_vmspace` differ from the known PS5 values, as it should). **No kimports or kabi field was added after KIMPORTS 3 / KABI 8**: an experimental `sched_nice` import (KIMPORTS 4, v11) was dropped again (it changed nothing measurable and would have cost a required PS5 address). Everything below is therefore about *behaviour to confirm in the dump*, not new table entries, unless stated.

| Change | New PS5 requirement | Table impact |
|---|---|---|
| **vmspace_exec / TDP_EXECVMSPC** (kabi 8: new const `TDP_EXECVMSPC`, `core/proc/proc_start.c proc_new_vmspace`) | The core calls `vmspace_exec` twice on one endpoint thread (start, then the in-place exec reset) and does what stock `exec_cleanup` does afterwards: clear `TDP_EXECVMSPC` in `td_pflags` and `vmspace_free(oldvmspace)`. Needed from the dump: the **value of the `TDP_EXECVMSPC` flag** in Sony's `sys/proc.h` (0x40000000 on stock 11.4 and 14.4), whether Sony's `vmspace_exec` still sets it and asserts on recursion, and whether it still returns the old vmspace to the caller instead of freeing it. **(inference)** same as stock; if Sony's `vmspace_exec` frees the old map itself, the extra `vmspace_free` would be a double free. | required const `TDP_EXECVMSPC` in `kabi.consts` (checker: required, range-checked; `k_TDP_EXECVMSPC` in the C struct) |
| **CONSOLE WINSIZE** (`LKL_CONSOLE_WINSIZE`, tty irq -> kernel worker -> `tty_do_resize`) | none: it lives entirely inside the blob (core console <-> LKL's `/dev/console` tty); it reuses the console's existing irq source (`lkl_host_irq_*`, no import) and Linux's own `tty_do_resize` / `kill_pgrp`. | none |
| **PF_KTHREAD launcher** (`lkl_external_task_set_kthread`, called once after the launcher clone) | none: LKL-internal; no PS5 data. | none |
| **Zombie reaping + WAIT table** (the `lkl-handle` kthread reaps the launcher's zombies after every endpoint exit; WAIT served from a 256-entry exit table) | none: only existing external-task calls (`wait4`, `bind`, `release`) and host mutex/semaphore ops. | none |
| **Host records of threads killed in user mode** (`lkl_host_thread_forget_dead(td)`, called from the reap) | The core's per-thread host records are keyed by the **`struct thread *` pointer** (`curthread`). Needed: whether the PS5 recycles `struct thread` memory the way stock zones do (a stale record then makes the next process thread's first Linux-task bind fail with EBUSY; the fix releases the record at the reap, while the zombie still pins the td). **(inference)** the same as stock; if Sony thread structs are never reused the fix is a harmless no-op. | none |
| **Initial scheduling priority of an endpoint** (measured on 14.4/11.4: a kproc-forked child starts at the best *user* timeshare priority, `ps pri/upr 0` = raw `PUSER`, then ages normally; no kernel/realtime priority is ever used) | Report what priority a freshly forked child of a **kernel** process gets on the PS5 and whether it is inside Sony's user range; the core sets no priority itself. **(inference)** if Sony's scheduler gives kproc children a kernel-range priority, an endpoint could run above user threads until its first tick; the fix would then be a priority write (new kabi offsets), decided from your answer. | none for now |
| **First entry to user mode** (already in section 2): the unconditional `userret` of stock `fork_return` is skipped, pending ASTs are served by `doreti_ast` -> `ast()` | unchanged: confirm Sony's `doreti` still tests an AST flag and calls `ast()`/`userret` before returning to user mode. | none |

### Added with KIMPORTS 4 / KABI 9 (v13): receive-side ancillary data (optional)

| Item | What the dump should provide | Table |
|---|---|---|
| `m_freem` | address of the PS5 `m_freem(struct mbuf *)` (a plain function on 11.4 `kern/uipc_mbuf.c` and 14.4) | **optional** import `m_freem` |
| `mbuf.m_next`, `mbuf.m_data`, `mbuf.m_len` | byte offsets in Sony's `struct mbuf` (stock 11.4 and 14.4: 0, 16, 24; `m_hdr` first). **(inference)** Sony's mbuf header is unchanged; read them from the dump, do not copy these. | **optional** kabi offsets |

Why: the core answers a guest's `IP_PKTINFO` with the datagram's real destination address, which only comes back as ancillary data from `soreceive(..., &control)`: the caller gets the control mbuf chain, has to walk it and `m_freem` it (`kern_recvit` cannot be used: it copies control data with `copyout()` to a user pointer). The core also reads `IP_RECVTTL`/`IPV6_HOPLIMIT` from the same chain. If any of the four entries is missing the core asks for no control data and falls back to the guest's own binding / loopback / BOOT's `--net-address`, so these are not needed for P0 to load; fill them in only if the PS5 stack's `soreceive` returns control mbufs the stock way **(inference, check in the dump: `soreceive_dgram`/`soreceive_generic` `controlp` handling)**. Checker: the new entries are optional (0 errors, 0 warnings without them); required field count stays 262.

Counts for the checker output after a PS5 table is filled in: 262 required fields, plus the optional `proc.p_handler` (ABSENT natively; Q1 above).
