# Shared kernel: LKL inside every runner (design note and native prototype)

Status: design plus a native FreeBSD prototype (`probes/shared_kernel/`). Nothing here has run on the PS5 (the
memory/fork/shm probe ban in `ps5/KNOWN_FACTS.md` section 0 applies; every PS5-specific statement below is
labelled as unverified). Measurements are from one FreeBSD 14.4 VM (2 vCPU, AMD Ryzen 7 5700G host, TSC 3.79 GHz,
host shared with other VMs, so absolute numbers are noisy; 5 repeats each, raw output in
`probes/shared_kernel/results/`). Branch `shared-kernel`, base `mn-runtime` 68c2d649.

## 1. Result in five lines

- A runner process can run a real Linux syscall on its own thread against the one shared LKL instance: no request,
  no owner wake, no reply wake. `getpid` through `lkl_syscall`: p50 70-80 ns, p99 about 110 ns, 95 ns thread CPU per
  call. Through the production entry `lkl_ext_user_stop(handle, regs, ...)` (832-byte xstate copied both ways):
  p50 311 ns, p99 about 500 ns, 332 ns thread CPU.
- The same calls through a supervisor owner thread (today's shape: runner posts, owner wakes, owner runs LKL,
  owner posts, runner wakes) cost 2.6 / 3.1 us p50 in the same harness, 4.2-4.4 us CPU per call (runner + owner).
  The real runtime on the same VM (guest `getppid`, a real LKL syscall): **p50 9.5 us, p95 14.6 us, p99 22.1 us**;
  `fstat(0)` p50 15.1 us. The guest task's Linux-accounted time for that `getppid` is 1.24 us, so about 87% of
  today's round trip is outside Linux (transport, handoffs, runner and owner bookkeeping).
- Direct entry is not free when the CPU lease changes task: strict alternation of two runner processes costs
  2.0-2.9 us p50 per entry (p95 4.4-4.9 us, p99 7-8 us) because `switch_to_host_task` runs the LKL scheduler and
  the kernel cache lines move. Contended aggregate throughput on 2 vCPUs: 1.0-2.0 M calls/s direct (production /
  legacy entry) against 0.22-0.57 M calls/s through one owner thread.
- Blocking works across processes: a futex wait in runner A, woken by runner B, 300/300 genuinely slept, wake to run
  p50 11.4 us, p95 23.5 us, p99 28.9 us. A Linux timeout armed from a runner is fired by the supervisor's timer
  (overshoot p50 97 us on a 2 ms timeout). Runners started from a zygote forked **before** the kernel booted work,
  so a runner never holds a private copy of kernel state.
- Full implementation: roughly 35-45 engineer-weeks (8-10 months for one engineer) to native parity, plus PS5
  bring-up under the one-change-per-run rule (estimates, section 6). The two decisions Main has to make first: (1) the guest and the kernel would share
  one native address space (section 7, risk 1); (2) the lease holder is now a runner thread, so a crashed or
  descheduled runner stalls every other runner (risks 2 and 3).

## 2. What was built, and how to reproduce

`probes/shared_kernel/shk.c` (one file) links the real patched LKL (`liblkl.a` from the native build, the same
objects `lkl-ubuntu-runtime` links) and runs it as a supervisor plus runner processes.

- `build.sh <kernel-build> <kernel-src> [out]`: extracts `lkl.o` and `liblkl-in.o` from `liblkl.a`, renames every
  writable section of `lkl.o` (`.data*`, `.init.data`, `.data..ro_after_init`, `.bss`) to one output section
  `shk_data`, and links non-PIE at `--image-base=0x40000000` like the supervisor. No kernel source change.
- `shk` (no flags): legacy host-task entry (`lkl_syscall`). `shk --ext`: production entry (`lkl_external_task_claim_init`,
  one `lkl_external_task_clone` per runner, `lkl_external_task_bind` once per runner thread, then
  `lkl_ext_user_stop`). Other flags: `--calls --owner-calls --futex-iters --alt-calls --ext-nr 110 --negative`.
- Phases: FreeBSD `getpid(2)` and an empty stack switch (floors); A direct, one runner; B the owner-thread model;
  C blocking futex wait/wake; D contention (2 and 4 runners, direct); E strict alternation of two processes
  (unpinned, same CPU, cross CPU); T a Linux timeout armed from a runner; `--negative` a control with a private
  kernel stack. In `--ext` mode the owner model uses `lkl_ext_user_syscall_fused` (bind + stop + unbind under one
  lease, what a non-fiber owner does today).
- Measured on VM slot H, inputs copied from the `perf2/kernel-build` native LKL build (`posix-host.c`,
  `cpu_lease.inc` and `lkl_ext_user.h` there match `kernel/` on `mn-runtime` by md5; the rest of the build was not diffed). The real-runtime baseline used `perf2/binM36` and the `microrun.sh` flags; the guest
  loop is `results/real_runtime_lat.py`.

What the prototype is not: no translator, no native projection, no signals, faults or exec/fork lifecycle, no
virtio/network, kernel threads are supervisor pthreads on arena stacks, 256 KiB kernel stacks without guard pages,
timer and TLS re-implemented for sharing, runners are zygote children (libc present), `--ext` tasks have no mm
(so `lkl_ext_user_projection_pending` is skipped and fused's `-EPERM` from it is ignored when `rax` changed).

## 3. Design

### 3.1 One kernel, one set of addresses

| Region | Contents | How it is shared | Same VA how |
| --- | --- | --- | --- |
| Kernel text (+ `.rodata`) | `lkl.o` `.text` 9.2 MB, `.rodata` 2.4 MB | Code mapped from the supervisor image; identical bytes | Zygote fork inheritance (not trimmed). An exec'd runner must be linked at the same base. |
| `shk_data` | all writable kernel statics: 3.78 MB (`init_task`, `_current_thread_info`, `cpu` lease state, `lkl_ops`, `task_key`, run queues, pid table, ...) | Remapped `MAP_SHARED` (anonymous shm) over its own page range before the zygote forks | Fixed link address |
| LKL RAM | every `kmalloc`, page tables, `task_struct`, `thread_info` (incl. `sched_sem`, jump buffers), external-task handles, page cache | The existing shm backing (`lkl_posix_shmem_dup`); each runner maps it at `CONFIG_LKL_MEMORY_START` | Fixed (0x50000000 today) |
| Arena | host objects the kernel reaches through host ops: semaphores, mutexes, thread descriptors, the timer, kernel stacks, fiber stacks | One shm object, size-class allocator under a process-shared lock | Fixed (0x1000000000 in the prototype) |
| Supervisor-private | libc/jemalloc heap, virtio devices and backends, host sockets, console, observability, reaper, spawn | Not shared | n/a |
| Runner-private | runner image, guest address space and translator islands, TLS | Not shared | n/a |

Facts that make this tractable:
- `lkl.o` (the whole kernel) has exactly three undefined symbols: `lkl_bug`, `lkl_printf`, `_GLOBAL_OFFSET_TABLE_`.
  Everything else is reached through `struct lkl_host_operations` (`llvm-nm -u lkl.o`). The kernel's closure is
  therefore the host-ops table plus two functions.
- `lkl.o` has no TLS use; `__tls_get_addr` appears only in `liblkl-in.o` (the host library).
- LKL RAM is already a shared mapping. What was private is the kernel's own static data and the host library's heap.
- The remap must precede the zygote fork and any kernel code. `.rodata` is linked writable (`WA`) in `lkl.o`; the
  prototype leaves it private, a full implementation should share it too (2.4 MB, no cost) because a silent private
  write there diverges without any fault.
- `UMTX_OP_WAIT_UINT`/`UMTX_OP_WAKE` are the cross-process forms; FreeBSD keys them by VM object and offset only
  when the map entry inherits as shared. On 14.4 an `mmap(MAP_SHARED)` of shm already does (the prototype passes
  without `minherit`); this is the behaviour `control_notify.c` already relies on, and it is unverified for
  PS5 firmware beyond that existing use.

### 3.2 Host operations when the caller is in another process

Today every `lkl_ops->` function runs in the supervisor. Direct entry runs them in whichever process holds the lease,
so each op must work on shared state, or forward to the supervisor.

| Op | Prototype | Full implementation |
| --- | --- | --- |
| `sem_*` (`sched_sem`, `cpu.sem`, ...) | Arena, 64-bit word (units low 32, sleeper count high 32, same no-lost-wakeup argument as `host/freebsd/lkl_host_sem.h`) on shared `UMTX_OP_WAIT_UINT/WAKE` | Same. Conflicts with `docs/PS5_SCHED_RESEARCH.md` optimisation A (process-private semaphores): any semaphore a runner can post must be shared, which is the costlier UMTX path. |
| `mutex_*` (`cpu.lock`) | Arena futex mutex (0/1/2 states), recursive variant by owner token | Same |
| `thread_self`/`thread_equal` | Token = pointer to an arena thread descriptor, created lazily per thread (pthread_t is meaningless across processes) | lwp id or (pid, lwp) token; never a pointer into a process heap |
| `thread_create` | Arena stack via `pthread_attr_setstack`, supervisor only | Must be forwarded to the supervisor (a kernel thread created in a runner process would die with it). With `lkl_kthread_fibers=1` no host thread is created at run time, but (from reading `__switch_to` / `lkl_run_current_fiber`, not exercised) kernel-thread work then runs on whichever runner thread carries the fiber; recommended first cut is supervisor-hosted kernel threads (`kthread_fibers=0`). |
| `fiber_*` | `lib/fiber.c` copy with descriptor and stack in the arena (needed even with fibers off: `threads_init` boots on a fiber) | Same; carriers are per thread |
| `tls_*` | Key object in the arena, values in plain `_Thread_local` (the stock key is `malloc`ed in the supervisor; `task_key` in shared data would point into a heap the runner does not have) | Same; run destructors on the kernel stack |
| `mem_alloc/free` | Arena, sized header | Dedicated shared slab |
| `timer_*` | One arena timer object and a supervisor thread; any process arms it (`deadline` store, `seq` bump, UMTX wake). The stock timer is a `calloc`ed struct plus a condvar: a runner would arm its private copy and the real timer would never fire | Same, with a bounded wake rate |
| `time`, `jmp_buf_*`, `memcpy`... | libc | Runner-local raw-syscall versions (no libc in a runner) |
| `shmem_mmap`/`munmap` (hosted kernel aliases: `mmap_pages_for_ptes`) | Not exercised | **Per-process mappings of the kernel's own address space.** `vmalloc`/`vmap` aliases made by one process are invisible to the others. Needs a shared alias ledger plus demand mapping in the runner's fault handler, or no aliases (find every `vmalloc` user first). |
| `iomem_access` -> `virtio_write(QUEUE_NOTIFY)` | Not exercised | `virtio_process_queue` runs the backend on the calling thread today. Backend state is supervisor heap. Must become a doorbell (shared word + supervisor wake). Disk and network I/O then cost one extra wake per notify. |
| `host_socket` | Not exercised | Native sockets are fds of the supervisor process: forward as async requests; completion already comes back as an IRQ. |
| `print`, `panic`, `observability_emit` | stderr / abort | Ring buffer drained by the supervisor; a panic in a runner must stop the whole instance. |

### 3.3 `current`, the CPU lease, and a thread from another process

- `_current_thread_info` and the `cpu` lease struct are kernel globals, so they are shared automatically. Only the
  lease holder runs Linux code, exactly as now; the single-CPU model is unchanged and the instance is still one.
- `cpu.owner` is compared with `thread_self()`; with a process-unique token the lease logic is unchanged.
  Uncontended `lkl_cpu_get`/`put` is a handful of atomics with no system call, consistent with the 70-80 ns.
- Entry is the existing host-task mechanism: `switch_to_host_task(task)` makes the calling thread the task's host
  thread (`task->tid = thread_self()`). If `current` is already that task it returns at once (hot path). Otherwise it
  does `wake_up_process; thread_sched_jb(); sem_down(task sched_sem)`: by reading `threads.c`, the calling thread
  runs `schedule()` with the previous task's jump buffer set on its own stack, posts the new task's semaphore and
  returns to itself, so no stack of another thread is entered (consistent with the alternation runs never faulting). Cost 2.0-2.9 us per change of task
  (measured). `lkl_ext_user_stop` needs the calling thread bound to the handle
  (`lkl_external_task_bind`, once per runner thread, `require_bound`).
- The kernel stack of every thread that can block inside Linux must be in shared memory at the same address. A
  wait-queue entry (`DEFINE_WAIT`, an on-stack completion) lives on the sleeper's stack and the waker
  list-adds/removes it. The runner switches to a per-thread arena stack for the duration of a kernel call
  (`shk_call_on_stack`, a seven-instruction trampoline). Negative control (`--negative`): the reader's kernel frames on
  a stack only the reader maps; the waker took SIGSEGV at the stack address inside Linux's wake-up
  (`results/negative.txt`).
- Lease spin is disabled (`lkl_cpu_spin_configure(0, 0)`): the project bans spinning (KNOWN_FACTS 26) and the
  measurements are blocking-only.

### 3.4 Blocking and wake-up

A blocking syscall leaves `schedule()` through `__switch_to`, which posts the next task's `sched_sem` and
`sem_down`s its own on the thread's own kernel stack. The runner thread therefore sleeps in a shared UMTX wait,
inside the kernel call, on its arena stack. Any later waker (another runner, a timer, an IRQ) wakes it with a
single shared UMTX wake: one cross-process hop instead of today's two (waker -> owner -> runner). The wait is
measured at 11.4 us p50 (waker's `futex(WAKE)` entry to the waiter's return, includes the lease handoff and a
cross-vCPU scheduler wake).

Under contention a thread that cannot take the lease registers as a sleeper and is woken by the releaser with a
reservation (existing handoff logic, unchanged). Measured with 4 runners on 2 vCPUs: aggregate 0.55-0.68 M calls/s,
p99 29-37 us (lease convoy when the holder is descheduled), which is the shape to expect on the PS5 where runnable
runners outnumber the granted cores.

Recommended structure: **try-lease, else combine.** A runner takes the lease with `lkl_cpu_try_get`; if the
holder is busy it posts its request to the existing owner path instead of sleeping on `cpu.sem`, and the holder
(or the owner) drains posted requests on release with `lkl_ext_user_syscall_fused`. The old transport stays as a
bounded fallback, which also bounds priority inversion (risk 3).

### 3.5 Timers, interrupts, backends: supervisor keeps them

Timer thread, virtio/network backends, console, observability, reaper and runner creation stay in the supervisor.
Interrupt handlers run on whichever thread triggers them (`lkl_trigger_irq` from the timer thread today) and
never block, so their stacks need not be shared; the prototype still gave the timer thread an arena stack.
The kernel programs the clock event from any thread (`timer_set_oneshot` from `schedule`/idle paths), so the timer
object is shared (table above). `T` phase: a 2 ms futex timeout in a runner returns `-ETIMEDOUT` 97 us late (p50).

### 3.6 Signals

Linux stays authoritative. The signal frame is built in the kernel (`ext_user/signal.c`) from the register image and
returned in `regs`; nothing about that moves. What changes:

- `lkl_external_signal_notifier` runs in kernel context on an arbitrary thread, possibly under `siglock`, and must
  only post non-blocking work. Today it posts to the supervisor's reactor, which kicks the target runner with
  `thr_kill2(pid, lwp, pause_signal)` (`worker_clone.inc:1199`). Keep exactly that: the notifier pushes the target
  into a shared MPSC list and wakes the supervisor. Runners do not send cross-process native signals (KNOWN_FACTS 1).
- A runner thread is now inside Linux, holding the lease, when a kick can arrive. The pause handler
  (`runner_trampoline_pause_handler`) must test an `in_kernel` flag (TLS) and defer: set a pending bit and return;
  the thread re-checks it on kernel exit. Masking the signal per entry costs two system calls and is not an option.
- Fatal guest signals: delivery sets `exit_state` as now; the runner thread learns it from the returned action.

### 3.7 Page faults

The runner's fault path calls `lkl_ext_user_stop(handle, regs, &fault, ...)` (the fault variant of the same stop)
on its kernel stack. `handle_mm_fault` may sleep (file I/O); that is the blocking case above. The seven
projection callbacks (`lkl_ext_user_projection_ops`: attach, project, flush_ready, translation_invalidate_end,
translation_overlap, release, release_exit) then run on the runner thread, so the registry they use
(`worker_projection*.inc`, `worker_vm_project.inc`, supervisor heap today) must live in the arena, and the runner
executes its own process's queued native `mmap`/`munmap`/`mprotect` operations itself on return (it already has
a queue executor, `runner_trampoline_projection.inc`). Unmap/downgrade of a mapping other runner processes project
(shared files, fork COW) still needs the barrier stop of exactly those runners, which now has to be issued from
inside a lease hold by a runner thread: the supervisor-side asynchronous stop must not wait for a process that is
itself waiting for the lease.

