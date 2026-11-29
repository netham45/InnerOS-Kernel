# LKL task execution model: handoff accounting and redesign

Status: C0 measured the current handoff reasons. C1--C3 were implemented and
measured but rejected by the keep-only-faster rule; the final patch is C0.
The original source review remains in place so its predictions can be compared
with observed counters. Paths in the source-review sections are relative to
`~/lkl-perf-fastcalls` (tips `d5f3aa5`, `367141d`). Implementation and
measurement artifacts are relative to `~/lkl-perf-sched`. Statements marked
**[INFERENCE]** come from reading code or arithmetic. Everything else is
either cited code or a cited measurement.

## 0. Summary

- The LKL CPU is one baton. Each LKL task is a host pthread parked on its own
  semaphore (`sched_sem`). A Linux context switch to a task whose frames live on
  another pthread costs one host wake and one host block (`threads.c:119-124`).
  Kernel code that runs a different task's continuation can never avoid that
  handoff while tasks are 1:1 with host threads.
- The code gives the following baton-handoff counts per operation
  (§1.4–§1.7). Supervisor (non-LKL) hops are listed separately.

  | Operation | LKL baton handoffs | Timer-thread wakes | LKL CPU get/put pairs | Supervisor hops |
  |---|---:|---:|---:|---:|
  | `getppid` | 0 | 0 | ~13 | ~4–5 |
  | futex round trip (both sides block once) | 8 deterministic + 0–~10 `cpu.sem` | ~2 | ~4 × 13 | ~16–20 |
  | `fork` (parent side + child bring-up) | 0 (+ contention) | 0 | ~25–30 | ~4–5, plus 1 `pthread_create` |

- **Correction to the measured premise.** The "~30 handoffs per round trip"
  figure divides whole-lifetime per-thread counters by 100. Those counters are
  `_Thread_local`. They start when the host thread is created
  (`posix-host.c:53,263`) and are printed when it exits (`posix-host.c:266,295`).
  - The two dominant threads are the swapper and `idle_host_task`. The swapper
    runs on the `lkl_run_kernel` thread (`setup.c:61-66,116`; entry
    `…427312`); `idle_host_task` runs on a `thread_bootstrap` thread
    (`syscalls.c:97-114,137`; entry `…538736`). Both live from boot to shutdown.
  - The 100 round trips took 29.5 ms in total, against about 2.2 s of LKL
    uptime: printk 0.08 s to the unmount at 2.247 s in `artifact://16002`.
  - The code predicts **2 swapper→idle_host_task cycles per round trip** (§1.5),
    which is about 200 of the 2,991 measured. **[INFERENCE]** The rest come
    from boot, runtime setup, the static bootstrap, fork, exit and halt; a
    dynamic exec alone was measured at about 8.1k swapper/idle pairs
    (`PERFORMANCE_PLAN.md:699`).
  - About 30 host handoffs per round trip system-wide is still plausible once
    supervisor hops are included. The LKL-internal part is about 8–18.
  - Checkpoint C0 (§4) measures this per round trip before any redesign is
    judged.
- **The 150 µs "syscall body" also includes waiting.** The mean is over 306
  futex calls (`PROFILE_REPORT.md:402-411`). A blocking `FUTEX_WAIT`'s body
  includes the peer process's entire publish→claim→driver→LKL→wake pipeline.
  **[INFERENCE]** Scheduler handoffs are part of that body, not all of it.
- **Recommendation: (a) as the end state, as in `PERFORMANCE_PLAN.md` D1.** Reach
  it through measurable steps: C0 measure; C1 drop `sigprocmask` from every jump
  switch; C2 the kqueue timer; C3 stop preempting the waker at exit-to-user;
  C4 one LKL entry per syscall; C5 idle and kthreads as fibers on token
  carriers (arch-local, no supervisor change); C6 the single executor.
  - Not recommended:
    - the direct-umtx handoff (b1): FreeBSD has no directed switch, so it has
      the same syscall count as `sem_post`/`sem_wait`;
    - deleting the per-put fairness pass: it is a progress requirement
      (K3, `PERFORMANCE_PLAN.md:700`);
    - parking the swapper without fibers (K2 as written): it breaks the nohz
      and `finish_task_switch` pairing (§2.2).

---

## 1. Where the handoffs come from

### 1.1 Primitives

| Primitive | Code | Host cost |
|---|---|---|
| `lkl_cpu_get` | `cpu.c:95-114`. Takes `cpu.lock` (pthread mutex) in `__cpu_try_get_lock` (`cpu.c:56-77`). If another thread owns the CPU: `sleepers++`, `sem_down(cpu.sem)` (`cpu.c:104-108`). | Uncontended: 1 mutex pair. Contended: **1 baton handoff** (`cpu.sem`). |
| `lkl_cpu_put` | `cpu.c:126-163`. Drains pending IRQs with irqs enabled (`:133-138`). **Fairness pass** (`:141-149`): if `current` is a host task, `!single_task_running()` and `count == 1`, call `thread_sched_jb()` and return *without releasing*; the CPU leaves via `schedule()`. Otherwise `--count`; if there are sleepers, `sem_up(cpu.sem)` (`:156-159`). | Fairness pass: 1 `schedule()` plus a jump switch, which **wakes the next task's thread**. Sleeper wake: **1 baton handoff**. |
| `thread_sched_jb` | `include/asm/sched.h:8-23`. Marks the current host task `TIF_SCHED_JB`, sets it `TASK_UNINTERRUPTIBLE`, and calls `jmp_buf_set(&sched_jb, schedule)`. | `setjmp` plus `schedule()`. |
| `jmp_buf_set` / `jmp_buf_longjmp` | `tools/lkl/lib/jmp_buf.c:4-14`: plain `setjmp`/`longjmp`. | **[INFERENCE, FreeBSD libc semantics]** FreeBSD `setjmp`/`longjmp` save and restore the signal mask. That is one `sigprocmask` syscall each, so 2 per jump switch. `_setjmp`/`sigsetjmp(env,0)` would avoid both. Confirm with `truss -c`. |
| `__switch_to(prev,next)` | `threads.c:88-132`. Sets `_current_thread_info` and `abs_prev`, then `lkl_cpu_change_owner(next->tid)` (mutex, `:107-108`) and `sem_up(next->sched_sem)` (`:119`). **Jump** (prev has `TIF_SCHED_JB`, or the terminal-exit flags, `:97-101`): `longjmp` to prev's continuation on the *calling* thread (`:121`). **Non-jump**: `sem_down(prev->sched_sem)` (`:123`). | Non-jump: **1 baton handoff** (wake next thread, block self). Jump: wakes next's thread, unless next is the caller's own target (self-post, no block). |
| `switch_to_host_task(task)` | `threads.c:139-156`. Records `tid = thread_self()` (`:144`). Returns at once if `current == task` (`:146-147`). Otherwise: `wake_up_new_task`/`wake_up_process(task)` (`:149-152`), `thread_sched_jb()` on the *previous* current (`:153`), then `sem_down(task->sched_sem)` (`:154`), which consumes the self-post, then `schedule_tail(abs_prev)`. | No host switch when `task` is the scheduler's choice. If another runnable task is picked first: **≥2 handoffs** (that task's thread runs; the caller waits until `task` is picked). |
| Idle | The swapper runs on the `lkl_run_kernel` thread (`setup.c:61-66`). `arch_cpu_idle` (`cpu.c:205-223`) enables irqs, which runs pending IRQs (`irq.c:209-215`), then `wakeup_idle_host_task()` (`syscalls.c:91-95`) → `need_resched` → `schedule_idle()` → `__switch_to(swapper, idle_host_task)` non-jump. `idle_host_task_loop` (`syscalls.c:97-114`): `schedule_tail`, `lkl_cpu_put()` (releases; wakes one CPU sleeper), `sem_down(own)`. | **2 baton handoffs per idle cycle** (blocker→swapper, swapper→idle_host_task), +1 if a CPU sleeper is woken. |
| Timer | `NO_HZ_IDLE`, `NO_PREEMPT`, `!SMP` (`arch/lkl/Kconfig:3,12-13`). The clockevent's `set_next_event` → `timer_set_oneshot` (`time.c:105-108`) → `pthread_cond_signal` (`posix-host.c:640`) wakes the condvar timer thread (`posix-host.c:486-534`). Expiry → `lkl_trigger_irq` (`time.c:72-75`, `irq.c:74-99`). | **1 timer-thread wake per reprogram.** Measured: 2,901 waits against 220 callbacks (`PROFILE_REPORT.md:427-429`). |

