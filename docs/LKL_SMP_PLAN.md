# LKL SMP: plan for several concurrently executing guest CPUs (planning study, 2026-11-21)

Status: **plan only.** Nothing here has been built, run, or tested. The plan reads the `kernel-lkl` tree in `~/lkl-kernel`. Kernel paths are relative to `kernel/arch/lkl/` unless they start with `kernel/`, `core/`, or `docs/`. **[INFERENCE]** marks a statement that comes from reasoning or arithmetic rather than from cited code or a cited measurement. The measured numbers come from `docs/PS5_FIRST_CORE_RUN.md` "Lease convoy analysis" (g24 m3bm, 180 s Plasma desktop) and `docs/PS5_PT_CAPACITY_DESIGN.md` §10.

Binding rules (AGENTS.md):
- The Linux `mm` is authoritative. Native pmaps are a projection of it.
- Unmap, PTE replacement, and permission downgrade synchronously revoke the mapping only in the vmspaces that project that `mm`. There is no global projection barrier (AGENTS.md:18).
- There is one live LKL instance (AGENTS.md:14).
- PS5 console-safety rules apply (AGENTS.md:24-34; `ps5/KNOWN_FACTS.md` 26 "no spinning anywhere"). Any scheduling change needs a written starvation and killability argument (`docs/KERNEL_LKL_PLAN.md:676-679`).

---

## 1. How Linux runs on one CPU today

### 1.1 Why it is a uniprocessor kernel

- `Kconfig:3`: `config LKL ... depends on !SMP`. It also selects `GENERIC_ATOMIC64` (`:5`), `NO_HZ_IDLE` (`:15`) and `NO_PREEMPT` (`:16`).
- Because `!SMP` and non-preemptible, the kernel uses TINY_RCU (`config/mn-kernel.config:98`, `CONFIG_TINY_RCU=y`; also `PREEMPT_NONE` at `:78`).
- With `!SMP`, Linux compiles `spin_lock()` to preemption bookkeeping only, `smp_mb()` to `barrier()` (see the comment in `include/asm/barrier.h`), and every generic atomic, `cmpxchg` and `atomic64_t` to `local_irq_save/restore` around plain memory operations. `irq.c:246-252` says so explicitly: those primitives "are only correct while ONE host thread runs Linux code, i.e. holds the CPU lease".
- **The lease replaces everything SMP would provide.** Every host thread that executes Linux code must hold it.

### 1.2 Global state that is single-instance by construction

| State | Where | Note |
|---|---|---|
| `current` | `_current_thread_info`, one global pointer | `kernel/threads.c:76`; written in `__switch_to` at `:123` |
| `schedule()`'s "prev" | `abs_prev` | `kernel/threads.c:88`. Switch accounting stamps `acct_sw_enter/exit` and `acct_bind` sit at `:91-93`. |
| Linux interrupt flag | `static bool irqs_enabled` | `kernel/irq.c:53`. Read by `arch_local_save_flags` (`:217-220`) and written by `arch_local_irq_restore` (`:330-348`). |
| Pending interrupts | `irq_status[]` / `irq_index_status` | `kernel/irq.c:25-47`. Only the owner drains them, in `run_irqs` (`:136-146`). |
| The CPU lease | `struct lkl_cpu cpu` | `kernel/cpu.c:37-111`: `lock`, `sem`, `owner`, `count`, `sleepers`, `handoffs`, `spinners`, `irqs_pending`, accounting |
| Idle | one swapper and one `idle_host_task` | `kernel/syscalls.c:107-134` |
| Clock event | one `clock_event_device` and one host timer | `kernel/time.c:127-187` |
| Parked-task count | `lkl_parked_nr` | `kernel/kernel/sched/core.c:5431`; `lkl_sched_needs_pass()` reads `raw_rq()` at `:5495-5500` |
| Identity fast-path gate | `lkl_ident_gate` | `kernel/cpu_lease.inc:14`. It is a seqlock in which every lease hold is the one writer interval (`kernel/ident_gate.h:7-21`). |
| uaccess translation cache | `lkl_uaccess_cache` | `kernel/ext_user/uaccess.c:387`; keyed by task, mm, page and `uaccess_generation` (`:416-418`) |
| Lockless atomic uaccess | `uaccess_fair.h` | `BUILD_BUG_ON(SMP \|\| PREEMPT \|\| ...)` at `kernel/ext_user/uaccess_fair.h:56`; `docs/KERNEL_LKL_KPI.md:311` |

### 1.3 The lease itself (`kernel/cpu.c` and its pieces)

**Acquire: `lkl_cpu_get()`** (`kernel/cpu_lease.inc:230-353`)
- `__cpu_try_get_lock()` (`:126-185`) takes `cpu.lock`, a host mutex (`core/host/host_mutex.c`). It succeeds when the lease has no owner or the caller already owns it (recursion: `cpu.count++`).
- It honours the reservations that a release posts for a woken sleeper (`handoffs`) and lets an arrival barge past a reservation only after `lkl_cpu_handoff_expired()` (`:19-25`).
- On the first acquisition of a hold it opens the identity gate (`:174-179`) and starts hold accounting (`lkl_cpu_acct_hold_begin`).
- On contention the caller either spins (`lkl_cpu_spin`, `:81-96`) or sleeps:
  - Spinning happens only if `lkl_cpu_spin_configure` enabled it (`:64-70`). The PS5 passes 2 spinners and 32000 TSC cycles (`core/include/lkl_target.h:53-54`, `core/entry/boot.c:1052`); FreeBSD passes 0, 0.
  - Otherwise the caller registers in `cpu.sleepers` and calls `sem_down(cpu.sem)` (`:311-322`).
- `cpu.sem` is the core's strictly FIFO semaphore (`core/host/host_sem.c:2-28`), FIFO because `wakeup_one` favours priority and that starved sleepers for 3-21 s. The file states the cost: "Handoff costs a context switch per contended release (a convoy)".
- Control threads (lklctl) wait outside the sleeper protocol with a time budget (`:100-124`, `:245-286`).

**Release: `lkl_cpu_put()`** (`kernel/cpu_lease.inc:365-455`)
1. It drains deferred IRQs while Linux interrupts are enabled (`:375-381`).
2. If another kernel context is runnable, it runs the **fairness pass**: `thread_sched_jb()` hands the lease to that context through `schedule()` instead of releasing it (`:384-395`). `lkl_sched_needs_pass` ignores parked user-mode tasks (`kernel/kernel/sched/core.c:5419-5500`).
3. Otherwise it releases the lease. It grants it directly to a spinner, or posts one sleeper with a reservation (`:405-421`). It closes the identity gate (`:430-436`) and posts `cpu.sem` after dropping `cpu.lock` (`:448-454`).

**Task switches move the baton without releasing the lease.**
- `__switch_to` (`kernel/threads.c:95-161`) sets `_current_thread_info`, calls `lkl_cpu_change_owner(next->tid)` (`kernel/cpu_lease.inc:194-226`), `sem_up(next->sched_sem)`, and then either longjmps (`TIF_SCHED_JB`) or blocks on its own `sched_sem`.
- Each Linux task is pinned to one host thread. That thread's stack holds the task's kernel frames.
- One hold can therefore span several host threads and several tasks (`kernel/cpu.c:174-183`).