### 3.8 Runner creation and the runner image closure

Today the runner is a zygote child trimmed to the runner ranges (`runner_zygote_trim.h`;
`scripts/check-runner-image-closure.py` fails the build if anything else survives, `RUNNER_LIMIT` 491520 bytes).
The kernel must not be trimmed away. What changes:

- Keep and map in the zygote/runner: kernel text and `.rodata` (about 11.6 MB), `shk_data` (shared, 3.78 MB), LKL
  RAM (`RUNNER_ZYGOTE_FD_BACKING` already carries the fd; add the fixed-address kernel mapping), the arena.
- Add ranges to the closure gate (`lkl_text`, `lkl_rodata`, `lkl_host_text`) and forbid everything else exactly as
  now. The size cap applies to the runner proper, not the kernel ranges.
- A new runner-side host-ops library with no libc: raw-syscall `_umtx_op` semaphores/mutexes, thread tokens, fiber
  and jump-buffer assembly, arena allocator, shared-timer arming, `lkl_printf`/`lkl_bug` to a ring, freestanding
  `memcpy/memset/memmove` (there is already `translation_libc.c`). About 600 lines.
- Ordering: remap `shk_data` and create the arena **before** the zygote is forked (it forks before LKL init), and
  never fork a runner from the booted supervisor. The prototype first did the latter, which hid two bugs
  (stock TLS key and timer in the supervisor heap); with a pre-boot zygote any pointer from kernel data into
  supervisor-private memory crashes the runner immediately. That is the audit mechanism: every pointer the kernel
  stores must reference shared memory or process-independent state.
- A per-process ops page is cleaner than same-address host code: place `lkl_ops` and the table in a private page
  (not in `shk_data`) so an exec'd runner can have its own function addresses. Kernel text must still be
  at identical addresses; function pointers inside kernel data point into it.
- The guest address space and the kernel regions share one native VA space. The kernel ranges (supervisor image
  from 0x40000000, RAM from 0x50000000 for 1.5 GiB, arena) lie inside the guest-visible low range and must be
  reserved against Linux `mmap` (as the runner image at 0x6fff0000/0x70000000 already is), or relocated above the
  guest ceiling (`CONFIG_LKL_MEMORY_START` is a build constant). On the PS5 the guest VA ceiling is already tight
  (KNOWN_FACTS 17).

## 4. Measurements

Per call, ns, `rdtsc` around the call (floor: empty stack switch + two `rdtsc` = 20 ns p50). 5 runs, median of
medians; ranges in `results/`. Real-runtime row: guest python loop, 60 000 calls, its own floor (a loop with no
syscall) is 621 ns p50.

| Path (same VM) | p50 | p95 | p99 | thread CPU / call |
| --- | --- | --- | --- | --- |
| FreeBSD `getpid(2)` (reference) | 60 | 60-70 | 60-90 | 72-77 |
| **Direct**, `lkl_syscall(getpid)`, same task repeatedly | **70-80** | 80 | 110 | 95 |
| **Direct**, `lkl_ext_user_stop(getpid)`, bound task | **311** | 321 | 491 | 332 |
| Owner-thread model, legacy entry | 2 635 | 3 056 | 3 627 | runner 1 542 + owner 2 688 |
| Owner-thread model, `lkl_ext_user_syscall_fused` | 3 156 | 3 386 | 4 448 | runner 1 562 + owner 2 931 |
| Direct, 2 processes strictly alternating (every entry switches task), legacy | 2 575 | 4 428 | 7 033 | |
| same, pinned to one CPU / two CPUs | 2 054 / 2 284 | 2 885 / 2 685 | 3 997 / 4 378 | |
| Direct `lkl_ext_user_stop`, alternating | 2 875 | 4 929 | 7 955 | |
| same, pinned to one CPU / two CPUs | 2 384 / 2 575 | 2 976 / 2 825 | 4 579 / 4 809 | |
| **Real runtime today**, guest `getppid` (LKL syscall) | **9 497** | 14 627 | 22 092 | guest task accounted 1 237 |
| Real runtime today, guest `fstat(0)` | 15 108 | 23 895 | 36 508 | guest task accounted 1 742 |
| Real runtime, guest `getpid` (runner fastcall, never reaches LKL) | 761 | 982 | 1 623 | |

Aggregate throughput (calls/s, medians): 2 runners direct 1.99 M (legacy) / 1.01 M (`lkl_ext_user_stop`); 2 runners
through one owner 0.57 M / 0.22 M; 4 runners direct on 2 vCPUs 0.68 M / 0.55 M with p99 29-37 us.

Reading the table honestly:
- The owner-thread model is a lower bound on today's transport: the real runtime's 9.5 us also contains the runner
  trampoline, register/xstate capture, mailbox protocol, fiber submit/complete and accounting, none of which the
  model has. That is why model (2.6-3.1 us) and real (9.5 us) differ by 3x.
- 8.3 of the 9.5 us are outside Linux (guest task accounted 1.24 us). Direct entry removes the post/wake/claim/reply
  part and keeps the runner-side bookkeeping, so [INFERENCE] the native per-call cost would fall to roughly 1-4 us
  (hot to task-switching), a 3-10x gain on the VM. The PS5 figure (150-300 us) is dominated by wakes and slower cores;
  [INFERENCE] direct entry should help more there, and lease contention could take part of it back. Not measured.
- The 70-80 ns / 311 ns hot figures are best case (same task, lease free). Boot-like traffic changes task
  constantly; the 2-3 us alternating rows are the better first estimate for a multi-process workload.

## 5. Blocking, timers, single instance: what was demonstrated

| Claim | Evidence |
| --- | --- |
| One kernel, not a copy | The supervisor `kill(pid, 0)` on the runner's Linux pid returns 0; runner pids are distinct from the supervisor's (34, 35, ...); runners never saw boot (pre-boot zygote) and still operate. |
| Blocking across processes | `blocking_futex`: 300 iterations, 300 sleeps >= 250 us in the kernel, all `FUTEX_WAIT` returned 0 and all `FUTEX_WAKE` woke exactly 1. |
| Supervisor timers serve runners | `timeout_via_supervisor_timer`: 200/200 `-ETIMEDOUT`. |
| Private kernel stack is fatal | `--negative`: waker SIGSEGV at the reader's stack address, inside Linux's wake-up. |
| Shared-memory wake needs no extra flag | Same results without `minherit(INHERIT_SHARE)` on FreeBSD 14.4. |

## 6. What a full implementation needs

Effort is engineer-weeks for someone who knows this code base; these are estimates, not measurements. Risk H/M/L.

| # | Work | Effort | Risk |
| --- | --- | --- | --- |
| 1 | Shared layout: `shk_data` link step in `ps5/build-mn.sh` (SDK linker), remap before zygote fork, arena allocator and fixed VAs, relocate or reserve kernel ranges in the guest VA space, include `.rodata` | 3 | M (PS5 mapping and VA behaviour unverified, probe-banned) |
| 2 | Runner host-ops library (no libc), per-process ops page, kernel stacks with guard pages in every process, `lkl_printf`/`lkl_bug` ring | 3-4 | M |
| 3 | Forwarders: `thread_create`, virtio doorbells (disk, net), `host_socket`, observability, panic; hosted-alias (`vmalloc`) ledger and demand mapping | 3-4 | H (hosted aliases: silent failure class) |
| 4 | Replace the runner-to-supervisor request path for SYSCALL stops with kernel-stack switch + `lkl_ext_user_stop`; per-thread bind; try-lease-else-combine; action handling (resume, exit, exec, fork/clone, new thread) | 4 | M |
| 5 | Lifecycle actions that need native processes (fork, clone, exec, exit, reap, vfork, containment `worker_process_containment.inc`) stay supervisor work but are triggered from a runner thread after it leaves the kernel | 3-4 | H |
| 6 | Fault path and projection callbacks moved into the runner: registry in the arena, own-process executor, barrier stops of other runners issued from a lease hold, `flush_mm`, translation overlap | 6-10 | H (largest piece) |
| 7 | Signal kick and `in_kernel` deferral, pause handler changes, notifier to MPSC | 2 | M |
| 8 | Death-in-kernel: supervisor watchdog on the lease owner (EVFILT_PROC), instance shutdown policy, cooperative runner exit audit | 2 | H |
| 9 | Scheduling: lease holder priority, runner FIFO priority interaction, owner fallback bounds, affinity (`PS5_SCHED_RESEARCH.md`) | 2-3 + PS5 runs | H |
| 10 | Validation: native parity suite (`run-ext-user-parity.py`), regression of every `probe-*` gate, counters for the new path (hold, wait, switch, convoy), PS5 console runs, one reviewed change each | 6-8 | M |

Total about 35-45 engineer-weeks (8-10 months for one engineer), roughly 5-6 months with two engineers working items
1-3 and 4-8 in parallel, plus PS5 runs. Items 1-5 can ship behind a default-off knob for syscalls only while faults
and projection stay on the supervisor: a half-way point that gets the syscall rate (the bulk of the 501 000 boot
syscalls) without item 6, at the price of the runner still waiting on the owner for every fault.

## 7. Risks

1. **Isolation.** Guest code runs in the same native address space as every kernel byte (text, data, RAM, arena),
   mapped writable. Today the runner has no kernel mapping at all. A translator or guest memory-safety bug, or any
   guest store to a kernel VA, now corrupts the one kernel. Mitigations are partial: reserve the ranges in Linux
   (does not stop a native store), map kernel data `PROT_NONE` outside kernel entry (two `mprotect`s per entry, far
   above the 311 ns), protection keys (not on the PS5). Needs an explicit product decision.
2. **The lease holder is a runner.** A runner killed, crashed (`lkl_bug` in a runner calls `abort`), or stopped
   while holding the lease deadlocks all runners; a dead holder mid-update can corrupt shared state. Needs a
   watchdog and a "kernel dead, stop the instance" policy. KNOWN_FACTS 1: runner kills already freeze the PS5, so
   runner death must stay cooperative.
3. **PS5 scheduling.** Runners are FIFO 700; equal priority never preempts. A woken lease holder or handoff
   recipient queues behind compute-bound runners while every other runner waits for the kernel (the owner thread
   can run above 700, a runner must not). The measured 4-runner convoy (p99 29-37 us on 2 vCPUs) is the VM-scale
   shadow of this. Try-lease-else-combine bounds it; unmeasured on the console.
4. **Silent divergence.** Any kernel-reachable state left in private memory (`.rodata` linked writable, host library
   globals such as virtio device structs, `malloc`ed TLS keys and timers) is a private copy per process and fails
   without a fault. The pre-boot zygote makes pointer errors crash early; add a build gate listing every writable
   symbol of `lkl.o` and `liblkl-in.o` and the region it lands in.
5. **Hosted kernel aliases.** `mmap_pages_for_ptes` maps `vmalloc`/`vmap` pages by `shmem_mmap` in the calling
   process only. Not exercised by the prototype; the first runner-side `vmalloc` is a crash or silent hole.