Two structural facts follow from this table.

1. **"Released" host tasks stay `current`.** A put that finds only the current
   task runnable releases the CPU and leaves that task `TASK_RUNNING` as
   `current`. The next caller to bind a different task runs `thread_sched_jb()`
   *in the previous task's name* (`threads.c:153`; `sched.h:10-13`). This is
   cheap, a jump with a self-post. It also means every external task executing
   natively is `TASK_UNINTERRUPTIBLE` in Linux's view, which is the
   representation `PERFORMANCE_PLAN.md:1038` requires to be preserved.
2. **A task blocked inside the kernel pins its host thread**, because its frames
   are on that pthread's stack. Any *other* thread that makes it runnable
   (futex wake, completion, vfork release) cannot continue it. It must wake the
   pinned thread. That is the irreducible handoff of a 1:1 design.

### 1.2 The per-syscall supervisor dance (ext-user, ENTRY, RESUME)

Every LKL entry below is a separate `lkl_cpu_get` … `lkl_cpu_put`. Each
`begin`/`end` is `lkl_ext_user_begin` (`entry.c:214-243`: get +
`switch_to_host_task`) and `lkl_ext_user_end` (`entry.c:245-254`: put, which can
run the fairness pass).

| # | Thread | Call | Switch? | Code |
|---|---|---|---|---|
| E1 | event owner O | `bind_process` → `lkl_external_task_bind` | yes | `worker_process.c:3975`; `external_tasks.c:2890,2950,2962` |
| E2 | O | `unbind_process` → `lkl_external_task_unbind` | **no** (get+put only) | `worker_process.c:4139`; `external_tasks.c:2985-3012` |
| E3 | driver D | bind | yes | `worker_process.c:2238` |
| E4 | D | `lkl_ext_user_set_xstate` | yes | `worker_process.c:1881`; `entry.c:266-284` |
| E5 | D | `lkl_ext_user_syscall` (body + `lkl_ext_finish_user` + exit-to-user) | yes | `worker_process.c:1890`; `entry.c:482-544`; `signal.c:493-523` |
| E6 | D | `lkl_ext_user_flush_projection` | yes | `worker_process.c:2029`; `ext_user/mm.c` begin/end |
| E7 | D | `lkl_ext_user_get_xstate` | yes | `worker_process.c:2048`; `entry.c:286-301` |
| E8 | D | `lkl_ext_user_take_signal_events` | yes | `worker_process.c:2071`; `entry.c:303-321` |
| E9 | D | `ext_sweep_reaped` (O(N); may bind others) | varies | `worker_process.c:1953,1703` |
| E10 | D | unbind | no | `worker_process.c:2322` |
| E11 | O | `ext_finish_job` bind | yes | `worker_process.c:3766` |
| E12 | O | signal selection / fast resume | yes | `worker_process.c:3932-3945` region |
| E13 | O | unbind | no | `worker_process.c:3955` |

So there are about 13 get/put pairs and about 8 `switch_to_host_task` calls per
mediated syscall, and 3 bind pairs (`PERFORMANCE_PLAN.md:496`, M-entry
"~14 / 3"). Each switch is a no-op when `current` is already the task
(`threads.c:146`). Each put is a potential fairness pass. Each get is a potential
`cpu.sem` handoff whenever two supervisor threads overlap.

