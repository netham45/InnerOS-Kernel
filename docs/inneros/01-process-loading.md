# 01 — Process loading: how an unmodified Linux ELF starts executing

Question: Linux executes `execve("/usr/bin/foo")`. Nothing in GameOS knows what an ELF is. How does the program reach its first user instruction as a GameOS-scheduled thread?

Answer in one line: **Linux loads the ELF into a Linux `mm` exactly as it always does; the core then creates a native process whose only job is to host a thread that executes it, and projects the Linux mappings into that process on demand.** Paths are relative to `~/lkl-kernel`; `E/` = `kernel/arch/lkl/kernel/ext_user/`, `P/` = `core/proc/`. Conventions: [README](README.md).

## Ownership model

`struct lkl_eproc` is one native BSD process (`p_emuldata`); `struct lkl_endpoint` is one Linux task's native thread (`td_emuldata`). Linux and BSD identities are separate: Linux PID/TID are not BSD ones (`P/proc_internal.h:40-90`). Endpoints are execution vehicles, never a second process model (`~/lkl-freebsd/AGENTS.md:21`).

## Sequence: exec to first user instruction

```mermaid
sequenceDiagram
    autonumber
    participant L as Linux (task context, under lease)
    participant C as InnerOS core (core/proc)
    participant G as GameOS kernel
    participant T as Native endpoint thread
    L->>L: kernel_execve, load_elf_binary builds mm, stack, auxv
    L->>L: arch_setup_additional_pages: vDSO and vvar mapped
    L->>L: start_thread: IP, SP, RFLAGS 0x202, selectors, then publish EXEC_IMAGE_READY
    L->>C: take lifecycle, unbind task from the launcher thread
    C->>G: lkl_endpoint_create: fork1 RFPROC, RFCFDG, RFSTOPPED from a thread of kproc lkl
    C->>G: set p_sysent to the Linux vector, p_emuldata, td_emuldata
    C->>G: cpu_fork_kthread_handler runs lkl_endpoint_start, sched_add
    G->>T: GameOS schedules the new thread
    T->>G: vmspace_exec: fresh native address space
    T->>G: insert objectless NONE/NONE placeholder over the Linux user range
    T->>C: create projector, bind Linux handle, attach vmspace
    T->>L: acknowledge lifecycle (Linux task now owns this thread)
    T->>G: return to user mode with converted registers
    G->>T: first user instruction runs
    Note over T,L: first page fault: lkl_ext_user_page_fault, handle_mm_fault, projection MAP (see 04)
```

## What happens at each step