6. **Kernel stacks.** Per-thread shared stacks need guard pages installed in every process, and the depth in thread
   mode is unmeasured (fiber stacks are 64 KiB with a profile). Overflow corrupts a neighbouring stack.
7. **First-touch cost and page-table footprint.** Each runner maps the kernel RAM pages it touches (16 KiB granule on
   the PS5); hundreds of runner threads in tens of processes multiply that. Prefault policy needed.
8. **Cross-process signals and PS5 behaviour.** Everything in 3.1 about `MAP_SHARED|MAP_FIXED` over the data segment,
   fork inheritance of shared mappings, same-VA mappings and shared UMTX keys is verified on FreeBSD 14.4 only. The
   console has run only what already ran; this needs a reviewed single-change run (not a probe).
9. **Latency shape.** Hot path is 0.1-0.3 us, but task changes cost 2-3 us, blocking wake 11 us, tail 7-8 us p99 for
   alternation and 30-37 us under convoy. A workload dominated by many short, interleaved processes gets less than
   the hot-path number suggests.
10. **Incompatible with PS5_SCHED_RESEARCH optimisation A** (private semaphores) and with owner-only batching ideas
    (C, D) unless combining is kept; they target the old shape.

## 8. Invariants (AGENTS.md)

- One live LKL instance: there is one set of kernel state, shared. No runner boots LKL and none holds a copy
  (demonstrated by the pre-boot zygote).
- A Linux guest address is not a supervisor pointer; uaccess still walks the task's Linux page tables into LKL RAM
  (now with the RAM mapped in the runner). Unchanged.
- Linux stays authoritative for mm, tasks, fds, signals. Unchanged.
- FreeBSD still owns each native address space and performs projection operations physically; the runner now performs
  its own process's operations on return from the kernel.
- Needs an edit to AGENTS.md if adopted: the runner image is no longer kernel-free, and the supervisor is no longer
  the only thread of execution of kernel code.

## 9. Integration findings against the real runtime (m161 line)

Attempting the "syscalls only, owner as fallback" first cut in the real runtime (read, not built) showed it is not
separable from the callback and service surface. These are the concrete blockers, each with the code that causes it.
Nothing below was implemented in the runtime; the build environment (VM slot H, kernel-src/build copied from
`perf2`, tree rebased onto `m161`) was set up and torn down.

1. **The lease holder runs other tasks' fibers.** `lkl_ext_task_submit_inline()` (`external_fibers.inc`) calls
   `yield()` on the caller; `__switch_to` switches fiber to fiber on the current carrier; after a syscall completes
   the task's fiber calls `schedule()` and the scheduler runs any task the syscall woke (futex wake, pipe write)
   on the same thread. A runner that submits its own request therefore executes arbitrary woken tasks.
2. **Those fibers fire supervisor-private callbacks.** A syscall request runs
   `lkl_ext_user_stop_cpu_held_mode()`, whose epilogue calls `lkl_ext_user_flush_mm()` and so the seven projection
   callbacks (`worker_projection*.inc`, supervisor heap and locks). `lkl_external_task_set_signal_notifier` (`notify_signal`
   in `worker_process_ready.inc`) and the completion notifier (`lkl_task_reactor_notify`, `task_reactor.c`) take a
   heap `struct process` / reactor job and post to a kqueue. `task_reactor.c` also hard-checks
   `pthread_equal(pthread_self(), reactor->owner)` on attach, submit and advance. Anonymous-file callbacks
   (console, display, input: `external_files.inc`) and the mapping-revoke handler are supervisor code too.
3. **Host services run on the caller thread.** `virtio_write(QUEUE_NOTIFY)` runs `virtio_process_queue` and the
   block backend inline (heap state); `host_call()` in `host_socket.c` calls supervisor sockets. A `read()` of an
   uncached file or any socket fd reaches them, so a syscall-number whitelist cannot exclude them.
4. **The owner's per-stop state machine is the contract.** A syscall stop is `fiber_begin_stop_owner` ->
   `fiber_submit_stop_owner` -> reactor job (`generation`, `pending`) -> `fiber_complete_owner` ->
   `fiber_continue_stop_owner` (reap sweep for wait4/kill, projection flush job, signal-frame copy job, FETCH/RIP
   projection unless `syscall_fast_eligible`, then `fiber_finish_owner`). The mailbox rejects non-increasing
   `request.generation`; the generation lives in the supervisor-private job. A runner-completed or in-flight
   request has to be adopted by that machine (generation and `pending` moved into the control page, a new
   completed-stop entry in `fiber_begin_stop_owner`), and the runner's PARKED/RUNNING publication has to stay
   coherent with pause, barrier and census logic (`runner_control_acquire_parked_state`, `worker_pause_locked`).
5. **Address-space layout.** In a runner, guest VAs equal native VAs. LKL RAM at 0x50000000 (1.5 GiB) overlaps the
   runner image (`--image-base=0x70000000`, `RUNNER_ZYGOTE_IMAGE_ADDRESS`, translator `ISLAND_REACH`), and
   `VMALLOC_START..VMALLOC_END` (above RAM up to `LKL_EXT_USER_TASK_SIZE` = 0xf000000000) covers the whole guest
   range, so `vmalloc` aliases (`mmap_pages_for_ptes`) would collide with guest mappings in every runner. Needs a
   relocated RAM base (kernel config), a small reserved vmalloc window and these ranges reported as native-occupied.
6. **PS5 only:** the zygote trim (`runner_zygote_trim_once`, `__PROSPERO__`) must gain keep ranges for kernel text,
   rodata, `shk_data`, arena and host ops. On native FreeBSD the zygote is an untrimmed fork, so kernel text is
   already present at identical addresses in every runner (this is why the native prototype needs no image work).

### Revised first cut (what would make it safe)

"Limited carrier": a runner-carried request runs only its own fiber, never IRQs, and never the callbacks.
- Kernel (overlay `external_fibers.inc`, `cpu_lease.inc`, `threads.c`): `lkl_ext_task_submit_direct()` = try-lease,
  admit only if nothing else is runnable, run the task's fiber directly (no `yield()`), skip `flush_mm` and report
  `projection_pending`, release without `run_irqs` (the IRQ pump handles them), report `service_due` instead of
  scheduling woken tasks; a per-thread management binding for runner threads.
- Host services: virtio doorbell forwarded to a supervisor device thread; `host_socket` and external-file callbacks
  bail with a restart-on-owner status while no irreversible step has happened; signal and completion notifiers
  rewritten to arena records plus a shared notify word the owner already sleeps on.
- Owner: adopt a completed or in-flight direct stop; generation/pending in the control page.
- Foundations (arena, `shk_data` link/remap, shared sem/mutex/timer/TLS/fiber ops, pre-fork ordering, RAM/vmalloc
  relocation, native-range reporting) are required first and can be proven alone by an unchanged Ubuntu boot with
  `LKL_SHARED_KERNEL=1` before any runner calls Linux.

Revised effort for the syscalls-only cut to the acceptance bar (native boot plus Firefox harness with no new deaths):
about 20-26 engineer-weeks, i.e. most of items 1-5, 7, 8 and part of 10 in section 6; faults and projection stay on
the owner but their callbacks must still be made safe to fire from a runner carrier or provably never fire there.

## 10. Per-process native sockets (user goal: the native socket of a guest AF_INET/AF_INET6 socket lives in that guest's runner)

Scope: `kernel/arch/lkl/kernel/host_socket.c` (proto family `HOSTSOCK`, ops forwarded through `lkl_ops->host_socket`)
and `host/freebsd/socket_passthrough.c` (the only implementation of that op today). Linux keeps the descriptor
table, the open-file description (`struct file` -> `struct socket` -> `struct lkl_host_sock{handle}`), blocking,
`poll`/`epoll` wait queues and signals. The native FreeBSD socket is only the transport behind the handle
(AGENTS.md: BSD descriptors are transport capabilities). AF_UNIX, AF_NETLINK, pipes and every non-IP family stay
pure Linux and are untouched.

### 10.1 What exists today (facts from the code)

- One supervisor-owned object (`struct lkl_socket_passthrough`) with one `pthread_mutex_t`, a table of
  `passthrough_socket {int descriptor, guest_bound[], native_bound, ...}` and one kqueue thread. `handle` =
  table index + generation (`make_handle`). Every op takes the global lock.
- The kernel never blocks in the host: sockets are created non-blocking (`create_socket_locked`); `host_sendmsg` /
  `host_recvmsg` / `connect` / `accept` loop on `-EAGAIN` with `host_wait()` = `prepare_to_wait(sk_sleep)` +
  `host_ready()` (a `POLL` op) + `schedule()`. All blocking is a Linux wait.
- Readiness: `event_thread` sleeps in `kevent` over all native fds (`EV_CLEAR`, `udata` = socket) and, on any
  event, `lkl_trigger_irq(host_socket_irq)`. The handler `host_socket_interrupt` wakes the wait queue of every
  host socket; woken tasks re-`POLL` their own socket.
- Payload bytes already travel through a kernel buffer (`kvmalloc`, so shared LKL RAM), never through the
  supervisor heap: `request.buffer` is a kernel pointer. That stays valid in a runner once LKL RAM is mapped there.
- Address policy (hostfwd rewrite, `guest_bound`, DNS/SSH tracing) is per socket plus read-only config.

### 10.2 Design

**State.** A shared handle table in the arena (kernel-readable, 16-byte-aligned entries):
`{u32 generation; u8 state (FREE, LIVE, CLOSING); u8 family,type,protocol; u32 creator_runner; u64 holders[]
bitmap; guest_bound/native_bound (moved from passthrough_socket); counters}`. The handle format does not change.
Each runner process has a private table `handle -> native fd`; the supervisor has the same table (anchors).