Ownership note (Main's arbitration): the E6–E10 bookkeeping inside `ext_run_job`
now belongs to PerfSyscallExit. The event/wake path, `kernel_driver` and
`start_driver` belong to PerfDispatch.

### 1.3 Thread census today (PS5: 510 threads per process, `PS5_PLAN.md:262-266`)

The supervisor runs:
- one host thread per kthread (`threads.c:204`);
- the swapper thread and the `idle_host_task` thread;
- the timer thread;
- one `kernel_driver` pthread per Linux task (`worker_process.c:2493`), which is
  also the host thread that a blocked Linux task pins;
- the owner and service threads.

**[INFERENCE]** The total grows with the number of Linux tasks plus kthreads. A
desktop crosses 510 (`PERFORMANCE_PLAN.md:499`, M-thr).

### 1.4 `getppid` (non-blocking), steady state

Precondition: the CPU is free, `current` is task A from the previous syscall or
another released task X, and nothing else is runnable.

1. E1 `bind(A)`: get. If `current != A`, then `wake_up_process(A)`,
   `thread_sched_jb(X)` (`setjmp`), `schedule()` → `__switch_to(X, A)` jump →
   `change_owner`, self `sem_up`, `longjmp`. Then `sem_down(A)`, which consumes
   the self-post, and `schedule_tail`. Put: single task, so release.
2. E2–E13: every switch returns early (`current == A`). Every put finds a single
   task and releases. `getppid` runs in E5. `exit_to_user` has no work.

| Item | Count |
|---|---:|
| LKL baton handoffs | **0** |
| `schedule()` | 1 (0 if A was already current) |
| Jump `__switch_to` | 1 (0 if A was already current) |
| `sigprocmask` from `setjmp`/`longjmp` **[INFERENCE]** | 2 (0 if A was already current) |
| get/put pairs (each = `cpu.lock` ×2 + TLS lookup) | ~13 |
| Timer wakes | 0 |
| Supervisor hops (runner→O→D→O→runner, plus RUNNING ack) | ~4–5 (`PERFORMANCE_PLAN.md:81`) |

The measured 35–47 µs end to end is therefore not LKL scheduling. It is
supervisor transport plus about 13 serialized, mutex-heavy LKL entries.
**Consequence: (b) cannot move `getppid`. Only (c) or (a) can.**

### 1.5 Futex wait/wake round trip (`fixtures/perf_benchmarks.c:546-583`)

Parent task A has driver DA; child task B has driver DB. The loop per iteration
is: parent `FUTEX_WAKE`, then `FUTEX_WAIT` while `*state != 0`; the child's
`FUTEX_WAKE` and `FUTEX_WAIT`; and one `write` from `emit_sample`
(`perf_benchmarks.c:177`, `:122`). The 306 futex calls per 100 iterations
(`PROFILE_REPORT.md:402`) imply about 3 futex calls per round trip.

Start state: B is blocked in `futex_wait_queue → schedule()`, so DB is parked in
`__switch_to` `sem_down(B)` (`threads.c:123`). `current` is `idle_host_task`
(I).

| Step | Event | Code | Baton | Timer |
|---|---|---|---:|---:|
| 1 | O binds A: `switch_to_host_task(A)` from I (jump, self-post) | `threads.c:149-154` | 0 | |
| 2 | DA E5: `futex_wake` → `wake_up_q(B)`. CFS/EEVDF wakeup preemption sets `NEED_RESCHED` on A **[INFERENCE: likely, since B slept]** | kernel/futex | | |
| 3 | DA: `lkl_ext_user_exit_to_user` sees `NEED_RESCHED` → `schedule()` → `__switch_to(A,B)` non-jump: wake DB, block DA | `signal.c:512-513`; `threads.c:119,123` | **1** | |
| 4 | DB: B's wait returns; exit work; `lkl_ext_user_end` → put: A is runnable (preempted) → fairness pass → `__switch_to(B,A)` jump: wake DA | `cpu.c:141-149`; `threads.c:110-121` | **1** | |
| 5 | DB continues E6–E10 for B, but DA owns the CPU, so DB sleeps on `cpu.sem`. DA finishes A, puts, and wakes DB. The DA/DB alternation repeats for each remaining entry while both drivers and O run their 5–9 remaining entries concurrently | `cpu.c:104-108,156-159` | **0–~5** | |
| 6 | A's `FUTEX_WAIT`, if the child has not yet stored 0: `futex_wait_queue` → `schedule()` → nothing runnable (B was set UNINTERRUPTIBLE when A was switched in) → `__switch_to(A, swapper)` non-jump | `threads.c:123` | **1** | |
| 7 | Swapper: `do_idle` nohz enter/exit reprograms the clockevent; `arch_cpu_idle` → wake I → `__switch_to(swapper, I)` non-jump | `cpu.c:205-223`; `syscalls.c:91-95`; `time.c:105-108` | **1** | **~1** (measured 2,901 waits for 2,991 swapper cycles) |
| 8 | I: put releases. If DB or O is a `cpu.sem` sleeper, wake it | `syscalls.c:106`; `cpu.c:156-159` | **0–1** | |
| 9 | Child's `FUTEX_WAKE`: O binds B from I (jump). DB: `wake_up_q(A)`, preempted at exit-to-user → wake DA | as 1–3 | **1** | |
| 10 | DA: A's wait returns; put → fairness pass → wake DB | as 4 | **1** | |
| 11 | Remaining entries alternate as in step 5 | | **0–~5** | |
| 12 | Child's `FUTEX_WAIT` blocks → swapper → I | as 6–8 | **2 (+0–1)** | **~1** |

**Totals per round trip (code):**
- **8** deterministic baton handoffs: 2 wake-preempt pairs and 2 idle cycles;
- **0–~10** `cpu.sem` handoffs, depending on overlap;
- **~2** timer-thread wakes;
- **4** `schedule()` calls that switch host threads, plus about 4–8 jump
  switches. Each jump switch costs 2 `sigprocmask` **[INFERENCE]**.

Supervisor hops: about 4–5 per mediated syscall over about 4 syscalls (3 futex
plus 1 `write`), so about 16–20.

```mermaid
sequenceDiagram
  participant DA as DA (task A)
  participant DB as DB (task B)
  participant S as swapper thread
  participant I as idle_host_task thread
  participant T as timer thread
  Note over DB: B parked in futex_wait (sem_down B)
  DA->>DB: FUTEX_WAKE: wake_up_q(B), exit_to_user schedule() [handoff 1]
  DB->>DA: B returns; put fairness pass -> A [handoff 2]
  DA-->>DB: cpu.sem alternation for E6..E13 [0..~5]
  DA->>S: A FUTEX_WAIT blocks, nothing runnable [handoff 3]
  S->>T: nohz reprogram (cond_signal)
  S->>I: arch_cpu_idle wakes idle_host_task [handoff 4]
  I-->>DB: put releases CPU, wakes cpu.sem sleeper [0..1]
  DB->>DA: B FUTEX_WAKE preempts at exit [handoff 5]
  DA->>DB: put fairness pass -> B [handoff 6]
  DB->>S: B FUTEX_WAIT blocks [handoff 7]
  S->>I: idle hop [handoff 8]
```

Which handoffs are avoidable:
- Steps 3 and 9 are avoidable by policy. If the waker skips the exit-to-user
  `schedule()`, its own put hands the CPU to the woken task once, which removes
  2 handoffs (C3).
- Steps 6–8 and 12 are the idle hop, the swapper thread plus I. Fibers remove
  them entirely (C5).
- Step 5 and 11 contention scales with the number of entries per syscall (C4).
- The handoffs in steps 4 and 10 are **irreducible with 1:1 threads**: B's
  continuation lives on DB's stack.

### 1.6 `fork` (ext-user)

- **Parent syscall** (E1–E13): `sys_fork` → `copy_process`.
  - `copy_thread` → `lkl_ext_user_copy_thread` (`threads.c:186-188`;
    `ext_user/process.c:113-148`). This creates **no host thread**: the child is
    `TIF_HOST_THREAD` with no tid.
  - The child start is deferred (`ext_user/process.c:151-154`), so the child
    stays `TASK_NEW` and is not on the runqueue.
  - `post_syscall` adopts the child (`ext_user/process.c:157-203`). The put
    finds a single task. Baton handoffs: 0.
- **`ext_finish_child`** (`worker_process.c:3340-3422`):
  1. Bind the child (`:3394`). `switch_to_host_task(C)` sees `TASK_NEW`, so it
     calls `wake_up_new_task` and `thread_sched_jb(A)` (A becomes UNINTERRUPTIBLE).
     It is a jump to C on the caller's thread; C's first `schedule_tail` runs
     there, including `CHILD_SETTID` through ext uaccess (`external_tasks.c:2943-2954`).
  2. `get_identity` (`:3399`; `external_tasks.c:3014-3030`).
  3. `ext_bound_image`, about 2–3 begin/end pairs (`:3406`).
  4. Unbind (`:3409`).
  5. `lkl_ext_user_lifecycle_started`: it drops and reacquires the CPU around
     `lkl_external_task_commit` (`ext_user/process.c:277-313`).
  6. `start_driver` → **`pthread_create`** (`worker_process.c:2493`).

| Item | Count |
|---|---:|
| LKL baton handoffs | **0** (+ `cpu.sem` contention) |
| `schedule()` / jump switches | ~2–3 (A↔C switches) |
| get/put pairs | ~25–30 **[INFERENCE: E1–E13 plus about 12–15 in the finish path]** |
| New host threads | **1** (the PS5 cap) |
| Timer wakes | 0 |

Fork's cost is not scheduling. It is the native worker spawn, the page-table
copy and COW write-protect projection revocations under the CPU, and about 30
serialized entries. **(a) still matters for fork, through the thread census and
entry count.**

### 1.7 What else feeds the swapper/idle counters

- **Kthread wakes.** Example: a tick → softirq → `kworker`. At the next put the
  fairness pass jumps to the kthread, which wakes its pthread (1). The kthread
  sleeps and nothing is runnable (the released host task was made
  UNINTERRUPTIBLE by that pass), so it switches to the swapper (1). The swapper
  hops to I (1). Total: **3 handoffs plus about 1 timer wake per kthread run**.
- **The tick is never stopped in practice.** While a released host task or I is
  `current`, Linux is not idle. The measured 220 timer callbacks match
  HZ = 100 × about 2.2 s of uptime **[INFERENCE]**, so `NO_HZ_IDLE` rarely
  engages. Each tick IRQ either runs on the timer thread (CPU free) or is left
  pending for the owner's put (`cpu.c:165-177`).
- **Legacy `lkl_syscall`** from supervisor threads binds a per-thread host task
  through `host0` (`syscalls.c:56-86`; `external_tasks.c:416-434,489-524`).

---

## 2. Redesign options

### 2.a M:1 fibers on one executor thread (UML model; `PERFORMANCE_PLAN.md` D1/P4)

**Mechanism.**
- `thread_info` gains a guarded, demand-paged stack allocated from host memory
  (not `kmalloc`; today `thread_info` is `kmalloc`ed with no stack,
  `threads.c:24-40`) and a saved callee-saved/rsp context.
- `__switch_to` becomes a register and stack swap. There is no
  `sched_sem`, `thread_sched_jb`, `idle_host_task` or per-kthread pthread.
- One executor thread E runs the scheduler.
  - IRQ sources (timer, I/O, host-socket readiness, spawner) post to an MPSC queue.
  - Worker events arrive through the D2 doorbell.
  - An external task's fiber loops: wait for an event → syscall/resume body →
    on return to user, publish regs, `xstate[0..size]` and projection ops →
    sleep. This is completion-based replies.
- Idle is a state: E computes the next deadline and waits on the doorbell
  with that timeout. The timer thread is gone.

**Expected host wakes per operation.**

| Operation | LKL baton handoffs | Host wakes total | Notes |
|---|---:|---:|---|
| `getppid` | 0 | 2 (runner→E doorbell, if E sleeps; E→runner reply) | ~13 entries collapse to one fiber run; ~0 doorbell wakes when E is busy or spinning |
| futex round trip | 0 | ~4–8 (about 2 per mediated syscall: doorbell + reply) | wake → woken fiber runs on E; its reply goes straight to its runner |
| `fork` | 0 | ~2–4 (spawner request + completion; child doorbell) | no `kernel_driver` pthread |

**Correctness hazards.**
- *Non-preemptive UP.* This is preserved exactly. Fibers switch only inside
  `schedule()`. Spinlocks stay compiled out legitimately, because "one host
  thread executes kernel code" becomes structural instead of a `cpu.lock`
  discipline. Today IRQ handlers run on whatever thread wins
  `lkl_cpu_try_run_irq` (`irq.c:74-99`); under (a) they run only on E.
- *Code that drops the CPU inside a kernel path and waits on the host.* Such
  code deadlocks on a single executor. Each instance must become a fiber sleep
  or an executor-internal operation. Known sites:
  - `exit_commit_locked` reacquires after `do_exit` hands the CPU away
    (`external_tasks.c:3977-3998`);
  - `lkl_ext_user_lifecycle_started` drops and reacquires around commit
    (`ext_user/process.c:290-297`);
  - the borrowed-CPU mapping transaction (`external_tasks.c:526-561`,
    `binding->tid_copy`);
  - the revoke handler, which must not call back into LKL (`worker_process.c:4707`).

  P4's census (`PERFORMANCE_PLAN.md:996-999`) must list every
  `lkl_cpu_put…host wait…lkl_cpu_get` pattern.
- *Sleeping in atomic context.* This is unchanged: `schedule()` from atomic
  context is the same bug as today. New exposure: a host call that blocks
  while holding E (block I/O, console write, synchronous projection stop)
  stalls everything. That is equally true today, but under (a) it is
  structural, so D8/D11 (no blocking host I/O on the owner) are prerequisites.
  Bounded atomic-context revoke waits stay inline and counted.
- *Stacks.* Kernel code currently runs on large pthread stacks. 64 KiB fibers
  (D1) need painting over PID1 and the desktop probes (`PERFORMANCE_PLAN.md:997`).
  Overflow must hit a guard page. E needs `sigaltstack` so that a guard fault is
  reported, not silently fatal. KASAN needs `kasan_unpoison_stack` on every
  stack switch (it is done for the longjmp today, `sched.h:15-19`).
- *Continuations.* `TIF_SCHED_JB`, `TIF_EXIT_JB` and `TIF_EXT_USER_EXIT_JB`
  (`threads.c:97-117`; `entry.c:505-520`; `external_tasks.c:3979-3980`) become
  fiber entry points. A dead fiber's stack is freed by the *next* task's
  `finish_task_switch`, never on itself.
- *Signals.* Linux signal delivery is unchanged (`signal.c:493-523`). Native
  threads are still paused with `thr_kill2`, but E sends the pause. Host signal
  masks are untouched: no `swapcontext`.
- *Identity.* The `task_key` TLS binding (`external_tasks.c:365-370`) becomes
  "current task". The lock-order assert hooks (`src/lkl/service.c:98-117,344-348`)
  move to E.
- *Task state.* External tasks executing natively remain `TASK_UNINTERRUPTIBLE`
  (`PERFORMANCE_PLAN.md:1038`). **[INFERENCE]** These are counted in loadavg
  today, and keeping the representation keeps that behaviour.
- *PS5 510 cap.* Solved: the thread count no longer depends on the number of
  Linux tasks (≤ 19–24, `PERFORMANCE_PLAN.md:170-182,1045`).

**Effort.** Large: **[INFERENCE]** 6–10 weeks. It requires:
- a fiber primitive (about 50 lines of asm plus stack allocation);
- rewrites of `threads.c`, `cpu.c` and `syscalls.c`;
- the executor loop with the MPSC queue and doorbell;
- converting about 60 `lkl_external_*` entry points, each a
  get/switch/put today, and every supervisor caller (R6) into executor requests;
- completion-based replies co-designed with the D2 transport.

**Migration trap.** Do **not** turn today's synchronous API into a
"post to E and wait" RPC one call at a time. That turns 13 free uncontended
entries per syscall into 13 × 2 host wakes. The per-syscall chain must first
become one entry (C4) or move into the fiber (C6).

### 2.b Keep host threads; direct handoff; remove the idle hop and the fairness pass

**b1 — direct futex/umtx handoff in place of POSIX semaphores.**
- `sem_post`/`sem_wait` on FreeBSD are already `_umtx_op` wake/wait on a private
  word. The sems are created with `pshared = 0` (`posix-host.c:40,134-155`).
- A hand-rolled `UMTX_OP_WAKE` + `UMTX_OP_WAIT_UINT_PRIVATE` makes the same two
  syscalls and the same wake latency.
- FreeBSD has no directed "switch to thread X" call: no `FUTEX_SWAP` or UMCG
  analogue.
- **Expected gain: ~0** **[INFERENCE]**.
- Adaptive spinning on the receiving side was the only latency lever, and the
  futex lane measured worker-side `sched_yield` regressing by 46–136 %
  (`PROFILE_REPORT.md:456-471`).
- Not recommended.

**b2 — remove the idle_host_task hop, without fibers (K2 as written,
`PERFORMANCE_PLAN.md:699`).** The swapper would release the CPU and park inside
`arch_cpu_idle` while remaining `current`. Two consequences:
- The next binder finds `current == swapper`, but `thread_sched_jb` requires a
  host task (`sched.h:20-21`). Either the binder wakes the swapper thread to run
  `schedule_idle()`, which is 2 handoffs and worse than today's jump, or the
  binder runs `schedule()` *in idle's name* on its own stack.
- The second option leaves the swapper's frames frozen inside `cpuidle_idle_call`:
  - `tick_nohz_idle_exit` has not run (the tick stays stopped while tasks run,
    which loses tick accounting);
  - the swapper's later resume enters at `arch_cpu_idle`, not at
    `context_switch`, so it needs an `idle_host_task`-style
    `schedule_tail(prev)` (`syscalls.c:112`) to pair `finish_task_switch`.

It is feasible, but nohz/RCU-tiny subtle, and it saves only 1 of 2 handoffs per
idle cycle. **C5 (idle as a fiber) saves both, with ordinary idle code.**
Not recommended in this form.

**b3 — "remove the per-put fairness pass".** With 1:1 threads, any non-current
runnable task is one of two kinds, and each needs its own thread woken:
1. a kthread, parked in its own `__switch_to`;
2. a host task that was woken while blocked in the kernel, parked in its own
   `sem_down`.

Released host tasks are made UNINTERRUPTIBLE when another task is switched in
(`threads.c:153`), so they never sit runnable behind the current one.
Skipping the pass therefore strands work. That is exactly the measured K3
failure: the vfork parent was left stopped in syscall 58, and systemd's
generator manager timed out with `EPROTO` (`PERFORMANCE_PLAN.md:700`; the
earlier measured switch reduction is at `~/lkl-freebsd/artifacts/BLOCKER.md:13081-13086`).

What *is* removable is the **double handoff caused by waker preemption** at
`signal.c:512-513`. That is C3:
- *Mechanism.* In `lkl_ext_user_exit_to_user`, when `current` is an external
  host task, drop `_TIF_NEED_RESCHED` from the loop condition instead of calling
  `schedule()`. The task returns to native code anyway, and `lkl_ext_user_end`'s
  put still runs the fairness pass, so progress is unchanged.
- *Expected handoffs.* The wake path goes from 2 to 1: −2 per futex round trip,
  and −2 per any cross-task wake (pipe, socket, wait4, vfork completion).
  `getppid` and `fork` are unchanged.
- *Hazards.*
  - The flag must be masked, or the `for (;;)` loop spins.
  - Signal work must still run in order.
  - The vfork x50 and PID1 generator gates (K3) are mandatory.
  - The woken task's latency rises by the waker's remaining exit work (µs).

**Full (b) result** (b2 + C3 + K1): futex round trip goes from 8 to about 4
baton handoffs, plus `cpu.sem`. `getppid` and `fork` are unchanged. The PS5 cap
is **not** addressed. Effort: about 1–2 weeks. b2 carries the nohz risk.

### 2.c No context switch for external syscalls that do not block

**SMP (`CORE_SMP=1`).** An established endpoint takes a CPU token and installs
its host-local `current` while the runqueue keeps its idle carrier as `curr`.
A nonblocking return releases the token without a scheduler pass. First
entry, terminal exit and runqueue work can still use the Linux scheduler;
an outermost detached sleep instead posts and waits on the endpoint's own
counted scheduler semaphore without enqueueing it. It reports the RCU
quiescent state while still detached and before taking `pi_lock` or the
runqueue lock: Tree RCU can wake a kernel thread from the report itself.
The state and pending signal checks share `pi_lock` with the wake: early
wakes cancel the sleep, and committed sleeps are woken (including fatal
signals) after dropping that lock. Only the sleeper can reacquire a token.

Fresh borrowers bypass a token with runnable work, and a releasing holder
does not reserve a busy token for waiting endpoints. Already-reserved
grants can be honored once without preventing the next release from
serving the carrier. This prevents new entry traffic from starving a
woken vfork parent or a runnable kernel thread.

The analysis below describes the unchanged UP path.

Today a non-blocking syscall on the already-current task makes **no** host
switch and no `schedule()` (`threads.c:146`). When `current` is another
released task, it makes one `schedule()` plus a jump: no host block, but
`wake_up_process`, a CFS pick, and **[INFERENCE]** 2 `sigprocmask` from
`setjmp`/`longjmp`. The syscall must run with `current == task` for creds,
files, mm, signals and pid. Running it "without `schedule()`" while another task
is `rq->curr` would break scheduler invariants (`rq->curr`, accounting,
`prev->__state`). So (c) reduces to the following:

1. **One LKL entry per syscall.** A `lkl_ext_user_run(handle, in, out)` performs
   E3–E10 under one get/put: `xstate[0..size]` in, syscall, exit work, flush,
   lifecycle, `xstate` out, signal events. It also drops the O-side binds E1/E2
   and E11–E13 once the owner stops binding for capture and finish (P1.T T2,
   P2.T; `PERFORMANCE_PLAN.md:709-710,1247`).
2. **A same-task fast path.** If `current == task`, there is nothing to switch
   (this exists already). Otherwise, use the jump switch with `_setjmp`/`_longjmp`
   (C1).
3. **Optimistic execution with the normal slow path.** Nothing is special-cased.
   If the syscall blocks (uaccess fault, `GFP_KERNEL` reclaim, a mutex), it goes
   through `schedule()` exactly as today. "Doesn't block" is not knowable in
   advance, and (c) needs no prediction.

| Operation | Baton handoffs | Entries |
|---|---|---|
| `getppid` | 0 (unchanged) | ~13 → 1–2 |
| futex round trip | `cpu.sem` contention 0–~10 → ~0–2; the 8 deterministic ones unchanged | 4 × 13 → 4 × 1–2 |
| `fork` | 0 | ~25–30 → ~5–8 **[INFERENCE]** |

The gain is CPU time and contention, about 13 mutex-protected round trips per
syscall. It does nothing for idle cycles or for cross-task wake handoffs.

**Hazards.**
- Lifecycle actions (exec, exit, fork child) must still be taken atomically with
  the syscall result.
- Projection flush ordering against revocation must stay (R6).
- The fairness pass must still run at the single put.

**Effort.** About 1–2 weeks, mostly supervisor-side. That side is now owned by
PerfSyscallExit (`ext_run_job`) and PerfDispatch (the owner path). The arch side
is one new entry in `entry.c`. It is also a **prerequisite of (a)**: the
executor's per-task fiber body is exactly `lkl_ext_user_run`.

### 2.d Hybrid stepping stone: idle and kthreads as fibers on token carriers (C5)

This is not one of the three requested options. It is recorded because it gives
most of the scheduler win of (a) **without any supervisor change**, and every
line of it is reused by (a). `PERFORMANCE_PLAN.md:1009` already stages P4 as
"kthreads first, gated, then external tasks"; C5 makes that stage independent
of the executor.

**Mechanism.**
- Kthreads and the swapper become fibers (stack + context, no pthread).
  External tasks stay pinned to their host threads, exactly as today.
- The host thread that currently owns the token is the **carrier** of any fiber
  the scheduler picks. That thread may be a driver, the owner, the timer or a
  poll thread.
- Each carrier has a **home**, the continuation it must resume when the fiber
  chain ends:
  - a driver whose task blocked in `__switch_to(A, fiber)` parks on `A.sem`, as
    `threads.c:123` does today;
  - a binder inside `switch_to_host_task` proceeds as its target;
  - an IRQ or put caller returns from `lkl_cpu_put`/`lkl_trigger_irq`.
- `__switch_to(prev, next)`:
  - next is a fiber: swap stacks on this thread, with no semaphore;
  - next is a host task bound to *this* thread: return home;
  - next is a host task on another thread: `sem_up(next)`, then go home.
    This is the only remaining baton handoff.
- `arch_cpu_idle` (now running on the idle fiber): save the idle context,
  release the token (waking one sleeper), and go home. The next binder that finds
  `current == idle`:
  1. calls `wake_up_process(target)`;
  2. resumes the idle fiber on its own thread;
  3. lets `do_idle` run `tick_nohz_idle_exit` and `schedule_idle()` normally;
  4. arrives at its target, "bound to this thread", and returns home.

  Idle bookkeeping always runs to completion in the idle task's own frames.
- The "lock owner" no longer changes on fiber switches (the same carrier owns
  it), so `lkl_cpu_change_owner` (`cpu.c:86-93`) is needed only for host-task
  handoffs. `kill_thread`/`thread_join` (`threads.c:55-64`) become stack frees.

**Expected handoffs.**

| Operation | Today | After C5 |
|---|---|---|
| futex round trip | 8 deterministic | **2** with C3, or 4 without C3 (idle cycles cost 0: the blocking driver runs idle and parks, which it had to do anyway) |
| kthread run | 3 | **0** (it runs on the current carrier) |
| `getppid` / `fork` | 0 | 0 (unchanged) |
| Thread census | — | −(kthreads + 2) host threads |

**Hazards.**
- A kthread can now run on any carrier, including the timer or virtio poll
  thread. Any blocking host call it makes blocks that carrier while it holds the
  token. That is equal to today's global stall, but it can delay the timer's
  next expiry measurement. **[INFERENCE]** This is acceptable once K1 makes
  re-arming non-blocking.
- Carriers have differing host signal masks: the timer thread blocks signals
  (`posix-host.c:536-580`), others may not. Kernel code must not depend on them.
  **[INFERENCE]** It does not today.
- Kthreads inherit 64 KiB stacks. The same audit as (a) applies.
- Nested `lkl_cpu_get` (`count > 1`): fiber switches must assert `count == 1`,
  as `change_owner` does (`cpu.c:89-90`).
- KASAN unpoisoning on each stack swap.
- Effort: **[INFERENCE]** about 2–3 weeks, entirely in `threads.c`, `cpu.c`,
  `syscalls.c`, and `tools/lkl/lib` for the fiber primitive.

---

## 3. Comparison

| | (a) executor + fibers | (b) threads, umtx, no idle hop, C3 | (c) one entry, no needless switch | (d)/C5 fibers on carriers |
|---|---|---|---|---|
| futex RT baton handoffs (8 today, + `cpu.sem`) | 0 | ~4 + `cpu.sem` | 8 + ~0–2 | 2–4 + `cpu.sem` |
| `getppid` entries / host wakes | 1 / 2 | 13 / unchanged | 1–2 / unchanged | 13 / unchanged |
| `fork` new host threads | 0 | 1 | 1 | 1 |
| Timer-thread wakes | 0 (folded into idle wait) | 0 with K1 | unchanged | 0 with K1 |
| PS5 510 cap | solved | not solved | not solved | kthreads removed only |
| Supervisor changes | large (D2, R6, completion replies) | none | moderate (owned by PerfSyscallExit/PerfDispatch) | none |
| Main hazards | stack sizing, CPU-drop sites, completion replies, executor stalls | nohz/`finish_task_switch` pairing (b2); vfork progress (C3) | lifecycle atomicity, revoke ordering | stacks, carrier diversity |
| Effort [INFERENCE] | 6–10 weeks | 1–2 weeks | 1–2 weeks | 2–3 weeks |
| Reused by (a) | — | C3 policy only | yes (fiber body) | yes (fiber switch, stacks, idle-as-state) |

---

## 4. Recommendation and step plan

**Adopt (a) as the end state**, confirming D1. It is the only option that removes
the irreducible cross-task handoff (§1.1 fact 2), collapses the supervisor
transport, and meets the PS5 thread cap. Reach it through the checkpoints
below. Each one lands alone, has a numeric gate, and runs the parity gates
named. C1–C3 are small and independent. C4 and C5 can proceed in parallel
(supervisor side and arch side). C6 is P4.

| Step | Change | Files / owner | Gate (all must pass) |
|---|---|---|---|
| **C0** | Windowed, per-reason handoff counters. Replace the thread-lifetime-only profile with global atomic counters by reason: non-jump switch, jump switch, `cpu.sem` wait/post, fairness pass, exit-to-user resched, idle entry, timer reprogram, `sigprocmask`-bearing `setjmp`. Snapshot them per mediated syscall into the existing per-number attribution. | `tools/lkl/lib/posix-host.c`, `arch/lkl/kernel/{cpu,threads}.c` (extends `0110-switch-profile.patch`); P0.4 counter hooks (`PERFORMANCE_PLAN.md:617-641`) | Reports per-round-trip counts for `futex_process_pingpong`, `futex_thread_pingpong` and `getppid`. Confirms or refutes §1.5's 8 + 0–~10 and §1.4's 0. Native and swapper counts reconcile with the run totals. |
| **C1** | `jmp_buf_set`/`longjmp` use `sigsetjmp(env,0)`/`siglongjmp`. Every jump is same-thread (`threads.c:110-121`, `entry.c:520/506`, `external_tasks.c:3980`), so the saved mask is identical and the restore is a no-op. | `tools/lkl/lib/jmp_buf.c` | `truss -c` over 1k `getppid`: `sigprocmask` per syscall goes to 0. G-parity 48/48; `probe-ext-user-lifecycle`; `probe-ext-user-thread-signals`. |
| **C2** | K1: kqueue `EVFILT_TIMER` timer, with no wake on re-arm (`PERFORMANCE_PLAN.md:698`). | `posix-host.c` timer ops | M-timer ≤ 1.2; timer wakes per futex RT ≈ 0 (C0). |
| **C3** | No waker preemption at exit-to-user for external host tasks. Mask `_TIF_NEED_RESCHED` in the loop; the put's fairness pass hands the CPU over. | `arch/lkl/kernel/ext_user/signal.c:493-523` (LKL patch in the owning lane's range) | C0: −2 baton handoffs per futex RT. vfork x50, `probe-ext-user-vfork-pause-exec`, the PID1 generator stage (K3), G-life, G-abi. |
| **C4** | `lkl_ext_user_run`: one LKL entry per syscall. Owner capture and finish without bind (P1.T T2, P2.T). | `entry.c` (arch); `worker_process*.c` `ext_run_job` (PerfSyscallExit), owner path (PerfDispatch) | M-entry from ~14/3 to ≤ 2/1. `cpu.sem` waits per futex RT ≤ 1 (C0). M-null measured. G-parity, G-life, G-mm. |
| **C5** | Idle and kthreads as fibers on token carriers (§2.d). Delete `idle_host_task`, the swapper thread and the per-kthread pthreads. | `arch/lkl/kernel/{threads,cpu,syscalls}.c`, new `tools/lkl/lib/fiber.c` (P4 range `0160–0169`, `PERFORMANCE_PLAN.md:1001`) | Swapper/idle_host_task counters gone. Idle cycle = 0 baton handoffs. Kthread run = 0. Futex RT ≤ 2 baton handoffs with C3. Stack-paint maximum < 50 % of the fiber size over PID1. Census: −(kthreads + 2) threads. G-parity, G-life, G-mm, the LKL scheduler stress test (`PERFORMANCE_PLAN.md:1058`), G-PID1 ×1. |
| **C6** | Single executor (P4). External tasks become fibers. `kernel_driver`, bind/unbind, `task_key`, `sched_sem` and the timer thread are deleted. IRQ sources and supervisor requests go through MPSC and the doorbell. Completion-based replies. Prerequisite census: every CPU-drop-and-host-wait site (§2.a) and every supervisor LKL caller (R6) converted first. | as `PERFORMANCE_PLAN.md:1001-1031` | `PERFORMANCE_PLAN.md:1043-1054`: M-sw ≤ 2 per blocking mediated syscall; futex ≤ 30 µs per handoff; M-thr ≤ 24 with 1,000 tasks; G-PS5 thread census; G-PID1 ×2. |

