# In-kernel LKL: a Linuxulator-style Linux x86/x86-64 personality on FreeBSD

**Status.** Plan only. Nothing here has been built, loaded or run.

**Sources.** Each FreeBSD claim cites the vendored 14.4 source (`vendor/freebsd-src/sys/...`). Each repo claim
cites the current tree. Anything not read from source is marked **[INFERENCE]**.

**Rule override.** The user has explicitly overridden AGENTS.md's "no BSD kernel module / no Linuxulator-like
approach" rule for this work. AGENTS.md is not edited here; §9 lists the lines whose owner has to change them.

**User direction (2026-11-11, binding for this plan):**

1. **No translation.** Translation, code islands and everything built around them are removed completely. Standard
   x86 and x86-64 syscalls arrive by the standard mechanisms: the `syscall` instruction, `int $0x80`, hardware #PF
   and other CPU exceptions. They are handled the standard way: a per-process ABI vector dispatches them in the
   kernel, and the Linux code that runs is stock code. Nothing falls back to a translator on any platform,
   including the PS5. If a platform cannot run Linux user code natively under standard traps, that platform is
   blocked (§10). It does not get a fallback.
2. **PS5 loading.** The PS5 has no module loader. The user can map RWX kernel pages and install a custom syscall
   handler per process. The design therefore puts our code into mapped RWX kernel pages and installs per-process
   syscall vectors that point into it. An "init" control syscall starts LKL. Native FreeBSD uses exactly the same
   core image and mechanism; only the step that places the image differs (§2.0).
3. **Process creation belongs to Linux.** fork, clone, vfork and exec are handled by Linux creating the process in
   Linux's space: stock `kernel_clone`/`execve` inside LKL build the task, its `mm` and its start registers. The
   core then creates a fresh, *empty* native execution endpoint for that task. A FreeBSD process is never forked
   from another BSD process and converted, a Linux task never inherits BSD state from a BSD parent, and FreeBSD
   `execve` is never used (§3.1).

---

## 0. Summary

- **One core image.** `lkl-core.bin` is one position-independent blob. It contains:
  - the existing LKL kernel (`kernel/`, pinned `d0f76a77e8c2`, still built `-fPIC` as today, Makefile line 12),
    with kernel code-generation restrictions added (no red zone, no SSE/AVX);
  - a host layer that calls FreeBSD only through an import table and touches FreeBSD structures only through an
    offset table.

  The same bytes run natively and on the PS5.
- **Two thin loaders.**
  - **Native:** `lkl_loader.ko`, about 300 lines. It allocates RWX kernel memory, copies the blob, fills the
    import/offset tables from linked symbols and `offsetof`, and registers one bootstrap syscall.
  - **PS5:** the payload copies the blob into the RWX kernel pages the user can map. It fills the tables from
    firmware addresses and offsets, and installs a per-process syscall handler.

  From then on everything goes through **control syscalls** into the blob. `LKL_CTL_INIT` is the "init syscall".
- **Linux processes.** Linux creates every process. For each new Linux thread group, the core creates an empty
  FreeBSD process as a child of the core's `lkl` kernel process. That process has an empty vmspace, an empty
  descriptor table and `p_sysent` set to the common LP64 core vector, including ELF32 tasks, and
  its first thread starts at the Linux task's start registers. Each Linux task is exactly one FreeBSD thread.
- **Syscall path.** The standard path is `syscall` → `fast_syscall` → `amd64_syscall` → `syscallenter` → the
  vector's `sv_fetch_syscall_args` → one dispatcher. The dispatcher calls the existing `lkl_ext_user_stop()` on the
  trapframe image. No supervisor, runner, control page, translator or owner thread exists.
- **Memory.** The Linux `mm` remains authoritative, and the FreeBSD vmspace is a projection:
  - Mappings are installed lazily, from the page-fault entry, and only in the faulting vmspace.
  - Revocation is synchronous: `pmap_remove`/`pmap_protect` on every vmspace projecting the `mm`. This replaces the
    park/ack/generation protocol.
  - uaccess still walks Linux page tables (`kernel/arch/lkl/kernel/ext_user/uaccess.c`, unchanged).
- **Deletions.** About 70 k lines of host code are deleted (§7).
- **Milestones.**
  - K0–K8 are native, on stock FreeBSD 14.4 `GENERIC` plus `lkl_loader.ko`. Each has its own native test (§6).
  - PS5 steps P0–P5 run the identical blob. They are gated on the remaining user-only questions (§10).

---

## 1. What exists today, and why it collapses in the kernel

Today (IMPLEMENTATION_PLAN.md §3; README "Current status"):

- `lkld` owns LKL.
- `lkl-translated-runner` processes execute guest code through a translator. They report syscall, fault and pause
  events over an authenticated control page. They apply map/unmap/protect batches with a park/ack/generation
  protocol.
- 16 KiB DIRECT/MIXED quartets exist because the PS5 maps at 16 KiB. MIXED blocks need translated memory guards
  (`SHARED_POST`).

That machinery compensates for three user-space facts:

1. **Syscall capture.** User space cannot take a guest's `syscall` away from the BSD table. The substitution
   attempt failed (README "Explicit exclusions"), and the translator exists because of that.
2. **Foreign page tables.** User space cannot write another process's page tables, so the target process has to be
   stopped and made to project for itself.
3. **No shared kernel address space.** This is why `docs/history/SHARED_KERNEL.md` needs a `shk_data` remap, arenas, shared
   kernel stacks, alias replay and supervisor forwarding.

In the kernel all three go away:

1. **Syscall capture.** `sysentvec` is a per-process syscall vector (Linuxulator: `sys/amd64/linux/linux_sysvec.c:700-719`).
2. **Foreign page tables.** Any thread can edit any pmap, and shootdown is synchronous.
3. **Shared address space.** KVA is global.

The measured precedent is `docs/history/SHARED_KERNEL.md` §1:

| Path | `getpid` p50 |
|---|---|
| Direct entry into the one LKL from a runner thread | 70–80 ns |
| Through `lkl_ext_user_stop` | 311 ns |
| Today's owner round trip (`getppid`) | 9.5 µs |

---

## 2. Architecture

```text
FreeBSD kernel (stock GENERIC natively; Sony kernel on PS5)
  RWX kernel pages: lkl-core.bin (one PIC image, self-relocating)
    header        magic, version, sizes, entry offsets, RELATIVE-reloc table, import/offset table slots
    lkl.o         LKL kernel (~9.2 MB text, ~3.8 MB data; SHARED_KERNEL.md §3.1)
    host layer    sem/mutex/thread/tls/timer/mem/time/jmp_buf/print/panic via imports
    vectors       lkl_ctl_vec (controller processes), common LP64 Linux vector (ELF64 and ELF32)
    projection    per-mm projector set {vmspace*}; pmap_enter/protect/remove via imports
    backends      virtio-blk on a vnode, host sockets on so*, console/log ring, vvar page, frame export
  LKL RAM         wired kernel pages (allocated through imports); pfn -> vm_page array
  Linux endpoints empty struct proc created by the core for each Linux thread group (child of kproc "lkl",
                  p_sysent = lkl_linux64_vec); 1 Linux task = 1 struct thread
  LKL kthreads    FreeBSD kthreads of one kproc "lkl" (incl. the endpoint reaper), large kstacks

Loaders (place the blob, nothing else)
  native: lkl_loader.ko   malloc(M_EXEC) pages, imports from linked symbols, offsets from offsetof,
                          one bootstrap syscall that installs lkl_ctl_vec in the caller
  PS5:    payload         RWX kernel pages (user capability), imports/offsets from firmware tables,
                          per-process handler install on itself

User space
  lklctl  controller process (p_sysent = lkl_ctl_vec): boot config, image fds, port forwards,
          console/log relay, RFB presenter, acct dump; asks Linux to SPAWN processes (never becomes one)
```

### 2.0 One core, two loaders

**Blob format.**

- `lkl.o`, the host layer and a short asm self-relocator are linked with `ld -pie -static --no-dynamic-linker`.
  `objcopy -O binary` produces the image, plus a table of `R_X86_64_RELATIVE` relocations.
- The build check rejects:
  - any other relocation type;
  - any undefined symbol;
  - any SSE, AVX or x87 instruction;
  - any red-zone access.
- LKL keeps `-fPIC` (`kernel/arch/lkl/Makefile:11-12`). Add `-mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-avx
  -msoft-float -fno-asynchronous-unwind-tables`. The red zone matters: kernel-mode interrupts push onto the current
  stack.
- `lkl.o` already has only `lkl_bug`, `lkl_printf` and `_GLOBAL_OFFSET_TABLE_` undefined (SHARED_KERNEL.md §3.1).

**Separation rule (user, 2026-11-11).** LKL/Linux and BSD stay separate:

- The blob contains no BSD source, and BSD's kernel image contains no LKL code.
- The blob reaches BSD only by calling BSD's existing entry points through the import table, just as `posix-host.c`
  calls BSD syscalls from user space today.
- LKL already abstracts the "bare metal" side of Linux behind host operations. Moving into the kernel converts each
  host operation from a userland call into the corresponding kernel call, essentially 1:1. No BSD kernel code or data
  is patched (Q4).
- Where BSD has a syscall implementation, the host layer calls that (`kern_*`/`sys_*`). Lower-level KPIs are used
  only where no syscall-level interface exists: sleep/wakeup, kthreads, callouts, pmap entries and endpoint creation.

**Import table: `struct lkl_kimports`.** These are function pointers, filled by the loader. FreeBSD is reached only
through them. The core targets the **FreeBSD 11** KPI, because the PS5 kernel is FreeBSD 11-based (Q3) and its
syscall dispatcher matches stock. Where 14.4 changed a signature, the native 14.4 loader supplies a small adapter
thunk. The PS5 loader passes raw addresses from your kernel dump.