**The supervisor's remaining role is descriptor lifetime and transfer only, never data.**
- *Anchor.* When a runner creates a native socket (`CREATE`, or `ACCEPT` which makes a new one) it keeps the fd and
  sends a duplicate to the supervisor on a per-runner `SOCK_SEQPACKET` control socket with `SCM_RIGHTS`
  (asynchronous, one `sendmsg`; the supervisor's broker thread files it in `anchors[handle]`). The anchor keeps
  the socket alive after the creator exits and is the fd that supervisor carriers use (see blocking, 10.3).
- *Import.* The first time a runner (or the supervisor) operates on a handle it does not hold, it asks the broker
  for a duplicate (`IMPORT handle` -> reply with `SCM_RIGHTS`; one round trip per (process, socket)), sets the bit in
  `holders`, caches the fd. The broker first drains the creator's control socket so a `REGISTER` that is in flight
  is never missed.
- *Close.* Linux's last `fput` calls `host_release` on any carrier. It sets the entry `CLOSING`, bumps the
  generation, and posts the handle to the broker, which `shutdown(anchor, SHUT_RDWR)`s and closes the anchor:
  the connection ends on the wire immediately even though other processes still hold a native duplicate (a
  duplicate shares the one socket object). Each holder runner closes its copy lazily: the close queue is an
  arena MPSC list drained at every syscall entry/exit and notify wake, so a copy never outlives the next trap.
  A runner that has already exited has no copy. The entry returns to `FREE` when `holders` is empty.
- *Native fds are non-blocking and `O_NONBLOCK` is per open-file description in FreeBSD, so duplicates agree.*

**Operations in the runner** (`socket`, `bind`, `connect`, `listen`, `accept4`, `sendmsg`, `recvmsg`, `shutdown`,
`get/setsockopt`, `getsockname/peername`, `FIONREAD`, `POLL`) become a small libc-free module (raw FreeBSD system
calls: the runner already issues raw syscalls, `runner_trampoline_syscall6`) that implements exactly the cases of
`lkl_socket_passthrough_dispatch` against the shared table. The registered `lkl_ops->host_socket` becomes a
stateless function pointer valid in every process: it resolves `handle -> fd` for the calling process (runner copy,
or the anchor when called on a supervisor carrier). The global mutex is replaced by per-entry state (the two global
pieces, the 64 KiB `datagram_buffer` and the forward list, become per-thread stack/TLS scratch and read-only shared config).

**fork / clone.** Linux copies the files table: parent and child fds point to the same `struct file`, hence the same
handle. Threads (`CLONE_FILES`) are in one native process and share its fd cache. A forked child is a new native
runner and holds nothing; its first use imports (lazy). An eager `IMPORT` of all sockets the parent holds is possible
but not needed. Prefork servers (several processes accepting on one listener) work: each imports the listener and
`accept` runs natively in whichever process wins; the thundering herd is the same as native semantics.

**exec.** In-place exec reuses the native runner process, so its fd cache survives. Linux closes `O_CLOEXEC` fds
through ordinary `fput`: if that was the last reference the close protocol above runs, otherwise the process keeps
an unused native duplicate until the final release (bounded by the table, one fd per socket per process).

**dup / dup2 / close-on-exec / SCM_RIGHTS.** Pure Linux: they copy or move `struct file` references and never touch
the native layer. A socket passed over an AF_UNIX `SCM_RIGHTS` message arrives in the receiver's files table as the same
handle; the receiver's runner imports it on first use. No native fd is ever sent between guest processes, so
"moving the native socket between runners" does not occur: there is only one native object, anchored in the
supervisor, with per-process duplicates imported on demand. (The alternative, one native fd moved from holder to
holder, needs the current holder to answer while it is running guest code and deadlocks with a stopped or dead
holder, so it is rejected.)

**poll / select / epoll readiness.** The kernel side is unchanged: `host_poll` -> `sock_poll_wait` + `host_ready`
(a native `poll()` on the resolved fd) and `host_wait`. What changes is where native readiness is observed.
Each runner process owns one kqueue; every native fd it holds is registered `EVFILT_READ|EVFILT_WRITE, EV_CLEAR`,
`udata` = handle. The runner's kqueue fd is passed to the supervisor at birth with the other descriptors and added to
the supervisor's single event kqueue as an `EVFILT_READ` source (a kqueue is itself pollable). A native event in any
runner wakes that one supervisor thread, which calls `lkl_trigger_irq(host_socket_irq)` exactly as today; Linux wakes
the host-socket wait queues and the sleeping tasks re-`POLL`. So the supervisor does readiness notification, one
wake per burst, and never touches a payload byte. This keeps today's broad wake (every host-socket queue); making it
precise needs the runner to publish the ready handle into a shared bitmap before the kqueue fires (cheap, deferred).
A fully supervisor-free variant (a helper LWP per runner sleeping in `kevent` and calling `lkl_trigger_irq`, which
works from any process once the kernel state is shared) is possible but costs one thread per runner, which the PS5
thread and priority rules make unattractive.

**Blocking under the limited-carrier model.** There is no native blocking at all: native sockets are non-blocking and
a would-block call returns `-EAGAIN` to Linux, which sleeps the task on its wait queue. In the limited-carrier model a
blocking request returns `-EINPROGRESS` to the runner and is adopted by the owner path (design 9); when readiness
resumes the fiber, it runs on a **supervisor** carrier (the IRQ pump or owner), re-executes `RECVMSG` there and so
needs an fd: it uses the anchor. Hence the anchor is not optional, and the same handle is served by the runner's
duplicate when the caller is a runner carrier and by the anchor when the caller is a supervisor carrier. Both are
the same native socket, so ordering is the socket's own.

**Teardown on exit.** `do_exit` closes the files table through the same `fput` path. The native duplicates of a
dead runner vanish with the process (FreeBSD closes them); entries it held are cleared from `holders` by the
supervisor when it reaps the runner (it already tracks runner exit). A crashed holder cannot leak the socket because the
anchor and the entry belong to the handle, not to the holder. A periodic audit (anchors vs `LIVE` entries) reports
leaks; it runs from the existing acct dump, never from kernel mm paths.

### 10.3 What it changes in the plan

- It **removes** `host_socket` from the list of forwarders the limited carrier needed (stage 3 item 2): no
  `bail-to-owner` for sockets. It **adds** a supervisor broker (anchors, import, close) and a runner-side network module.
- It needs the shared handle table and shared `lkl_ops` function pointers from stage 1 (done: arena, shared data), a
  runner that maps LKL RAM and the arena (stage 2, foundations in the runner), and, for the data path to run in a
  runner at all, the limited carrier (stage 3). Before that, every socket op still runs on the owner thread.
- **New stage 2b "socket table and anchors" (belongs between stages 1 and 3, provable alone).** Move
  `passthrough_socket` into the arena table, introduce `handle -> fd` resolution and the anchor/import/close protocol
  with the supervisor as the only process, keep one kqueue. No visible behaviour change; proof: the existing network
  gates (guest SSH in, DNS, `apt`-style downloads, the guest `getppid`/`curl` loops) and a two-runner import test
  (`SCM_RIGHTS` over AF_UNIX between guest processes) with identical results and unchanged socket counters.
  Effort 3-4 engineer-weeks, risk M, can be handed to MNRuntime-3 on its own because it changes nothing visible.
- **Stage 3b "runner-local socket module" (after the limited carrier works for syscalls).** Runner-side module,
  per-runner kqueue and the supervisor kq-of-kq notifier, import at first use, close queue, exit cleanup, the
  default-off switch, native proof with the Firefox harness (network-heavy), fault injection (kill a holder mid-send,
  close from a non-holder, fork storm importing one listener). Effort 6-8 engineer-weeks, risk H (fd lifetime and
  the close protocol are the classic leak/hang sources; PS5 socket calls from a runner and kqueue-in-kqueue are
  unverified there and fall under the probe ban, so first PS5 exposure is a runtime ELF after native proof).
- Net effect on the total: +9-12 engineer-weeks (the limited-carrier forwarder item for sockets, about 1-2 weeks, is
  deleted), i.e. the syscalls-only-plus-sockets cut is about 30-38 weeks for one engineer.

### 10.4 Risks specific to this goal

1. **Descriptor lifetime.** The close protocol must be exact: `shutdown(anchor)` ends the connection, lazy per-runner
   closes only free descriptors; a lost `CLOSING` leaves a socket open on the wire. Mitigation: generation checks
   everywhere, the audit, and the anchor being the single wire-level authority.
2. **Import storms** (an epoll set or a fork of a server with thousands of sockets): batch import and per-process
   caching; measure before enabling by default.
3. **Per-runner fd limits and kqueue count** on the PS5 are unknown; the runner already runs with few descriptors
   (`closefrom`, fixed `RUNNER_*_FD` slots).
4. **Broad IRQ wake** scales with socket count; known today, not worse.
5. **SDK/Sony sandbox**: whether a runner process may create and poll sockets on the PS5, and nest a kqueue in
   another process's kqueue, is not known from the repo; no probe may be run (KNOWN_FACTS #0).
6. **Accounting**: the lease must not be held across a native socket call that could block: all native calls are
   non-blocking, but a `sendmsg` of 64 KiB on a runner carrier still holds the lease; keep `HOST_IO_BYTES` and time-box it.

## 11. Stage 1 result (foundations, native FreeBSD, VM slot H; commit on branch `shared-kernel`)

What it is: `LKL_SHARED_KERNEL=1` (needs a runtime built with `SHARED_KERNEL=1` and a kernel with
`CONFIG_LKL_MEMORY_START=0xf100000000`). `lkl.o`'s writable sections (`.data*`, `.init.data`, `.bss`, `.rodata`,
`.pci_fixup`; 6.2 MB) are renamed to the output section `shk_data` (`scripts/shk-rename-sections.sh`, linked with
`shared_kernel_pad.c`), `shk_early_init()` (first statement of `main`, before any thread or the zygote) remaps that
exact page range `MAP_SHARED`, and a 1 GiB shared arena at 0xf300000000 backs the semaphores, mutexes, thread
tokens, TLS keys, fiber descriptors and stacks (`lib/fiber.c` gained `lkl_fiber_set_shared_alloc`), the clock-event
timer and the kernel's `mem_alloc`. Kernel RAM moved above the guest address range, and `VMALLOC_END` follows RAM
when `CONFIG_LKL_MEMORY_START >= 0xf000000000` (`pgtable-mmu-3level.h`). No runner calls Linux yet.

Evidence (not run on the PS5):
- Unchanged native Ubuntu boot (forced 16K, `vdso=0`, flags of `perf2/microrun.sh`): guest ssh up in ~30 s warm,
  `uname` and `systemctl is-system-running` identical to the knob-off boot of the same binary (`degraded` in both),
  `shared_kernel_active` printed with 6 209 536 data bytes at 0x40a29000, supervisor VMMAP shows the shared mapping,
  0 `shared_kernel_fatal`.
- Guest syscall round trip, same VM, same binary: `getppid` p50 8.8-9.1 us (knob on) vs 9.5 us (stock binary, section 4);
  `fstat(0)` p50 12.0-12.4 us vs 15.1 us. No difference attributable to the knob; the improvement vs the earlier
  baseline is the newer build (m161). Knob on adds nothing measurable because the owner thread is still the only
  Linux thread.
- Browser harness (stock Firefox + xeyes via the autostart units, `DISPLAY=192.168.3.206:0.0`, forced 16K, 5 min per run,
  `ps5`-style rootfs copy): from inside the guest the X server answered (`x11 setup reply status 1`, accepted).
  Deaths, knob on x3 / knob off x2: Firefox `native_poison` SIGSEGV (`fault_in_code_range`, pid ~690-694) followed by
  `native_containment_abandoned` -16 in 2 of 3 on-runs and 2 of 2 off-runs, the known Firefox failure
  (KNOWN_FACTS 13). One on-run (the first) additionally lost an early guest process (pid 78, SIGSEGV with a fault at
  0x395c000, then sshd refused connections); it did not repeat in two more on-runs and has no off-run counterpart in
  five runs, so it is an unexplained single event, not yet attributable and not excluded. Counters (`lkl_acct` lease
  gets per 439 s): on 9.9 M / 8.7 M, off 10.3 M / 7.9 M.
- The stock m161 tree does not build natively with `-Werror` (`runner_zygote_sdk_trace`, an unused variable in
  `zygote_client.c`); `runner_zygote.h` now carries a native no-op and the proof build used
  `-Wno-error=unused-variable`. The kernel build also needs the generated include copy refreshed after the overlay
  rsync (`kernel-build/tools/lkl/include/*.h` was stale and produced a spurious `class_calls` error).

Not claimed: no runner maps the kernel yet; supervisor image base (0x40000000) still lies in the guest range
(native runs use `SUPERVISOR_IMAGE_BASE` only for forced-16K layouts); PS5 behaviour unknown.

## 12. Stage 3 result: limited-carrier direct entry (native FreeBSD, VM slot H; commit on `shared-kernel`)

Switches (both staging only; the shipped design deletes the old path and the switches): `LKL_SHARED_KERNEL=1` (stage 1) and
`LKL_DIRECT=1` (stage 3; optional `LKL_DIRECT_NRS=110,102,...` narrows the set). Build: `SHARED_KERNEL=1`, kernel
`CONFIG_LKL_MEMORY_START=0xf100000000`.

### 12.1 What runs where

A runner thread stopping on an eligible syscall (`lkl_ext_task_direct_eligible`: fstat, lseek, uname, getrlimit, getuid,
getgid, geteuid, getegid, getppid, gettid, sched_getaffinity: none blocks, wakes another task, signals, changes an address
space or reaches a host service) does not publish an event. `runner_direct_try` (runner_trampoline_direct.inc, called
from `runner_trampoline_park`) builds the entry registers exactly as the supervisor's
`guest_worker_ext_user_entry_state` does, calls `lkl_ext_task_direct()` on the arena kernel stack of its context, installs
the result in `page->cpu`/`page->xstate` and resumes the guest locally (`local_enter`, as for a discovery stop). The owner
never sees the stop. `lkl_ext_task_direct`:

1. `lkl_cpu_try_get_nowait()`; busy -> -EAGAIN and the owner path serves (try-lease-else-owner).
2. Task must be live, idle (mailbox IDLE), not runnable, no pending signal; nothing else runnable (`single_task_running`).
3. Direct carrier flag (`lkl_cpu_direct_set`) on: `run_irqs`/`run_irqs_bounded`/`lkl_cpu_fiber_waiter_yield` leave IRQ work
   pending and re-arm the supervisor's IRQ pump; `lkl_cpu_put_direct` never adopts a runnable fiber on release.
4. Request goes straight into the task's mailbox (no ingress list), `wake_up_process`, `yield()` (up to 32 more if the task
   was merely preempted), consume DONE. `task->thread.ext_direct` makes the stop epilogue skip `flush_mm` (the projection
   callbacks are supervisor-private).
5. Not finished after the retries: the request stays in the mailbox as an orphan (`direct_orphan`, completion notifier kept
   quiet), the runner publishes the same stop to the owner, and the owner's `lkl_ext_task_submit_inline` adopts the orphan
   instead of enqueueing (generation rewritten, DONE consumed if it already finished). Seen 143 times in 150 000 calls; no
   death.

Per-process state a runner needs but the supervisor creates late (hosted vmalloc aliases, the RAM backing, per-thread
carrier/errno/TLS) is handled by: an append-only alias log in the kernel (`lkl_alias_log`, replayed per process at lease
acquisition through the `alias_sync` host op), `RUNNER_RAM_FD` (10) added to the zygote descriptor set, and a per-thread
`shk_ctx` in the arena found through the thread's native GS base during the call.

### 12.2 Evidence (same VM, same binary, alternating, 3 + 3 boots of the Ubuntu rootfs, forced 16K, `vdso=0`)

| call | owner path p50 / p99 | direct p50 / p99 |
| --- | --- | --- |
| guest `getppid` | 9.5-11.0 us / 20.4-25.0 us | 4.0-4.1 us / 10.9-11.8 us |
| guest `fstat(0)` | 12.9-16.0 us / 34.7-40.0 us | 7.3-7.6 us / 21.9-28.7 us |

`deaths_before_teardown=0` and `abandon=0` in all six runs; 116 000-150 000 direct completions per boot. Served/refused per
boot (last `lkl_direct` line): busy 22 852, runnable 21 824, task_state 5 917 (the task was not in the idle state: not
yet started / exiting), blocked-then-adopted 143.

### 12.3 Bugs found on the way (each cost a boot; keep for the next stage)

- A runner forked from the zygote has the supervisor image with every lazy PLT slot still unresolved; the first libc call
  entered rtld, whose lock needs a libthr curthread, read through `%fs` = the guest's TLS (fault address 16 = `fs:0x10`).
  Fix: link the supervisor `-z now`. Any process-private static set after the zygote forked (`lkl_fiber_set_shared_alloc`,
  hooks) is invisible to runners; set before `shk_early_init`'s fork or publish through the arena.
- `rflags`/`rcx`/`r11` and the error numbers of the direct API are Linux values; the runner includes FreeBSD errno.h.
- `inline_inflight` suppresses the completion notifier; the owner's submit rejected a stop whose flag a direct call left
  set (-EPERM -> contained death).
- `Kconfig`: `LKL_MEMORY_START` had no prompt, so the relocated base in the config file was silently ignored.

### 12.4 Not done / not claimed

- Eligible set is 11 syscalls. Everything that touches memory mappings, blocks, signals, forks or reaches a host service
  still takes the owner path; widening needs the projection (`flush_mm`) and notifier rewrites listed in section 9.
- Native only. The PS5 zygote trims the supervisor image, so the runner there lacks the kernel text/data/arena unless the
  keep ranges (`runner_zygote_trim_once`) are extended; the RAM fd and `-z now` equivalents on the PS5 toolchain are
  untested. No PS5 exposure by this work.
- Direct calls run kernel code under the lease on a runner thread: `kernel printk` from there goes raw to stderr, `panic`
  exits the runner.

## 13. PS5 enablement design (for MNRuntime-3's review; nothing here has run on the console)

Goal: a runner on the PS5 can execute the eligible syscalls of section 12 itself. This needs five things the native build gets
for free because the native zygote is an untrimmed fork of the supervisor.

