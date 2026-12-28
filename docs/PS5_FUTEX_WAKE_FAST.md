# Lease-free private FUTEX_WAKE with no waiter (design, gate proof, status)

Enabled by default on supported SMP blobs. Use `lklctl boot --no-fastfutex` to disable it, or `--fastfutex` to opt in on UP. The table is independent of FASTCALL and FASTIDENT. Kernels without futexes or an MMU, with futex fault injection, or with unqualified instrumentation leave the table disabled and reject explicit requests to enable it.

## Measured motivation (m3bint4 loaded-desktop run, 600 s, `ps5: fx` lines)

8.72M futex entries (14.5k/s); `FUTEX_WAKE`: 4.54M of which **2.64M woke nobody** (58% of the wakes, avg 0-1 us of work); `FUTEX_WAIT`: 4.19M of which 3.04M slept (idle waiters) and 1.11M returned `-EAGAIN` (word already changed, no sleep).  100% private futexes.  `row202` (all futex syscalls) average lease wait **87 us**: zero-work calls (woke-nobody wake + `-EAGAIN` wait = 3.75M, 43% of the futex entries) cost about 330 thread-seconds of queueing for ~4 s of work.  This design removes the woke-nobody WAKE half (2.64M entries, 30% of the futex entries, ~12% of all guest entries); the `-EAGAIN` WAIT half was tried and removed (see its section: the word changes during the lease wait, so a read before the queue sees 5 % of them).

## What it answers

Legacy x86-64 `futex` and i386 `int80` `futex` can answer exactly `FUTEX_WAKE_PRIVATE` (0x81) and `FUTEX_WAKE_BITSET_PRIVATE` (0x8a, nonzero low 32 bits of arg 6). Plain wake ignores arg 6; neither operation filters on the wake count. The aligned four-byte range must pass the ordinary guest address-limit check for the process's image, not the syscall ABI. No mapping, word load or user copy is required. An empty bucket returns 0; all other cases use ordinary Linux entry, including collisions, shared keys, PI, invalid arguments, and pending policy work.

## The protocol (no gate, no snapshot)

SMP uses Linux's atomic `futex_hb_waiters_inc()` and barrier (A), and `futex_hb_waiters_pending()` and barrier (B). UP retains the serialized writer count and explicit hardware fences: Linux's usual UP probe always reports pending, and its `smp_mb()` is only a compiler barrier. The probe shares Linux's private-key constructor and uses the actual, once-allocated Linux hash table (normally 16384 buckets).

The native endpoint must own its Linux handle: the probe compares it with native TLS before dereferencing it. Native and Linux quiet/accounting gates bracket the probe; if native ticks are available but no baseline has been taken, ordinary entry must establish it first. SMP also refuses when staged accounting needs flushing or Linux CPU timers are armed. A hit takes no token. HALT/DEAD/RESET close and drain fast admission; endpoint retirement prevents a caller from crossing a boot generation.

## Gate proof (why no waiter is ever missed)

In `futex_wait_setup`, the waiter increments the bucket count, executes barrier (A), and only then reads the futex word under the bucket lock. The waker's native store precedes barrier (B) and the count read. If a waiter keeps its reservation, both parties cannot see old values: either the waiter sees the new word and doesn't sleep, or the native probe sees a nonempty bucket and Linux takes the same bucket lock as usual. This applies to a distinct, non-reverted release store. Without a word change, a wake may legally observe zero before a future enqueue. Retiring a reservation removes only its own contribution; Linux's requeue path reserves the destination before locking and keeps transferred queues counted.

* `tests/futex_wake_tso_model.py` explores the store-buffered protocol, including both missing fences and both reversed steps. The abstract counter update is relaxed; on x86 a locked RMW may mask deletion of (A) in hardware.
* `tests/futex_wake_lkmm.py <pinned-linux>/tools/memory-model` checks the same six cases using Linux atomics and `smp_mb__after_atomic()`/`smp_mb()` under `herd7`.
* `tests/futex_wake_queue_model.py` checks multiple waiters, collisions, waitv, fault/cancel/timeout cleanup, and requeue (including PI and shared-to-private); count and key mutants must produce counterexamples.