| Area | Functions |
|---|---|
| Memory | BSD's page allocator in 16 KiB blocks (`kmem_malloc` / `vm_page_alloc` family, or the PS5 memory manager's BSD-backed path), `kva_alloc`, `pmap_qenter`, `malloc`/`free` |
| Sleep and locks | sleepq / `msleep` / `wakeup`, `sx_*`, `mtx_*` |
| Threads | `kproc_create` / `kproc_kthread_add`, `kthread_exit` |
| Timers | `callout_*` |
| Pmap | `pmap_enter`, `pmap_remove`, `pmap_protect`, or the 4 KiB entry path from Q2 |
| Process | `fork1`, `cpu_fork_kthread_handler`, `thread_alloc`, `cpu_copy_thread`, `thread_link`, `tidhash_add`, `sched_add`, `thread_exit`, `exit1`, `kern_wait6` |
| VM maps | `vmspace_exec`, `vm_map_insert` / `vm_map_remove` |
| Signals | `tdsignal`, `kern_sigaction` |
| FPU | `fpugetregs`, `fpusetregs` |
| Files (syscall level) | `kern_openat`, `kern_pread`/`kern_pwrite` (or `kern_preadv`), `kern_fsync`, `kern_close`, `fget`/`fdrop` for descriptors passed at `BOOT` |
| Sockets (syscall level) | `kern_socket`, `kern_bindat`, `kern_connectat`, `kern_listen`, `kern_accept`, `kern_sendit`, `kern_recvit`, `kern_setsockopt`/`kern_getsockopt`, `kern_shutdown`, plus `soupcall_set` for readiness |
| Time | `kern_clock_gettime` |
| Copy | `copyin`, `copyout` |

**Offset table: `struct lkl_kabi`.** These are field offsets and sizes, so the core never compiles against FreeBSD
headers:

- `proc.p_sysent`, `p_vmspace`, `p_emuldata`, `p_comm`, and the per-process handler handle (Q1). On the PS5 that
  handle is zeroed on fork, so the core rewrites it on every endpoint after `fork1` and before the child first
  runs;
- `thread.td_frame`, `td_pcb`, `td_emuldata`, `td_oncpu`, `td_proc`;
- `pcb.pcb_flags`, `pcb_fsbase`, `pcb_gsbase` and the `PCB_FULL_IRET` value;
- `vmspace.vm_pmap` and `vm_map`;
- the `trapframe` field offsets;
- `sysentvec` field offsets for the fields the core overrides: `sv_size`, `sv_table`, `sv_sendsig`,
  `sv_fetch_syscall_args`, `sv_set_syscall_retval`, `sv_trap`, `sv_onexit`, `sv_ontdexit`, `sv_flags`;
- `sysent` size and layout (`sysent.h:65-75`).

Native values come from `offsetof`. The PS5 values come from your kernel dump. `p_vmspace` (0x200) and `p_sysent`
(0xa00) are already known (`host/freebsd/runner_zygote.c:617`).

**Bring-up sequence (same on both platforms after the placement step).**

1. **Place.**
   - Native: `kldload lkl_loader.ko` reads `/boot/modules/lkl-core.bin` with `firmware(9)`/`vn_rdwr`. It copies the
     blob into `malloc(size, M_LKL, M_WAITOK | M_EXEC)` memory (`M_EXEC`: `sys/malloc.h:63`).
   - PS5: the payload writes the blob into RWX kernel pages it maps.
2. **Install the controller vector on the controller process.**
   - Native: `lklctl` calls the loader's bootstrap syscall, which is registered with `kern_syscall_register`
     (`kern_syscalls.c:126`).
   - PS5: the payload uses its per-process handler capability on itself.

   In both cases the effect is the same. The controller's `p_sysent` points to `lkl_ctl_vec`, built by cloning the
   process's current vector: it copies `sv_size` entries of `sv_table` and adds one entry at an unused slot,
   `LKL_SYS_CTL`, whose `sy_call` is the blob's `lkl_ctl_entry`. Every other native syscall still works, because the
   clone keeps the native `sv_fetch_syscall_args`.
3. **`LKL_CTL_INIT(kimports*, kabi*, flags)`.**
   1. The first call self-relocates the blob (static-PIE style: the relocator touches nothing through the GOT
      before relocation finishes).
   2. It copies in and validates the tables: version, size and a magic per table.
   3. It builds `lkl_linux64_vec` and `lkl_ctl_vec` from the native vector plus the kabi offsets.
   4. It returns. The native loader passes kernel pointers; the PS5 payload passes user pointers, which are copied
      in.
4. **Further control ops.** After that, control ops are `LKL_SYS_CTL(op, arg)`:

   | Op | Purpose |
   |---|---|
   | `BOOT` | cmdline, RAM size, image fds and netdev |
   | `HALT` | stop LKL |
   | `STATE` | BOOTING / RUNNING / HALTING / HALTED / DEAD |
   | `SPAWN` | ask Linux to create a process (`path`, `argv`, `envp`); returns the Linux PID or the Linux errno (§3.1) |
   | `WAIT` | Linux `wait4` on a SPAWNed process, through the Linux launcher task |
   | `LOG_READ` | drain the console/log ring |
   | `SNAPSHOT` | the existing `lkl_cpu_acct_*` / `lkl_ext_user_*_snapshot` / census entry points |
   | `FRAME_READ` | `copyout` of an exported DRM frame for the RFB presenter |
   | `RESET` | §5 |

**Why one path.** The PS5 kernel cannot be natively tested (KNOWN_FACTS 5). Here the PS5-only code shrinks to:

- the placement step;
- the table values;
- the per-process handler install.

All of it is data. Every instruction the PS5 executes in the blob has already executed natively.

### 2.1 Where LKL code and data live

- The code and data are blob pages: RWX on the PS5, `M_EXEC` natively. Linux init sections stay resident, because
  `free_initmem` is a no-op.
- `.data` and `.bss` are part of the image. `RESET` (§5) restores the pristine `.data` from a copy kept at the end
  of the blob, and zeroes `.bss`.
- The user-space host library (`liblkl-in.o`, `posix-host.c`, the user-space virtio backends) is not linked.

### 2.2 LKL memory

- **Allocation unit: 16 KiB blocks from BSD, subdivided by the core (user, 2026-11-11).**
  - On the PS5, the existing memory manager can defer to BSD for 16 KiB mappings. The core requests 16 KiB blocks from
    BSD and splits each into four 4 KiB LKL frames itself.
  - Native FreeBSD uses exactly the same scheme: it allocates aligned 16 KiB blocks (four 4 KiB pages) and splits
    them, so the allocator code the PS5 runs is the code native tests run.
  - The blocks are wired, allocated at `BOOT`, and mapped contiguously into KVA (`kva_alloc` + `pmap_qenter`) at
    LKL's `CONFIG_LKL_MEMORY_START`.
- **Frame lookup.** `lkl_ram_frame[pfn]` is `{block page, sub-index 0–3, physical address}`. Natively each 4 KiB
  frame also has its own `vm_page`, from `OBJT_PHYS`/unmanaged pages (`vm/vm_object.c:427-428`,
  `amd64/pmap.c:7179-7181`). On the PS5 a frame is a 4 KiB quarter of a 16 KiB BSD page, so installing it in a user
  pmap uses the Q2 mechanism. LKL "physical offsets" keep today's meaning.
- **Not quartets.** The 16 KiB block exists only for allocation from BSD. Linux sees independent 4 KiB frames and
  allocates, compacts and migrates them with stock behavior. User mappings are per-4 KiB (§4.2).
- **Kernel allocations.** Host `mem_alloc` uses imported `malloc`; `page_alloc` uses imported `kmem_malloc`.
- **Hosted vmalloc aliases** become `pmap_qenter` into a KVA window. The per-process replay log (`lkl_shk_alias_seq`,
  `alias_sync`; host_ops.h:312-320, 388) is deleted.

### 2.3 Threads

| LKL concept | In-kernel realization |
|---|---|
| External Linux user task | The FreeBSD `struct thread` that runs its user code. `td_emuldata` points to `struct lkl_ktask {handle, lkl_stack, entry jmp_buf, ...}`. `p_emuldata` points to `struct lkl_kproc {mm_id, ...}`. |
| Linux kernel threads | `kproc_kthread_add()` into kproc `lkl`, with large `pages` (§4.4) |
| LKL idle | One kthread on the idle semaphore. The C5 idle-fiber (SCHED_DESIGN.md §4.2) is not carried. |
| Timer and IRQ delivery | `callout` and socket upcalls set pending bits and `wakeup()` the `lkl-irq` kthread. That kthread takes the lease and runs `lkl_trigger_irq`. Non-sleepable contexts never take the lease. |
| `thread_self`/`thread_equal` | The `curthread` pointer |
| `tls_*` | A slot array in `struct lkl_ktask`, or a `td`-keyed hash for kthreads |
| Fibers, mailboxes, M:N carriers | Deleted. In 1:1 direct entry the calling thread is its task's host thread (SHARED_KERNEL.md §3.3). |

### 2.4 Controller process

- `lklctl` runs the control ops. It keeps the existing user-space pieces: `host/freebsd/console_server.c`,
  `display_rfb.c`, `display_presenter.c`, `config.c`, the acct dump and the PS5 log relay.
- Kernel paths never print. The log ring is drained with `LOG_READ` (the KNOWN_FACTS §0 STAGEJ3 lesson).
- After the one-time install, the PS5 payload uses no kernel read/write primitive. Every later operation is a control
  syscall, which removes the kern.proc walks and `sigbase_repair` primitives of KNOWN_FACTS 3 and 46.

---

## 3. Syscall entry and per-process Linux ABI selection

### 3.1 Process creation: Linux creates, the core supplies an empty endpoint

**Rule.** Every Linux process is created by Linux, in Linux's space:

- `fork`, `vfork` and `clone` run stock `kernel_clone` inside LKL. Linux creates the task, its COW `mm` (or the
  shared one), its descriptor table, credentials and signal state, and the child's start registers.
- `execve` runs stock binfmt inside LKL. Linux builds the new `mm`, maps the ELF and interpreter, lays out the stack
  and auxv, and produces the start registers.
- The first processes come from Linux too: PID 1 at `BOOT`, and `SPAWN`ed processes from a Linux launcher task.

Only after Linux has a task that is ready to enter user mode does the core create a native execution endpoint for
it. That endpoint carries no BSD state from anywhere:

- empty vmspace;
- empty FreeBSD descriptor table;
- fixed credentials;
- Linux registers.