### 13.1 What the PS5 runner process has, and what direct entry needs

After `runner_zygote_trim_once` a runner owns only the KEEP groups (runner text/rodata/data, shared decoder, zygote service
text, decoder tables, the native TCB window, the main stack, the shared pages) plus the descriptors the zygote hands it
(`runner_zygote.c stage_descriptors`: report, backing, control, code, fork, time, notify, and since the native branch RAM).
Everything else of the payload image (the whole LKL kernel text, rodata and data, libc, the SDK stubs) is unmapped. The kernel is
reached through nothing but its own text, its own data and the host operations table. Facts from the native build that carry
over: `lkl.o` has 3 undefined symbols (`lkl_bug`, `lkl_printf`, `_GLOBAL_OFFSET_TABLE_`); the kernel calls the host only through
`struct lkl_host_operations`.

| # | Need | PS5 mechanism (proposed) | Why not the native one |
| --- | --- | --- | --- |
| N1 | kernel text and rodata present at their link addresses | two new retained groups in `ps5/payload.ld`: `.shk_text` (`lkl.o` .text, `shared_kernel.c`, `fiber.c`, and the new libc-free helpers, 16 KiB aligned, start/end symbols) and `.shk_rodata`; two more `keep[]` entries in `runner_zygote_trim_once` (array 14 -> 16) | native keeps the whole image |
| N2 | kernel data (`shk_data`, 6-14 MB, relocations already applied) shared between all processes | supervisor copies it into an anonymous shm object once (before the zygote forks, like the native remap), remaps its own range `MAP_FIXED\|MAP_SHARED` from that fd, and passes the fd to every runner in a new descriptor slot; the runner maps it itself, `MAP_FIXED` into the hole the trim left. The trim keeps nothing of the data | native relies on fork inheritance of a `MAP_SHARED` mapping; KNOWN_FACTS 2 records fork inheritance as unproven on the PS5, while "runner maps a received fd `MAP_SHARED`" is exactly what projection does today |
| N3 | arena (semaphores, mutexes, fiber stacks, ops table, thread contexts) | same as N2: one shm fd, runner maps it | same |
| N4 | LKL RAM at its kernel base | same as N2/N3 (native already does this with `RUNNER_RAM_FD` 10) | n/a |
| N5 | every call from the direct path stays in retained code | host operations that used libc get retained, libc-free versions: `memcpy/memset/memmove`, `print` (raw write to the report fd or dropped), `panic` (exit), `time`, `jmp_buf_*` if reachable; no PLT/GOT call may be reachable from `.shk_text` (the native `-z now` fix was the same defect: an unresolved lazy slot entered rtld) | libc and the SDK stubs are gone after the trim |
| N6 | syscalls | `shk_sys` becomes a call of `runner_trampoline_syscall6` (already in retained runner text; `jnc/negq` convention matches) | a second raw `syscall` site in new text would be a new, unreviewed instruction address class on a kernel that already rejects some callers |
| N7 | thread identity | native GS base := per-thread `shk_ctx` during the call (`sysarch(AMD64_SET_GSBASE)`, already used by the dispatcher); FS is the guest's and never touched | unchanged |

### 13.2 Address plan (needs facts I do not have)

Native uses RAM 0xf100000000, vmalloc window 4 GiB above it, arena 0xf300000000, all above `LKL_EXT_USER_TASK_SIZE`
0xf000000000, so guest mappings can never collide and a replayed vmalloc alias (`alias_sync`, `MAP_FIXED`) cannot clobber a runner mapping.
`RUNNER_CONTROL_USER_MAX` is 0xefffffffff. Evidence from a PS5 runner's raw birth VMMAP (artifacts/ps5/20261108T091457172529Z-ubuntu-ssh,
`birth_vmmap_order_raw`): payload image from 0x200a78000, system modules 0x7efe40000..0x8154d0000..0x8ff804000, the top shared page
0xdfff7f8000. Whether the PS5 maps anonymous/shm memory in 0xf000000000..0x10000000000 is not established anywhere I can find
(the F10 note says the 256 MiB grant ending at 0xf000000000 is "below the user ceiling", which is the guest ceiling, not the
hardware one). Questions for MNRuntime-3 / Main: (a) any evidence of a successful PS5 mapping at or above 0xf000000000;
(b) the actual user VA limit of the console kernel; if there is none, the fallback is to keep RAM/arena/vmalloc in the low window
(RAM 0x50000000 as today) and report them to the kernel as native-occupied ranges per runner (the census that already reports the
runner image), which also needs the vmalloc window shrunk or moved so no alias can land on a runner mapping (the supervisor image
0x200a78000.. and the system modules sit inside the current window).

### 13.3 Budgets and gates

- `check-runner-image-closure.py`: runner groups are exactly at their 524 288-byte limit; the direct path adds about 2 KiB of runner
  text and a few statics. It needs either one more 16 KiB page of budget (Main) or a page freed elsewhere. The new `.shk_*` groups are
  not runner groups: they get their own span, limit (kernel text is about 9.2 MB + 2.4 MB rodata, a fixed property of the kernel
  build, so the limit is a ratchet on the measured size) and the same closure rules (no PLT/GOT target outside retained groups;
  every direct call/RIP reference resolves inside retained groups). `AGENTS.md` invariant "workers must be native runner executables, not
  independently booted LKL instances" stays true (one kernel, shared), but "runner image is kernel-free" (closure script docstring) does not.
- `check-elf-load-margins.py`: new groups sit inside the existing three PT_LOADs; no new segment.
- `runner.c`'s raw birth VMMAP report stays valid: the runner maps N2-N4 after it prints the report (the report is the
  pre-direct picture), and the supervisor learns the runner's direct ranges from the control page, not from a vmmap.

### 13.4 What is new on the console side (for the run note)

New mappings in every runner (three shm objects, ~2.6 GiB of address space, mostly untouched; arena resident use measured 10-380 MB natively),
one more descriptor per runner, kernel code executing on a runner thread under the CPU lease (a bug there holds the lease: the supervisor owner
waits for it exactly as it waits for any lease holder), `sysarch` GS writes on the runner thread, and no new supervisor calls. The knob is default-off
(`LKL_DIRECT` read once at supervisor start); with it off the runner never maps anything extra, takes no new path, and the descriptor is not sent.

### 13.5 Order of work

1. Native: replace inheritance by fd mapping (N2-N4) behind the same knob and prove it with a runner that first unmaps the three ranges
   and then maps them from the descriptors, i.e. the order the trimmed PS5 runner sees (the zygote trim itself cannot run natively, KNOWN_FACTS 5).
2. Native: libc-free helpers (N5/N6 with a native `shk_sys`) plus a build gate that fails if `.shk_text` references a PLT/GOT slot or an undefined symbol.
3. PS5 build: linker groups, keep entries, closure checker, `ps5/build-mn.sh` ELF with the knob compiled in and default off; facts and margins checks.
4. Review by MNRuntime-3 of the trim change (smallest possible: two keep entries) before any ELF leaves the build machine; Main decides the console run.

### 13.6 Review answers and risks found on the way (MNRuntime-3, Main, 2026-11-08)

- Address plan: no PS5 mapping at or above 0xf000000000 is known (the supervisor itself rejects > 0xefffffffff; the highest proven
  mappings are the time page at 0xdfff7f8000 and a kern.proc entry near 0xe000000000). Main: use the low window. So RAM stays at
  0x50000000, the arena and the kernel's hosted-alias (vmalloc) window move into low addresses that are reported to the kernel as
  native-occupied in every runner (the supervisor already does this for the runner image; the census still assumes RAM at 0x50000000, see
  `worker_memory.inc`, `control_census.inc`). The vmalloc window must be disjoint from every runner mapping (image at 0x200a78000, system
  modules at 0x7efe40000..0x8ff804000): a replayed alias uses `MAP_FIXED` and would otherwise replace a runner mapping.
- Budget: `RUNNER_LIMIT` (524 288) is a self-imposed ratchet, not a loader limit; Main approved +1 page (540 672). Load margins
  (16 383 between PT_LOADs) are unaffected because the new groups sit inside the existing PT_LOADs.
- Syscalls: reuse `runner_trampoline_syscall6` only; no new `syscall` instruction in retained text (MNRuntime-3 will refuse one).
- `runner_zygote_trim_once` checks each keep group as 16 KiB aligned and re-derives it from linker symbols: the new groups get their
  symbols and join the same loops (`for group < 9`, `keep[12]`/`keep[13]` special cases); `runner_zygote_vmmap` (1 MiB static) must still hold the snapshot.
- **R1, the biggest unknown: the PS5 charges every mapping, even an untouched reservation, to one budget shared by the payload's process tree**
  (comment above `release_idle_thread_slots`: 63 idle thread slots cost about 82 MiB per runner and had to be released). Mapping 1.5 GiB RAM +
  the arena + the kernel data into every runner would multiply that charge by the runner count unless the PS5 charges a shared object once. That
  is unknowable without a console test (banned), so the design must not need it: the runner maps kernel RAM/arena/data **on demand in 1 MiB
  chunks** from the received descriptors, from its native fault handler (a fault inside the kernel windows while `in_kernel` is set maps the chunk
  and retries the instruction; any other fault is the existing guest/native fault path). The charge is then proportional to what direct calls touch.
  Native proof is possible (the handler logic is the same), the PS5 charging itself is not.