## Where the private key's mm comes from (no snapshot: it cannot be stale)

The mm is **not** taken from a per-task snapshot: `lkl_external_task_fast_futex_wake` reads `READ_ONCE(handle->task->mm)` at the moment of the attempt, on the endpoint thread of the task that makes the call, which is exactly the field the ordinary path uses (`get_futex_key`: `key->private.mm = current->mm`).  Nothing can lag:

* **exec** (including the core's in-place exec): `exec_mmap()` replaces `task->mm` inside the task's own execve syscall, under the lease, before the syscall returns to user mode.  The attempt runs only when the task is *in user mode* (`kt->in_entry == 0`, checked before and after by `fast_quiet`), i.e. after any earlier exec completed; the next wake reads the new mm.  An exec by *another* thread of the process first kills this thread (`de_thread` -> SIGKILL, `PF_EXITING`/pending signal): not quiet, refused.
* **clone(CLONE_VM)** (threads, and vfork children until their exec): the new task's `task->mm` is the *same* `mm_struct *` as its parent's, so threads of a process and a vfork child before exec hash into the same bucket as the slow path would (the key compares the pointer).  A vfork child that execs gets a new `task->mm` through `exec_mmap` in its own syscall (as above).  fork without CLONE_VM gets a new mm at `copy_process`, before the child's first user instruction.
* **mm switch / kernel threads**: user endpoint tasks never use `kthread_use_mm`; a task without an mm (kernel thread) is refused (`mm == NULL` -> policy).
* **Lifetime of the pointer**: the bound owner holds the live task and its current mm across the read. A foreign, colliding or stale entry still contributes to the count and forces a refusal; the probe does not rely on who owns the waiters.

If a future change ever published the mm through a snapshot, the rule would be: refuse until the snapshot's generation equals the gate's (the identity path's STALE rule); none is needed here.

## Qualification fixtures

`tests/futex_fast_kernel_host.py` runs the extracted kernel guard and bucket-probe logic against owned/unowned endpoint, image, mm, policy, and accounting timelines. `tests/core_vec_fast_glue_host.py` checks ABI decoding, unchanged fallback registers and frame/drain behavior; `tests/core_entry_host.py --smp` covers boot validation, a fresh tick baseline and flag reset.

On a real SMP LKL VM, build `tests/futex_fast_smp_guest.c` with `cc -O2 -static -pthread` and run the same binary on the same sealed core with `--fastfutex` off and on. The default run checks the guest errno, queued sleepers, CPU migration, robust/clear-TID exit, ptrace rewrite, seccomp TSYNC, signals/timers, and private mm identity across fork/vfork/exec. A separate `trace` run emits 2048 empty wakes with a known TID for BOOT `--trace` and token snapshots. With tracing off, `bench WORKERS KIND` reports p50/p95/p99 cycles for isolated and fan-in x64 hot buckets (`0`), cold buckets (`1`), queued disjoint-mask declines (`2`), and `int80` hot buckets (`3`).

On the eight-CPU FreeBSD 14 qualification VM, the ordered LKMM test had zero lost-wake witnesses; all five ordering mutants had one. The hardware stress found zero in 50,000 rounds, and the linked blob emitted a locked waiter increment and a hardware store/load fence before the empty-bucket read. The real-VM correctness cases passed with both flag settings; migrating wakers completed 2,048 rounds and changed native TSC_AUX 31 times on each run. The dedicated empty-wake trace marked 2,047 of 2,048 calls FAST with the flag on, versus 0 with it off. The FAST branch and its reachable helpers contain no token acquisition; the lease snapshots include concurrent system threads and are not per-call counters.

### Quiet SMP latency (flag off → on)

Same sealed blob (`eea17a9f6251…`) and guest program; median of three runs of 4,096 samples per worker, TSC cycles at 3.793 GHz. One SMP8 VM, host CPU PSI `some avg10` at most 0.08 in the five-second preflight and 0.02 at the end.

| Workload | Workers | p50 | p95 | p99 |
|---|---:|---:|---:|---:|
| Hot x64, empty | 1 | 3914 → 1482 | 4864 → 1900 | 5852 → 1900 |
| Hot x64, empty | 2 | 4636 → 1672 | 10184 → 2508 | 21774 → 2698 |
| Hot x64, empty | 4 | 6878 → 2052 | 17062 → 2736 | 30210 → 3192 |
| Hot x64, empty | 8 | 10754 → 2508 | 35302 → 3572 | 117648 → 4066 |
| Cold x64, empty | 1 | 4256 → 1862 | 5244 → 2698 | 6232 → 3800 |
| Cold x64, empty | 8 | 10906 → 2546 | 38380 → 3838 | 147250 → 4446 |
| Queued, disjoint bitset | 1 | 3952 → 4104 | 4902 → 4522 | 5168 → 6384 |
| Queued, disjoint bitset | 8 | 10868 → 12008 | 35492 → 38000 | 133684 → 117686 |
| Hot int80, empty | 1 | 4028 → 2014 | 5054 → 2090 | 5206 → 2242 |
| Hot int80, empty | 8 | 10868 → 2584 | 37278 → 3800 | 148390 → 4294 |

Declines pay the failed probe before ordinary entry, and their measured tails were mixed. This VM result is not a console or game benchmark.

## The -EAGAIN WAIT half was built, measured and REMOVED

Built as m3bint8: the core read the futex word of a private `FUTEX_WAIT` itself (plain `copyin` on the task's own thread) and answered -EAGAIN when it differed, without the lease; host-tested (0 mutant survivors) and the Drepper-mutex model (2 and 3 threads, spurious -EAGAIN allowed) showed it could not lose a wakeup.  Console result (m3bint8, 600 s, `g24-m3bint8-nullfs-compositor.log:9320-9335`): WAIT attempts 2,071,592, hits 114,954 (5.5 %), word still equal at the fast read 1,907,158, read faults 0; the ordinary kernel WAIT still returned -EAGAIN 1,083,855 times.  The word is changed by the other thread during the ~90 us lease wait that follows the fast read, so the -EAGAINs of the m3bint6 profile (1.27M) are decided AFTER the lease queue, not before it: a read before the queue cannot see them, and reading after it is the ordinary path.  Lease waits per entry were unchanged (row202 avg_lease_wait 90 us vs 88/89 us).  Removed (verdict Main, 2026-11-21): `fast_futex_wait`, the `lkl_external_task_fast_futex_admit` kernel entry, its counters, ring line, tests, mutants and the model.  Only the WAKE half remains.

### Rebuilt (pf118) because the premise of the removal no longer holds -- UNPROVEN on the console

The removal rested on a ~90 us lease queue after the fast read.  The pf117 console log (BL4 gameplay, 256 M lease gets, 1,780 s) shows `lease: ... waits=2563`: the lease is essentially never waited for, so the window between the fast read (entry) and the ordinary kernel's read (inside the hold, about `acq + bind + import + prebody` = 2.3 us later, `ps5: sysprof`) is two orders of magnitude shorter than in m3bint8.  The same log has `fx wait n=52.4 M ... eagain=36.7 M` (70 % of the waits return -EAGAIN, avg 2 us) and `Background Work` threads alone make 51.5 M futex calls, 29 M of them -EAGAIN: 61 % of all syscall entries are futexes and every one of these entries pays the ~8.7 k cycles of transport (`ps5: sysprof`).

What is built: `fast_futex_wait` (core/vec/vec_fast.c) answers `FUTEX_WAIT_PRIVATE` (0x80) and `FUTEX_WAIT_BITSET_PRIVATE` (0x89, bitset != 0), since the bounded spin below also the shared ones and those with a valid timeout, when the aligned word differs from the low 32 bits of the expected value: result -EAGAIN (i386: `eax = 0xfffffff5`).  Admission is `lkl_external_task_fast_futex_wait` (external_handles.inc), the same leaf as the wake (`lkl_fast_futex_leaf`: knob, bound owner, native/Linux quiet, no uncharged native time, aligned and inside the address limit, a task with an mm) without the bucket probe; the word is then read with the task's own `copyin` outside the frame; equal words, unreadable words (the ordinary entry answers `-EFAULT` / maps the page), CLOCK_REALTIME and every refusal go the ordinary way.  A kick, signal or due native time that arrives while the word is read refuses.  Same enable: `--no-fastfutex` turns both off.

Why it cannot lose a wakeup: the answer is the value of the word at one instant (the `copyin`), exactly the comparison `futex_wait_setup()` makes after queueing; nothing is queued and nothing sleeps, so a later wake finds no waiter, and the caller is told the word changed (the Drepper-mutex model of the m3bint8 build applies unchanged: -EAGAIN is always allowed).

Counters: `ps5: fastfx wait attempts= hits= equal= fault= refused=` (cumulative).  The decision rule, to avoid repeating m3bint8: the build is justified when `hits` is a large share of the `fx wait eagain` count of the same window (the log has both); if `equal` dominates (the word changed only after the entry) it is removed again.  Tests: `tests/core_vec_fast_glue_host.c` (`test_futex_wait`, 8,678 checks, plain / ASAN / TSAN), `tests/core_vec_fast_glue_mutation.py` (21 new mutants, 0 survivors), `tests/futex_fast_kernel_host.c` (the wait gate), `tests/core_entry_host.py` (plain and `--smp`).  Not run: the real SMP LKL VM guest case (`tests/futex_fast_smp_guest.c` has no wait case against the fast path) and the console.

### The bounded spin before a sleep

A lock that is held for about a microsecond used to cost each waiter a host sleep and its wake (0.33 to 0.5 ms in Borderlands 4, 13 to 19 % of the time of its render workers). `fast_futex_spin` (core/vec/vec_fast.c) polls the word for at most 20 us before the ordinary entry puts the caller to sleep. A word that changes is answered `-EAGAIN`, by the same argument as above, so no wakeup is lost.

* **Which calls:** `FUTEX_WAIT` and `FUTEX_WAIT_BITSET`, private and shared, without a timeout or with a valid one (a relative timeout shorter than the spin does not spin; an invalid one is Linux's to refuse). `FUTEX_LOCK_PI` / `LOCK_PI2` spin while nobody sleeps on the lock, then Linux takes it. Not `FUTEX_CLOCK_REALTIME` waits (glibc's condition variables) and `futex_waitv` (Wine's events): those are long waits.
* **Only for a holder that runs:** a PI word names its holder, and so does a glibc mutex (third word). `vec_tid_running` looks its host thread up by tid; asleep or in line for a CPU ends the spin at once. For other locks the PS5 policy (`LKL_PRI_ROLE_QUEUED`) says whether a thread of priority 680 to 767 is in line for this CPU: it may be the holder, so the spin ends after four polls. With nobody in line every holder that can run does.
* **Starvation:** the spinner holds no CPU token, no lock and no lent priority, so a holder at 680 to 740 is never behind it for longer than the 20 us.
* **Long waits:** a word that outlasts the spin, or whose spin a thread in line ended, is not spun on for the next 1, 3, 7 ... 63 waits, until a spin succeeds. Without the second case every wait of a game that keeps all CPUs busy would pay for the four polls.
* **One difference from Linux:** a shared wait on a private read-only page whose word differs is `-EAGAIN` here, `-EFAULT` there.

`fastfx wait` counts a spin that succeeds as a hit. `scripts/core-lock-bench.py` measures it in the VM. On the console: UNPROVEN.

## Lease-free sched_yield (pf118) -- UNPROVEN on the console

Motivation (LoadTime, pf117 BL4): Mesa's `vn_relax` issues up to 255 `sched_yield` per ring wait; the guest does ~300 k syscalls/s at 5.6 us each (transport 8.7-10.3 k cycles per call).  A yield with nothing else runnable is a no-op, so the lease (get, bind, import, body, export, unbind, release) is pure cost.

Semantics kept exactly: `do_sched_yield()` on a lone task changes nothing (`yield_task_fair` returns when `nr_running == 1`, `requeue_task_rt` with an empty queue, `schedule()` picks the same task) and the call returns 0.  The kernel gate `lkl_external_task_fast_yield` (SMP only; UP and any other build refuse) admits when: the futex knob is on; the caller is the bound owner of a live handle with no mapping transaction; the task is quiet (no signal / ptrace / seccomp / audit / task work / lifecycle / stopped; the same predicate as the futex gates); no uncharged native time (`lkl_fast_futex_accounting_due`); the policy is not `SCHED_DEADLINE` (`yield_task_dl` sleeps to the next period even when alone); and a lease get would take a free CPU slot whose runqueue holds nothing but the idle carrier (`lkl_cpu_slot_free_quiet`, the first test of `lkl_cpu_try_fast_slot`, read lock-free): the entry this replaces would bind there as the only runnable task.  Quiet and accounting are re-read after the probe.  Otherwise (`BUSY`: no free quiet slot, i.e. every token held or kernel contexts runnable) the ordinary entry runs and yields to what is runnable.  `core/vec/vec_fast.c fast_yield` then sets `rax = 0` (64-bit syscall 24 and i386 158 via int80) after the same native re-check as the futex wait; it shares the futex table's alive flag and knob (`--no-fastfutex` turns both off, no new BOOT flag).

On the PS5 the answer is then followed by the host's half of a yield: a thread of an equal or better priority queued for the CPU gets it (`docs/PS5_UNLEND_CHEAP.md`, "The guest's `sched_yield`").

Behaviour change to expect: a `vn_relax` spin that used to cost ~5.6 us per yield now costs the guest-entry fast path (~hundreds of cycles), so the spin loop finishes sooner in wall time and burns the same number of iterations faster; the lease is no longer taken by spinners, which also removes their lend/unlend (`ps5: pri ceiling`).

Counters: `ps5: fastfx yield attempts= hits= busy= refused=` (cumulative).  Decision rule: `hits` should be most of the `sched_yield` (nr 24) call count in `ps5: sysprof call nr=24`; a large `busy` share means the token pool is saturated and the gate needs the next step (answering 0 even when all tokens are held, which needs a design argument about token waits).

Tests (kvmhost only): `tests/core_vec_fast_glue_host.c` `test_sched_yield` (plain / ASAN / TSAN: 8,809 checks), `tests/core_vec_fast_glue_mutation.py` (20 new mutants, 0 survivors in the 124+20 set), `tests/futex_fast_kernel_host.c` (the real gate text: all five flag variants), `tests/core_entry_host.py` (plain, `--smp`), `tests/ps5_prof_host.py`, `core/proc/test/run.sh`.  The kernel objects (`external_tasks.o`, `cpu.o`, UP and SMP) were only compile-checked against a cached kernel tree; no VM or console run.

## Lifetime and teardown

The attempt is inside the same `inflight` / `lkl_vec_fast_quiesce` protocol as the time and identity tables (alive flag re-read after `inflight++`, kernel structures not touched after `inflight--`, the quiesce waits sleeping, never spinning), and runs in a `lkl_host_entry_run` frame (a core fault becomes DEAD, not a panic).  The Linux-side knob `lkl_external_futex_fast_enable` is switched on before the table is admitted and off after the drain.

## Evidence

Host tests: `tests/core_vec_fast_glue_host.c` (the table's gates, op filter incl. every other op and syscall number, counters, quiesce; mutation-checked by `tests/core_vec_fast_glue_mutation.py`), the TSO model and the stress above.  Console: `ps5: fastfx attempts= hits= bitset_hits= refused= nonempty= policy= acct= args=` (cumulative) and `ps5: fx wake ... w0=` / `row202 avg_lease_wait_us` (before/after).  Expected: `hits` ~ the woke-nobody wakes (minus nonempty), the lease acquisition rate falls by the hit count, `row202` average lease wait falls.

`errno-matrix` in `tests/futex_fast_smp_guest.c` compares every futex command and both flag bits for x86-64, compat time32 and compat time64, plus timed waits, PI, requeue and wake-op errors; `waitv-robust` covers futex_waitv and robust-list errors. On the bcb773e535 eight-CPU VM, both fast-default and `--no-fastfutex` returned the native Linux 7.0.14 digest `89db65933038d4ff` and passed the robust-list cases. The native syscall boundary logs at most 16 `core: futex unexpected` lines for the glibc condvar opcode 0x189, including the Linux result, native action, final errno, operation and flags; a mismatched Linux result versus final errno distinguishes a front-door failure from a kernel syscall result.

The `ptrace-xstate` guest case stops a tracee at entry to an untimed real-time `FUTEX_WAIT_BITSET`, requests its `NT_X86_XSTATE` regset, resumes it and wakes it. On native Linux the regset is accessible; on PS5 the self-only native FPU backend correctly rejects remote access with `-ESRCH`. That error must go back to the ptracer only: latching it into the stopped tracee's `thread.xstate_error` changes the tracee's unrelated futex result to `-ESRCH`, which glibc treats as impossible. Only errors from the current active external-user task's own FPU continuation are latched.

Before the fix, a direct PS5 v0.1.49 `PTRACE_SYSCALL` reproducer stopped the tracee at that futex entry, observed `PTRACE_GETREGSET/NT_X86_XSTATE` fail with `ESRCH`, and then observed the resumed futex itself return `ESRCH` instead of sleeping until woken. The reproducer did not involve the futex fast path; the leak was in external-user ptrace state handling.

The focused `bcb773e535` eight-CPU VM image with only the xstate error-scope fix passed `ptrace-xstate`, `errno-matrix` (digest `89db65933038d4ff`) and `waitv-robust`; the same C binary passed all three cases on native Linux. Both native Linux and the VM permit the remote regset request. On the patched PS5 v0.1.51, the same `ptrace-xstate` binary observed the PS5-specific `PTRACE_GETREGSET` error `ESRCH` (3) while the tracee's futex returned successfully after a wake (0). Steam was already running when checked: its main process and web helper remained alive beyond two minutes, with nine helpers running; the current manager capture contained no `futex unexpected` entries.

The `restart-nohandler` guest case tests an untimed private `FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME` waiter across both `SIGSTOP`/`SIGCONT` and `PTRACE_ATTACH`/`PTRACE_DETACH`, for x86-64 and compat int80 time32. A same-process helper must wake the original waiter normally; unexpected errno, wrong syscall restart or a stuck waiter fails the case. The same static C binary passed all four cases on native Linux, the focused `bcb773e535` eight-CPU VM, and PS5 v0.1.51. The game thread's transition from a futex wait to a separate `pause()` call was not reproduced; its reason remains unknown because the user killed the game before its stack or signal state was captured, and the manager log has a gap spanning the freeze.

## Open risks

* The overlay copies of `futex.h` and `core.c` follow the pinned upstream LKL commit (`sources.lock.json`); a kernel pin bump must re-copy them (two small hunks, both under `CONFIG_LKL`).
* The counter is now incremented/decremented for every futex wait/requeue/PI queueing (a few extra instructions and one real barrier per wait).
* `-EAGAIN` WAIT (1.11M/10 min) is not covered, and cannot be by a read before the lease queue (measured, see above).