### 4.1 C0 result and measured C5 plan update

C0 ran 100-iteration cold and warm fixtures with
`LKL_SWITCH_PROFILE=1 LKL_CALL_ATTRIBUTION=1`. The raw logs, latency samples
and derived values are in `artifacts/perf-sched/c0/`; all eight fixture modes
returned zero and produced 100 samples. The warm per-operation attribution is:

| Operation | non-jump | remote jump | `cpu.sem` wait | handoff proxy | idle entry | timer reprogram / wake / callback | exit resched |
|---|---:|---:|---:|---:|---:|---:|---:|
| `getppid` (100,000 calls) | 0.58 | 0.50 | 0.58 | **1.66** | 0.57 | 1.86 / 0.75 / 0.003 | 0 |
| thread futex RT (306 futex calls / 100 RT) | 52.43 | 49.58 | 55.65 | **157.66** | 51.21 | 162.19 / 62.48 / 0.07 | 0 |
| process futex RT (304 futex calls / 100 RT) | 52.04 | 49.30 | 55.23 | **156.57** | 50.78 | 167.30 / 65.76 / 0.06 | 0.02 |

The handoff proxy is `non_jump_switches + remote_jump_switches +
cpu_sem_waits`; posts independently reconciled with waits in the complete
process totals. These figures **refute** the earlier 8 + 0–~10 estimate as a
measurement of the current mediated path. They also refute zero observed work
around `getppid`. The reason is visible in the data: a call-attribution window
spans the remaining 5–13 serialized LKL entries and overlaps other owner,
driver, timer and kthread windows. Global monotonic deltas therefore attribute
concurrent work to every overlapping call. They are deliberately not relabeled
as exclusive syscall counts. The counters still identify the dominant
components and provide like-for-like before/after gates.

