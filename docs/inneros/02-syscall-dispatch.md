# 02 — Syscall dispatch: how a GameOS-scheduled thread enters and leaves Linux

Question: a Linux program issues `syscall`. The CPU is executing a native GameOS thread, scheduled by GameOS. How does that reach the Linux x86-64 syscall table inside the modified LKL, and how does control come back?

Paths are relative to `~/lkl-kernel`. See [README](README.md) for diagram conventions, [01-process-loading](01-process-loading.md) for how the endpoint thread came to exist, and [03-scheduling](03-scheduling.md) for what the lease and bind mean for scheduling.

## The mechanism in one diagram

```mermaid
sequenceDiagram
    autonumber
    participant U as Linux userspace (native thread, user mode)
    participant G as GameOS kernel (Sony syscall entry)
    participant V as InnerOS core (core/vec)
    participant K as InnerOS kernel (LKL ext_user)

    U->>G: syscall instruction (Linux x86-64 ABI)
    G->>V: p_sysent is the Linux vector: one dispatcher entry for every number
    V->>V: lkl_dispatch: find endpoint, import trapframe
    alt number answered by a core fast table (time, identity, private futex wake)
        V-->>U: export registers, EJUSTRETURN
    else
        V->>V: vec_handle: entry frame, switch to the task's LKL stack
        V->>K: lkl_ext_user_syscall
        K->>K: lkl_cpu_get (single CPU lease, may sleep FIFO)
        K->>K: bind: current = this task (park old, unpark this)
        K->>K: lkl_ext_regs_to_pt, FS/GS/LDT import, uaccess reset
        K->>K: ptrace, seccomp, audit entry hooks
        K->>K: lkl_ext_invoke: x86-64 table (or ia32 table)
        K->>K: audit exit, lkl_ext_finish_user (signals, resched, registers out)
        K->>K: park task, lkl_cpu_put (lease released)
        K-->>V: return
        V-->>G: export registers to trapframe, EJUSTRETURN
        G-->>U: return to user mode
    end
```

