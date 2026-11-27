# 03 — Scheduling: how Linux tasks map onto GameOS scheduling entities

Question: who schedules what? The short answer is that there are **two schedulers stacked on one set of threads**, and they decide different things. GameOS decides *where and when a native thread executes on a CPU*. Linux decides *which Linux task is `current` while Linux kernel code runs*, and only one Linux task may do that at a time (the lease). Paths are relative to `~/lkl-kernel`. Conventions: [README](README.md); entry mechanics: [02-syscall-dispatch](02-syscall-dispatch.md).

## The mapping

This is an entity-relationship view because the point is cardinality and ownership, not flow.

```mermaid
erDiagram
    LINUX_TASK ||--o| ENDPOINT_THREAD : "user code runs on"
    LINUX_TASK ||--o| KERNEL_HOST_THREAD : "kthread runs on"
    LINUX_MM ||--|{ ENDPOINT_PROCESS : "projected into (one per CLONE_VM family member)"
    ENDPOINT_PROCESS ||--|{ ENDPOINT_THREAD : "contains"
    KPROC_LKL ||--|{ KERNEL_HOST_THREAD : "owns (kthreads)"
    KPROC_LKL ||--o{ ENDPOINT_PROCESS : "parent of"
    CPU_LEASE ||--o| LINUX_TASK : "held on behalf of one"
    GAMEOS_SCHEDULER ||--|{ ENDPOINT_THREAD : "places on CPUs"
    GAMEOS_SCHEDULER ||--|{ KERNEL_HOST_THREAD : "places on CPUs"

    LINUX_TASK {
        string pid "Linux PID/TID, authoritative"
        string state "UNINTERRUPTIBLE while its thread runs user code"
    }
    ENDPOINT_THREAD {
        string kind "BSD thread, td_emuldata = endpoint"
        string stack "private LKL stack for entry frames"
    }
    KERNEL_HOST_THREAD {
        string kind "kproc_kthread_add in kproc lkl"
        string examples "lkl-irq, lkl-gpu, lkl-net, blk workers"
    }
    CPU_LEASE {
        string count "exactly one holder"
        string queue "FIFO semaphore, bounded barging"
    }
```

| Linux object | GameOS object | Who decides what |
|---|---|---|
| Task with user code | One native thread (endpoint) in a native process per Linux process; `CLONE_THREAD` tasks are extra threads in the same native process | Linux: PID, state, signals, wakeups. GameOS: CPU placement, preemption, user-mode time slices |
| Linux process | `struct lkl_eproc` → BSD process, child of kproc `lkl` | Linux owns lifetime; the native side mirrors it ([01](01-process-loading.md)) |
| Kernel thread (kworker, ksoftirqd, `lkl-launcher`, device workers) | A kernel thread added with `kproc_kthread_add` to the single kproc `"lkl"` — so "kthreads as kprocs" in the first draft is really *kthreads of one kproc* | Linux scheduler picks among them like any task; GameOS runs the backing thread |
| Blocking wait (`wait_event`, futex, poll, I/O) | Host wait bucket on native `_sleep`/`wakeup`; semaphores for the lease and the baton | Linux decides to sleep; GameOS parks the thread |
| Timer interrupt | Native callout raises a pending IRQ only; `lkl-irq` runs the Linux timer callback inside an entry frame so it can take the lease | Linux owns timekeeping; GameOS provides the callout |
| Linux CPU | One virtual CPU (UP kernel; TINY_RCU), guest affinity mirrors host CPUs | See below |

Sources: endpoint/thread mapping `core/proc/proc_internal.h:40-90`; kthread creation `host_op_thread_create → host_thread_create_named → kproc_kthread_add`, all in kproc `"lkl"`, with `lkl-irq` as its anchor (`core/host/host_thread.c:435,530-533,600-618`); waits (`core/host/host_wait.c:134-150,173-175`); timers (`core/host/host_timer.c:193-238,284-313`); virtual CPU and affinity (`kernel/arch/lkl/kernel/vcpu.c:3-7,88-115`).

## The lease: who may run Linux kernel code

Exactly one native thread at a time owns the **CPU lease** (`lkl_cpu_get`/`lkl_cpu_put`, `kernel/arch/lkl/kernel/cpu_lease.inc:19-24,62-116`). The lease holder binds *its* Linux task as `current`, runs Linux code, and releases. Linux user code and native threads that are not inside the kernel run in parallel on the GameOS CPUs; only Linux *kernel* execution is serialized. A thread that cannot get the lease sleeps on `cpu.sem` (FIFO, with a bounded barging exception when a handoff expires: `cpu_lease.inc:83-87`; `core/host/host_sem.c:66-74,156-162`).