The C5 implementation plan is revised as follows:

1. **Fiberize idle first, separately from kthreads.** Preserve ordinary
   `tick_nohz_idle_exit()` and `finish_task_switch()` pairing as in §2.d. The
   isolated gate is zero host-thread switches to `idle_host_task`, removal of
   its pthread, and a material drop from the measured ~51 attributed idle
   entries and ~52 non-jump switches per futex RT. `arch_cpu_idle` invocations
   are diagnostic, not themselves claimed as handoffs.
2. **Fiberize kthreads second.** Record scheduler picks by task class so the
   residual remote jumps can be split into kthread and external-task work. The
   isolated gate is zero kthread semaphore wakes and removal of every kthread
   pthread, with the external-task continuation path unchanged.
3. **Do not use the old “C3 saves two” arithmetic as C5's baseline.** C0 saw
   only 0–0.02 exit reschedules per futex RT, and locked ABBA timing regressed
   thread futex by 3.72%, so C3 was rejected. C5 starts from retained C0 and
   reports non-jump, remote-jump and `cpu.sem` components independently.
4. **Leave `cpu.sem` reduction to C4/C6.** Its measured ~55 waits per futex RT
   comes from overlapping serialized entries as well as scheduling. C5 passes
   only if it removes idle/kthread handoffs without increasing this component;
   C4 still owns entry collapse and C6 removes the remaining external-task
   handoff.