Solid arrows are control flow. There is no dashed arrow because no bulk data moves here: syscall arguments are registers, and buffers are read through the Linux page tables by the kernel itself (see [04-memory](04-memory.md#uaccess)).

## What each hop is

1. **Hook: a replaced vector pointer, not a patched table.** The endpoint's native process gets `proc.p_sysent = proc_g.vec`, `p_emuldata = pr`, and its thread `td_emuldata = &ep->kt` before it first runs (`core/proc/proc_core.c:700-713`). The vector is a cloned `sysentvec` with one dispatcher entry, `sv_size = 1`, and overrides for fetch-args, return values, `sendsig` and `sv_trap` (`core/entry/vec.c:27-32,58-62`; `core/vec/vec_build.c:39-52`). GameOS's global syscall table is not touched. This is the real meaning of "process list entry modified to use a custom syscall handler" in the first draft.
2. **Argument fetch.** `lkl_fetch_syscall_args[_stack]` points `callp` at the single entry whatever the number; the Linux register convention (`rdi,rsi,rdx,r10,r8,r9`, with `r10/rcx/r11` reconstructed) is applied there (`core/vec/vec_syscall.c:42-94`). `lkl_dispatch` finds the endpoint and imports the trapframe (`core/vec/vec_dispatch.c:863-882`).
3. **Fast tables.** `vec_fast_try` can answer without the lease: `clock_gettime/gettimeofday/time/getcpu/clock_getres`, identity snapshots (`getpid/gettid/getppid`, UID/GID variants) and private futex WAKE with an empty bucket (`core/vec/vec_dispatch.c:899-916`; `core/vec/vec_fast.h:2-5`; `core/vec/vec_fast.c:368-383`). A refusal falls through to the full path.
4. **Entry frame and stack switch.** `vec_handle` (optionally lends priority, see [03-scheduling](03-scheduling.md#priority)) sets `in_entry`, runs `lkl_host_entry_run`, which saves a jump target and arms `pcb_onfault` so a fault inside the core unwinds instead of panicking. `vec_entry_fn` then calls `lkl_call_on_stack` onto the task's LKL stack and runs `vec_stack_fn` → `lkl_ext_user_syscall` (`core/vec/vec_dispatch.c:226-277,701-718`; `core/host/host_dead.c:280-310`). If the core has been marked DEAD the thread instead calls `leave_dead` and `exit1(..., SIGKILL)` (`core/vec/vec_dispatch.c:400-405`).
5. **Lease.** Arbitration is in `kernel/arch/lkl/kernel/cpu_lease.inc` (`lkl_cpu_get`: shutdown-gate increment, `cpu.lock`, owner check; contended callers register as sleepers on `cpu.sem`; the last `put` reserves one handoff, clears the owner and posts the semaphore) (`cpu_lease.inc:19-24,62-116,218-232,275-321,337-353`). `core/entry/lease.c` is only watchdog and reporting (`core/entry/lease.c:2-15`). The semaphore is FIFO (`core/host/host_sem.c:66-74,91-105,156-162`), but an expired handoff permits bounded barging, so "strict FIFO" overstates it (`cpu_lease.inc:83-87`).
6. **Bind.** `lkl_ext_user_begin_cpu_held` marks the task active, attaches the handle, calls `switch_to_host_task`, resets uaccess and charges the native user time (`kernel/arch/lkl/kernel/ext_user/entry.c:406-435,504-523`). If the task is not already Linux `current`, bind wakes it, jumps through `thread_sched_jb`, waits on the task's `sched_sem` and finishes with `schedule_tail` (`kernel/arch/lkl/kernel/threads.c:368-443`).
7. **Execute.** `lkl_ext_regs_to_pt` copies 21 register words, then FS/GS/LDT import, ptrace/seccomp/audit entry hooks, then `lkl_ext_invoke` indexes `lkl_x64_sys_call_table[463]` (generated from `syscall_table.h`, default `-ENOSYS`) (`ext_user/entry.c:127,247-273,1017-1020,1035-1059,824-846`). Linux x86-64 numbers are never interpreted by GameOS.
8. **Return.** `lkl_ext_finish_user` exports registers, runs post-syscall lifecycle handling and the `lkl_ext_user_exit_to_user` loop (reschedule, signals, notify-resume) (`ext_user/entry.c:973-1000,451-467`; `ext_user/signal.c:550-587`). The task is parked, the lease released, and the core exports the trapframe and returns `EJUSTRETURN` so GameOS does not rewrite errno or registers (`ext_user/entry.c:1117-1127`; `core/vec/vec_dispatch.c:788,930`; `core/vec/vec_syscall.c:96-112`). The register conversion forces `PCB_FULL_IRET`, so GameOS returns to user mode through its full-iret path rather than `sysret` (`core/vec/vec_regs.c:90-97`); the final instruction site itself was not located (`[INFERENCE]` beyond that flag).

## Page faults take the same route

A user page fault enters `lkl_sv_trap`, which carries `tf_addr/tf_err`, then `VC_PFAULT → lkl_ext_user_page_fault`. It acquires and binds exactly like a syscall, calls `handle_mm_fault`, and either installs a projection (see [04-memory](04-memory.md)) or selects SIGBUS/SIGSEGV (`core/vec/vec_trap.c:15-35`; `core/vec/vec_dispatch.c:240-245`; `ext_user/mm_fault.inc:1010-1017,1088,1113-1135,1198-1235`). Other synchronous exceptions use `lkl_ext_user_fault` (`ext_user/entry.c:1222-1239`). `core/entry/fault.c` is unrelated: it contains faults raised by the core's own kernel-side code via `pcb_onfault` (`core/entry/fault.c:9-23,190-201`).

## The 32-bit path

ELF class and syscall ABI are independent. A compat `CS` or an identified `int 0x80` is routed to `vec_int80`, which keeps the low EAX as the number and `EBX,ECX,EDX,ESI,EDI,EBP` as arguments and tags the call `LKL_NR_IA32_TAG` (`core/vec/vec_dispatch.c:801-823,878-879`). In the kernel the tag is stripped before policy hooks and `ia32_syscall` selects `lkl_ia32_table`, whose entries receive six zero-extended 32-bit arguments (`ext_user/entry.c:832-834,1035-1048`; `ext_user/ia32.c:311-330`). The register boundary carries CS/SS/FS/GS and bases, validates writeback, keeps a null FS for ELF32 and supports LDT selectors (`core/vec/vec_regs.c:39-59,63-81,129-148`). Only `int 0x80` is a supported 32-bit entry; literal `sysenter` and `syscall32` are explicitly excluded and no host MSR or stub patching is claimed (`docs/IA32_COMPAT.md:87-100`). Details: `docs/IA32_COMPAT.md`, `docs/KERNEL_LKL_SEGMENT_ABI.md` (its historical int80 rejection is superseded by the code above, `docs/KERNEL_LKL_SEGMENT_ABI.md:144-149`).

## What it costs

`docs/PS5_SYSCALL_TIMING.md` stamps each stage. On the hwgl6 desktop session a syscall held the lease for a mean 8.9 µs; bind was the largest stage (about 41% of the hold on the sampled entries), body about 49% (`docs/PS5_SYSCALL_TIMING.md:111-122`). Its section 4 (lock-free lease word, direct parked-to-parked bind, flat scheduler config) is a **design proposal**, not current source (`docs/PS5_SYSCALL_TIMING.md:49-56`; the scout found the lease and bind code still as described above). The doc's later section 9.3 records the decision not to implement the direct switch.

## Related

- Native endpoint creation: [01-process-loading](01-process-loading.md).
- Why the lease exists and what GameOS vs Linux schedule: [03-scheduling](03-scheduling.md).
- `docs/PS5_LEASE_HOLDER_PREEMPTION.md`: the heading says "NOT implemented", but an opt-in priority-lend policy (`LKL_PRI_ELEVATE`, default off) exists in `core/target/ps5/ps5_pri.c:27-29,85-125`.