**Entries** (each one is a lease hold)
- Syscall: `lkl_ext_user_syscall` (`kernel/ext_user/entry.c:938-960`) → `lkl_ext_user_begin_acct` (`:496`) → `lkl_cpu_get` → `switch_to_host_task` (`kernel/threads.c:186-241`), then the syscall body. The exit path is `lkl_ext_user_end_acct` (`:527`) → `lkl_sched_park` → `lkl_cpu_put`.
- Fault: `lkl_kernel_page_fault` (`kernel/ext_user/mm_fault.inc:947`). It runs `handle_mm_fault` under `mmap_read_lock` and then the projection in `lkl_kernel_project_page` (`:835-897`), all inside one hold.
- The core reaches both from the per-process vector: `lkl_dispatch` → `vec_handle` → `lkl_host_entry_run` → `lkl_call_on_stack` (`core/vec/vec_dispatch.c`). The FreeBSD thread of a guest task runs its own Linux entry. There is no executor thread and no hand-off to another thread (`docs/KERNEL_LKL_PLAN.md:269-275`).
- Legacy host calls: `lkl_syscall` (`kernel/syscalls.c:66-99`).

**IRQs and the timer**
- The single clock event (`kernel/time.c:181-187`, ONESHOT) programs one host callout: `host_op_timer_set_oneshot` → `callout_reset_sbt_on(..., cpu = -1)` (`core/host/host_timer.c:351`).
- The callout context only sets a bit and wakes the `lkl-irq` kthread (`host_timer.c:107-113`, `:164-227`; `docs/KERNEL_LKL_PLAN.md:666`).
- That kthread calls `lkl_trigger_irq` (`kernel/irq.c:83-110`) → `lkl_cpu_try_run_irq` (`kernel/cpu_irq.inc:176-194`). If the lease is busy, the IRQ is marked pending and the owner runs it at its next `put` or `local_irq_enable`.

**Idle**
- `arch_cpu_idle` (`kernel/cpu_irq.inc:279-308`) wakes `idle_host_task`. That task's thread does `lkl_cpu_put()` and sleeps on its `sched_sem` (`kernel/syscalls.c:116-134`). This is the only point where the lease is actually free while tasks exist.

**Long holds**
- With no preemption, a hold runs until it schedules.
- `lkl_cpu_courtesy_due` and `lkl_cpu_courtesy_sleep` (`kernel/cpu_irq.inc:118-168`, called from `cond_resched` in `kernel/kernel/sched/core.c:7384-7393`) park a task that has held the lease for more than about 300 µs while waiters exist.
- Its comment depends on UP explicitly: "this UP, PREEMPT_NONE, TINY_RCU kernel has no preempt_count for spinlocks/RCU, so the call SITE carries the guarantee".

**What already runs concurrently**
- Guest user code runs natively on host CPUs, outside the lease (`kernel/kernel/sched/core.c:5421-5424`).
- Core work outside Linux runs concurrently:
  - register import/export in `core/vec`;
  - the lease-free fast tables (`core/vec/vec_fast.c:1-21`);
  - device threads;
  - the FreeBSD side of pmap shootdowns.
- `vcpu.c:1-8` and `include/asm/vcpu.h` only report `lkl_vcpus=N` host CPUs to userland (`sched_getaffinity`, `getcpu`, sysfs). The header states: "Linux itself stays a one-CPU kernel (one CPU lease, !SMP: num_online_cpus() == 1 for Linux's own code)".

### 1.4 What the measurements say about the lease (m3bm)

- **Volume and hold time.** 57k acquisitions/s, with the lease held 40 % of wall time:
  - syscalls 43.8k/s × 5.8 µs = 25.3 %;
  - faults 11.9k/s × 10.7 µs = 12.7 %;
  - IRQs 2.1 %.
  - Mean hold ≈ 0.40 / 57k ≈ **7 µs** [INFERENCE: arithmetic].
- **Blocking.** 50 % of acquisitions block (28k/s), for 62 µs on average. Blocked thread-time is 312 s per 180 s, so 1.7 threads wait on average and up to 39 at once.
- **Long holds.** The worst hold was 486 ms.
- **Projection is not the cost.** Projector ops are about 2 % of the lease (`docs/PS5_PT_CAPACITY_DESIGN.md:171`).
- **The convoy cost is hand-off gaps, not hold time.** If every idle moment of the lease while someone waited was a hand-off gap, each contended hand-off costs up to (1 − 0.40) / 28k ≈ **21 µs**. Then 0.40 held + 28k × 21 µs ≈ 0.99 of wall: **the lease is saturated by hand-off gaps, not by Linux work** (`docs/PS5_FIRST_CORE_RUN.md:316` [INFERENCE in that doc]). This determines the order of §4 and §6.
- **The FreeBSD tier shows the same effect.** glmark2 on a 2-vCPU 14.4 VM: LKL ~1050 against 1240-1354 natively on 1 CPU and 1840 on 2 CPUs. Unloaded `getpid` takes 660 ns, but under load the same calls take 12-25 µs (`docs/KERNEL_LKL_KPI.md:1232`).

---

## 2. What real SMP needs here

### 2.1 Model: a vCPU is a token, not a thread

- **Reject a fixed executor thread per vCPU** (the old idea in `docs/history/abandoned-PERFORMANCE_PLAN.md:1083`). It would add a cross-thread hand-off to every syscall, which is exactly the ~21 µs gap measured in §1.4. It would also undo the 1:1 direct-entry architecture (`docs/KERNEL_LKL_PLAN.md:275`).
- **A vCPU is per-CPU Linux state** (runqueue, `current`, irq flag and pending bits, preempt and softirq state, percpu area, clock event, RCU state, idle task) **plus an ownership token.**
  - A host thread that wants to run Linux code acquires *some* free token `i`. While it holds the token, it *is* CPU `i`.
  - This generalises today's lease from one unit to K units. The `cpu_lease.inc` protocol (FIFO sleepers, reservations, bounded spin, ctl waiters, quiesce, DEAD) becomes per-token state plus a counting wait queue for "any token".
- **Token choice:**
  1. `task_cpu(task)` if that token is free (runqueue locality, no migration);
  2. otherwise any free token, and the entering task is migrated to that runqueue before it runs;
  3. otherwise wait FIFO.