5. Keep the original safety gates: guarded 64 KiB stacks with PID1 paint below
   50%, KASAN unpoisoning, no fiber switch at nested CPU depth, scheduler and
   lifecycle stress, parity, vfork ×50, and one PID1 run. Add a required
   before/after C0 counter record so an aggregate latency change cannot hide a
   shifted handoff reason.

**Explicitly not doing:**
- b1, the direct umtx handoff. It brings no syscall or latency reduction on
  FreeBSD **[INFERENCE]**, and measured spinning regressed
  (`PROFILE_REPORT.md:463-466`).
- K2's swapper park without fibers. C5 supersedes it with 0 handoffs instead of
  1 and without the nohz pairing hazard.
- Any unconditional removal of the put fairness pass. It is required for
  progress (K3).

**Measured trajectory and next C5 gate.** The original 8 + 0--10 prediction
is superseded by the C0 process-global attribution windows above. C1 and C2
had focused microbenchmark wins and passed 48/48 parity, but C1 regressed
static/dynamic-cold/dynamic-warm exec by 14.49%/14.71%/3.83%; cumulative
C1+C2 remained 8.20%/3.60% slower for dynamic cold/warm exec. Isolated C2
regressed thread futex by 26.77%, and C3 regressed it by 3.72%. None was
retained. C5 must now reduce the measured ~51 idle entries and ~52 non-jump
switches per futex round trip, first by removing the idle pthread handoff and
then by converting runnable kthreads. Each substep is isolated: the counter
gate is a reduction in the targeted reason with no increase in remote jumps
or `cpu.sem` waits, and the latency gate is another locked ABBA run plus the
full safety set in item 5.