- **R2, a runner killed inside the kernel holds the CPU lease forever.** Containment kills runners with SIGKILL (KNOWN_FACTS 1: kills are already
  the most dangerous host operation). `in_kernel` must be published in the control page and the kill path must not signal a runner whose thread is
  inside the kernel; the window is microseconds, but "never spin/poll" forbids waiting for it, so the deferral has to be an event (the runner's
  exit from the kernel wakes the supervisor's existing runner-exit notification). Native test: kill a runner at random points of a direct-call loop.
- **R3, per-thread kernel contexts must not outlive their thread** (found natively: 256 KiB kernel stacks of dead runner threads leaked, 1139 of them
  = 285 MiB in a 7-minute Firefox run; the owner path and the shared kernel without direct entry stay at 10 MB). Fixed: a direct call borrows a
  context + stack from a pool in the arena for its duration (only the lease holder runs kernel code, so the pool holds a handful).
- Native 400-fork/1500-thread churn kills the guest's sshd with or without the knob (25 contained deaths at baseline), so it is not a valid leak test as written; the
  leak test uses 600 threads + 60 forks per round.

## 14. Progress on the PS5 order (2026-11-08, native FreeBSD, slot H; PS5 untouched)

Done and proven natively (boot + guest getppid/fstat latency unchanged at 4.1 / 7.7 us p50, 0 deaths):

- **Arena growth (Main's item 2): it was a leak, mine.** Each runner thread kept a 256 KiB kernel stack + context forever (1139 of them = 285 MiB in
  a 7-minute Firefox run; the shared kernel without direct entry stays at 10 MB). A direct call now borrows a context from a pool in the arena
  (`shk_ctx_get/put`). Churn test (600 threads + 60 forks per round, 3 rounds): arena live 10-11 MB before and after, bump flat; control without
  the knob identical. Per-size-class live counts are in the periodic `lkl_arena` line.
- **No fork inheritance (13.1 N2-N4).** Runners no longer rely on inheriting the arena or kernel data: the zygote passes three descriptors
  (`RUNNER_RAM_FD` 10, `RUNNER_SHK_ARENA_FD` 11, `RUNNER_SHK_DATA_FD` 12), the first direct call unmaps whatever the fork inherited, and
  `runner_shk_demand_map` maps 1 MiB chunks of RAM/arena/kernel data from the descriptors when the native fault handlers see a fault inside a kernel
  window with `in_kernel` set (both `runner_trampoline_fault_handler` variants). A runner touches ~10-12 MiB of the arena (R1 mitigation).
- **Libc-free runner-reachable code (13.1 N5).** lib/fiber.c is not used in shk builds (it is back to m161): `op_fiber_*` in `shared_kernel.c`
  are arena-resident ports (same register switch, mxcsr/x87/errno host-context save when the kernel asks, a canary instead of guard pages).
  Everything that needs pthreads or the posix-host library is reached through `struct shk_sup` (supervisor fills it; a runner that finds
  itself in such an op is fatal). Gate: `scripts/shk-reach.py` (call-graph reachability from the host-op entry points over the compiled objects):
  externals reachable from the runner-visible ops = none.
- PS5 baseline: `ps5/build-mn.sh` on this branch (knobs off) builds and passes `check-runner-image-closure.py` (runner_groups=524288, at the limit)
  and `check-elf-load-margins.py` (16383).

Next, in order: split `shared_kernel.c` into a runner-retained object (`shared_kernel_rt.c`) and the supervisor part so the linker script can group by
object; `.shk_text/.shk_rodata` groups in `ps5/payload.ld`; keep entries 14/15 in `runner_zygote_trim_once` (empty ranges are skipped, so non-shk builds
are unchanged); extend the closure checker for the new groups (budget +16 KiB approved); report RAM/arena/alias windows as native-occupied per runner;
`runner_trampoline_syscall6` instead of the inline `syscall`; in-kernel kill protection (R2).

## 15. PS5 build (2026-11-08): what exists, what is unproven

`PS5_SHARED_KERNEL=1 ps5/build-mn.sh` (build/mn.mk carries `PS5_SHARED_KERNEL=0`; the knob changes the kernel config `CONFIG_LKL_SHARED_KERNEL`,
the supervisor sources and the link) produces `build/ps5/console-stages-perf/lklfb-ubuntu-init.elf` that passes
`check-runner-image-closure.py` (runner_groups 540 672 of the new limit; `shk_text` 9 519 104 and `shk_rodata` 16 384 are retained groups that are
checked by their own rules) and `check-elf-load-margins.py` (16 383). With the knob 0 (default) the same script builds the m161-equivalent ELF.
Run-time switches (both default off, baked into the stage config by the PS5_SHARED_KERNEL=1 build (the PS5 has no environment; ps5/stages/runtime_stage.c SHARED_KERNEL_CONFIG)): `LKL_SHARED_KERNEL=1`, `LKL_DIRECT=1` (+ `LKL_DIRECT_NRS`).

New on the console side when both are on: the supervisor creates two named POSIX shm objects (the same primitive as the kernel's RAM, posix-host.c) of 1 GiB
(arena, at 0x1c0000000, `MAP_EXCL`) and the kernel's writable data (14 MB, remapped over its own image range), passes them and the RAM fd
to every runner (descriptors 10-12, zygote protocol: fd mask 128/256/512), and the runner maps 1 MiB chunks of them on demand when a direct call faults inside
those windows. A runner thread then executes kernel code for the 11 eligible calls (section 12). The trim keeps `.shk_text`/`.shk_rodata`.

Native evidence for this exact code (slot H): boot + guest getppid 4.2 us / fstat 7.5 us p50 (owner path 9.5-11 / 13-16 us), 0 deaths; Firefox+xeyes harness
5.5 min on DISPLAY=192.168.3.206:0.0, 0 deaths; arena flat after churn; runner-reachable code has no libc/PLT/TLS reference (`scripts/shk-reach.py`, and on the PS5 ELF the closure checker's
RIP/branch/relocation rules for `.shk_text`).

**Not proven and cannot be proven natively (the reasons not to launch without Main):**
1. Whether the PS5 allows what the supervisor now does at start: `shm_open` + 1 GiB `ftruncate`, `MAP_SHARED|MAP_FIXED|MAP_EXCL` at 0x1c0000000, a `MAP_SHARED|MAP_FIXED` remap over the supervisor's own
   14 MB data range, and per runner `MAP_SHARED|MAP_FIXED` of fd chunks (R1: charged per mapping). All fail closed (`shared_kernel_fatal`, exit 97) in the supervisor; in a runner a failed demand map is the
   existing native-fault death path. Only with the knob on.
2. Kernel text retention in the runner (trim keep entries 14/15) and the `.got` placed in `.shk_rodata`: validated by the closure checker only; the zygote trim cannot run natively (KNOWN_FACTS 5).
3. R2 (a runner killed while it holds the kernel's CPU lease) is not handled: the supervisor's lease waiters would wait for a dead holder. Containment kills of runners are the very operation KNOWN_FACTS 1 warns about; a runner is inside
   the kernel for ~1-3 us per direct call, so the window is small but real. Needed before any run that kills runners: publish `in_kernel` in the control page and make the cooperative-exit path defer; recover the lease from a dead owner.
4. The supervisor-created threads use `pthread_attr_setstack` on an arena stack (native-proven; the PS5 SDK's wrapped `pthread_create` is not).
5. The kernel's alias window (4 GiB after RAM, 0x1b0800000 end) and the arena are assumed free on the PS5 below the payload image at 0x200a78000 (birth VMMAP of M196+ shows nothing below it).

Files for review (all in this branch): `ps5/payload.ld`, `ps5/build-console-stages.sh` (+`payload-shk.ld` generated), `ps5/build-mn.sh`, `build/mn.mk`, `scripts/check-runner-image-closure.py`, `scripts/shk-rename-sections.sh`,
`host/freebsd/runner_zygote.c` (keep[14..15], fd mask), `host/freebsd/shared_kernel*.{c,h}`, `host/freebsd/runner_trampoline_direct.inc`.

## 16. Widened direct set (native, 2026-11-08)

The runner's coarse filter (`lkl_ext_task_direct_eligible`, bitmap now 512 bits: openat/newfstatat/statx/getrandom were silently dropped by the old 256-bit map) admits: read, pread64, close, lseek,
stat, fstat, lstat, newfstatat, statx, access, faccessat(2), readlink(at), openat (read-only), getdents64, getrandom, prlimit64 (read), uname, getrlimit, sched_getaffinity, the id calls, set_tid_address and
set_robust_list. The kernel then decides per call (`ext_direct_args_ok`, under the CPU lease, before the task is woken); anything else takes the owner path:

* user output buffers must be present, writable and dirty in the task's Linux page tables (a missing page would be a projection fault the carrier cannot wait for); path arguments need their first two pages present;
* file descriptors (read/pread/getdents/lseek/close) must be regular files or directories on ext4/tmpfs/ramfs/proc/sysfs/vfat (no sockets, pipes, devices: they reach host services or sleep);
* the task must be in plain state: not TASK_NEW (a clone child at its first stop is started by the owner's ingress; `wake_up_process` cannot), no signal pending, **no queued native projection work** (`pending_ops`: a fork child's first
  stop; the owner applies it before the task resumes, a carried call would resume the runner without it and the guest faulted on pages the native side never got), and a carried call that still reports projection_pending is fatal (not masked).
A call that sleeps is orphaned to the owner (stage 3 mechanism, counted per number: `lkl_direct_nr` with ok/bail/gate/orphan, `lkl_direct_hist` is every runner stop by number).
virtio doorbells written by carried kernel code (the block device) are queued in a ring in the arena and replayed by a supervisor forwarder thread (futex-parked, no polling); iomem reads in a runner are fatal.
Removed: rt_sigaction (contained deaths: it installs handlers the owner's signal state needs).

Findings that cost time and the cause of each: (1) the `shk_global` struct grew past its arena page (nr_hist), corrupting the allocator at boot: now a static assert on `SHK_GLOBAL_PAGES`; (2) polkitd `kill_escalation` at ~115 s with set_tid_address/set_robust_list
admitted: thread-start calls ran on a TASK_NEW child; (3) guest SEGV in forked children after `access`/`openat`: pending projection ignored. Both found by bisecting the set on the native VM and reading the guest task's census, not by a timeout.

Measured natively (same VM, forced 16K granule, python loop, p50): getppid 4.1 us (owner 9-11), pread 5.3 us (owner 10.5), access 5.8 us (11.0), readlink 7.2 us (12.7), openat+close 10.7 us (20.9), stat 8.9 us (13.6).
Under the Firefox harness the direct path serves about 330k of ~1.25M syscalls in 7 minutes (the rest are not in the set, or poll/futex/write/mmap which need the later steps).

### 16.1 Failure classes found while widening (native, same VM, 80 s boots, "real" = a contained death that is not a teardown `native_exit`)

1. **Orphaned direct call versus the owner's STACK_WINDOW pre-operation (ours, fixed).** A direct `getdents64` slept (disk read), was left in the task's mailbox (`direct_orphan`) and the runner published the stop; the owner's
   `fiber_begin_stop_owner` first submits `STACK_WINDOW` (mailbox op 14) when the stack pointer is near the floor, found the mailbox DONE/busy, `-EBUSY` -> contained error -> the guest died at its first slept call. Fix: the owner asks
   the kernel (`lkl_ext_task_direct_orphaned`) and goes straight to the SYSCALL submit (the adoption) for an orphan. Before the fix: 1 in about 10 boots; after: not seen in 25 boots.
2. **Missing gates (ours, fixed):** TASK_NEW clone child, queued native projection work, path argument pages not present, `set_tid_address`/`rt_sigaction` semantics (see above). Each was found by the guest-task census and the
   `SHK_DIRECT_TRACE` per-tid call log, not by a timeout.
3. **`verify_residents_unstopped` -> `external_user_projection_failed publish_residents -22` -> `worker_vm_failed` (NOT ours, pre-existing).** A revocation of one 4 KiB page (UNMAP) runs the vm barrier; `shared_verify_residents_stopped` / `shared_publish_residents`
   then find the owner's own member in control state PARKED with a NEW unclaimed event (`event_seq = claimed_seq + 1`), so `worker_memory_stopped()` is false and the whole process is killed (`translation_group_failure`). Same signature as the PS5 M140/M141
   Firefox deaths that `clear_residents` already repairs with a re-stop. Measured with the shared kernel on and direct OFF: 1 in 25 boots; with the widened set ON: 1 in 25 boots (the same event). The `publish`/`verify` checks do not have the re-stop that `clear_residents` has;
   handed to MNRuntime-3 (the barrier code is its).

## 17. PS5 console loss with shk-ad05d73b (2026-11-08): cause analysis and fix

Facts (evidence: ps5/live/evidence/shk-ad05d73b-ping.log, artifacts/ps5/20261109T050017203395Z-ubuntu-ssh: collector.out, ports.log, hold.log):
* The log collector CONNECTED at 22:01:35 and the live log stayed EMPTY (0 bytes); pings answered until about 22:01:55, then rc=1 and `No route to host`; 8084/9021/9607 closed. The console was lost ~20 s after launch.
* The supervisor's early notes (EARLY_STAGE ...) are only flushed once `begin()` starts the log thread, which happens AFTER `runner_zygote_preinit()`. An empty log therefore says the loss happened between `main` and the end of the zygote pre-init, not later.
* M211 and M212 (identical payload layout: the retained `.shk_*` groups, the zygote trim with its 16 keep entries, the zygote fork) ran that same window fine; their only difference from ad05d73b is that shk_early_init() did nothing (knob off).
* So the window contains exactly the new runtime operations: shm_open + 1 GiB ftruncate + `MAP_SHARED|MAP_FIXED|MAP_EXCL` of the arena, the `MAP_SHARED|MAP_FIXED` remap of the supervisor's own kernel-data range, AND, because shk_early_init ran BEFORE `runner_zygote_preinit`, the **fork of the zygote from a process that held those MAP_SHARED mappings**. Measured natively (old order, bind26): the zygote and every runner process held the 1 GiB arena mapping after the fork (37 processes). A fork that inherits a large `MAP_SHARED` shm mapping is the fork+shm class that KNOWN_FACTS 0 lists as the console-killer; the runtime itself never does it (runners map the guest backing after birth from passed descriptors).
* This is the most probable cause, NOT proven: nothing on the PS5 distinguishes it from the mapping operations themselves (the arena creation, or the image-data remap) because no log line exists. The code change below removes the fork-with-shared-mappings condition entirely; it does not make the mapping operations themselves proven safe.

Fix (commit "create the arena and share the kernel data AFTER the zygote is forked"): `shk_early_decide()` runs before the zygote and only reads the switches, publishes the trim decision and hooks the kernel's two libc symbols; `shk_early_init()` runs after `zygote_preinit_done` and creates the arena and shares the kernel data. The PS5 sequence up to and including the zygote fork is now the M211/M212 sequence. Runners and the zygote never inherit a shared-kernel mapping (measured natively, new order: the zygote holds none; runners hold only the chunks they demand-mapped); the old inherited-mapping pruning code is deleted.

What is still unproven on the PS5 and now happens after the zygote exists and before the log thread starts: the arena shm creation and mapping in the supervisor, and the remap of the supervisor's own image data range. A refusal of either prints `shared_kernel_fatal` and exits 97, but the line is only delivered once `begin()` has started the log thread, so a hard loss there would again leave an empty log. Nothing in the repo can prove those two operations safe on the PS5. The minimal run that exercises them without any runner involvement is the build with `LKL_SHARED_KERNEL=1` and `LKL_DIRECT` unset (runners keep nothing); that is Main's decision, not a probe.

### 17.1 Result of shk-68f56c11 (PS5, 2026-11-09) and the cause of the supervisor fault

BrowserLane's run: the console survived; log: `shk_step arena_begin` (+0.00 s), `arena_done_data_begin` (+0.30 s), `data_done_finish_begin` (+0.31 s), then `NATIVE_SUPERVISOR_FAULT signal=11 pc=0x200d45a0c addr=0x200f30db8 rbx=0x200cb81d0 ...` and exit. So the PS5 allowed the 1 GiB shm arena (shm_open/ftruncate/MAP_EXCL) and the remap of the supervisor's own kernel-data range. The fork-inheritance hypothesis for ad05d73b stands (not contradicted); these two operations are now proven fine on the console.
The fault, resolved against the ELF (image base 0x2002b4000, fixed by the frames: caller `_start+0x10`, `__crt_start+0x2d6`): pc = `shk_early_finish+0x2c`; fault address = `shk_sup` exactly (offset 0), inside `.runner_data` [0xc7c000,0xcb8000). `release_supervisor_runner_image()` (zygote_client.c, PROSPERO only) `munmap`s `__runner_text/rodata/data` and the zygote service text from the SUPERVISOR at the end of `runner_zygote_preinit()`; shared_kernel_rt.c's process statics (`shk_sup`, arena pointer, original ops table, `shk_rt_runner`) are in `.bss.runner_keep` = `.runner_data`, so the supervisor lost them. ad05d73b never hit it because `shk_early_init` then ran before the release. Natively the release does not exist, which is why 100+ native boots never saw it.
Fix: when the shared kernel is wanted the supervisor keeps the `runner_data` range (240 KiB) (`runner_zygote_shk_supervisor_data`, set by `shk_early_decide`).

### 17.2 Cause of the PS5 runner death in the arena (shk-e9edeef0), found offline

Fault: `ldmxcsr 0x4(%r15)` in `op_fiber_switch` (pc 0x52998 in the image; read of the TARGET fiber's saved FP state, which lives in the arena)
at address 0x1C0270070, MAPERR, in a runner that holds the CPU lease. The PS5 stage config gives the kernel 2 GiB of RAM (BrowserLane:
`ram_va 0x50000000 ram_bytes 2147483648`), not the 1.5 GiB the design assumed. The kernel's vmalloc window is [ (RAM end + 8 MiB) & ~8 MiB-1 , +4 GiB )
= [0xD0800000, 0x1D0800000); the arena was at 0x1C0000000..0x200000000, so its first 264 MiB sat INSIDE the vmalloc window. Hosted vmalloc aliases
(`shmem_mmap`/`alias_sync`: MAP_FIXED of RAM pages, and the matching unmaps) are replayed in every process that runs the kernel; a replay (or an
unmap entry) over that window replaces or removes the demand-mapped arena chunk under a running runner. Natively the arena (0xf300000000) is
far above RAM (0xf100000000 + 1.5 GiB) and its window (ends 0xf260800000): the overlap cannot happen there, which is why 150+ native boots never
showed it. This is also the only PS5/native difference that needs no PS5-specific kernel behaviour. It is NOT proven (no PS5 capture of an alias
replay at that address); the diagnostics shipped in b6b677c3 (`"shk"` array: refused map result) would not have shown it either, because the
chunk was simply no longer mapped and the demand map succeeded in placing it again only if the fault was taken in kernel mode (a fault taken
while the runner executes the kernel from an alias-clobbered state is not).
Fix: arena moved to 0x300000000 on the PS5 (above the window, above the payload image at 0x200000000..0x203000000; the runner birth VMMAP
(`birth_vmmap_order_raw`) shows nothing mapped between 0x2026xxxxx and the system modules at 0x7efe40000), and `shk_direct_enable()` now
computes the real window from the real RAM size and refuses to start (loud `shared_kernel_fatal`) on any overlap of the arena with RAM or the window.

## 18. Page-table budget on the PS5 and the bounded runner working set (2026-11-09)

PS5 pool (ConsoleCrash `page_table_costs`, via Main): ~2.8 units per resident MiB per mapping (a unit behaves like a KiB), 8192 units, baseline 4.3-6.0k, ~1.5-2k of headroom for everything the runners map after the boot cut, 21-49 live runners.
Unbounded (1 MiB chunks, nothing evicted), native stock boot, 28 runners, procstat RES of the shm mappings (an upper bound): RAM avg 54 / max 214 MiB per runner, arena avg 2.0 / max 5.1, kernel data avg 2.7 / max 5.7: 1.64 GiB total = ~4.6k units. Does not fit.
One-path fix (no fallback): each runner keeps a FIXED number of chunks of each window mapped (FIFO ring, 16 KiB chunks = the PS5 granule: RAM 192 = 3 MiB, arena 96 = 1.5 MiB, kernel data 128 = 2 MiB); a miss maps the chunk and unmaps the oldest of that window; an evicted chunk faults and maps again. Measured natively (same boot, 28 runners): RAM avg 1.4 / max 3.0 MiB, arena 0.1 / 0.6, data 0.6 / 1.5; total 58.7 MiB = ~164 units (+ supervisor arena 5.6 MiB = ~16 units; the kernel-data remap is the same pages as before: net ~0). Worst case (every runner at its cap, 6.5 MiB, 49 runners) = 318 MiB = ~890 units: inside the 1.5-2k headroom. Mappings per runner: avg ~100, max ~250 entries (unbounded: ~25).
A 64 KiB chunk with caps 48/24/32 (same 6.5 MiB) THRASHED natively (stat 191 us, openclose 304 us, write 251 us versus 9/12/6 us): kernel structures are scattered over RAM, so the granule must be the page, not 64 KiB. With 16 KiB: getppid 4.1 us, pread 5.4, stat 9.1, openclose 11.7, write 5.8 (unbounded numbers: 4.1 / 5.3 / 8.9 / 10.7 / 5.8): no measurable cost. 8 stock boots: 0 I/O errors, 0 deaths, 0 fatal, 86-156k direct completions each.

## 19. R2: a runner killed while it executes shared-kernel code (implemented and proven natively)

Why recovery is not possible: a runner inside the kernel holds the single CPU lease and is, at the instant it dies, anywhere in a kernel call: possibly holding kernel mutexes or spin state (the lease is the only exclusion), having half-updated a list, a page-cache page, a dentry or the fiber/ctx structures in the shared arena, and with its registers (the only record of where it was) gone with the process. Releasing the lease and carrying on would run the rest of the guest on structures of unknown consistency; completing the call from another thread is impossible without the dead thread's registers. So the defined path is: detect, say so, and end the supervisor, which ends the guest. It must be LOUD and must never be a hang.

Mechanism (commits "runner died in the kernel is fatal", "containment: the died-in-kernel fatal check sits on both native-death paths"): the runner publishes `shk_in_kernel` in its control page around every kernel entry (set before the first kernel instruction, cleared after the last one; the pause handler defers a cooperative exit while it is set). The supervisor's native-death containment (both paths: the exit-with-fault path and the plain native_exit path) reads the flag of the dead runner's page after `native_death_context`; if it is set it flushes the trace and ends the supervisor with `SHARED_KERNEL_FATAL reason=runner_died_in_kernel guest_pid=N` (exit 97; on the PS5 also on the terminal log channel). It takes no CPU lease and runs on the thread that observed the death, so a lease held by the dead runner cannot block the detection.

Proof (native, stock image, compile-time injection `SHK_TEST_KILL_IN_KERNEL=3000`: one runner SIGKILLs its own process from inside the kernel window after 3000 kernel entries): 6 of 6 boots: `SHARED_KERNEL_FATAL ... guest_pid=127-129` printed and the supervisor exited 4-5 s after boot (the kill lands ~2-3 s in), no hang, no surviving process. An earlier injected map-failure death (SHK_TEST_FAIL_MAP) showed the same, and it exposed that the check had only been on one of the two death paths (a plain SIGKILL takes the other): fixed. Control (`SHK_TEST_KILL_OUTSIDE=3000`: the same SIGKILL taken just OUTSIDE the kernel window, flag clear): 4 of 4 ordinary contained deaths (`native_contained_death cause native_exit signal 9`, guest pid 128), NO shared-kernel fatal; the guest (systemd) then decided on its own to reboot and the runtime shut down through its normal path. Both injections are compile-time, default off, and are not in any PS5 build.

## 20. Native continuation after the console freeze (SharedKernel2, 2026-11-09)

No PS5 payload was uploaded or launched by this lane. `shk-cd80530a` must not be
relaunched; no shared-kernel console ELF is eligible while the freeze cause is
unapproved.
**Withdrawn qualification:** the Firefox harness observations in this section
used the non-stock `5f27de57…` checkpoint with baked-in browser units.
They are diagnostic evidence only: never acceptance, gate, or comparison
evidence. See `WITHDRAWN_PROOFS.md`. Separate 4 GiB observation-boot images had
unverified provenance and also establish no stock-Ubuntu acceptance.


The predecessor's `w63` Firefox loop overlapped a separate harness which killed
the same runtime; those lives are not clean reproduction evidence. Its final
`x63` loop left only `br_x63_1.log` on slot H when work resumed; a complete scan
of that 38,729,581-byte file found no shared-kernel fatal. The earlier
`br_w53a.log` containing the original `host_socket` fatal is no longer present
on H; the predecessor transcript retains the fatal line but not an attributed
direct syscall or host operation.

An isolated repeat with the predecessor's `bind63`, `LKL_SHARED_KERNEL=1`,
`LKL_DIRECT=1`, forced 16 KiB and strict granule checking completed the Firefox
harness without a contained death or shared-kernel fatal. Evidence:
`probes/shared_kernel/results/resume63.log.gz` and
`resume63.profile.txt`. The latter is the unmodified output of
`scripts/ps5-run-profile.py` from the m161 worktree, against that log:

| Counter (last periodic record, sequence 44) | Observed |
| --- | ---: |
| Wall | 439.9 s |
| Direct completions | 575,838 |
| Runner syscall stops | 1,346,602 |
| LKL lease held | 29.3 s |
| Owner busy / idle | 51.8 / 388.1 s |
| Owner user / system CPU | 22.7 / 7.6 s |
| Translator stop time | 45.0 s |

This is a single-arm observation, **not** evidence of a speedup, nor a fix of
the rare fatal. The harness reported active Firefox and xeyes units; it did
not establish a changing Firefox content-area hash, so this is not a browser
liveness acceptance result.

Fatal attribution now retains the complete direct-call arguments (the previous
six-hex-digit truncation lost pointer bits), the host-op caller PC, and the
original second argument of the host op (the socket operation selector).
These are emitted only on the existing terminal fatal path, not from normal
kernel execution. The caller PC is needed because the direct path's initial
`single_task_running()` admission does not itself prove which fiber executes
after a syscall sleeps or wakes another task. Unrestricted fiber-to-fiber
switching is a source-supported candidate, not an established culprit.

The next instrumented series (`binresume64`) completed four Firefox diagnostic
lives with zero contained deaths/fatals and then failed during the fifth
non-stock boot before SSH. `resume64_5.log.gz` preserves that failure:
`native_exit_abort_origin` reports RIP `1073911059` (`0x40029513`),
fault address `20850064`, and `shk_in_kernel` remained set. Native
`llvm-objdump` of that exact `lkl-ubuntu-runtime` identifies
`lkl_owner_note_host+0x13`, `movq -0xe3b0(%rax), %rcx`, after loading `%fs:0`.
That accesses supervisor TLS using the runner's guest FS base.
`lkl_owner_note_host` is called by the supervisor projection adapters in
`src/lkl/worker_process_ext.inc`; its diagnostic TLS load is the first fault,
not the cause of entering a supervisor-only callback. It has not been disabled
or bypassed.

`binresume66` compiled successfully natively with memory-only death attribution
for the carried syscall number and fault-time RDI/RSI/RBP in the existing
`native_death_context` record. These fields are not yet exercised by a captured
fatal. Main approved a native-only explicit supervisor-carrier handoff design
for implementation, contingent on wake-audit publication/consumption tracking,
loud full-queue failure, lock/deadlock analysis, and before/after latency and
direct-served-share evidence. No integration or console ELF was approved.

### 20.1 Supervisor-carrier handoff implementation and safety argument

The native-only implementation parks the *same Linux continuation* immediately
before the centralized host-socket call and each registered projection callback.
It does not replay a syscall or skip an operation. A stack record is linked into
the shared kernel's handoff list under the CPU lease; the task becomes
`TASK_UNINTERRUPTIBLE`; the existing deferred-notifier ring publishes exactly one
wake callback and raises the external-fiber IRQ. `schedule()` returns the direct
carrier to its existing orphan/adoption path. The supervisor IRQ drains the ring,
wakes that task, and the continuation enters the original callback unchanged.
The callback asserts supervisor execution; no delay, retry, timeout, priority
change, or recovery sweep is introduced.

**Wake guarantee and bounded queue.** `ext_notify_defer` writes the callback and
operand before advancing the tail and raising the IRQ, all while holding the
CPU lease. A direct carrier cannot drain IRQs (`irq.c:run_irqs_bounded`); its
lease release rearms/wakes the supervisor pump through the existing lease path.
The callback and task cannot race on the stack record because they also hold
the lease. Ring overflow, an unregistered IRQ, failed IRQ publication, an
already-woken task, or a return on a direct carrier is a kernel BUG, never a
dropped request or tolerated error. The record remains alive until resumption.

**Carrier affinity and starvation.** The old `single_task_running()` admission
check comes *after* `switch_to_host_task(halt_host)`, which can resume the current
Linux fiber. It alone is insufficient. New direct admission therefore rejects
before binding whenever handoffs published != handoffs resumed. An existing
direct carrier cannot consume the IRQ or overlap the supervisor's lease; after
publication every new direct entry leaves the pending continuation for the
supervisor. The rejection ends as soon as all handoffs resume, not after their
host operations finish. This is an explicit owner-service boundary, not a
permanent scheduling preference. Supervisor pump starvation remains an existing
runtime liveness dependency, now visible as an outstanding handoff.

**Killability.** The uninterruptible interval is only publication -> supervisor
wake -> resumption. A pending SIGKILL cannot cancel it or free its stack record;
it is processed by the ordinary Linux exit path after resumption. An absent pump
would consequently leave an unkillable Linux task; it is not claimed impossible
by inspection. The record-only wake audit exposes published/woken/resumed
counts plus the oldest outstanding task, sequence, stage and age. A queued
handoff older than the existing 250 ms observation threshold records a missed
wake; a wake-issued but unresumed handoff records stale scheduling. Neither
observation changes execution or supplies a backstop.

**Lock/deadlock argument.** Handoff occurs before entering supervisor C code,
so it carries no mutex acquired by that callback, no supervisor TLS reference,
and no supervisor-private operand dereference. Linux callbacks can retain
`mmap_lock`, `flush_lock`, `finish_mutex`, `blocks_mutex`, or reclaim's folio /
`i_mmap` locks; those remain owned by the same Linux task and continuation.
The IRQ wake path only manipulates the deferred ring and Linux runqueue: it
does not acquire those mm/socket locks or synchronously call a projection
service. The resumed callback therefore does not need another task to acquire
any retained Linux lock before it can resume. Kernel atomic/IRQ-disabled
contexts are rejected with BUG rather than silently scheduling under a
spinlock. This is a source-level argument, not native or PS5 proof; real
workloads must establish which callback contexts actually exercise the handoff.

The snapshot ABI writes sixteen words; its sole host consumer is migrated
together with the kernel. `supervisor_handoff` records are printed only by the
existing periodic accounting dump, never from kernel/IRQ paths.

### 20.2 Wake-audit process-control layout

The imported audit did not fit the fixed process-control prefix. Pruning
supervisor/kernel-only records from runner mappings was necessary but insufficient:
the native compiler still reported `sizeof(struct runner_control_page)=132032`
against the old 131072-byte prefix. The twelve runner sites retain their full
64-bit counters and first-miss samples in `wake_audit_runner_block`; their
absolute site IDs are rebased only at `wake_audit_runner_site`.

Main approved one additional 16 KiB prefix page for native proof. The fixed
prefix is now 147456 bytes, the bulk slot remains 65536 bytes, and the complete
process-channel mapping is 212992 bytes. Projection/thread channels remain one
16384-byte page. The existing build-time `sizeof <= fixed mapping` assertion
is retained; the control ABI version advances to 46 (47 with fatal-context
capture), and every bulk offset and mapping-length consumer uses the shared
macro. Native boot and measured residency are required before this layout
contributes to a performance result.

For explicit PS5 page-table bookkeeping only, the requested model gives
`(16384 / 1048576) * 2.8 = 0.04375` additional units per process mapping:
2.1875 units at 50 mappings, or 6.125 units at the 140 live runners reported
by the preserved native `resume63` profile. These are formula-derived costs,
not observed PS5 counters, residency measurements, or speed findings.

Offline closure builds can route their ELF through `PS5_STAGE_OUTPUT`:
`ps5/build-console-stages.sh` accepts the output directory directly, while
`ps5/build-mn.sh` accepts a checkout-relative output directory and forwards it
through the build container. Scratch closure images are never uploaded or
launched and do not go through the normal handoff output directory.

The additional prefix also changes the 64-slot `control_reservation` ELF
symbol by 1048576 bytes (64 * 16384). This is not free address space on the
PS5: untouched private RW/PROT_NONE mappings consume its sparse-mapping
budget (`FOOTPRINT_DESIGN.md:40-43`, `INTEGRATION_16K.md:816-820`).
Native FreeBSD retains the whole reservation. Current PS5 source instead
releases the zygote's complete reservation before serving children
(`runner_zygote.c:1787-1797`), the supervisor's copy after zygote creation
(`runner_trampoline_prepare.inc:382-394`), and child idle slots
(`runner_trampoline_prepare.inc:355-379,684-686`). Thus code predicts a
steady root-channel growth of 16384 bytes per runner, not 1048576 bytes,
after successful release. At 50 runners that is 0.78125 MiB of additional
runner mappings plus 0.78125 MiB in supervisor prefix views. The full native
reservation delta is 50 MiB at that population. Actual PS5 release execution
and shared-map charge for this build remain unproven; N2's established
private reservation charge must not be conflated with the unknown shared
alias charge.

Local Linux layout/mapping probes passed: the default layout was 131712
bytes in the 147456-byte prefix, and the mapping probe reported 47 channels,
6930432 bytes for the old all-full-prefix allocation policy versus 2736128
bytes for 15 process-prefix / 32 thread-page mappings; its bulk-copy
transition peaked at 2801664 bytes and retirement returned to zero. These
are host allocation-policy checks, not a before/after Ubuntu speed result.

The scratch PS5 build `build/offline-sharedkernel2-closure-only` produced
ELF SHA256 `d1c476a9081a05916ea4286e442e907343716eb10ba0a80e80925f0f574d1a7e`.
The runner-image closure check passed with 557056 bytes of runner groups
against a 573440-byte limit (16384 slack), and both PT_LOAD gaps passed
at 16383 bytes. This ELF was neither uploaded nor launched.

The separately built native `binresume67` layout boot reached authenticated
guest SSH after 44 seconds and completed its observation with zero native
contained deaths, containment abandonments, or shared-kernel fatals. It did
not run latency workloads and is not counted as a performance sample.
`systemctl is-system-running` returned `degraded`; its failed-unit inventory
was not collected in that first boot, so their identities are not asserted.

Paired native map observations (`results/control_layout_residency.json` and
`results/control_layout_native_receipt.txt` under `probes/shared_kernel`)
identified root control maps by the exact ELF `control_reservation` symbol.
Each observation returned 30 live root-control maps. The old layout mapped
196608 bytes per root: 17 maps had 36864 resident bytes and 13 had 24576.
The new layout mapped 212992 bytes: 17 maps had 40960 resident bytes and
13 had 28672. Thus the observed root-map delta was **16384 mapped and
4096 resident bytes per runner** on native FreeBSD's 4096-byte pages;
across those 30 roots, 491520 additional mapped bytes and 122880 additional
resident bytes. The ELF reservation separately grew from 14680064 to
15728640 bytes per native image. Root shared mappings are inside that
reservation, so those two mapped deltas must not be added.

The process inventories were non-atomic: old/new observations enumerated
34/33 native processes and explicitly retained 2/1 failed `procstat` queries
for processes that disappeared during sampling, plus the supervisor and
zygote without root shared-control maps. No missing map query is counted
as zero residency. The measured 30-root increase corresponds to 1.3125
page-table units under Main's 2.8-units/MiB/mapping model, not a measured
PS5 counter.

The old and new layout boots both returned exactly two failed guest units:
`apport.service` and `multipathd.service`, each `Result=exit-code`,
`ExecMainStatus=1`. No new failed unit was present. Both reached SSH
(48/51 seconds in this receipt), with zero contained deaths, abandonment,
or shared-kernel fatal. These observation boots ran no latency workloads.

### 20.3 Handoff proof status (not yet exercised)

Commit `e2b0ce86` implements the carrier handoff; it is **not approved for
integration**. Native `binresume68` compiled and completed the first Firefox /
xeyes unit harness without a contained death, abandonment, or shared-kernel
fatal. Nevertheless, all 45 sampled `supervisor_handoff` records had
published = woken = resumed = 0. This run does not prove the transfer
mechanism, and zero fatals alone does not prove the rare callback defect fixed.
Raw evidence is `results/resume68_1.log.gz` and the unchanged authoritative
profiler output is `results/resume68_1.profile.txt` under `probes/shared_kernel`.

Firefox actually executed (`guest_sandbox_syscall`, `lkl_acct_longhold`), but
the late census shows its PID 714 at an existing projection barrier:
log line 177214 reports D state, owner stage 41, owner running 1, pause pending
1, barrier phase 102, and a claim age above 1.16e12 TSC ticks. No supervisor
handoff was outstanding. This is a runtime/barrier liveness blocker reported
to MNRuntime4, not an attributed handoff failure or browser-content acceptance.

The **non-stock, diagnostic-only** native browser checkpoint is
`/home/builder/syscall-rt-private/mnrt/browser/lklfb-ubuntu-rootfs.ext4`,
SHA256 `5f27de57b27508f5c7377a5b65b92977c31563625b02df349b310ffcd6c4d9f8`;
the existing `cidata-browser.img` is
`5e012e7561855aa9256691dd22b8d40aa0f19a8f4bd4d0e4ca5e4de3660f7f07`.
It contains baked-in `lklfb-xeyes` / `lklfb-firefox` units. Main explicitly
withdrew it from all acceptance, gates, and comparisons. Its path is a required
input of the pre-existing, untracked repository script `x` (lines 3–5);
both are retained only because Main ordered preservation of that dependency.
Neither is eligible for any acceptance use. The identity read also overlapped
the subsequent diagnostic repetitions; no speedup is claimed from any of
these counters. The sequence was stopped and its disposable run image deleted.

Main's required removal of inherited artificial PARK/release holds landed as
`e5cde2cb` (cherry-pick of `4c0c2b65`) before any subsequent build. Native
`binresume68` predates that source cleanup; no artificial-hold option was
enabled in its runs. Future qualification must use the cleaned sources.


### 20.4 Canonical stock run 69: terminal evidence, cause unresolved

Native `binresume69` includes `e2b0ce86` and the artificial-hold removal
`e5cde2cb`. Its verified immutable stock root was
`513927c6d743579b01d5f935cb55663b2cf29aa487cceb91ffe57ddab7bba2d1`;
the approved installation seed was
`e96ac0d0b6cfa47239ebbaccdead45844dfe2b002c41f7405e2a9187dbb3a160`.
The seed installs Firefox and Chrome through ordinary guest package tools;
the run did not use the withdrawn browser checkpoint or baked browser units.
The failed run's preserved native executable SHA256 identities are:

- `binresume69/lkl-ubuntu-runtime`:
  `a1ed7e5d0a323f50c46cada8863134d94f6475017f4add18049872d5d1379715`.
- `binresume69/lkl-translated-runner`:
  `cb1c6b14fa3529373f77132644845576d9d9afb283e371e9047fc98207bf4bb9`.


The supervised native process exited 97 after 9m31s. The complete **retained
terminal tail**, not the complete run, is banked at
`probes/shared_kernel/results/stock69-terminal-retained.log`. Its 712 lines
include the service status header. Earlier stdout/stderr was not saved by
the bounded service buffer; this receipt must not be presented as a full log.

Lines 709–712 identify native runner 87760 / Linux PID 7273, native exit
status 32512 (normal exit 127), and `runner_died_in_kernel`. The saved guest
SIGSEGV is explicitly marked `fault_is_cause:false` (line 710), with its
translated RIP inside a registered code range. It is not an attributed
crashing guest instruction. Line 711 records `shk_call:1`; the source writes
this field immediately before attempting `api->direct_syscall`, so it
identifies the last attempted Linux `write`, not a recovered current kernel
instruction, task, or call stack. No guest-PC mapping for that translated
RIP was retained.

The native exit has zero abort site and poison, with control state 1
(line 709). Ordinary trampoline abort records a nonzero site and poison
before exiting 127 (`runner_trampoline_state.inc:711–726`). The runner
`op_panic` also exits 127 directly (`shared_kernel_rt.c:1188–1194`).
These facts narrow the investigation but do **not** establish the panic
caller, panic message, or original kernel failure. No matching panic output
exists in the retained stream or the session's captured tool results.

After termination, native slot h had no surviving runtime processes;
`fstat -p 86947` reported no such process. Consequently its shared kernel
RAM, live translation metadata and active kernel stack were unavailable for
postmortem extraction. The exact guest instruction and kernel failure
remain unknown. This failed run proves neither handoff continuation nor
Firefox acceptance; no performance improvement is claimed. Do not repeat
it merely to obtain another outcome: the standing user rule permits only
one confirmation of a real fix on the exact failing case.

### 20.5 Default-off dead-runner evidence retention

`LKL_CRASH_DUMP=1` now enables a record-only hook at both existing
`runner_died_in_kernel` fatal call sites. With the option unset, neither the
hook nor its direct-entry context breadcrumbs execute; the control-page
layout/version and existing exit-97 behavior are unchanged. The application
dump facility is from `14c41150` (integrated here as `64ae5158`), and requires
an owned, mode-0700 native directory in `LKL_CRASH_DIRECTORY`. Do not enable
`LKL_CRASH_DUMP_TEST` for the normal canonical workload.
The confirmation build additionally includes the retained-workspace change
`7d3b6904` (`9f2fd3a0` here), MNRuntime4's trim/layout retention `3a78ad9b`
(`bf7ab6f6` here), and SDK-errno preservation `6c8d56e4` (`e5e65bfd` here).
The zygote's two existing shared-kernel keep ranges remain present; the
dump workspace occupies a separate seventeenth keep entry.


The hook retains a preallocated `SHKFATAL` version-1 aggregate (layout:
`host/freebsd/shared_kernel_fatal.h`) through dump site `0x53484b01`, before
writing the terminal summary. It copies only the mapped extent of the
dead thread's control record, plus the retained root control prefix if
different. Those copies include the guest GPR/FP state, guest/event PCs,
fault/death records, direct syscall number and six entry arguments, and
translation metadata still present in the root prefix. The aggregate also
records raw and decoded native termination status and whether the saved
native fault is actually attributed to the death.

The runner publishes its reserved direct context token in the previously
unused `shk_diag[15]` only across `api->direct_syscall`, clearing it before
the context can return to the pool. The kernel's bounded lockless
`lkl_cpu_fatal_snapshot` always records scalar lease owner/count and takes
no lease, lock, TLS or host-operation path. It reads current thread/task
links only if the saved token is nonzero and still matches the nonzero
lease owner. This guard matters: `shk_in_kernel` also covers pre-lease
mapping/context work and alone does not establish ownership. Unavailable
task/syscall fields have explicit validity bits, syscall `-1`, and zero
arguments, not a fabricated task attribution.

After matching dead ownership, the host may copy the reserved context,
its 256-KiB direct stack and the current host fiber's stack (up to 64 KiB).
Every object and stack must fit wholly in the supervisor's existing shared
arena mapping; there is no dead-process memory API, recursive heap walk,
guest-memory walk, kernel-log persistence, allocation, timer or retry.
Kernel task/fiber addresses and saved host-fiber addresses are retained
separately so inconsistencies remain visible. No scheduling policy changes.

The terminal records are `shk_dead_runner_control`,
`shk_dead_runner_guest_regs`, and `shk_dead_runner_kernel`. A concurrent
fatal cannot overwrite the first preallocated aggregate; it emits
`shk_dead_runner_capture_busy` and retains the existing fatal exit, so a
complete first dump must not be assumed in that case. Formatting failure
is likewise explicit. A record with no matched lease cannot claim deep
kernel task or stack capture. These are source-described diagnostics,
not yet a native capture or PS5 safety proof.

### 20.6 Sole canonical confirmation 70: target not reached

Main authorized one canonical stock confirmation of the retention change,
not a loop to force the earlier fatal. The final capture build, source
`e5e65bfd`, completed successfully (`artifact://80829`). Exact executable
hashes and the native DWARF aggregate layout are banked in
`results/stock70-binary-layout.json` under `probes/shared_kernel`: the
aggregate is 593088 bytes. Static type inspection is not execution proof.

The single `ShkStock70Capture` run exited 1 after 1.8 seconds, before guest
execution. Its complete retained 371-line terminal is
`results/stock70-terminal.log`. Line 131 records
`external_user_spawn_failed`, stage `control_bind`, status `-5`, control
state 2, poison 0, and zero abort/fault fields. Line 146 reports
`process_integration_failed`, `service_boot_proven:false`, and zero guest
calls, forks and execs. There is **no** `runner_died_in_kernel` or new
retention summary. The original fatal therefore was not exercised; this
is not a successful non-recurrence qualification.

`results/stock70-dumps.tar.gz` preserves the native dump directory, SHA256
`13614d6c76f2fb2e91558e4fabb827f403c900b3559099acc00df8605f12ffd9`.
All eight preallocated 16-MiB `.part` files have zero headers, not `LKLDMP`
magic. No captured dump exists, so control/register/task/syscall/lease/stack
contents and dump checksums **could not be validated by the decoder**.
The archive checksum is not a claim that a crash dump was validated.
The structured verdict and slot-header evidence are in
`results/stock70-result.json`.

The run included the updated mapped dump core and trim integration. Its
bootstrap failure is not yet attributed to those changes or to another
source. DumpImpl independently reported a different armed stock-boot
SIGSEGV; that report is not proof of the cause of this run's `control_bind`
failure. No second confirmation, forced fault, modified guest, or PS5
operation was performed. The retention feature remains **unproven and not
approved for integration**.