- **K vs N.** K is the number of Linux CPUs, a boot parameter, initially 2, then 4-8. N is the host CPU count that `vcpu.c` reports to userland. Keep them separate at first: `vcpu.c` keeps reporting N and Linux's `nr_cpu_ids` = K. Unifying them is a later option.
- **Prior art.** UML gained SMP in 2025 with "each virtual processor represented as a separate host thread", host-signal IPIs, a per-thread CPU id, and a per-mm TLB-sync spinlock ([LWN 1043532](https://lwn.net/Articles/1043532), [patch 5/8](https://mail-archive.com/linux-um@lists.infradead.org/msg07787.html)). UML's guest user code runs in stubs; ours runs natively on FreeBSD threads, which is why the token model fits better here [INFERENCE].

### 2.2 Per-CPU execution context and `current`

- **`current` / `smp_processor_id()`.** Every Linux execution already runs on the task's own stack: the endpoint task's private LKL stack through `lkl_call_on_stack`, and kthreads on their kproc stacks (`core/host/host_thread.c`).
  - Recommended: put `thread_info` at a THREAD_SIZE-aligned base of every LKL stack and derive `current_thread_info()` from `%rsp`. This is the classic approach and costs one instruction.
  - Then `smp_processor_id()` = `current_thread_info()->cpu`. Linux's `set_task_cpu` already maintains that field.
  - This deletes the `_current_thread_info` global (`kernel/threads.c:76`).
  - The cost: `thread_info` is a separate `kmalloc` today (`kernel/threads.c:27-43`, `THREAD_SIZE 4096` in `include/asm/thread_info.h`). Kthread stacks would have to move to core-allocated aligned stacks (`lkl_call_on_stack`).
  - Alternatives: a `td_emuldata` slot read through `curthread` (three dependent loads, and the kabi offset differs on the PS5), or the host TLS hash (`core/host/host_tls.c`, too slow for every `this_cpu` op).
  - `%gs` cannot be used: the host kernel owns it for its own pcpu [INFERENCE: FreeBSD amd64 convention].
- **Percpu areas.** Use the generic `setup_per_cpu_areas` with `__per_cpu_offset[]`, so `my_cpu_offset` = `__per_cpu_offset[smp_processor_id()]` (asm-generic percpu). `this_cpu_*` falls back to the generic per-vCPU irq-save forms, which are correct once the irq flag is per-vCPU (§2.4).
- **Arch globals that become per-vCPU arrays:**
  - `abs_prev`, `acct_sw_enter/exit`, `acct_bind` (`kernel/threads.c:88-93`);
  - `irqs_enabled`, `irq_status`, `dummy` regs (`kernel/irq.c:25-55`);
  - the `cpu` struct (`kernel/cpu.c:37-111`);
  - `idle_host_task` (`kernel/syscalls.c:107`);
  - the clock event and timer (`kernel/time.c:127-187`);
  - `lkl_parked_nr` / `lkl_sched_needs_pass` (per runqueue, `kernel/kernel/sched/core.c:5431-5500`);
  - the cpu_acct snapshots (`kernel/cpu_acct.inc`, `core/target/ps5/ps5_lease_stats.c`).
- **Secondary CPU bring-up.** `GENERIC_SMP_IDLE_THREAD`. `__cpu_up(i)` creates vCPU `i`'s idle task and an `idle_host_task` thread for it. It "starts" by releasing token `i`; there is no hardware to start.

### 2.3 Atomics, barriers and spinlocks

- **Atomics.**
  - Drop `GENERIC_ATOMIC64` (`Kconfig:5`) and the generic UP `atomic`/`cmpxchg`. Provide x86-64 lock-prefixed implementations, the same instructions as `arch/x86` (an arch `atomic.h`/`cmpxchg.h`).
  - This is useful even before SMP. It removes the "never call a Linux atomic without the lease" trap (`docs/KERNEL_LKL_KPI.md:805-808`, the v9 utime incident) and makes futex-style lease-free reads sound (§4).
  - `lkl_phys_cmpxchg` already uses host atomics.
- **Barriers.** `include/asm/barrier.h` already makes `__mb`/`__smp_mb` a real `__sync_synchronize` and leaves `rmb`/`wmb` as compiler barriers (x86 TSO). Under `CONFIG_SMP` the `smp_*` variants then take real effect, and nothing else changes.
- **Spinlocks (implemented).**
  - A host thread holding a Linux spinlock can be preempted by ULE at any time. `critical_enter()` cannot be used: a fault with `td_critnest != 0` is an uncontainable panic (`docs/KERNEL_LKL_PLAN.md:688-692`).
  - LKL SMP uses a 32-bit test-and-test-and-set raw spinlock (acquire compare-exchange, release store) with `cpu_relax()` on contention. Unlike the former ticket lock, an unlocked lock never waits for the next ticket's descheduled carrier: any running waiter may acquire it. The one-word layout, static initializer, queued-rwlock writer wait lock, and lockdep/debug wrappers retain their existing sizes and interfaces; UP remains unchanged.
  - This trades strict FIFO fairness for availability under host descheduling. Neither this lock nor x86's `virt_spin_lock()` TAS fallback provides starvation bounds; measure worst-case latency as well as throughput. Enabling generic qspinlock plus `virt_spin_lock()` would add an unreachable MCS slowpath and per-CPU queue nodes without improving that fairness. Plain qspinlock without the TAS fallback recreates the preempted-head convoy.
  - A true PV qspinlock could recover ordered handoff with `pv_wait`/`pv_kick` over host wait buckets, but needs atomic registration and wakeup without lost kicks, dead-host cancellation semantics, and a guaranteed host callback safe while a Linux raw spinlock is held with IRQs disabled. It is not implemented; the existing bounded host nap applies instead. Queued rwlocks still serialize writers on this raw spinlock and retain their reader-count/writer-pending behavior.
  - Nested spin-waiters still need to relinquish a physical core: the PS5 FIFO scheduler cannot run a runnable holder if all cores are occupied by same/higher-priority spinners. LKL `PREEMPT_NONE` does not count held spinlocks, so the arch lock tracks depth in `thread_info`. A first-lock waiter keeps the existing graded 50–1000 µs host nap; while holding a raw lock, the waiter spins up to 100 µs or 4096 relax calls before a fixed 5 µs nap (with `C_PREL(7)` timer precision). Real wake latency can exceed requested time; `nap_site` reports nap counts/cycles separately for depth zero and held-lock waiters.
  - Effect on the hold path: every `spin_lock` becomes a lock-prefixed RMW instead of nothing. The **single-thread slowdown estimate of 5-15 % of Linux-side hold time** remains [INFERENCE; to be measured in P3].

### 2.4 Interrupt flag, IRQs and IPIs over the host

- **IRQ flag.** Make it per-vCPU: `arch_local_irq_restore` (`kernel/irq.c:330-348`) works on the current vCPU's flag and drains *that* vCPU's pending set. `lkl_irq_slow` (DEAD and lease-check points, `:254-299`) stays global. The lease-owner check (`:309-318`) becomes "the caller holds some token, and it is the one its `thread_info->cpu` names".
- **IPIs are software.** Each vCPU gets an atomic pending mask (RESCHEDULE, CALL_FUNCTION, CALL_FUNCTION_SINGLE, IRQ_WORK, TIMER). `arch_smp_send_reschedule` / `arch_send_call_function_ipi_mask` set the bit, then:
  - **Target token held:** do nothing more. The holder polls at the existing poll points: `arch_local_irq_restore`, `lkl_cpu_poll_irqs` from `cond_resched` (`kernel/kernel/sched/core.c:7385`), `lkl_cpu_put`, and the arch spinlock's spin/sleep loop when that vCPU's irqs are enabled (the same rule as hardware: `spin_lock_irqsave` waiters do not take IPIs).
  - **Target token free (vCPU idle):** grant token `i` directly to the right host thread. That is the woken task's own thread (it is asleep in `__switch_to` on its `sched_sem`) when the reschedule enqueued it, otherwise vCPU `i`'s `idle_host_task` thread. That is one host wake, the same price as today's baton.
  - No hardware IPI, no FreeBSD `smp_rendezvous`, and no new PS5 import or CFI route is needed.
- **IPI latency risk.**
  - A vCPU whose holder is descheduled by the host, or blocked in a host op while holding the token, acks late. Host ops that can block with the token held include the `vp->lock` host mutex, Sony's `mtx_lock_flags_` in `core/target/ps5/mm_pte.c`, and `lkl_host_wait_ms` in `target_vp_pre_release` (MmProjection survey of `core/mm/mm_proj.c`, `core/target/ps5/mm_proj_target.inc`).
  - `smp_call_function_many(wait=1)` and expedited RCU wait for those acks.
  - Mitigation: a holder that is about to block in a host op longer than a bound must first leave the vCPU (release the token and re-acquire afterwards), the same rule `lkl_mm_shortage_backoff` follows today (`kernel/ext_user/mm_fault.inc:1092`).
  - Measure CSD wait times in P3 before raising K.
- **Device IRQs.**
  - Replace `dummy_irq_chip` (`kernel/irq.c:162`, `:355`) with an irq_chip that has `irq_set_affinity`. `lkl_trigger_irq` picks the IRQ's target vCPU.
  - If the target token is free, the `lkl-irq` kthread takes that token. If it is held, the IRQ is marked pending on that vCPU.
  - Default affinity: spread virtio-blk, host-socket, net and gpu IRQs over vCPUs. The timer IRQ is per-vCPU (§2.5).
  - One `lkl-irq` kthread (`host_timer.c:164-227`) becomes a serialisation point at higher K. Plan one irq thread per vCPU at K ≥ 4.
  - Implementation: S3 uses an edge-triggered device IRQ handler for concurrent replay and one host pump per vCPU (block on pump 0, net on the last, other devices on non-block pumps). S4 uses at least one network worker per vCPU with per-socket ordering. S7 executes fd-free socket sends and receives on the calling thread when that socket has no earlier queued work; the existing workers handle earlier calls and fd-based connected-datagram destination changes. All paths are unconditional.
  - The BOOT path configures all IRQ pumps before devices allocate sources or network workers; HALT permits exactly those persistent pumps until `host_thread_fini` stops them. Counting only the original anchor makes a four-pump HALT time out before it can issue the stop.
  - Exact socket readiness must return `READY_UNKNOWN` when a scanned sockbuf offset is absent; it must not read through the sentinel. Pinned socket page lists use the iterator's page count, not byte length (three one-byte iovecs can live on three pages). A direct socket call that returns after HALT releases socket ownership and admission before unwinding its native caller.
  - A queued socket caller waiting on its per-thread completion semaphore must retire admission via the semaphore's DEAD cleanup callback after the host waiter is unlinked; host TLS teardown does not call destructors. The worker retains the call record until it finishes. Pinned stream page lists stop at FreeBSD's 1024-native-segment limit and return a partial byte count; an oversized expanded datagram uses the existing bounce path to preserve message atomicity.

### 2.5 Timers, clock events, NO_HZ

- **Clock events.** Register one `clock_event_device` per vCPU (`cpumask_of(i)`, ONESHOT), each backed by its own host callout (`host_timer.c`, at most 32 timers, `HOST_MAX_TIMERS`, `:299`; enough for K ≤ 16 plus today's users, to be checked).
  - The expiry path is unchanged up to the irq thread: callout → bit → `lkl-irq` → per-vCPU timer IRQ delivered on vCPU `i` as above.
  - `callout_reset_sbt_on(cpu = -1)` stays: a vCPU is not a host CPU, so binding the callout to a host CPU would gain nothing.
- **Clocksource.** The clocksource and `sched_clock` (`kernel/time.c:78-125`) are already lock-free reads of the calibrated TSC line. No change.
- **NO_HZ_IDLE stays** (`Kconfig:15`). A released vCPU is idle and needs no tick. A busy vCPU gets its tick for scheduler load balancing and RCU.
- **Native user time.** A task running native user code holds no token. From the vCPU's point of view this is not "user mode on that CPU"; the vCPU is idle or runs something else.
  - Native user time stays charged from `td_uticks` (`docs/KERNEL_LKL_PLAN.md:681`).
  - The parked-task freeze (`lkl_sched_freeze_exec`, `kernel/kernel/sched/core.c:5434-5456`) stays, per runqueue.

### 2.6 Scheduler, idle, entry binding

- **Idle.** One `idle_host_task` per vCPU. `arch_cpu_idle` on vCPU `i` releases token `i` (`kernel/cpu_irq.inc:279-308`).
- **Entry binding.** `switch_to_host_task` (`kernel/threads.c:186-241`) now:
  1. acquires a token;
  2. if `task_cpu(task) != i`, migrates the task (it is TASK_RUNNING and parked on another runqueue: dequeue, `set_task_cpu`, enqueue under both rq locks);
  3. then does today's `wake_up_process` / `thread_sched_jb` / `sem_down` sequence on runqueue `i`.
  - **Open design question:** should a parked task stay queued (today, for `nr_running` and `/proc` state R) or be dequeued while native and re-enqueued at entry? Queued tasks mean cross-rq migration on every entry from another vCPU. Dequeued tasks need care so that load average and `/proc` still say R. Decide in P2 with `tests/pass_model.py` extended.
  - **Lazy-attach update (`exp-smp`):** established endpoints run off the runqueue. Detached resume and targeted retry both return migration-disabled tasks to their source vCPU, even if their Linux affinity mask changes while detached.
- **Detached release (`exp-smp`):** clear `on_cpu` with release ordering before publishing the CPU token free. Otherwise a new native entry can mark the same task `on_cpu=1`, then the old releaser can overwrite it with zero; remote migration may incorrectly move the live detached task before it binds again.
- **Owner spinning (`exp-smp`):** `vcpu_is_preempted(cpu)` observes the token owner and the token holder's explicit host-yield/sleep interval without taking the transition lock. A free token or napping carrier cannot advance an optimistic lock owner. `owner_on_cpu` also rejects detached native endpoints even when their `on_cpu` bit has not yet cleared. Arbitrary host scheduler preemption has no available lock-free signal; only explicit host naps are detectable here.
  Scheduler idle placement treats a free token as available even though the owner-spin heuristic treats the same CPU as unable to advance a lock holder.
- **Fairness pass.** It becomes per-vCPU. `lkl_sched_needs_pass` uses `this_rq()`.
- **Lease courtesy** (`kernel/cpu_irq.inc:118-168`). A long hold now blocks only its own vCPU, so retire courtesy or make it per-vCPU, gated on that vCPU's waiters.
- **Kernel-thread wakeups.** A woken task enqueued on an idle vCPU's runqueue is started by the direct token grant of §2.4.
- **Load balancing.** Standard CFS/EEVDF SMP balancing over K runqueues, driven by the per-vCPU tick and `SCHED_SOFTIRQ`.
- **Preemption model.** Keep `PREEMPT_NONE` (or `PREEMPT_VOLUNTARY`).
  - Full preemption would need asynchronous interruption of a host thread that is executing Linux code. Nothing provides that, and it is not needed: under SMP a long kernel loop stalls one vCPU, not the guest.
  - Per-CPU data safety comes from non-preemptibility. A task can change vCPU only inside `schedule()`, because a host thread runs only its own task.

### 2.7 RCU

- **Switch to TREE_RCU.** TINY_RCU requires `!SMP`.
- **Quiescent states:**
  - context switches (`__switch_to`);
  - token release (vCPU idle): `ct_idle_enter`/`exit` at release and acquire, like `arch_cpu_idle`;
  - the per-vCPU tick for long-busy vCPUs.
- Expedited grace periods use the software IPIs (§2.4) and inherit their latency risk.
- **Audit sites that relied on TINY_RCU.** Grep for "TINY_RCU", "UP" and "lease" in comments. Known site: the courtesy comment at `kernel/cpu_irq.inc:124-126`. Expect more in the 47 generic files that carry LKL hooks (`kernel/kernel/*`, `kernel/mm/*`, `kernel/fs/*`; the list is a grep of `lkl_|CONFIG_LKL` outside `arch/lkl`).

### 2.8 TLB shootdown and the projection invariant

**Fact 1: Linux vCPUs hold no hardware translations of guest user memory.**
- Guest user memory is reached from Linux code only by walking the task's Linux page tables into LKL physical RAM: `lkl_ext_user_page`, `lkl_kernel_lookup`, and `kernel/ext_user/uaccess.c` (AGENTS.md:16).
- Guest user code never runs on a vCPU. It runs on the endpoint thread in the endpoint's FreeBSD pmap.
- So the three things a Linux "TLB shootdown" must invalidate are:
  - (a) the **native pmaps** of the endpoints projecting the mm;
  - (b) Linux-side **software translation caches** (`lkl_uaccess_cache`, `kernel/ext_user/uaccess.c:387-445`);
  - (c) **kernel mappings** (vmalloc). These are host mappings: KVA is entered and removed through host pmap calls, `flush_tlb_kernel_range` is empty (`include/asm/tlbflush.h`), and the host performs its own shootdown [INFERENCE: the vmap → host path was not traced in this study; confirm in P2].

**(a) Native pmaps: already the AGENTS.md:18 rule, and SMP needs no new mechanism.**
- Revocation is a synchronous `pmap_remove`/`pmap_protect` (or the PS5 granule/leaf edits in `core/target/ps5/mm_proj_target.inc` and `mm_pte.c`) on each vmspace in the mm's `projectors` list (`kernel/ext_user/mm.c:51-70`).
- The host pmap code shoots down only the CPUs in that pmap's `pm_active` (`docs/KERNEL_LKL_PLAN.md:574`; Sony's `0x8e2a40/0x8e2ba0/0x8e2d20/0x8e2ef0`, `docs/PS5_PT_CAPACITY_DESIGN.md:40`).
- That is exactly "synchronously stop only the workers projecting that mm".
- **The lease added a global serialisation the rule never asked for.** Under SMP, revokes of different mms proceed in parallel on different vCPUs, and revokes of one mm stay serialised by that mm's `projection_lock` (`kernel/ext_user/mm_projection.inc:128`).
- `unmap_vmas` has an LKL-only lookahead to choose relaxed invalidation for private VMAs; upstream has only the unmap loop. The lookahead must reject `xa_is_zero()` before reading the next VMA's `vm_end`: fork/OOM rollback can expose the maple tree's `XA_ZERO_ENTRY` (0x406), which is not a VMA. The upstream unmap loop already guards its own iterator. Regression coverage: `tests/mmap_unmap_model.py` and `tests/mmap_oom_fork_guest.sh`.
- `mm_cpumask` and Linux IPIs play no part in (a). `switch_mm` stays a no-op (`include/asm/mmu_context.h`).

**(b) Software caches: the only real Linux-level "shootdown".**
- **The global `lkl_uaccess_cache` must become per-vCPU.** Each copy must either:
  - **(recommended)** hold a folio reference for the duration of the per-page copy, as GUP does, and check the mm's `uaccess_generation` per page with acquire ordering. A concurrent unmap then cannot free the frame under the copy, and no IPI is needed; or
  - make `flush_tlb_mm_range` send a synchronous `CALL_FUNCTION` IPI to the vCPUs in a maintained `mm_cpumask`, which drop their cache entry. Freeing would then wait for every vCPU mid-copy. This works, but adds IPI latency to every munmap.
- `uaccess_generation` must become a real atomic (today it is generic UP `atomic64_t`; MmProjection survey of `kernel/ext_user/mm_projection.inc`).

**Revocation ordering that the lease guaranteed implicitly and must now be guaranteed explicitly:**
1. **The revoke queue needs its own lock.** The PTE hooks (`set_ptes`, `pte_clear`, PMD variants: `include/asm/pgtable-mmu-3level.h:336,346,369,567` → `kernel/ext_user/mm_pte_notifier.inc:22-70`) enqueue into the per-mm `pending[]` / `revoke_all` under the PTL only (`lkl_kernel_queue`, `kernel/ext_user/mm_projection.inc:171`). Split PTLs let two vCPUs enqueue into one mm concurrently, so the queue needs a per-mm spinlock or a lock-free MPSC design.
2. **Sample-then-install vs a concurrent revoke.** Today a fault samples the PTE under the PTL and installs it after dropping the PTL, with no Linux code able to run in between. The MAP2M comment relies on that explicitly (`kernel/ext_user/mm_fault.inc:171-185`).
   - Under SMP the argument becomes: the installer holds `projection_lock` from `lkl_kernel_flush_locked` through the `project()` call (`mm_fault.inc:835-897`).
   - A concurrent PTE change queues its revoke under the PTL and drains it under `projection_lock`. That is after the install, so a stale install is removed before `tlb_flush_mmu` → `lkl_ext_user_tlb_revoke_ready` (`kernel/mm/mmu_gather.c:372`) lets the frame be freed.
   - The installed folio is pinned during the install.
   - This argument needs a written proof covering the `revoke_all` overflow, `dying`, the MMU-notifier START path (`mm_pte_notifier.inc` `lkl_kernel_invalidate_start`) and fork write-protect. Add a model test to the existing host suite.
3. **Lockless atomic uaccess** (`uaccess_fair.h`, `BUILD_BUG_ON` SMP) is deleted: SMP retains `mmap_read_trylock` and a PTE lock. The assumption that a queued writer always runs on the second CPU was disproved by the `futex_mmap_race` fixture on 14d: one futex worker held CPU 1 for over 77 s while CPU 0 was idle and the other native workers slept in `lklwait`. A failed atomic trylock now marks the task's mm; its next sleepable user access takes a read-lock barrier and schedules only if that barrier stole the lock ahead of a queued writer without switching. This lets the woken writer run on the CPU where the non-preemptible futex retry was spinning; UP's guarded lockless path is unchanged.
4. **PS5 PT-pool guard** (REMOVED 2026-12-17, user order: there is no floor on Sony's page-table pool any more; the core never refuses on its free count, only `ps5_ptpool_refresh` reads it, lock-free, once a second, for the gauges). It was `ps5_ptpool_allow`, check-then-act against Sony's free list (`core/target/ps5/ps5_ptpool.c`): two vCPUs could both pass the floor.
5. **`ptx_lock`** (`mm_proj_target.inc`) is a busy-wait spinlock over table scans. It becomes contended under SMP and must turn into a sleep lock (KNOWN_FACTS 26).

**Net effect.** The projection invariant is unchanged and stays per-mm. SMP needs no global barrier and no Linux-level IPI for native mappings; it needs explicit locking where the lease used to provide exclusion.

### 2.9 Containment, lifecycle and observability

- **DEAD.** Every holder unwinds at its own DEAD check point (`lkl_cpu_dead_check`, `include/asm/cpu.h`).
  - `lkl_cpu_dead_point` (`kernel/irq.c:293-299`) compares against "the" owner; it becomes "this thread holds a token".
  - Sleepers on arch spinlocks and on tokens must be in the DEAD wake set (`host_wait.c` buckets).
  - Holders inside host ops must reach an unwind-safe point (`thread_unwind_safe`, `kmod/lkl_loader/lkl_tables.c:249-257`; PS5 `ps5_ki_thread_unwind_safe`).
- **HALT, FINI, quiesce.** `lkl_cpu_quiesce_try/confirm` (`kernel/cpu_irq.inc:205-243`) must check all tokens. The PS5 FINI's 9.5 s bound (`docs/PS5_FIRST_CORE_RUN.md:161`) must cover K holders.
- **Watchdog and snapshots.** The lease watchdog (`docs/KERNEL_LKL_PLAN.md:699`), `lkl_cpu_lease_peek` (`kernel/cpu_irq.inc:28-77`) and the `ps5: lease:` lines become per-vCPU. Keep the aggregate lines, so m3bm numbers stay comparable.
- **Identity gate.** "Any hold is the writer" (`kernel/ident_gate.h:7-21`) becomes "any open hold on any vCPU": a holder count plus a generation. Better still: targeted invalidation, where credential and parent changes bump the task's own sequence. That is SMP-ready and also improves the UP hit rate (§4.4).
- **Diagnostics rule.** The "no printing under lease/PTL/mmap/pi/rq locks" rule (AGENTS.md:28) extends to "no printing with a Linux spinlock held or a vCPU's irqs disabled".

---

## 3. PS5 vs FreeBSD host differences that matter

| Topic | FreeBSD 14.4 / 11.4 (VM tiers) | PS5 | Consequence for SMP |
|---|---|---|---|
| Host CPUs | `mp_ncpus` of the VM. The perf data used 2-vCPU VMs (`docs/KERNEL_LKL_KPI.md:1232`). | The image's `mp_ncpus` word = 16, not measured live (`docs/ps5_p3/cpu_affinity.md:17`). The effective runnable set is unconfirmed, possibly ~2-3 physical cores for user-gated threads (`ps5/KNOWN_FACTS.md:49-51`, #28-30). Kthreads of kproc `lkl` get the kproc's global cpuset. | **The gain ceiling on the PS5 is the real core count.** Measure it before choosing K (P0). Raising K above the host cores that are really available only adds spinlock-holder preemption. VM slots of ≥ 4 vCPUs are needed for meaningful native SMP tests. |
| Thread creation | `kproc_kthread_add` into kproc `lkl`, 128 KiB stacks of 32 × 4 KiB (`core/include/lkl_target.h`) | Same import, 8 × 16 KiB pages | Aligned LKL stacks for `current`-from-`%rsp` (§2.2) are the core's own allocation on both |
| Pinning | `cpuset_setthread` bound (`kmod/lkl_loader/lkl_tables.c:810`). `--one-host-cpu` is the deterministic tier. | Not bound. `ONE_HOST_CPU` is refused (`core/host/host.c:199-203`). | The token design needs no pinning. `--one-host-cpu` with K = 2 is a useful FreeBSD stress tier: vCPUs share one host CPU, which maximises holder preemption. |
| Priorities | None used. Sleeps carry priority 0 (`core/host/host_wait.c:18-19`). | Same. The `pause_sbt` adapter forces PCATCH (`core/target/ps5/ps5_adapt.c:122-131`). | No priority change is planned. SMP *reduces* the pressure for one, unlike a priority-boosted lease holder. |
| Wake primitive | `_sleep`/`wakeup` on 256 hashed `MTX_DEF` buckets (`host_wait.c:23,134-139`) | Same code, Sony's kernel | The token grant and the spinlock kick use this. A wake costs ~20 µs on the PS5 by inference (§1.4), so avoid wakes on hot paths: grant directly and keep contention low. |
| Spinning | Policy 0 (`docs/KERNEL_LKL_PLAN.md:663`). `LKL_TARGET_LEASE_SPINNERS 0` (`lkl_target.h:78-79`). | Bounded lease spin approved by Main (m3bo; `lkl_target.h:53-54`, kernel caps `cpu_lease.inc:54-56`) | The arch spinlock's spin budget follows the same per-target knob and needs the same written review (KNOWN_FACTS 26 is a user ruling). Default: FreeBSD 0, PS5 ≤ 20 µs. |
| Cross-CPU primitives | `smp_rendezvous` optional and bound (membarrier, `core/proc/proc_xstate.c:150`); `critical_enter` bound | `smp_rendezvous` not bound (membarrier → -EINVAL, `docs/KERNEL_LKL_KPI.md:1036`); `critical_enter` bound at 0x6bd160 | The SMP design uses **none** of them: IPIs are software (§2.4). No new kimport. |
| CFI routes | n/a (loader thunks) | 7 kernel → core routes (SYSCALL, FETCH, TRAP, RETVAL, SENDSIG, DISPATCH, UPCALL; `core/target/ps5/ps5_cfi_route.h`) | **No new route.** Every SMP mechanism runs inside existing core/kernel code paths and host waits. A new route would need a census-free thunk and a console rung. |
| Pmap | Stock `pmap_enter/remove/protect`, which shoot down `pm_active` | Sony's pmap with direct PTE edits under the pmap mutex; PT pool guard (`docs/PS5_PT_CAPACITY_DESIGN.md` §3, §4) | Concurrent projection from several vCPUs into *different* pmaps is like several Sony processes. The PT-pool guard race (§2.8.4) is PS5-specific. |
| Containment | `WITNESS`/`INVARIANTS` kernels are available for lock-order proofs (`docs/KERNEL_LKL_PLAN.md:669`) | A freeze is a silent console (KNOWN_FACTS 12). One init per boot (#49). Never overlap loader runs (#57). | Lock-order and deadlock proofs **must** be done on WITNESS VMs first. The PS5 only gets K = 2 after the FreeBSD tiers pass. |
| Run rules | `scripts/kvm-kmod.py` in assigned slots (AGENTS.md:34) | `ps5/loader_run.py` only, with Main's go (AGENTS.md:26, :34) | Each phase gates on the previous tier (§5) |

---

## 4. Intermediate options (concurrency or capacity sooner), with expected gains

All gains below are **[INFERENCE]** from the m3bm numbers in §1.4 unless marked measured. The central fact: about 59 % of wall is inferred hand-off gap, against 40 % hold.

| # | Option | Mechanism | Expected gain | Cost and risk | Status |
|---|---|---|---|---|---|
| 4.1 | **Bounded lease spin** (convoy option 3) | Direct grant to a spinner, which takes the lease within a cache-line round trip (`cpu_lease.inc:405-410`). At most 4 consecutive grants while sleepers exist (`:56`). | If grants take ~1 µs and ≤ 4 of every 5 contended releases are grants, the mean gap is ≤ (4×1 + 21)/5 ≈ 5 µs. The lease is then busy 0.40 + 28k × 5 µs ≈ 0.54 of wall at the same demand, i.e. no longer saturated. Up to ~1.8× headroom; queue waits should fall several-fold. | ≤ 2 spinners × 20 µs of PS5 core per contended acquire (worst case 56 % of a core, `PS5_FIRST_CORE_RUN.md:323`). Modelled (`tests/lease_spin_model.py`). | **Implemented (m3bo), console verdict pending.** Criterion: blocking share falls from 50 %, held share rises, no new `holdhist` bucket. |
| 4.2 | **Early wake** (option 2) | `sem_up` the head sleeper before the owner finishes its put | Hides at most the hold tail, ~7 µs mean of a ~21 µs gap: ≤ 1.3× on sleeper hand-offs. Compounds with 4.1 on the forced 5th wake. | Changes the reservation protocol. Needs the `lease_model.py` re-proof. | Not built |
| 4.3 | **Per-syscall lease breakdown** (measurement, zero risk) | Bank the existing per-key accounting: hold time by syscall nr, `KEY_BIND/IMPORT/EXPORT` (`include/asm/cpu_acct.h:180-189`), `lkl_cpu_acct_runs`. No per-family breakdown exists today (EntryPaths survey). | None by itself. It decides 4.4 and 4.5. | One console run with existing code paths (snapshot read-out) | Required first |
| 4.4 | **More lease-free fast paths** | (a) **Existing time and identity tables**: default off, VM proof pending per AGENTS.md:38. The identity gate refuses whenever any hold opened since the task's last release; at 57k holds/s (one per ~17 µs) it will mostly refuse under load, so switch to targeted invalidation (§2.9). (b) **`FUTEX_WAKE` with no waiters**: read the private futex bucket's waiter count lock-free, as upstream `futex_hb_waiters_pending` does. Needs real atomics (§2.3) and a real `smp_mb` on the waiter side, which is `barrier()` on UP today, so that the waiter's increment is ordered before its futex-word read. (c) A native `sched_yield` (`kern_yield`) for a task with no Linux work pending: rule-sensitive (Linux task state is authoritative), needs a user ruling. | Each removes its share of the 43.8k syscall holds/s and the hand-offs they cause. Unloaded futex-wake-without-waiter is 710-980 ns but 12-25 µs under load (`docs/KERNEL_LKL_KPI.md:1232`, measured). Total gain unknown until 4.3. | (b) touches `kernel/futex` ordering: a lost-wake risk, so it needs a model test. Lease-free code may not touch UP atomics (`KERNEL_LKL_KPI.md:805-808`) until §2.3 lands. | (a) exists; (b) and (c) not built |
| 4.5 | **Shorter holds** | Trim entry overhead (bind/import/export/seccomp gating). Batch IRQ work (IRQs are ~10 % of hold time). Move host-socket data copies (`host_call` under the lease, 64 KiB chunks, `kernel/host_socket.c:47`) off the hold if 4.3 shows them large. | Bounded by each share. Entry overhead is probably ≤ 25 % of a 5.8 µs syscall hold [INFERENCE]. | Low to moderate | Not built |
| 4.6 | **Off-lease core work** (projection) | A helper thread performs UNMAP/PROTECT while the Linux task sleeps (`PS5_PT_CAPACITY_DESIGN.md` §10 design (2)) | ≤ 2 % of the lease (measured) | Moderate | **Rejected** by that doc's m3bm verdict. Do not revive. |
| 4.7 | **"Splitting the lease"** | Two leases for two subsystems (say net vs mm) inside UP Linux | **Not possible.** Any two concurrent Linux executors share `current`, the irq flag, UP atomics, empty spinlocks and per-CPU data (§1.2). A split lease *is* SMP with K = 2 and needs all of §2. Only core-side work can be split (4.5, 4.6). | n/a | Folded into P3 |
| 4.8 | **Priority or affinity changes** for lease holders | Boost the holder | Would shorten holder preemption | Forbidden without a written starvation/killability argument (`KERNEL_LKL_PLAN.md:678-679`). No priority import exists. | Not proposed |

**What intermediate options cannot fix:**
- Work above one CPU's worth of Linux time.
- Long single holds: the 486 ms worst hold and 1.4 ms major faults still stall every entry behind them on UP.
- Only SMP removes those (§5 P3).

**Expected SMP effect [INFERENCE, M/M/c with mean hold 7 µs at today's offered load of 0.40 CPU]:**
- Erlang-C probability that an entry finds every vCPU busy: ~7 % at K = 2 and ~0.1 % at K = 4, against 50 % blocking measured now.
- Residual waits come from Linux lock contention (mmap_lock per mm, futex hash, zone and rq locks), which upstream Linux handles routinely at 4-8 CPUs.
- The ~5-15 % single-thread cost of §2.3 is paid on every hold.
- Demand will rise once stutter is gone, so re-measure rather than extrapolate.

---

## 5. Phased plan

Effort is engineer-weeks of implementer time, excluding console time. The ranges are planning estimates [INFERENCE]. Every phase ends with the tiers in this order: host tests → FreeBSD 14.4 VM → FreeBSD 11.4 fidelity VM → PS5 console. The console step runs only with Main's go, through `ps5/loader_run.py` (AGENTS.md:26, :34).

### P0: Facts (1-2 weeks; can start now)

- Console verdict on m3bo (4.1).
- The per-syscall breakdown (4.3).
- The PS5 effective-core probe for kproc `lkl` threads, to resolve KNOWN_FACTS 29-30 (bounded, no pinning, `docs/ps5_p3/cpu_affinity.md`).
- A FreeBSD VM load reproducer (glmark2 plus a Plasma session on a ≥ 4-vCPU slot) with lease lines comparable to m3bm.
- **Exit:** a table of hold share by syscall family, the real PS5 core count, and a FreeBSD baseline.

### P1: UP convoy fixes (2-5 weeks; parallel with P2)

- Keep or tune 4.1. Build 4.2.
- Build 4.4(b) only if 4.3 shows futex ≥ ~10 % of holds.
- Build 4.5 items above ~5 % each.
- Targeted identity invalidation (§2.9).
- **Verification:**
  - `tests/lease_model.py` and `tests/lease_spin_model.py` extended;
  - a futex lost-wake model;
  - VM batteries (K-series, Wine milestone, glmark2);
  - `fixtures/wake_stress.c`, `fixtures/futex_mmap_race.c`;
  - console rung per change, compared with m3bm lease lines.
- **Risk:** low to moderate (fairness and lost wakes). Each item is independent.

### P2: SMP-readiness refactors, behaviour-neutral, still `!SMP` / K = 1 (5-9 weeks)

Each item lands and is tested alone on today's tiers, with no change in behaviour:

| Item | Files |
|---|---|
| a. Per-vCPU arrays of size `NR_CPUS` = 1 for arch globals: `current` (or `%rsp`-derived `current` with aligned LKL stacks), `abs_prev`, irq flag and pending, idle host task, clock event, cpu_acct | `kernel/threads.c`, `irq.c`, `syscalls.c`, `time.c`, `cpu*.inc`, `include/asm/thread_info.h`, `core/host/host_thread.c` (stacks) |
| b. Real x86-64 atomics/cmpxchg/atomic64 (drop `GENERIC_ATOMIC64`) | new `include/asm/atomic.h`, `cmpxchg.h`, `Kconfig` |
| c. Lease → token array with K = 1 (same protocol, per-token state, counting waiter queue) | `kernel/cpu.c`, `cpu_lease.inc`, `cpu_irq.inc` |
| d. Projection queue lock; PS5 PT-pool guard serialisation; `ptx_lock` → sleep lock | `kernel/ext_user/mm_projection.inc`, `mm_pte_notifier.inc`, `core/target/ps5/ps5_ptpool.c`, `mm_proj_target.inc` |
| e. Per-vCPU uaccess cache plus folio-pinned per-page copy; real-atomic `uaccess_generation` | `kernel/ext_user/uaccess.c` |
| f. Written proofs: revoke ordering (§2.8 items 1-2), token protocol, DEAD/quiesce over K holders | this doc's successor; `tests/*_model.py` |
| g. Per-vCPU observability with aggregate lines kept | `kernel/cpu_snapshots.inc`, `core/target/ps5/ps5_lease_stats.c` |

- **Verification:**
  - host suite (`tests/core_host_suite.json`, plain/ASAN/UBSAN);
  - every 14.4 and 11.4 battery;
  - performance must be unchanged within noise (keep-only-faster rule, `SCHED_DESIGN.md` header);
  - one console regression rung for the whole P2 set.
- **Parallelism:** a-g touch disjoint files. Run up to 5 implementers with one integration owner for `cpu*.inc`/`threads.c`.
- **Risk:** moderate. Item (a) with `%rsp`-derived `current` changes every kthread stack, and (e) is on the hottest uaccess path.

### P3: SMP bring-up, K = 2, FreeBSD only (8-14 weeks)

- **Work:**
  - `CONFIG_SMP`, `NR_CPUS`, `GENERIC_SMP_IDLE_THREAD`;
  - arch spinlock/qrwlock (bounded spin, then host sleep; §2.3);
  - software IPIs and direct token grant (§2.4);
  - per-vCPU clock events (§2.5);
  - TREE_RCU (§2.7);
  - scheduler entry binding and migration plus per-rq park and fairness (§2.6), settling the parked-task question;
  - Every scheduler entry that can run on a parked external endpoint must handle it before `__schedule`: `rt_mutex_schedule()` (PI futexes) and the preemption entries bypass `schedule()`. A sleeping endpoint direct-blocks or attaches before the borrowed runqueue carrier can schedule; a refused runnable carrier defers rescheduling rather than retrying forever, while a refused sleeper is an invariant failure.
  - An SMP idle-host carrier must return from `schedule()` after one pass when `need_resched` is reasserted: its outer loop polls the CPU's timer/IPI events before retrying (`kernel/kernel/sched/core.c:__schedule_loop`, `kernel/arch/lkl/kernel/syscalls.c:idle_host_task_loop`). Continuous remote wakeups otherwise trap an always-runnable carrier in the scheduler retry loop and delay local hrtimer expiration by tens of milliseconds. Other SMP scheduler retries poll pending CPU events too; UP retains its original loop (`tests/smp_token_model.py --case carrier-schedule`).
  - The carrier is `SCHED_IDLE` (`lkl_create_idle_host`, `kernel/arch/lkl/kernel/syscalls.c`; its host thread keeps the normal native priority, `threads.c:lkl_sched_host_priority_changed`). As a `SCHED_NORMAL` peer it was re-picked by EEVDF whenever another task was runnable, spinning `schedule()` (~4M passes/s, 250 ms lease holds, about half of a busy vCPU) and delaying wakes by a slice. At weight 3 a runnable task wins every pick, a wake preempts it at once (`fair.c` `cse_is_idle && !pse_is_idle`) and `sched_idle_cpu()` reports the CPU idle for wake placement. Model and source checks: `tests/idle_carrier_sched_model.py`.
  - The carrier stays a pinned kthread outside the swapper's RCU idle state so an outside token borrower can use `current`. Retained idle ticks use Linux idle/iowait accounting, and the native wait and idle loop do not accumulate task runtime. Carriers and parked host continuations do not contribute to load. Off-lease user tasks supply native statclock samples to `/proc/stat` and their host runnable state to load average; host CPU capacity is not counted idle and busy at the same time.
  - A terminal host jump that waits for the next explicit bind uses `TASK_IDLE` (non-interruptible, not load-bearing); real kernel waits keep their ordinary signal and load semantics. A parked endpoint that returns to native userspace remains `TASK_RUNNING` off the Linux runqueue.
  - SMP `/proc/stat` CPU rows retain the individual Linux token counters. Native user statclock deltas are attributed to the observed host CPU (or the last observed CPU while descheduled), so a migrating thread's sampled delta is not a migration trace. UP retains its synthetic CPU rows.
  - The scheduler retry poll runs after the runqueue unlock but before dropping the CPU token. `lkl_cpu_poll_irqs()` may execute timer/IPI handlers and `irq_exit()` softirqs, including contended lock paths that yield the native thread. Keep this poll outside runqueue and PI locks; boot and PI regression tests must verify that no owner handoff leaves the token stranded.
  - External any-CPU waiters first receive advisory wakes: a release publishes an unreserved slot before notifying one waiter. After two delivered advisory wakes lose the eligibility race, a protected reprobe either succeeds or moves the waiter to the strict FIFO. Pinned waiters retain strict grants; Linux rq work and carrier handoffs keep their own protocol. One advisory wake per four hard-grant releases with persistent advisory demand prevents those grants from suppressing retry opportunities. This bounds retries, not wall latency. Budgeted ctl retries validate the absolute deadline before committing either a fast or a locked acquisition.
  - delete the `uaccess_fair` lockless path;
  - DEAD/HALT/FINI over K holders (§2.9);
  - audit the 47 hooked generic files for UP assumptions.
- **Verification:**
  - host models for token, IPI and spinlock-sleep protocols, including lost-wake and DEAD-with-sleepers mutations as `lease_spin_model.py` does;
  - a 14.4 **debug kernel with WITNESS/INVARIANTS** (`docs/KERNEL_LKL_PLAN.md:669`) plus a Linux `lockdep`/`PROVE_LOCKING`/`DEBUG_ATOMIC_SLEEP` guest config (`config/lkl-kernel-debug.config`);
  - the `--one-host-cpu` K = 2 tier (maximum holder preemption);
  - K-series batteries, Wine W1-W3, glmark2 (target: approach native 2-CPU 1840), `fixtures/loopsmp_stress.c`;
  - then the 11.4 tier.
- **Exit:** batteries clean on both tiers at K = 2; lease/vCPU lines show blocking ≪ 50 %; no CSD/RCU stall warnings in 1 h desktop soaks.
- **Parallelism:** a critical path with one owner (entry binding, scheduler, idle, IPIs). In parallel: spinlock primitive plus model, RCU/timers, DEAD/quiesce, and the generic-file audit. Four implementers at most; Main serialises integration.
- **Risk: high.**
  - Scheduler/entry-binding semantics with parked tasks.
  - IPI latency behind host-blocked holders.
  - Hidden UP assumptions in overlays.
  - DEAD unwinding with spinlocks held on other vCPUs. RESET restores Linux memory, but the core's own host locks must be released (`thread_unwind_safe`).

### P4: K = 4-8 and tuning (4-6 weeks; FreeBSD)

- IRQ affinity spreading and per-vCPU irq threads; load-balance tuning.
- Measure the spinlock spin budget's contribution (FreeBSD 0 vs bounded).
- Decide whether to unify K with the reported N (`vcpu.c`).
- **Verification:** same batteries at K = 4/8 on a ≥ 8-vCPU slot.
- **Risk:** moderate (performance, not correctness, if P3 is sound).

**v0.1.53 AppArmor exec gate (2026-12-01).** The production SMP Ubuntu DNS gate reached a second exec and faulted at `find_attach()` reading `attach->xmatch->dfa` through a NULL `xmatch` pointer. The preceding `d_namespace_path()`/`our_mnt()` return address was stale stack data, not the fault site. `aa_alloc_null()` now gives synthetic learning profiles the same refcounted empty policy database for attachment matching that it already gives their file and policy rules. `tests/guest/apparmor_null_attach.sh` reproduces the denied-exec/child-transition sequence; the exact DNS gate remains the release acceptance check.

The next exact gate reached io_uring teardown instead: `page_counter_uncharge()` faulted from `io_pages_unmap()` in the async ring-free worker. Commit `4e09c2733a` had accidentally removed `order = get_order(size)` from `io_mem_alloc_compound()`, leaving the allocation order uninitialized on both FreeBSD and quartet builds. The unconditional size-based initialization is restored before the quartet minimum-order adjustment; the guest ring fixture cycles multiple ring sizes through creation, completion, and teardown.

### P5: PS5 (2-4 weeks plus console time)

- **Rung order:**
  1. K = 1 blob of P2 (behaviour-neutral, already in P2);
  2. K = 2 boot + HALT + FINI;
  3. K = 2 desktop (m3bm scenario) compared on vCPU lines;
  4. K = min(4, measured cores).
- **Rules:**
  - Write the arch spinlock's PS5 spin budget up as the m3bo section was (starvation, killability, DEAD, CPU cost) and have Main review it before the first run (KNOWN_FACTS 26).
  - Tell the user if a run leaves the console needing a restart (AGENTS.md:27).
- **Abort criteria:** any freeze, any FINI ≠ success, any CSD/RCU stall line, or worse stutter metrics than the UP blob.

**Calendar:**
- [INFERENCE] With P1 ∥ P2 and the P3 critical path, K = 2 on FreeBSD is roughly 3.5-6 months out and on the PS5 about 1 month later.
- The total is 20-38 engineer-weeks.

---

## 6. Recommendation

**First, now:**
- P0 and P1: get the m3bo bounded-spin console verdict, bank the per-syscall breakdown, and fix the convoy on UP.
- The measurements say the single lease is saturated mainly by **hand-off gaps** (~21 µs each, ~59 % of wall inferred), not by Linux work (40 %).
- The spin direct-grant (already implemented) and early wake attack that gap within weeks, at low risk, with no architecture change. They should remove most of the constant microstutter that comes from 62 µs queue waits on ordinary syscalls.

**In parallel, start P2.**
- Its refactors are needed for SMP anyway and change no behaviour at K = 1.
- Several of them pay off on UP immediately:
  - real atomics end the "no Linux atomics without the lease" class of bugs and make lease-free futex reads sound;
  - per-vCPU accounting;
  - the projection queue lock.
- They also turn the risky SMP step into a configuration flip plus the P3 core.

**Then commit to SMP (P3 → P5) as the end state.**
- UP fixes cannot remove long-hold stalls (486 ms worst hold, 1.4 ms major faults blocking everyone behind them) or the one-CPU ceiling. The glmark2 gap is also the single lease (`docs/KERNEL_LKL_KPI.md:1232`).
- The architecture already favours SMP:
  - guest user code is native and already parallel;
  - the projection invariant is per-mm and needs no Linux IPIs (§2.8);
  - IPIs, timers and wakes map onto existing host waits, with **no new PS5 import or CFI route** (§3).
- **Gate P3 on P0's PS5 core-count probe.** If kproc `lkl` threads effectively get only ~2 cores, K = 2 is the PS5 ceiling and P1's gains matter more there.

**Do not build** off-lease projection (4.6, measured ~2 %), a "split lease" (4.7, which is SMP in disguise), or any priority change (4.8).