### 4.2 C5 idle-fiber implementation result

The isolated idle substep keeps every kthread on its existing pthread. The
swapper instead owns a guarded fiber and suspends to the current token carrier
from `arch_cpu_idle`; the carrier releases the token, and the next binder
resumes the same idle frames through `tick_nohz_idle_exit()` and
`schedule_idle()`. A carrier publishes CPU ownership and wakes a remote host
task only after the outgoing fiber context has been saved. Shutdown likewise
suspends the idle fiber before the carrier frees it, so cleanup never unmaps a
running stack.

The carrier's saved `home` task is also the wakeup authority. In particular,
pthread identity cannot decide whether a selected host task needs its
`sched_sem` posted: an idle `PARK` handler can immediately re-enter the idle
fiber with `home == NULL` and select a task on the same carrier. Skipping that
post leaves the outer `PARK` continuation blocked on its own semaphore while it
still owns the CPU. `lkl_handle_fiber_result()` therefore posts whenever
`selected != fiber_home()`, irrespective of pthread identity.

Locked slot-B ABBA measurements were:

| warm workload | C0 | idle fiber | change |
|---|---:|---:|---:|
| getppid | 36.498 us | 36.065 us | -1.19% |
| thread futex round trip | 211.156 us | 183.055 us | -13.31% |
| process futex round trip | 197.160 us | 167.138 us | -15.23% |
| fork+wait | 10.568 ms | 9.903 ms | -6.29% |
| static exec | 23.255 ms | 21.682 ms | -6.76% |
| dynamic exec, cold cache | 64.843 ms | 64.926 ms | +0.13% |
| dynamic exec, warm cache | 73.887 ms | 60.896 ms | -17.58% |

