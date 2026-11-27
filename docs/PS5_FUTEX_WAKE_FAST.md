# Lease-free private FUTEX_WAKE with no waiter (design, gate proof, status)

Status: implemented (`kernel/kernel/futex/{futex.h,core.c}` overlays, `kernel/arch/lkl/kernel/futex_fast.c`, `external_handles.inc`, `core/vec/vec_fast.c`), host-tested, **not run on the console**.  Opt-in BOOT flag `LKL_BOOT_F_FASTFUTEX` (0x400; `lklctl boot --fastfutex`), default off, independent of FASTCALL / FASTIDENT.

## Measured motivation (m3bint4 loaded-desktop run, 600 s, `ps5: fx` lines)

8.72M futex entries (14.5k/s); `FUTEX_WAKE`: 4.54M of which **2.64M woke nobody** (58% of the wakes, avg 0-1 us of work); `FUTEX_WAIT`: 4.19M of which 3.04M slept (idle waiters) and 1.11M returned `-EAGAIN` (word already changed, no sleep).  100% private futexes.  `row202` (all futex syscalls) average lease wait **87 us**: zero-work calls (woke-nobody wake + `-EAGAIN` wait = 3.75M, 43% of the futex entries) cost about 330 thread-seconds of queueing for ~4 s of work.  This design removes the woke-nobody WAKE half (2.64M entries, 30% of the futex entries, ~12% of all guest entries); the `-EAGAIN` WAIT half was tried and removed (see its section: the word changes during the lease wait, so a read before the queue sees 5 % of them).

## What it answers

`futex(uaddr, op, ...)` with `op` exactly `FUTEX_WAKE_PRIVATE` (0x81) or `FUTEX_WAKE_BITSET_PRIVATE` (0x8a, non-zero bitset in the low 32 bits of the sixth argument), uaddr 4-byte aligned and below `LKL_EXT_USER_TASK_SIZE`, 64-bit (non-i386) task, when the futex hash bucket of `(current mm, uaddr)` has **no waiter**: the result is `0` (nobody woken) and nothing else observable happens in Linux for a private futex with an empty bucket (`futex_wake` -> `get_futex_key` private path does not look at the page; `futex_hb_waiters_pending` false -> returns 0).  Every other case (shared futexes, other ops, `FUTEX_CLOCK_REALTIME`, REQUEUE / WAKE_OP / PI, bitset 0 (`-EINVAL`), a bucket with any waiter, any policy or return work, a pending signal ...) is the ordinary entry's, with registers and user memory untouched.

## The protocol (no gate, no snapshot)

Kernel side (`kernel/kernel/futex/futex.h` overlay, `CONFIG_LKL`): the per-bucket counter `hb->waiters` (which Linux maintains only on SMP) is maintained always: `futex_hb_waiters_inc()` = `atomic_inc` + a **real full barrier** `__atomic_thread_fence(SEQ_CST)` (barrier (A)), `futex_hb_waiters_dec()` = `atomic_dec`.  The writers run under the CPU lease (queue_lock / unqueue), so the counter's updates are serialised; a lease-free reader reads a value that is old or new, never torn (aligned int).  `futex_hash` size is raised from 256 to 16384 buckets (`core.c` overlay) so an unrelated sleeper rarely shares the bucket (a desktop keeps hundreds of threads asleep: with 256 buckets more than half of the buckets would be occupied and the fast path would mostly refuse).