It fills with pages lazily, by faulting against the Linux `mm` (§4.2). This is the existing external-user lifecycle
contract (IMPLEMENTATION_PLAN.md §3: "`FORK_CHILD` creates an empty native runner whose mappings are faulted lazily
from the child's COW `mm`"), and the existing `take_lifecycle`/`lifecycle_started` handshake (ext_user.h:87-102)
carries over unchanged.

**Not used:**

- `fork1()` of the Linux parent's BSD process. That is Linuxulator's `linux_fork`, which this plan does not follow.
- A BSD process that is forked by user space and then converted ("become Linux").
- FreeBSD `execve` or image activators.

**`lkl_endpoint_create(handle, kind)`** is the one function every creation path calls. `handle` is the retained
Linux task handle: `lifecycle.child` for fork and clone, or the new task itself for SPAWN and PID 1. Exec never
creates an endpoint; it resets the existing one (§3.5).

For `kind = PROCESS` (a new Linux thread group: fork, vfork, `CLONE_VM` without `CLONE_THREAD`, SPAWN, PID 1):

1. Call `fork1(lkl_kproc_td, {RFPROC | RFCFDG | RFSTOPPED})` with the core's `lkl` kernel process as the BSD
   parent. `RFCFDG` gives an empty descriptor table (kern_fork.c:419-422).
   - The parent is a kernel process, not the Linux parent's endpoint, so nothing user-visible is copied.
   - The precedents for kernel-originated user processes are `create_init`, which calls `fork1(&thread0, ...)` and
     then `cpu_fork_kthread_handler(..., start_init, ...)` (init_main.c:822-849), and `kproc_create`, which calls
     `fork1(&thread0, ...)` from arbitrary callers (kern_kthread.c:98).
   - Because the child is not `FR2_KPROC`, it is an ordinary user process: `P_SYSTEM|P_KPROC` are set only on
     that path (kern_fork.c:528-530).
2. While the child is stopped, set its `p_sysent` to `lkl_linux64_vec` (or `lkl_linux32_vec`) and its credentials to
   the ones captured at `BOOT`. Then call `cpu_fork_kthread_handler(td2, lkl_endpoint_start, ep)` and `sched_add`.
3. `lkl_endpoint_start` runs in the child, in kernel mode, as `start_init` does:
   1. `vmspace_exec(p, 0, VM_MAXUSER_ADDRESS)` (vm_map.c:4945) installs a fresh, empty vmspace, and the placeholder
      entry is inserted (§4.1).
   2. Every catchable FreeBSD signal is marked caught with `kern_sigaction` (kern_sig.c:800; §3.3–3.4).
   3. It sets `p_emuldata`/`td_emuldata` and `p_comm`, binds the Linux handle to this thread
      (`lkl_external_task_bind`), attaches the vmspace to the task's `mm_id`, and calls `lifecycle_started`.
   4. It writes the Linux start registers into the trapframe and sets `PCB_FULL_IRET`.
   5. It returns. `fork_exit` then runs `userret` and the thread enters user mode at the Linux RIP
      (kern_fork.c:1148-1218).

For `kind = THREAD` (`clone(CLONE_THREAD)`): a new FreeBSD thread is added inside the existing endpoint process of
that thread group (§3.5).

**Initial processes.**

- **PID 1.** `BOOT {init: "/sbin/init", argv, envp}` runs inside LKL:
  1. `lkl_external_task_claim_init`.
  2. The stock Linux `execve` of the init path from the LKL rootfs (`lkl_ext_user_exec_cpu_held`,
     ext_task_fibers.h:215).
  3. `lkl_endpoint_create(init, PROCESS)`.
- **`SPAWN {path, argv, envp}`** runs inside LKL:
  1. `lkl_external_task_clone` from a core-owned Linux launcher task (a Linux task with no endpoint, the Linux
     parent of spawned processes).
  2. The stock Linux `execve` in the new task.
  3. If exec failed: no endpoint is ever created, the task exits in Linux, and `SPAWN` returns the Linux errno.
  4. If exec succeeded: `lkl_endpoint_create(task, PROCESS)`, and `SPAWN` returns the Linux PID.

  During steps 1–2 the controller's thread is the Linux task's host thread, exactly as the supervisor thread is today.
  `lkl_endpoint_start` later rebinds the task to its endpoint thread. `WAIT` performs Linux `wait4` from the launcher
  task (`lkl_external_task_wait4`, external_tasks.h:105).

**Consequences:**

- ABI selection is per process, and the core sets it at endpoint creation. Nothing is inherited from a BSD parent.
  The controller never becomes a Linux process, and no Linux process is ever a FreeBSD descendant of the controller.
- The Linux vector has no FreeBSD table, so a Linux process can never reach a FreeBSD syscall. Other FreeBSD
  processes are unaffected.
- The FreeBSD parent of every endpoint is the `lkl` kproc. Its reaper kthread collects exited endpoints with
  `kern_wait6`, so no `proc_reparent` is needed. Linux parentage, wait and zombie state stay entirely in Linux.
- Earlier drafts' `execsw` activator and "become Linux" `EXEC` op are dropped.

### 3.2 x86-64 `syscall`

The standard path is `IDTVEC(fast_syscall)` (exception.S:525) → `amd64_syscall` → `syscallenter` →
`p_sysent->sv_fetch_syscall_args`.

**The vector must override `sv_fetch_syscall_args`.** Patching `sv_table` alone is not enough. The native fetch
reinterprets codes 0 (`SYS_syscall`) and 198 (`SYS___syscall`) as indirect syscalls (`amd64/trap.c:1076-1123`).
For a Linux process those codes are `read` and `lremovexattr`.

`lkl_fetch_syscall_args` follows Linuxulator (`linux_sysvec.c:139-171`):

- `tf_r10 = tf_rcx`: fast_syscall stored user r10 in `TF_RCX` (exception.S:546).
- `tf_rcx = tf_rip`, `tf_r11 = tf_rflags`: Linux's architectural rcx and r11.
- `sa->code = tf_rax`, and `sa->callp` is the single dispatcher entry.

`lkl_dispatch(td, args)`:

1. Convert the trapframe into `struct lkl_ext_user_regs` (ext_user.h:31-56, pt_regs order). `fs_base` and `gs_base`
   come from the pcb.
2. Switch to the task's LKL stack (§4.4). Arm the entry `jmp_buf` and `pcb_onfault` (§5).
3. Call `lkl_ext_user_stop(task, &regs, NULL, ...)`. It keeps today's semantics:
   - the x86-64 table (`entry.c:31`, 463 entries) and layout shims (`layout.h`);
   - the seccomp, audit and ptrace hooks (`entry.c:440`);
   - restart and signal frames (`signal.c`).
4. Copy the registers back. Update `fs_base`/`gs_base`. Set `PCB_FULL_IRET`, because sysret zeroes r8–r10
   (exception.S:590-597) while Linux preserves them (Linuxulator does the same at `linux_sysvec.c:210`). Return
   `EJUSTRETURN`.
5. On a positive return, run the lifecycle action (§3.5).

**xstate.** The ext_user contract changes to a lazy pull through `get_xstate`/`set_xstate` callbacks (imported
`fpugetregs`/`fpusetregs`). They are used only for signal frames, `rt_sigreturn`, ptrace regsets, exec reset and
clone. This avoids the 832-byte copy per call measured in SHARED_KERNEL.md §1.

### 3.3 Page faults and other CPU exceptions

**#PF, first choice: `sv_trap`.**

- `trap()` calls `p_sysent->sv_trap` for every user page fault before `trap_pfault` (amd64/trap.c:387-393). A return
  of 0 means handled.
- `lkl_sv_trap` reads `tf_addr` and `tf_err` and calls `lkl_ext_user_page_fault`. Linux `handle_mm_fault` then
  either:
  - installs the page through `pmap_enter` (§4.2); or
  - selects SIGSEGV/SIGBUS and returns the handler register image.
- It always returns 0, so FreeBSD `vm_fault` never handles the Linux range.

**#PF, route used if the PS5 vector has no `sv_trap` (§10 Q3).**

1. `trap_pfault` → `vm_fault` on the placeholder fails, which produces SIGSEGV. (Deviation: the placeholder is a NONE/NONE entry, not `MAP_NOFAULT`, whose faults panic; docs/KERNEL_LKL_KPI.md §0 item 9.)
2. `trapsignal` (kern_sig.c:2143-2151) calls `sv_sendsig`, because SIGSEGV is marked caught.
3. `lkl_sv_sendsig` sees `ksi_trapno == T_PAGEFLT` and the address. It resolves the fault through Linux exactly as
   above and returns to retry the faulting instruction.

This is still a standard hardware-trap path. **One path rule:** if the PS5 lacks `sv_trap`, the native build uses
this route too, so the native tests cover the code the PS5 runs.

**#UD, #GP, #DE, #BP, #DB, #MF, #XM.**

1. `trap()` → `trapsignal` → `sv_sendsig`. All synchronous signals are caught (§3.1).
2. `lkl_sv_sendsig` drops `ps_mtx` and the proc lock, as Linuxulator's `linux_rt_sendsig` does
   (`linux_sysvec.c:627-628`).
3. It calls `lkl_ext_user_fault(task, signo, code, addr, trapno, err, regs)`, and Linux builds the frame.

The kernel only reports what the CPU reported. There is no byte scanning and no emulation, with ONE narrow exception:

**Segment-emulation exception (user ruling, 2026-11-13: stock, unmodified Wine must run 32-bit Windows programs; the support lives in the core).**
Wine's WoW64 hard-codes three of Linux's GDT constants that a FreeBSD GDT cannot provide (docs/KERNEL_LKL_SEGMENT_ABI.md §4, §11): the 32-bit code
selector 0x23 and the 32-bit TLS selector 0x63. When a user thread takes `#GP` (trap `T_PROTFLT`) in 64-bit mode (`tf_cs` is the native 64-bit user code
selector), `lkl_sv_sendsig` may decode **only the one instruction at `tf_rip`**, and **only these forms**:

| form | bytes | accepted only when | Wine source (11.0) |
|---|---|---|---|
| far jump | `ff /5`, memory operand m16:32, no legacy prefix, REX without W and R | the m16 selector is 0x23 | `ljmp *(%r14)` in `unix_call_32to64`, the syscall return path and `BTCpuSimulate`, `dlls/wow64cpu/cpu.c` (to 32-bit mode through `cs32_sel`) |
| iretq | exactly `48 cf` | the CS slot of the popped frame is 0x23 | `iretq` after `movq cs32,8(%rsp)`, `dlls/wow64cpu/cpu.c` (context restore into 32-bit code) |
| mov to %fs | `8e /4`, register or memory source, optional `66`, optional REX (R clear) | the 16-bit value is 0x63 | `movw %ax,%fs` / `movw %dx,%fs` in the syscall dispatcher and its return, `dlls/ntdll/unix/signal_x86_64.c` (`fs32_sel`, `leave_handler`), `mov 0x90(%r13),%fs` in `dlls/wow64cpu/cpu.c` |

Anything else (another opcode, a prefix not listed, `lcall`, `lretq`, `iretd`, a selector value other than 0x23 / 0x63, an instruction that is truncated or
cannot be read, a fault taken in compat mode) takes the normal path above: Linux gets its `#GP`/SIGSEGV. There is no general decoder, no scanning of other bytes
and no fallback. The emulation itself is only the mapping of those two selector numbers to LDT descriptors the core owns (a 32-bit code alias per process and a
32-bit TLS alias per thread, written through the `modify_ldt` layer of the Linux mm, docs/KERNEL_LKL_SEGMENT_ABI.md §11). `int $0x80` is handled separately
(§3.6) and is not decoded.

**Wine transition patch (user ruling 2026-12-04; enabled by default, `lkl_wine_patch=0` opts out).** When the Linux side completes one of the emulated forms above it may,
only after a byte-exact comparison of Wine 11's own instruction sequence at a fixed offset before the decoded instruction (never a scan), make the next transitions of
that code not fault: P-FS rewrites the thread's own TEB DWORD that Wine's dispatcher loads into `%fs` (0x63 -> the thread's TLS alias), P-CS replaces the one 7-byte
`movl 0xbc(%r13),%edx` before wow64cpu's `ljmp *(%r14)` with `mov $cs32_alias,%edx; nop` in private executable memory, by a cross-modifying-code-safe page update.
Nothing else is patched; an unmatched case keeps the emulation.  Exact conditions: docs/KERNEL_LKL_SEGMENT_ABI.md §14.

### 3.4 Asynchronous Linux signals and FreeBSD-originated signals

**Task running user code on any CPU.** The arch hook `lkl_external_signal_wake` (external_tasks.h:80) calls
imported `tdsignal(td, LKL_KICK_SIG)` (kern_sig.c:2262). `LKL_KICK_SIG` is a FreeBSD signal number reserved
internally; FreeBSD signal numbers mean nothing to a Linux process. FreeBSD's own wakeup and IPI logic
(`tdsigwakeup`/`forward_signal`) gets the thread into `ast` → `postsig` → `sv_sendsig`. `lkl_sv_sendsig` then:

1. recognizes the kick;
2. calls `lkl_ext_user_resume()` (exit-to-user work: signal frame, stop, exit);
3. writes the registers back.

This replaces the earlier `ast_register(TDA_MOD1)` design. That API exists on 14.4 (subr_trap.c:221) but is not
known to exist in the PS5's base, and the signal route uses only standard signal machinery on both platforms. A
busy-looping thread receives Linux SIGALRM/SIGINT/SIGKILL this way, with no polling.

**Task blocked inside LKL.** Linux wakes it itself.

**FreeBSD-originated catchable signals.** These reach `lkl_sv_sendsig` through `postsig` (kern_sig.c:3513). They
become a Linux `kill()` on the tgid, and Linux decides delivery.

**FreeBSD SIGKILL/SIGSTOP.** A thread sleeping in LKL sleeps with `PCATCH`. When interrupted with SIGKILL pending, it:

1. queues a Linux SIGKILL for the tgid to `lkl-irq`;
2. re-sleeps without `PCATCH` until Linux returns `EXIT`;
3. calls `thread_exit`.

`sv_onexit`/`sv_ontdexit` count any process that exits before its Linux task does. Termination is always
Linux-driven, and no supervisor native kill exists (KNOWN_FACTS 1).

### 3.5 Lifecycle actions (`enum lkl_ext_user_action`, ext_user.h:71-80)

In every case, Linux has already done the semantic work inside LKL. The core only realizes the native endpoint.

- **`NEW_THREAD`** (`clone(CLONE_THREAD)`). Linux has created the thread in the existing thread group. The core adds
  a FreeBSD thread to that group's endpoint process, following `linux_clone_thread` (`linux_fork.c:283-339`):
  `thread_alloc(pages)`, `cpu_copy_thread`, then the trapframe set from `lifecycle.regs` and `fs_base` from
  `CLONE_SETTLS`, then `thread_link`, `tidhash_add`, `sched_add`. The new thread binds the child handle before it
  first enters user mode.
- **`FORK_CHILD`** (fork, vfork, and `CLONE_VM` without `CLONE_THREAD` such as posix_spawn). Linux `kernel_clone`
  has built the child task, its COW (or shared) `mm` and its registers. The core calls
  `lkl_endpoint_create(lifecycle.child, PROCESS)` (§3.1), which produces a new empty process under the `lkl` kproc.
  The child's vmspace attaches to the child's `mm_id`: a fresh COW `mm` for fork, or the parent's `mm` for
  `CLONE_VM`, which gives a second projector. Its pages arrive only by faults. The parent's BSD process is not forked,
  copied or touched. For vfork, Linux keeps the parent blocked inside LKL until the child execs or exits, as stock
  Linux does.
- **`EXEC_IMAGE_READY`.** Linux binfmt has already built the new `mm` and start registers in LKL, and Linux
  `de_thread` has already terminated the sibling tasks. The endpoint is reset in place, not replaced, because Linux
  keeps the same task and PID:
  1. Wait until the process's other FreeBSD threads have finished their `EXIT`. They already received it from
     `de_thread`.
  2. `vmspace_exec` gives a fresh, empty vmspace with a new placeholder. The old vmspace is detached from the old
     `mm_id`, and the new one is attached to the new `mm_id`.
  3. Load the start registers and update `p_comm`.

  No FreeBSD `execve` is involved, and no BSD state from the pre-exec image survives into the new image.
- **`EXIT`.** `thread_exit`, or `exit1` for the last thread. The `lkl` kproc is already the FreeBSD parent, and its
  reaper kthread collects the process with `kern_wait6`. Linux wait state is authoritative.
- **`DEFER_REHOME`, `DEFER_PROJECTION`, `DEFER_FLUSH_LOCK`.** Deleted.

### 3.6 i386 Linux processes (`int $0x80`): K8 validated on both native tiers

- ELF32/EM_386 processes use Linux's compat ELF loader, ia32 syscall table,
  signal frames and an ELF32 int80 vDSO. The native endpoint still uses the
  common LP64 vector; no separate FreeBSD32/Linuxulator personality is installed.
- `IDTVEC(int0x80_syscall)` → `ia32_syscall` → the existing fetch callback
  transports the i386 register ABI. The native entry stub identifies int80
  without decoding user instructions (the 14.4/11.4 proof is in
  `artifacts/contract-segabi/p5-1/`).
- Int80 from either ELF class reaches Linux's complete ia32 table. The old
  private 123/243-only dispatch is removed. The kernel strips the transport
  tag before seccomp, audit and ptrace.
- The vDSO exposes AT_SYSINFO/AT_SYSINFO_EHDR and uses int80, as Linux does
  without fast32 entry. Literal sysenter/compat-syscall support is excluded;
  no host MSR or IDT changes are made.
- Task address width is separate from code-segment width and syscall ABI.
  Native TLS uses one GS32 slot, actual ELF32 FS0 on exec, and Wine's own LDT
  fallback for its TEB. See `docs/IA32_COMPAT.md` for the approved deviations,
  explicit-target mm/LDT audit, real fixtures and current evidence.

---

## 4. External-user-mode semantics in the kernel

### 4.1 The vmspace of a Linux process

- One vmspace per FreeBSD process.
- One placeholder entry covers the Linux range: `vm_map_insert(map, NULL, 0, 0x1000, TASK_SIZE, VM_PROT_NONE,
  VM_PROT_ALL, MAP_NOFAULT)`. (Deviation, KPI §0 item 9: the call is `vm_map_insert(map, NULL, 0, 0x1000, TASK_SIZE, VM_PROT_NONE, VM_PROT_NONE, 0)`; a fault on a `MAP_NOFAULT` entry panics.)
  - It is accepted with no object (vm_map.c:1632-1634, 1670) and is never charged (vm_map.c:1707).
  - FreeBSD `vm_fault` fails on it. That is both the guarantee that only Linux decides mappings and the SIGSEGV
    entry used by the fallback route in §3.3.
  - FreeBSD `ptrace`/`proc_rwmem` cannot read Linux memory. Linux ptrace (`ext_user/ptrace.c`) is authoritative.
  - `vm_map_remove` at exit or exec runs `pmap_remove`, which clears the unmanaged PTEs.
- `LKL_EXT_USER_TASK_SIZE` (ext_user.h:9, `0xf000000000`, a runner-layout limit) becomes `0x7ffffffff000`. This
  removes the VA-ceiling class of KNOWN_FACTS 17.
- No FreeBSD shared page. Linux binfmt maps the Linux vdso and vvar (`ext_user/vdso.c`). The core writes the vvar
  time data, porting `src/lkl/time_page.c`.
- Ubuntu's Linux core-dump ABI requires `CONFIG_COREDUMP=y` and `CONFIG_ELF_CORE=y`, pinned in
  `config/required-kernel-options.txt`. The kernel host uses the existing Linux ptrace regset view for x86-64
  `NT_PRSTATUS`, `NT_PRFPREG` and `NT_X86_XSTATE` notes, including lazy native FP-state pulls; non-kernel
  library hosts retain their original ELF types. `fixtures/elf_core_dump.c` supplies known general-register,
  XMM and anonymous-stack data for a `kernel.core_pattern`/GDB guest check.
- External-user x86-64 exec selects a top-down mmap layout below the existing stack ceiling, with the pinned x86 stack gap,
  28–32 configurable mmap random bits (default 28), and 22 random stack-page bits. `ADDR_COMPAT_LAYOUT` or
  `vm.legacy_va_layout` selects bottom-up at one third of the guest limit; an unlimited stack only clamps the gap.
  PIE programs with an interpreter start at two thirds of that limit; interpreter-less ET_DYN loaders use mmap placement.
  Linux `ADDR_NO_RANDOMIZE` and `kernel.randomize_va_space` remain authoritative. Non-external library-call tasks retain
  their original bottom-up layout and host-pointer ABI. `fixtures/mmap_layout.c` compares placement classes and real
  `/proc/self/maps` with ordinary x86-64 Linux; `fixtures/static_pie_low_base.c` covers a low fixed reservation after loading.
  `MAP_32BIT` uses the x86 randomized 1–2 GiB search window in either layout, honors valid low address hints, and never
  falls back to high addresses on exhaustion; `MAP_FIXED` overrides that constraint.

### 4.2 Projection

| Event (today's `lkl_ext_user_projection_ops`, ext_user.h:174-191) | In kernel |
|---|---|
| `attach` | Add the vmspace (with a reference) to `lkl_kmm[mm_id].projectors`. **The native projection unit is a direct 4 KiB PTE on every platform.** User finding, 2026-11-11: the GameOS VM manager allocates a "16 KiB page" as a group of four 4 KiB units, not as one 16 KiB unit. So the hardware entries are 4 KiB, and the core can install, protect and remove them one at a time. Whether that goes through Sony's pmap or through direct PTE writes is still Q2. |
| MAP (native fault) | `pmap_enter(pmap, va, lkl_ram_page[pfn], prot_from_linux_pte, flags, 0)` in the faulting vmspace only. It runs under the lease and Linux's mmap/PTL ordering, so resolve-then-install is atomic against revocation. |
| UNMAP, COW replacement, PTE change | `pmap_remove` on every projector. It returns after shootdown to the CPUs in `pm_active`. A later access faults back into Linux. |
| PROTECT (downgrade) | `pmap_protect` on every projector |
| Upgrade | Lazy, through the next fault |
| `release`/`release_exit` | Drop the vmspace from the set |
| `flush_ready`, `translation_*`, PARK | Deleted |

**Rules kept:**

- Writable mappings are installed only on a write fault of a writable, dirty Linux PTE.
- `page_mkclean` produces PROTECT.
- `mm_pte_notifier.inc` stays the only source of revocations.

**Projection model with direct 4 KiB entries:**

- Every Linux 4 KiB PTE maps 1:1 to one native 4 KiB entry with Linux's exact R/W/X.
- There are no blocks. Absent or `PROT_NONE` pages stay unmapped, and guard pages keep trapping.
- There is no permission union, no scratch page and no private-copy redirect.
- **Quartets are removed (user, 2026-11-11):**
  - the `mm_blocks.inc` block table and the DIRECT/MIXED/EMPTY classification;
  - `lkl_quartet.h`;
  - the quartet-only zone, grouped order-2 allocation and quartet-atomic migration and tickets;
  - the 16 KiB native contract and `LKL_STRICT_GRANULE`/`LKL_FORCE_GRANULE`.

  Linux allocates, compacts and migrates with stock 4 KiB behavior.

**Removed:**

- translated guards and `SHARED_POST`;
- maintenance leases, parked or stale endpoints, generation publication;
- M:N invariants I1–I8 (docs/history/mn-invariants.md);
- reconcile/ghost repair (`mm_reconcile.inc` block revoke; KNOWN_FACTS 39).

**Executable pages.** Guest text executes natively from the projected LKL RAM page with the Linux X bit. The rule
"guest text NX + validated RX fragments" (README "Linux execution") is retired.

**Accessed/dirty.** Dirty tracking is exact, because writable mappings are installed only by faults. Accessed
tracking reads the native bit: Linux's test-and-clear-young (`asm/pgtable-mmu-3level.h`) reports the software bit OR
the native accessed bit of every projector (projection op `young`, lock-free, no flush) and clears both; a MAP sets the
native bit only when Linux's entry is young, and an identical re-projection leaves the native entry alone.

### 4.3 uaccess

Unchanged:

- LKL never dereferences user VAs. `uaccess.c` walks Linux page tables into LKL RAM, calls `handle_mm_fault` on a
  miss, and keeps Linux partial-copy and `-EFAULT` semantics.
- `lkl_phys_cmpxchg` stays a real atomic (uaccess.c:95-106).
- SMAP stays on. A stray direct user access is fatal (amd64/trap.c:823-826), so
  `lkl_ext_user_raw_pointer_forbidden` remains the guard.

### 4.4 Stacks

- Linux depth plus IRQ work on the lease holder's stack exceeds a 16 KiB kstack. **[INFERENCE]** The real size is
  measured at K1 with the watermark technique (`tests/runner_stack_watermark_host.py` pattern).
- Each external task gets its own LKL stack with a guard page. The dispatcher, the fault entry and `sv_sendsig` switch
  to it through `lkl_call_on_stack` (from `shk_call_on_stack`, SHARED_KERNEL.md §3.3).
- LKL kthreads are created with that stack size directly.

---

## 5. Loader, memory, scheduling and locking constraints

**Load, reset and unload.**

- **Placement does nothing else.** `LKL_CTL_INIT` registers no global hooks, so there is nothing to deregister.
  Vectors are per process.
- **Lifetime rule.** Blob pages are never freed while anything can reach them:
  - any process whose `p_sysent` is a blob vector: controllers, endpoints, and endpoint zombies before the reaper
    collects them;
  - any LKL kthread;
  - any armed callout or upcall.
- **Native unload.** `kldunload lkl_loader.ko` returns `EBUSY` until state is HALTED or DEAD-drained and every
  counter above is zero.
- **PS5.** The blob stays resident for the console session; its pages are never freed.
- **`RESET`.** Allowed only in HALTED or DEAD-drained state. It restores pristine `.data`, zeroes `.bss` and frees LKL
  RAM, so a new `BOOT` is a fresh LKL with no reload. This is the PS5 restart path.
- **Rediscovery.** A relaunched payload finds the resident blob from the kernel address recorded at install in a
  controller-owned file, verifies the magic, and re-installs `lkl_ctl_vec` on itself. That is the only kernel read the
  payload ever performs after install.

**Memory.**

- LKL RAM is wired and sized by `BOOT`.
- Natively, `vmstat -m` `M_LKL` returns to 0 after `RESET` and after unload.
- PS5: 16 KiB blocks obtained through the existing memory manager's BSD-backed path (§2.2). The size comes from
  `BOOT`.

**Locks.**

| Lock | Kind | Rule |
|---|---|---|
| CPU lease (`cpu.lock` + `cpu.sem`, cpu_lease.inc) | `sx` for host mutexes; sleepqueue semaphore for `sem_*` (the `host/freebsd/lkl_host_sem.h` word protocol) | The lease is sleepable. There is no spinning and no spin code (deleted 2026-11-21: `lkl_cpu_spin_configure` and the spinner / direct hand-off machinery are gone; KNOWN_FACTS 4/26). |
| Per-`mm` projector set | `sx` | Order: lease → projector set → pmap internals |
| FreeBSD proc, `ps_mtx`, map, object, vnode and sockbuf locks | — | Never held across an LKL entry. `sv_sendsig` drops the proc lock and `ps_mtx` first. |
| callout, soupcall, `bufdone` | — | Never take the lease. They set bits and call `wakeup()`. |

- `pmap_enter`, `pmap_remove` and `pmap_protect` are called with the lease held. They take only internal mutexes.
- Development may use any kernel in the FreeBSD VMs (user, 2026-11-11), including `WITNESS`/`INVARIANTS` debug
  kernels for lock-order proofs.

**Scheduling.**

- Linux user threads are ordinary ULE threads. Linux's scheduler only arbitrates the one LKL CPU, so serialization is
  unchanged.
- Lease waits are sleeps that do not change priority (`msleep` priority 0). The lease holder keeps the thread's
  existing priority. Userland priority is already set by the user and is not touched.
- Raising kernel-side priority is not part of the plan. If native K6 measurements show lease convoys, a priority
  change would be proposed separately, with a written starvation and killability argument, before any PS5 run.
- Linux nice and affinity are not mapped in K0–K7.
- Native user time is charged into Linux `utime` from `td_uticks` deltas. LKL kernel time comes from `cpu_acct.inc`.

**Failure containment (tested at K1).**

1. `lkl_bug` and the `panic` host op set DEAD and longjmp to the entry `jmp_buf`. They never call FreeBSD `panic()`.
2. Kernel-mode exceptions in LKL code — page faults (amd64/trap.c:895-907, :823-826) and #GP/#SS/#NP
   (trap.c:545-547) — land on the DEAD pad through `pcb_onfault`. Host ops that call `copyin`/`copyout` re-arm it.
3. Not containable, and therefore a FreeBSD panic (R1):
   - faults with `td_critnest != 0` or spin locks held (trap.c:791-796);
   - SMAP violations;
   - double faults and stack overflow;
   - wild writes into FreeBSD memory.
4. DEAD wakes every LKL sleeper:
   - external threads longjmp to their entry and call `exit1(SIGKILL)`;
   - kthreads longjmp to their trampoline and `kthread_exit`;
   - core-owned locks are force-released;
   - `STATE` reports DEAD, and `RESET` or unload is then allowed.
5. No printing from LKL, fault, fork or mm paths. Counters plus the `lklctl` dump only.
6. A lease watchdog counts hold time. A default-off knob may declare DEAD. It never auto-kills.
7. FreeBSD process exit always follows Linux exit (§3.4). There is no containment walk and no quarantine (KNOWN_FACTS
   1, 37).

---

## 6. Staged milestones

Every stage has a native test with `lkl_loader.ko` and the same `lkl-core.bin` the PS5 runs. The test runs on two
VM tiers:

- **FreeBSD 11.4** (amd64, from the official FreeBSD archive): the same kernel generation as the PS5, for KPI
  fidelity.
- **FreeBSD 14.4 GENERIC:** the existing acceptance VM.

A stage passes only when both tiers pass.

**Rules for every stage:**

- Tests run in the disposable VM (README "Reproduce the VM").
- Records are JSON with the real exit status and `timed_out`.
- Each stage is a separate reviewed change.
- Test-only control ops sit behind one default-off build knob, `LKL_CORE_TEST=0`.

### Host-only regression manifest

`tests/core_host_suite.json` is the permanent host-suite registry; do not rely on discovering only Python drivers.
It also includes the direct `core/vec/test/run.sh` and `core/proc/test/run.sh` suites in plain, ASAN and UBSAN modes,
each of which builds and executes both FreeBSD 11.4/14.4 mock-layout variants.
The vector suite also runs TSAN through `setarch x86_64 -R` to cover concurrent trace-slot
publishing and reading; the old volatile record-word accesses trigger a TSAN data-race report.
The process fixture's leak mutant is also registered: a deliberate dropped allocation must be reported by LeakSanitizer,
so making the clean fixture's mock objects reclaimable cannot silently disable leak detection.

`tests/core_build_guard_host.py` checks the container build lifecycle without starting Podman:
`core/build/build.py` gives each container a unique name and a hard two-hour Podman/runtime wall bound.
A detached guard opens a pidfd for the invoking builder; if that process dies, or the deadline expires,
it stops only that named container and records a nonzero result. The native-toolchain path is unchanged.
This prevents abandoned `make core-blob-native` containers from running indefinitely after an owner exits;
it does not claim an internal GNU make cause for previously killed, unsampled CPU-bound processes.

Run it with `python3 tests/run_core_host_suite.py --output "artifacts/host-$(date +%s%N)"`.
The K6 simulation consumes a real getppid provenance record (`--provenance PATH`, default
`build/core-k6-tools/getppid-linux.provenance.json`). Repeat `--only NAME` to select registered tasks.
The runner refuses an existing output directory and retains each command's real status, timeout, stdout and stderr;
bank any previously cited mutable build outputs before a full run reuses them. Direct subsystem builds use unique
invocation-local output paths. Host models never qualify native FreeBSD, a release blob or the PS5:
sealed closure checks and the native milestone runs below remain separate requirements.

### K0 — Blob and loader

**Deliverable.**

- A `CONFIG_LKL_HOST_FREEBSD_KERNEL` flag set.
- `core/` with the host layer skeleton, the self-relocator, a blob header and the import/offset table definitions.
- `kmod/lkl_loader/`: `bsd.kmod.mk`, `malloc(M_EXEC)`, the table fill, and a bootstrap syscall that installs
  `lkl_ctl_vec`.
- `INIT`, `STATE` and `RESET` ops.

**Native test.**

- `tests/core_blob_closure_host.py`:
  - only `R_X86_64_RELATIVE` relocations;
  - no undefined symbols;
  - no xmm/ymm/zmm/x87 instructions;
  - no red-zone stores;
  - header and table versions consistent.
- `scripts/core-k0.py`, repeated 50×:
  1. load;
  2. install `lkl_ctl_vec` on a test controller;
  3. `INIT` (self-relocation, then table validation);
  4. `STATE` returns BOOTING;
  5. confirm the controller's native syscalls still work: a syscall-sweep subset of `fixtures/ps5-syscall-sweep`,
     including syscall numbers 0 and 198;
  6. exit the controller;
  7. unload.

  Pass condition: `M_LKL` is 0 after each cycle.
- Before normal cycles, `scripts/core-k0.py` tests zero-length, short-header, truncated,
  wrong-protocol and out-of-range-entry blobs. Each `MOD_LOAD` returns `EINVAL`
  (visible as `ENOEXEC` from `kldload`), leaves no module, bootstrap syscall or
  `M_LKL` allocation, and is followed by a successful load of the restored blob.
  The failed-load `MOD_UNLOAD` callback must not touch a destroyed loader lock.
- The K0 JSONL ends with a `kind: "summary"` record containing the blob SHA-256,
  completed rejection cases and cycles, the actual exit status, any failure and
  `qualified` (a real core blob with at least 50 successful cycles).
- `tests/core_k0_driver_host.py` exercises the summary on success, malformed
  rejection, failed native cycle, short diagnostic and stand-in modes; it is
  a simulated harness test, not VM evidence.

### K1 — LKL boots in the kernel

**Deliverable.**

- Host ops: sem, mutex, thread, tls, timer, time, jmp_buf and mem.
- RAM.
- `lkl-irq`.
- virtio-blk over a vnode (`vn_rdwr` on an fd passed in `BOOT`).
- The log ring.
- `BOOT`, `HALT` and `LOG_READ` ops.
- DEAD handling.

**Native test: `scripts/core-k1.py`.**

1. **Boot and VFS check.** Boot the authenticated Ubuntu image (README "Authenticated Ubuntu root filesystem") read-
   only. Run an M1-equivalent VFS record through test-hook host syscalls: stat and read `/etc/os-release`, then write
   and fsync on a scratch overlay. Then `HALT`, `RESET`, boot again; repeat ×20 and unload.
   On test blobs, check `snapshot core` before HALT (and before a live
   DEAD injection): `irq_lease_violations` must be zero when the field exists;
   record the concurrent/free/caller counters on failure. Production images
   do not require this test-only snapshot.
   The live utime probe's scratch result is read at `/mnt/ut.json` inside
   the launcher's chrooted mount namespace; `/root/mnt` is not that mount.
2. **Fault injection.** Inject an `lkl_bug`, a NULL dereference and a non-canonical #GP into LKL. Each must end in
   DEAD, `RESET` and unload must succeed, the VM must stay alive (uptime, sshd), and there must be no panic.
3. **Stack depth.** Record the stack high-water mark for §4.4.
4. **Production image.** `--production --blob build/core/lkl-core.bin` uses the
   sealed production bundle and native loader without test hooks. Each cycle
   mounts the authenticated Ubuntu root and scratch disk, spawns a Linux shell
   to read `/etc/os-release` and write/read a scratch proof, waits for its
   successful exit, then halts, checks scratch integrity, resets and unloads.
   The JSONL summary records the blob SHA-256, actual exit status, failure and
   qualification; fault injection and test-only operations remain exclusive to
   the test-blob mode.
   `tests/core_k1_driver_host.py` covers the production shell SPAWN/WAIT,
   rejection of a failed Linux child and 20-cycle summary qualification with
   a simulated harness; it is not a native VM result.
   The sealed 14.4 memguard tier is selected with `--tier 14m --memguard`;
   `--memguard` sets and verifies `vm.memguard.desc=lkl` before module load,
   while the tier selects the debug kernel with `DEBUG_MEMGUARD`.
   A private regression can use `--debug --live-only --cycles 1` to run only
   live-HALT and live-DEAD-drain with an explicit nonqualifying summary; repeat
   the invocation for independent teardown/unload observations.
   For a private production leak diagnosis, `--debug --production --alloc-audit
   --native-export build/hostops-v12c/export` enables the blob's allocation
   audit and records post-HALT and post-RESET ring output per cycle. Run the
   same production blob without `--alloc-audit` to check the uninstrumented
   teardown; neither private diagnostic qualifies an archived release.

### K2 — First Linux ELF

**Deliverable.**

- The 64-bit vector: fetch override, dispatcher, and the page-fault entry (`sv_trap`, or the §3.3 route per Q3).
- `SPAWN`/`WAIT` and the Linux launcher task.
- `lkl_endpoint_create(PROCESS)`: `fork1` from the `lkl` kproc, `lkl_endpoint_start`.
- Projection.
- `EXIT` and the reaper.

**Native test: `scripts/core-k2.py`.** Static fixtures from `build/boundary-fixtures/%-linux` (Makefile:853):

- a write/exit_group hello;
- `fixtures/ext_user_mm.S`;
- `fixtures/systemd_service_proof.S`.

Checks:

- exit status;
- Linux console output;
- Linux PIDs;
- counters showing every syscall went through `lkl_dispatch`;
- a Linux `read` (syscall number 0) is served by Linux;
- `procstat -v` shows only the placeholder;
- endpoint provenance: the FreeBSD parent is the `lkl` kproc and not the controller; `procstat -f` shows no
  FreeBSD descriptors; credentials are the BOOT credentials;
- a `SPAWN` of a missing path returns `ENOENT` with no FreeBSD process ever created (process-creation counter
  unchanged);
- the process tree has no runner and no supervisor.

### K3 — Threads, signals, FPU

**Deliverable.**

- `NEW_THREAD`.
- The `tdsignal` kick route.
- The `sv_sendsig` exception route.
- FreeBSD-signal conversion.
- Lazy xstate.
- `arch_prctl`.

**Native test.**

- Existing fixtures: `fixtures/linux_signal_frame.S` and `fixtures/process_timer_abi.S`.
- New `fixtures/kmod_threads.c`:
  - pthreads;
  - cross-CPU futex;
  - `pthread_cancel`;
  - a busy loop interrupted by SIGALRM (the kick route);
  - SIGSEGV/SIGFPE/SIGILL handlers with `rt_sigreturn`;
  - AVX preserved across handlers.
- The thread-signal regression from IMPLEMENTATION_PLAN.md §3.
- From FreeBSD: `kill -TERM` reaches the Linux handler, and `kill -9` leaves zero FreeBSD and zero Linux tasks.

### K4 — Process lifecycle and multiple `mm`s

**Deliverable.**

- `FORK_CHILD` through `lkl_endpoint_create`: fork, vfork and `CLONE_VM` children, each a fresh empty process under
  the `lkl` kproc.
- `EXEC_IMAGE_READY` as an in-place endpoint reset (`vmspace_exec` after sibling `EXIT`s).
- Multi-projector revocation.

**Native test.**

- `fixtures/ext_user_lifecycle.S`.
- **Provenance and isolation checks** in a new fixture, `fixtures/kmod_fork_provenance.c`:
  - The parent runs a FreeBSD-invisible setup first: it touches pages, sets `FS` via `arch_prctl`, and opens
    Linux files.
  - After `fork`, the child's FreeBSD process must have the `lkl` kproc as its parent, no FreeBSD descriptors, and
    an initially empty pmap: the resident count before the child's first fault is 0, read through `SNAPSHOT`.
  - The child must still see all parent memory through COW faults, its Linux descriptors and its TLS.
  - After `execve`, the same FreeBSD PID has a fresh vmspace (old mappings gone), the Linux PID is unchanged, and
    `p_comm` is updated.
  - A core counter proves `fork1` was only ever called with the `lkl` kproc's thread as parent.
- The README immediate-exit/reap regression (`reap_exit_race.c` is absent from `fixtures/`; rewrite it as a Linux
  fixture): 200 fork/reap.
- New `fixtures/kmod_mm_revoke.c`:
  - Thread A loops reading and writing a page.
  - Meanwhile a sibling thread and a vfork child (second vmspace, same mm) perform `munmap`, `mprotect(PROT_READ)`,
    a `MAP_FIXED` replacement and a COW break.
  - A must immediately get SIGSEGV or see the new page.
- MAP_SHARED coherence across two processes, and SIGBUS after truncate.
- **M5 gate:** two independently `SPAWN`ed processes share one LKL filesystem with separate `mm`s and descriptor
  tables.

### K5 — Host bridges

**Deliverable.**

- `core/net/net_sock.c`: host sockets over `kern_*`/`so*` plus upcalls. Bind
  the guest's TCP/UDP port on the host and propagate native failures; a
  zero port reports the host's ephemeral assignment.
- The vvar page.
- The `FRAME_READ` op plus the `lklctl` RFB presenter.
- PTY/console relay.

**Native test.** Existing gates, rerun on this backend:

- `make probe-tty-pty-abi`;
- the socket gate (IMPLEMENTATION_PLAN.md §3);
- `scripts/probe-ubuntu-network-package.sh`;
- `scripts/probe-lkl-drm-rfb.sh`.

### K6 — Ubuntu acceptance on native FreeBSD

**Deliverable.** A PID 1 boot profile in `lklctl`.

**Native test.**

- `scripts/run-ubuntu-pid1-acceptance.py --runs 2`, with PID 1 created by Linux at `BOOT {init: "/sbin/init"}`.
  Afterwards `HALT`, `RESET` and unload must succeed, and `M_LKL` must be 0.
- `fixtures/ps5-syscall-bench`: `getppid` p50 reported against today's 9.5 µs. The target is ≤1 µs, an estimate,
  not a gate.

### K7 — Cutover

**Deliverable.** Delete everything in §7. Update README, IMPLEMENTATION_PLAN.md and the Makefile. AGENTS.md is
updated by its owner (§9).

**Native test.**

- `tests/kmod_no_translator.py`: the tree builds, and no deleted file or symbol remains.
- `scripts/run-nightly-matrix.py` on this backend returns every smoke row at status 0: one VM per tier on the production blob (`scripts/core-smoke.py`, ≤ ~15 min wall).
  `--full` (per-gate rows, both blobs) and `--include-k6` are on-demand.

### K8 — i386 Linux processes (implemented; 14.4/11.4 compatibility gates pass)

**Deliverable.** Linux compat ELF/syscall/signal machinery, int80 vDSO,
compat address limit and lifecycle/debugger support through the common vector.

**Native acceptance.** On 14.4 and 11.4: static/dynamic i386 fixtures, raw FS0
after exec from both parent ABIs, signals, pthread TLS/LDT migration, ptrace,
mixed-width fork/clone/exec/SSH pressure and the i386 loader --version.
Stock apt Wine9 must run wineboot and a PE32 hello; existing x64 and Wine11
WoW64 smoke paths and exec/signal interface checks must remain passing.

**Measured (2026-11-15, private16).** Matching TEST and production blobs pass
all of the above gates on both tiers, including 24 GS/LDT workers alongside
256 compat and 1024 x64 fork+execs and 32/32 fresh SSH connections. Native
interface cases pass 19 IDs per tier (194 checks on 14.4, 134 on 11.4).
All TEST workers are observed on both native CPUs after forced affinity
changes; production snapshots omit TEST-only migration fields. Final endpoint,
fork and exec failure counters are zero. Evidence and exact source/blob/loader
identities: `artifacts/ia32/loader8-handoff.json` and `docs/IA32_COMPAT.md`.
The integration owner's full frozen host/checkpoint suite remains separate.

### PS5 track

The PS5 runs the identical `lkl-core.bin` from the matching K stage, after that stage has passed on both native tiers.

**Console runs.** Each step goes through `ps5/console.py` with the idle-baseline check; tell the user when a run leaves the console needing
a restart. The core's log ring and counters are read through `lklctl`, and the ring sits at a kernel address recorded in the blob header, so a
kernel crash dump contains it and the crash-dump tooling (`ps5/recover-crash-keys.py`, `ps5/receive-kernel-data.py`) can extract it.

| Step | Content |
|---|---|
| **P0 (offline)** | From the FreeBSD 11-based kernel dump:<br>- the PS5 `lkl_kimports` addresses and `lkl_kabi` offsets: `p_vmspace` 0x200 and `p_sysent` 0xa00 are known, and the per-process handler handle is added (Q1);<br>- whether `trap()` calls `sv_trap` (open Q3 remainder).<br>A host-side checker compares every PS5 table field against what the blob's version requires. No console run. |
| **P1** | Place the blob in RWX pages, install `lkl_ctl_vec` on the payload, `INIT`, `STATE`, run a syscall-sweep subset through the cloned vector, then exit. Proves self-relocation, the table values, and that the payload stays killable. |
| **P2** | K1 on the PS5: boot, mount, `HALT`, `RESET`, boot again |
| **P3** | K2 hello through `SPAWN`. This is the first PS5 run that creates a process from kernel context (Q13). |
| **P4** | K3 and K4 fixtures |
| **P5** | Ubuntu PID 1, then the desktop workload |

### 6.W Wine milestone (user test goal; OPEN: W1-W2 passed on 14.4, W3 not yet; fixes ship from v16.2 except the P0 below)

**Goal.** Windows software runs under Wine in the Ubuntu guest, under the in-kernel LKL: Wine is an ordinary Linux userland program, so it exercises the same
core/kernel interfaces as any heavy guest, with a harder profile than a browser (wineserver over unix sockets with SCM_RIGHTS, the preloader's low fixed mmaps,
`arch_prctl` + gs-based TEB, signal-based exception handling with `sigaltstack`/`SA_SIGINFO` and `ucontext` edits, shared-memory and futex patterns, inotify).
No Wine special-casing anywhere: every failure is root-caused to the core or kernel interface responsible, reproduced by a minimal fixture that fails today,
and fixed in that interface (or handed to its owner: proc/signals/exec/vec, mm/host/net, build/config).

**Harness.** `scripts/core-interactive.py up --slot N --tier {14,11} --blob <production blob> --disk-size 16G`, then every step is run over the guest ssh with its
real exit status and output banked under `artifacts/wine-<ts>/` (`NN-name.out/.rc/.time`).  Tier 14.4 first, 11.4 after 14.4 passes.

| Step | Content | Gate |
|---|---|---|
| **W1** | `apt-get install -y wine64 xvfb winbind cabextract mingw-w64` (64-bit Wine only); `wine64 --version`; `WINEDEBUG=-all xvfb-run wine64 wineboot --init` | exit 0, a `~/.wine` prefix with `system.reg`/`user.reg`, wineserver exits when the last client does |
| **W2** | `wine64 cmd /c echo hello`; a mingw-w64 C program (`x86_64-w64-mingw32-gcc`) that runs threads, file I/O, TCP sockets and a structured (SEH) exception | prints the expected lines, exit 0 |
| **W3** | Windows Firefox x64 installer silently (`/S`) under `xvfb-run`; `firefox.exe --version`; a headless page load (`--headless --screenshot` of a local page) | installer exit 0, version printed, screenshot is a valid PNG of the right size |
| **W4** | The same on 11.4 | same gates |
| **W5 (later)** | 32-bit Wine (i386 multiarch, WoW64) | W1-W3 with `wine` 32-bit |

**Failure protocol (every step).** Capture first: `lklctl snapshot census`, `snapshot core --threads`, `snapshot ext-user` (the lockless counters), `lklctl logs`, and Wine's
stderr with a targeted `WINEDEBUG` channel (`+process,+server,+seh`, `+virtual` for mmap layout).  Then reduce to a fixture without Wine (a C program using only the
syscall pattern) in `tests/` or `fixtures/`; the fixture must fail before the fix and pass after.

**Found so far.** (1) v16.1 P0, fixed in v16.1 (HostOps): `fixtures/mm_write_only.c` — a PROT_WRITE-only mapping + write panicked the core (kernel `lookup` stripped READ, the host
`one_op` MAP refused a MAP without READ); wineserver64 hit it in `wineboot --init`.  (2) The Windows Firefox installer and its MSI are 32-bit programs; 32-bit Linux exec is
milestone K8 (deferred, §3.6), so a 64-bit-only Wine cannot run them: W3 proceeds with the 64-bit `firefox.exe` unpacked from the installer (7z) until K8.

**Status 2026-11-13 (14.4 and 11.4, blob hostops-wo2 8ebee047).** W1, W2 PASS; W3 PASS for `firefox.exe --version` and the headless screenshot with the 64-bit `firefox.exe` unpacked from the
installer (7z): the 1366x768 PNG is byte-identical to native Wine's on the host; the silent INSTALL step is blocked by K8 (the installer stub and the MSI are 32-bit programs; `/usr/lib/wine/wine`
is an i386 ELF).  Open: an intermittent Firefox shutdown hang (AsyncShutdown timeout on the formautofill extension startup, ~1/3 of runs on LKL, 0/18 native); evidence and control experiments in
`artifacts/wine-20261113T053152/flake/FINDINGS.md`.  W4 (11.4) passed with the same steps.

**Acceptance.** Windows Firefox installs silently and renders a headless screenshot on BOTH tiers (14.4 and 11.4), with the guest and core healthy afterwards
(census clean, lease free, `HALT=0 RESET=0 UNLOAD=0` at shutdown).  Results are banked in `artifacts/wine-<ts>/` with a `SUMMARY.md` per tier.

---

## 7. What carries over and what is discarded

### Carries over

**LKL kernel tree `kernel/` at `d0f76a77`.**

- Generic mm, vfs and net.
- From `arch/lkl/kernel/ext_user/`:
  - `entry.c`: x86-64 table, layout shims, seccomp/audit/ptrace hooks;
  - `signal.c`, `ptrace.c`, `uaccess.c`, `vdso*`;
  - `process.c`, with actions reduced to RESUME / EXIT / EXEC_IMAGE_READY / NEW_THREAD / FORK_CHILD, and the
    `take_lifecycle`/`lifecycle_started` handshake (Linux creates the task; the core publishes the endpoint);
- `mm_fault.inc`, `mm_pte_notifier.inc` and `mm_projection.inc` (op generation only, now applied synchronously).
- `external_tasks.c` with `external_process`, `external_signals` and `external_files`: claim_init, the Linux
  launcher-task clone, bind, wait4, exec, robust lists and tid callbacks.
- `cpu.c`/`cpu_lease.inc` without spinning.
- `threads.c` host-task switching.
- `cpu_acct*` and observability, as `SNAPSHOT` ops.
- The `host_socket.c` protocol.
- The `-fPIC` build mode.

**Kconfig.** `config/lkl-systemd.config` plus the new host flag.

**`lklctl` (user space).**

- `console_server.c`, `display_rfb.c`, `display_presenter.c`, `config.c`;
- `src/lkl/acct.c` and `kobs_drain.c`, drained through `SNAPSHOT`;
- `profile_*`.

**Ported into the core** (logic reused, I/O layer replaced):

- `src/lkl/time_page.c`, `image.c` and `netdev.c` (the discard netdev);
- the `socket_passthrough.c` translation tables;
- the `lkl_host_sem.h` word protocol.

**Tests and tooling.**

- `fixtures/*.S` and the C fixtures;
- `run-ubuntu-pid1-acceptance.py`, `run-nightly-matrix.py`, `probe-ubuntu-*`;
- the Ubuntu image builder;
- the PS5 launch tooling: `ps5/console.py` and the crash-dump receivers.

### Discarded (at K7; line counts from the current tree)

| Area | Size |
|---|---|
| `host/freebsd/runner*` | 16.7 k |
| `translation*` | 11.5 k |
| `x86_decoder*` | 2.9 k, plus `vendor/zydis`, `vendor/capstone` |
| `worker*` | 28.0 k |
| `zygote*` | 2.8 k |
| `control_*` | 7.3 k |
| `shared_kernel*` | 2.4 k |
| `elf_loader*` | 2.9 k |
| `handoff.S`, `runner_trampoline.S`, `runner_memops.S`, `translation_dispatch.S` | — |
| `src/lkl/worker_process*` | 16.3 k |
| `task_reactor.c`, `service.c` | ~1.9 k |

**Kernel side.**

- `ext_task_fibers` mailboxes, the direct-entry gates (`lkl_ext_task_direct*`) and `external_fibers.inc`.
- Translation grants and native/foreign-arena reservations.
- `lkl_ext_user_fetch_instruction*`.
- `mm_code.inc`.
- `stack_window`.
- `mm_blocks.inc`, `lkl_quartet.h`, and the quartet reconcile/revoke in `mm_reconcile.inc`.
- `alias_sync` and `lkl_shk_*`.
- The `flush_ready`, `translation_*` and PARK projection paths.
- The `DEFER_*` actions.

**Docs and tests.**

- `QUARTET_MM_DESIGN.md`, `NATIVE_OWNERSHIP_DESIGN.md`, `docs/TRANSLATOR_PER_THREAD.md`, `docs/mn-invariants.md`.
- `docs/history/SHARED_KERNEL.md`, moved to history.
- The `tests/mn_*`, `translation_*`, `runner_*` and `zygote_*` tests and `probes/*translation*`, with their Makefile
  targets. The quartet tests and probes go too: `lkl_quartet_host`, `projection_model_test`, `probe-lkl-quartet*`,
  and the quartet compaction and OOM targets (Makefile:924 and the `probe-lkl-*` quartet group).

**Mechanisms.**

- The control-page transport.
- The 16 KiB native projection contract, `LKL_STRICT_GRANULE` and `LKL_FORCE_GRANULE`.
- `PS5_SUPERVISOR_PRIO` RT threads.
- The kern.proc census and `sigbase_repair` (KNOWN_FACTS 3, 46).
- Supervisor native kills (KNOWN_FACTS 1).
- The `execsw` activator idea and the "become Linux" `EXEC` op: a BSD process is never converted into a Linux one.
- `fork1` of the Linux parent's BSD process (the Linuxulator `linux_fork` pattern) and `proc_reparent`.

---

## 8. Risks

- **R1 Blast radius.** A core defect, or a wild write by LKL, can panic the kernel. Containment (§5) covers bugs,
  NULL dereferences and non-canonical faults, but not corruption, stack overflow or faults under spin locks.
  - Natively: a VM reboot plus a `dumpon` kernel dump.
  - On the PS5: a console restart (tell the user).
- **R2 Toolchain.** LKL may assume user-space code generation somewhere. The K0 closure test exists to find it.
- **R3 Alternate kernel stacks.** DDB, `stack(9)` and DTrace unwinders will see stacks outside `td_kstack`.
  **[INFERENCE]** Acceptable for diagnostics but unverified.
- **R4 Lease.** One LKL CPU still serializes all Linux kernel work. SHARED_KERNEL.md measured 1.0–2.0 M calls/s
  contended on 2 vCPUs.
- **R5 FreeBSD internals inferred from source.** None of these has run yet; K2–K4 tests own them.
  - `fork1` with a parent thread other than `curthread`. Its precedent is `kproc_create` (kern_kthread.c:98), which
    uses `FR2_KPROC`; the non-kproc path is not yet proven for this. If it does assume `curthread`, a dedicated
    `lkl-spawn` kthread in the `lkl` kproc does the `fork1` instead, with the same result.
  - `cpu_fork_kthread_handler` followed by a return into `userret`, as `start_init` does.
  - `vmspace_exec` from inside the new process.
  - `tdsignal` waking a thread that is in user mode on another CPU.
  - All of the above on FreeBSD 11 as well as 14.4. The 11.4 VM tier exists to catch differences.
- **R6 Reclaim quality.** There is no hardware Accessed-bit feedback into Linux's LRU.
- **R7 Table drift.** A wrong PS5 import address or offset is an immediate kernel crash. Mitigations:
  - every table carries a version and size;
  - P0 checks every field offline;
  - P1 exercises only `INIT`/`STATE` and the cloned native vector before any LKL code runs.

  Natively the tables come from the compiler, so a native pass does not prove the PS5 values.
- **R8 Vector cloning.** `lkl_ctl_vec` and `lkl_linux64_vec` copy the native `sysentvec` byte for byte and override
  only the kabi fields, so any Sony-specific fields carry over unchanged. Sony's syscall dispatcher matches stock
  (Q3, answered), so `sv_fetch_syscall_args` is reached through `p_sysent`.
- **R9 FreeBSD 11 vs 14 KPI.** Kernel function signatures and structure layouts differ between the PS5's FreeBSD 11
  base and the 14.4 acceptance VM.
  - The core is written against the 11 KPI.
  - 14.4 differences live only in the native loader's adapter thunks.
  - The 11.4 VM tier runs the blob with no thunks, the same way the PS5 does.

---

## 9. AGENTS.md / IMPLEMENTATION_PLAN.md text this plan supersedes (owner edits; not edited here)

- **AGENTS.md:15** ("Do not enable Linuxulator, add a BSD kernel module ..."). Kernel-resident code is now the
  architecture: a native loader module plus the core blob, and on the PS5 RWX kernel pages. Linuxulator itself, and
  FreeBSD-side Linux syscall implementations, are still not used.
- **AGENTS.md:14** ("One live LKL instance belongs to the supervisor ... native runner executables"). Becomes: one
  live instance belongs to the kernel-resident core. Linux creates every process, and each Linux thread group's
  native endpoint is an empty FreeBSD process created by the core under its `lkl` kproc, running the core's vector.
  The rule "BSD lifecycle operations only realize actions requested by LKL" (IMPLEMENTATION_PLAN.md §1) is kept
  verbatim.
- **AGENTS.md:16–18** (projection wording). The `mm` stays authoritative and uaccess stays a page-table walk.
  Revocation becomes pmap revocation on the projecting vmspaces. Native entries are direct 4 KiB; the 16 KiB granule
  and quartets are removed.
- **AGENTS.md:22** (the translator as interception transport). Deleted.
- **AGENTS.md:32** ("Never add host-side calls that touch other processes ..."). The core edits other processes'
  pmaps and `p_sysent` by design. That rule needs rewording for kernel-resident code.
- **AGENTS.md PS5 rules.** Superseded: the old console-safety/run-discipline rules were dropped by the user
  (2026-11-19); AGENTS.md "PS5 console runs" keeps the baseline-checked launch through `ps5/console.py` and "tell the user when a restart is needed".
- **AGENTS.md:13 and :68** (every agent on `openai-codex/gpt-6.1-sol`). For this work: implementers are a mix of
  `openai-codex/gpt-6.1-sol` and Sonnet; review, planning and the main agent run on Opus (user, 2026-11-11).
- **IMPLEMENTATION_PLAN.md §1/§3** (supervisor/runner, 16 KiB contract, "no kernel module" at lines 216-221) and
  **README "Proven on stock FreeBSD"** ("no ... BSD kernel patch/module"). Native acceptance becomes unmodified
  GENERIC 14.4 plus `kldload lkl_loader.ko`, together with the FreeBSD 11.4 fidelity tier.

---

## 10. Questions: answered, and still open

### Answered (user, 2026-11-11)

- **Loading.** There is no module loader on the PS5. Our code goes into RWX kernel pages the user maps, plus a
  per-process syscall handler and an init syscall (§2.0).
- **Q1 — the per-process handler** is a handle on the process's entry in the process list. Sony's fork zeroes it
  (cause never determined), so the core writes it on every endpoint after `fork1` (§2.0 kabi). Its exact offset is
  P0 data from the kernel dump.
- **Q3 — the PS5 kernel** is FreeBSD 11-based. The user has a kernel dump, which supplies the import addresses and
  kabi offsets for P0. The syscall dispatcher matches stock BSD. Whether `trap()` calls `sv_trap` is still unknown
  (see below).
- **Q4 — patching.** None. LKL already abstracts the hardware side behind host operations; they change from
  userland calls to kernel calls, essentially 1:1, with no kernel patches. Patching is out of scope.
- **Q5 — crashes** are accepted for bring-up (tell the user when a restart is needed).
- **Q6 — memory.** The core takes 16 KiB blocks from BSD and subdivides them into 4 KiB frames itself (§2.2).
- **Q7 — priority.** Userland priority is already set and not up for debate. The plan changes no priorities (§5).
- **Q8 — `int $0x80` from 64-bit processes.** Identified by the native entry stub and dispatched through the complete Linux ia32 table, as for ELF32 (§3.6).
- **Q9 — i386.** Implemented through Linux compat machinery; private16's TEST and production compatibility gates pass on both 14.4 and 11.4 (K8). Integration/checkpoint qualification is separate.
- **Q10 — VMs.** Anything goes in the FreeBSD VMs: debug kernels, plus a FreeBSD 11.4 tier (§6).
- **Q11 — separation.** LKL/Linux and BSD stay separate. The blob calls BSD's existing entry points, preferring the
  syscall-level ones, and nothing is linked across (§2.0).
- **Q12 — models.** Implementers are `openai-codex/gpt-6.1-sol` and Sonnet; review, planning and the main agent run
  on Opus (§9).
- **Q14 — quartets** are removed (§4.2, §7).

### Still open

1. **Q2 — PS5 4 KiB user mappings** (user researching). Each LKL frame is a 4 KiB quarter of a 16 KiB BSD page
   (§2.2), and the user found that GameOS's "16 KiB page" is four 4 KiB units.
   - Can the core install individual 4 KiB user entries through Sony's pmap, or does it write hardware entries
     directly?
   - If it writes them directly, which function handles TLB shootdown, and how is Sony's pmap bookkeeping kept
     consistent?
   - Can those entries be executable for LKL RAM?
2. **Q3 remainder — `sv_trap`.** Does Sony's `trap()` call `p_sysent->sv_trap` on a user #PF? The kernel dump
   (FreeBSD 11 `trap.c` equivalent) can answer this. If it does not, page faults use the caught-SIGSEGV route (§3.3)
   on both platforms. No patching is needed either way.
3. **Q13 — PS5 process creation from kernel context.** The user's current belief: probably not, but not certain.
   Endpoints are processes the core creates with `fork1` from its own kernel process (§3.1).
   - Can such a process run user code on GameOS, or does Sony's process setup need state that this path lacks?
   - All endpoint creation goes through one function, `lkl_endpoint_create`. The Linux-side lifecycle does not
     depend on how that function obtains the native process, so its mechanism can change without touching anything
     else.