The handoff proxy moved from 1.659 to 0.00044 for getppid, 157.66 to
12.00 for thread futex, 156.57 to 12.13 for process futex, and 29.75 to
3.97 for fork+wait. Thus the isolated substep meets its mechanism gate and
materially improves both futex modes; the +0.13% cold dynamic-exec result is
noise rather than a measured regression. The maximum painted fiber stack was
5,168 of 65,536 bytes (7.9%).

After rebasing onto integration base `perf-next` `0954530`, which includes the
native thread-slot retirement fix, a new locked A/B/B/A run compared the exact
base and idle-fiber builds with the complete 100-sample-per-mode performance
suite. All four legs passed and retained the canonical rootfs hash:

| workload | `perf-next` | idle fiber | change |
|---|---:|---:|---:|
| getppid, warm | 49.991 us | 22.300 us | -55.39% |
| thread futex round trip, warm | 165.498 us | 58.826 us | -64.46% |
| process futex round trip, warm | 163.396 us | 63.322 us | -61.25% |
| fork+wait, warm | 778.054 us | 461.638 us | -40.67% |
| thread create+join, warm | 824.782 us | 605.822 us | -26.55% |
| static exec, warm | 2.273 ms | 1.404 ms | -38.26% |
| dynamic exec, cold cache | 19.387 ms | 14.086 ms | -27.35% |
| dynamic exec, warm cache | 19.035 ms | 13.118 ms | -31.09% |

Every primary row improves on the corrected integration base. Raw records are
under
`artifacts/perf-sched/perf-next-idle-abba/{base-a,idle-a,idle-b,base-b}.json`.

Native comparison: ~15 µs per round trip.