1. **Linux loads the image.** `lkl_ext_user_exec_cpu_held` calls `kernel_execve`; `load_elf_binary` calls the architecture hook for extra pages, `create_elf_tables` (argc/argv/envp, auxv: PHDR, interpreter base, entry, credentials, random bytes, EXECFN), `finalize_exec` and `START_THREAD` (`E/process.c:462-490`; `kernel/fs/binfmt_elf.c:842-847,225-335,1281-1294,1354-1356`). `load_elf_binary` is *not literally unchanged*: LKL accounting instrumentation sits inside it, but the loading logic is stock. Nothing is copied into a native address space yet.
2. **vDSO and registers.** `arch_setup_additional_pages` installs an executable `[vdso]` and a read-only `[vvar]` and, in quartet builds, aligns them to the 16 KiB projection granule so their special PTEs project directly (`E/vdso.c:420-477`; `docs/PS5_QUARTET_DESIGN.md:56-58`). `start_thread` clears the register image, sets IP/SP and RFLAGS `0x202`, selects native or initial `0x33/0x2b` selectors, resets xstate and publishes `LKL_EXT_USER_EXEC_IMAGE_READY` (`E/process.c:110-148`).
3. **Native process creation.** The core takes the lifecycle lock, unbinds the Linux task from the launcher host thread and calls `lkl_endpoint_create` (`P/proc_spawn.c:310-322`). `do_fork` insists that the calling thread belong to kproc `"lkl"`, calls `fork1(RFPROC|RFCFDG|RFSTOPPED)`, assigns the vector and emuldata, registers the child for reaping, installs `lkl_endpoint_start` via `cpu_fork_kthread_handler`, then `sched_add` (`P/proc_core.c:648-728,745-762`). It does **not** fork a native copy of the Linux parent: the new native process starts empty, with no inherited Linux state.
4. **Hooking the process.** `p_sysent = proc_g.vec` is assigned here, before the child first runs. See [02-syscall-dispatch](02-syscall-dispatch.md#what-each-hop-is) for the vector. Credentials come from kproc `"lkl"`, not from the foreground app (`core/include/lkl_target.h:29-31`; `P/proc_core.c:700-705`).
5. **Endpoint startup.** `lkl_endpoint_start` calls `vmspace_exec`, inserts an objectless NONE/NONE placeholder spanning the granule-aligned Linux user range (so GameOS knows the range is reserved and later `pmap_enter` has a vm_map entry), creates the projector, catches native signals except SIGKILL/SIGSTOP, initializes the trapframe, binds the Linux handle, attaches the vmspace, registers the xstate transport and signal notifier and acknowledges the lifecycle (`P/proc_start.c:34-123,145-208,264-269`). Register conversion forces `PCB_FULL_IRET`, so the first return to user mode goes through the full-iret path (`core/vec/vec_regs.c:90-97`; `P/proc_start.c:93-114` for the granule-aligned placeholder).
6. **First entry and lazy mapping.** No pages are mapped up front. The first user instruction faults; the fault takes the [syscall path](02-syscall-dispatch.md#page-faults-take-the-same-route), Linux resolves it, and the projector maps the granule ([04-memory](04-memory.md#projection-contract)).

## First process and spawn

PID 1 is not an exec by an existing task. `lkl_external_task_claim_init` binds `host0` and sets `init_pid_ns.child_reaper`; `lkl_proc_start_init` clones a non-user-executing `lkl-launcher` kthread and executes init through the same exec path (`kernel/arch/lkl/kernel/external_handles.inc:535-587`; `P/proc_spawn.c:279-303`). Before it, `lkl_core_rootfs_body` assembles the root: mounts sysfs, the root disk at `/root`, extra mounts, then chdir/move-mount/chroot (`core/entry/rootfs.c:195-283`; `core/entry/boot.c:1095-1112`). BOOT with PID 1 is covered in [07-lifecycle](07-lifecycle.md).

The `SPAWN` request (used by the core itself for launcher-style starts) is: bind launcher → clone and commit the Linux child → bind child → Linux exec → take lifecycle and unbind → create endpoint. A failed exec retires the Linux task without ever creating a BSD process (`P/proc_spawn.c:356-366,386-418`).

## exec of an already-running process

`proc_exec_inplace` takes the lifecycle, retires sibling threads with `thread_single(SINGLE_EXIT)`, replaces the native vmspace and placeholder, attaches a new projector, retires the old one, updates `comm`, calls `lkl_external_task_exec_detach` to release a vfork parent, acknowledges the lifecycle and replaces the return registers (`P/proc_exec.c:17-24,75-152`). The native process survives exec; its address space does not.

## fork, clone, threads

```mermaid
flowchart LR
  subgraph Linux["InnerOS kernel: Linux side"]
    A["copy_thread: child AX=0, stack, TLS, xstate"]
    B["defer child start until parent finishes the syscall"]
    C["post-syscall: publish FORK_CHILD or NEW_THREAD"]
  end
  subgraph Native["GameOS kernel: native side"]
    D["new process: fork1 from kproc lkl (fork, vfork, CLONE_VM)"]
    E["new thread in existing process: kern_thr_alloc (CLONE_THREAD)"]
  end
  A --> B --> C
  C -->|"no CLONE_THREAD"| D
  C -->|"CLONE_THREAD"| E
```

`lkl_ext_user_copy_thread` copies registers with child `AX = 0`, optional stack/TLS and xstate and records the child on the parent; `lkl_ext_user_defer_child_start` delays activation until the parent syscall completes; post-syscall adopts the child and publishes `NEW_THREAD` for `CLONE_THREAD`, otherwise `FORK_CHILD` (`E/process.c:165-237,263-295`). Process children go through the endpoint creation above; with `CLONE_VM` the new native process gets its own projector on the *shared* Linux `mm`. Threads use `kern_thr_alloc(existing_proc)`, link into the process and start at `lkl_thread_start` (`P/proc_fork.c:2-6,37-56`; `P/proc_thread.c:46-90,216-237`; `E/process.c:390-408`). A `vfork` parent waits until the child execs or exits.

## Exit

`lkl_external_task_exit_group` sets `SIGNAL_GROUP_EXIT` and zaps siblings; `lkl_ext_user_post_exit` publishes EXIT with PID/TID, exit status, signal and core flag (`kernel/arch/lkl/kernel/external_process.inc:397-426`; `E/process.c:298-338`). The endpoint acknowledges EXIT, clears its notifier, unbinds, marks `EP_EXITED`, wakes WAIT and frees its emuldata; non-last threads leave via `kern_thr_exit`, the last drops its projection and calls `exit1` (`P/proc_exit.c:27-81`). A native reaper uses `kern_wait6(WEXITED|WNOWAIT)` before freeing the zombie; Linux `wait` and zombie ownership stay entirely in Linux (`P/proc_core.c:1241-1261`). Session-wide teardown (the DEAD sweep) is in [07-lifecycle](07-lifecycle.md).

## Signals and ptrace

Linux's `get_signal()` decides delivery; the native side only provides a kick. The notifier targets the native thread with `tdsignal`, the sendsig route resumes Linux, and `lkl_x64_setup_rt_frame` writes the Linux signal frame and xstate on the user stack (`core/vec/vec_dispatch.c:412-419,948-951`; `core/vec/vec_sig.c:62-65`; `E/signal.c:358-443,497-540`). ptrace stops happen inside ext_user with a task-owned register image; FP regsets pull and push native xstate (`E/ptrace.c:3-9,198-255`).

## Corrections to older docs

`docs/KERNEL_LKL_PLAN.md:180-182,332-333,542-543,1197-1199` describe BOOT credentials and a per-process handler rewritten after fork; the PS5 implementation inherits kproc credentials and patches `p_sysent`. `docs/PS5_PORT_PLAN.md:365-366` marks `p_handler` as not written. "Exec placeholder mm" as a *Linux-side* object was not found; the placeholder is a native vm_map entry (`[INFERENCE]` on the older plan's intent).