**bind / park.** An idle Linux task whose thread is in user mode is *parked*: runnable-looking, `exec_start` frozen so Linux's scheduler does not account its user time. Entering the kernel *binds* it: `switch_to_host_task` makes it `current`, using `wake_up_process`, `thread_sched_jb` (setjmp/longjmp-style context jump), a per-task `sched_sem` baton and `schedule_tail`, unless it already is `current`. Leaving *parks* it again (`lkl_sched_park`) and releases the lease (`kernel/arch/lkl/kernel/threads.c:368-443`; `kernel/kernel/sched/core.c:5433-5473`; `kernel/arch/lkl/kernel/ext_user/entry.c:406-435`).

**State while user code runs.** The task is in `TASK_UNINTERRUPTIBLE`, not `RUNNING`: `ps` shows such tasks in state D with `/proc/<pid>/syscall == -1` and an empty `wchan`, which means *running user code*, not waiting in the kernel (measured: 16,207,285 of 16,207,379 entries found the entering task at `__state == 2`; `docs/PS5_SYSCALL_TIMING.md:209`). The source comment confirms that parked user-running tasks reach `TASK_UNINTERRUPTIBLE` during scheduling (`kernel/kernel/sched/core.c:5433-5473,4421-4424`). Because it is D, entering the kernel needs a *real* `try_to_wake_up` (about 1,000 cycles; `docs/PS5_SYSCALL_TIMING.md:209-210`), which is also why `voluntary_ctxt_switches` of such tasks counts more than blocking.

**Linux switches.** `__switch_to` updates `_current_thread_info`, changes the lease owner, posts the next task's `sched_sem` and blocks or jumps the previous context (`kernel/arch/lkl/kernel/threads.c:147-176`). Wakeups are ordinary `wake_up_process → try_to_wake_up`; a wake that has to reach a task sleeping in a native wait goes through the host wait bucket's `wakeup` ([02](02-syscall-dispatch.md) for the entry side).

## Cost shape (measured, not designed)

On the hwgl6 desktop session, syscall holds averaged 8.9 µs, 58% of lease gets had to wait (about 32 µs each), and bind was the biggest single class of lease time (about 27% of held time); 92% of jump binds switched from a parked task (`docs/PS5_SYSCALL_TIMING.md:97-124`). The lock-free lease word, direct parked-to-parked bind and flat-scheduler ideas in its section 4 are proposals. They are not in the source I read, and the doc records the decision not to implement the direct switch (`docs/PS5_SYSCALL_TIMING.md:49-56,187`).

## Fast paths that avoid the lease

The core answers some calls without taking it: time calls, identity snapshots and private futex WAKE where the caller is quiet and the bucket empty (`core/vec/vec_fast.c:368-383`; `docs/PS5_FUTEX_WAKE_FAST.md`). Everything else follows the full lease/bind path.

## Priority

GameOS schedules by `td_priority` (lower is better), with one shared run queue of 1,024 priority lists and per-CPU eligibility bitmaps, RR slices of four statistical ticks, and priority lending through turnstiles (`docs/PS5_SCHEDULER_RE.md:7-28,40`; offsets are raw Sony-image offsets, cited there). The core has an **opt-in** policy `LKL_PRI_ELEVATE` (default 0 = off): every LKL kthread gets a priority once at start, and each endpoint lends a better priority from entry to return, then unlends (`core/target/ps5/ps5_pri.c:27-29,85-125`; `core/vec/vec_dispatch.c:702-708`). The doc heading "NOT implemented" in `docs/PS5_LEASE_HOLDER_PREEMPTION.md:1-3` is stale against this code; the measured unlend cost (about 1.4 µs per return) is why it stays off by default (`docs/PS5_SYSCALL_TIMING.md:93-95`).

Why it matters: the lease holder is a native thread; if GameOS preempts it, every other Linux entry is stalled behind it. The 600 s profile found the holder runnable-but-not-on-CPU for about 12.6% of its held time (`docs/PS5_LEASE_HOLDER_PREEMPTION.md:7-13`).

## CPUs available

The payload is given few CPUs: observed affinity masks `0x6a00`/`0x2a00`, about two physical cores, with Sony's class-0 gate unconfirmed (`docs/PS5_LEASE_HOLDER_PREEMPTION.md:18`; `docs/PS5_SCHEDULER_RE.md:82`). This is `[INFERENCE]`: the count has not been measured (the doc says its gate probe was not recorded). Native CPU confinement of the guest is an optional knob (`core/vec/vec_dispatch.c:702-708`; `core/host/host_thread.c:309-324`).

## Corrections to the first draft

- "Linux apps are scheduled as normal PS5 apps, not by the Linux kernel" is right for *where they run*. Linux still selects its own `current` task, runs its kernel work serialized under the lease, and owns sleeping and wakeups.
- They are **not** added to a GameOS "app" list as separate PS5 apps: they are children of kproc `lkl`.
- The synthetic "DEAD" and `HALT` states belong to the whole core, not to scheduling; see [07-lifecycle](07-lifecycle.md).