Core side (`vec_fast.c` `fast_futex` -> `lkl_external_task_fast_futex_wake`, the endpoint's own thread, no lease): policy checks (the identity path's quiet predicate before and after, uncharged native user time refuses), `mm = task->mm` (the endpoint's task is in user mode: its mm cannot change or be freed), **full barrier (B)**, `lkl_futex_waiters_zero(mm, uaddr)` = `futex_hash(private key)->waiters == 0`, quiet predicate again, answer 0.

## Gate proof (why no waiter is ever missed)

Waiter (under the lease, `futex_wait_setup`): `cnt = 1 (inc)`; barrier (A); `r = *uaddr` (user read); it sleeps iff `r` equals the expected old value.  Waker (fast path): the user store `*uaddr = new` (before the syscall); barrier (B); `c = cnt`.  This is the SMP ordering rule of `futex.h` with the host threads as the CPUs (Dekker): under x86-TSO the only reordering is store -> later load, and both sides have a full barrier between their store and their load, so **either the waiter's read sees the waker's store (it does not sleep) or the waker's read sees the waiter's increment (it refuses and the ordinary entry wakes under the lease, which also orders it after the waiter's lease hold)**.  A waiter that queues after the waker's counter read and sleeps would have to have read the old word after the waker's store was globally visible, which barrier (B) rules out.  The decrement (a woken or timed-out waiter leaving) can only make the reader see a stale non-zero (refusal: safe).

* **Model-checked** (`tests/futex_wake_tso_model.py`): exhaustive exploration of every interleaving of the program steps and the store-buffer drains of the two threads under TSO: 0 lost-wakeup outcomes with both barriers; each broken variant (no waker barrier, no waiter barrier, none, counter read before the store, word read before the increment) is caught (>= 1 outcome).  `tests/futex_wake_stress_host.py` additionally runs 1M rounds on the real CPU (0 violations required).
* **Not modelled / argued**: the waiter's *dequeue after a wake or timeout* (only makes the counter fall: a refusal, never a false hit); several waiters on one bucket (the counter counts them all; any non-zero refuses); a futex word in a page that is not mapped (Linux's private path does not touch it either: both return 0 for a wake with no waiter); kernel threads (no mm: refused); `exec` / `exit` of the caller (the task is not quiet: refused; exec runs in the task's own syscall).

## Where the private key's mm comes from (no snapshot: it cannot be stale)

The mm is **not** taken from a per-task snapshot: `lkl_external_task_fast_futex_wake` reads `READ_ONCE(handle->task->mm)` at the moment of the attempt, on the endpoint thread of the task that makes the call, which is exactly the field the ordinary path uses (`get_futex_key`: `key->private.mm = current->mm`).  Nothing can lag:

* **exec** (including the core's in-place exec): `exec_mmap()` replaces `task->mm` inside the task's own execve syscall, under the lease, before the syscall returns to user mode.  The attempt runs only when the task is *in user mode* (`kt->in_entry == 0`, checked before and after by `fast_quiet`), i.e. after any earlier exec completed; the next wake reads the new mm.  An exec by *another* thread of the process first kills this thread (`de_thread` -> SIGKILL, `PF_EXITING`/pending signal): not quiet, refused.
* **clone(CLONE_VM)** (threads, and vfork children until their exec): the new task's `task->mm` is the *same* `mm_struct *` as its parent's, so threads of a process and a vfork child before exec hash into the same bucket as the slow path would (the key compares the pointer).  A vfork child that execs gets a new `task->mm` through `exec_mmap` in its own syscall (as above).  fork without CLONE_VM gets a new mm at `copy_process`, before the child's first user instruction.
* **mm switch / kernel threads**: user endpoint tasks never use `kthread_use_mm`; a task without an mm (kernel thread) is refused (`mm == NULL` -> policy).
* **Lifetime of the pointer**: the mm cannot be freed while this task is in user mode (it holds the reference); the read needs no lock.  A reused address of a freed mm cannot match a stale waiter: all waiters of a dead mm left the hash when their tasks exited.

If a future change ever published the mm through a snapshot, the rule would be: refuse until the snapshot's generation equals the gate's (the identity path's STALE rule); none is needed here.

## The -EAGAIN WAIT half was built, measured and REMOVED

Built as m3bint8: the core read the futex word of a private `FUTEX_WAIT` itself (plain `copyin` on the task's own thread) and answered -EAGAIN when it differed, without the lease; host-tested (0 mutant survivors) and the Drepper-mutex model (2 and 3 threads, spurious -EAGAIN allowed) showed it could not lose a wakeup.  Console result (m3bint8, 600 s, `g24-m3bint8-nullfs-compositor.log:9320-9335`): WAIT attempts 2,071,592, hits 114,954 (5.5 %), word still equal at the fast read 1,907,158, read faults 0; the ordinary kernel WAIT still returned -EAGAIN 1,083,855 times.  The word is changed by the other thread during the ~90 us lease wait that follows the fast read, so the -EAGAINs of the m3bint6 profile (1.27M) are decided AFTER the lease queue, not before it: a read before the queue cannot see them, and reading after it is the ordinary path.  Lease waits per entry were unchanged (row202 avg_lease_wait 90 us vs 88/89 us).  Removed (verdict Main, 2026-11-21): `fast_futex_wait`, the `lkl_external_task_fast_futex_admit` kernel entry, its counters, ring line, tests, mutants and the model.  Only the WAKE half remains.

## Lifetime and teardown

The attempt is inside the same `inflight` / `lkl_vec_fast_quiesce` protocol as the time and identity tables (alive flag re-read after `inflight++`, kernel structures not touched after `inflight--`, the quiesce waits sleeping, never spinning), and runs in a `lkl_host_entry_run` frame (a core fault becomes DEAD, not a panic).  The Linux-side knob `lkl_external_futex_fast_enable` is switched on before the table is admitted and off after the drain.

## Evidence

Host tests: `tests/core_vec_fast_glue_host.c` (the table's gates, op filter incl. every other op and syscall number, counters, quiesce; mutation-checked by `tests/core_vec_fast_glue_mutation.py`), the TSO model and the stress above.  Console: `ps5: fastfx attempts= hits= bitset_hits= refused= nonempty= policy= acct= args=` (cumulative) and `ps5: fx wake ... w0=` / `row202 avg_lease_wait_us` (before/after).  Expected: `hits` ~ the woke-nobody wakes (minus nonempty), the lease acquisition rate falls by the hit count, `row202` average lease wait falls.

## Open risks

* The overlay copies of `futex.h` and `core.c` follow the pinned upstream LKL commit (`sources.lock.json`); a kernel pin bump must re-copy them (two small hunks, both under `CONFIG_LKL`).
* The counter is now incremented/decremented for every futex wait/requeue/PI queueing (a few extra instructions and one real barrier per wait).
* `-EAGAIN` WAIT (1.11M/10 min) is not covered, and cannot be by a read before the lease queue (measured, see above).
