# PS5 BOOT affinity: Game cores or all logical CPUs

`PS5WL_CPUS=game` (default) selects 13 Game CPUs; `PS5WL_CPUS=all` selects
16 logical CPUs and does not narrow native affinity. The core derives
the guest CPU count from the selection, not from a native cpuset.

## 1. Which CPUs are the Game cores (authority)

The kernel image's own resource table (`~/lkl-ps5-launch/docs/PS5_CPU_RESEARCH.md` section 2, kernel_1060.bin, "high confidence" static identification; same text in `docs/PS5_SCHEDULER_RE.md` section 5 for the cpuset layout):

| category | CPU_SET (user numbering) | internal (kernel cpuset) numbering |
|---|---|---|
| BIG_APP, MINI_APP, NATIVE_GAME | `0x1fff` = user CPUs 0..12 | `0xfff8` = internal CPUs 3..15 |
| SYSTEM (what an elfldr payload gets) | `0xea00` = user CPUs 9, 11, 13, 14, 15 | `0x0057` = internal CPUs 0, 1, 2, 4, 6 |

- **Game cores** = user CPUs 0..12 (13 logical CPUs; titles report `sceKernelGetAvailableCpumask() = 0x1fff`).
- **System-only cores** = user CPUs 13, 14, 15 = internal 0, 1, 2 (`0xe000` / `0x0007`).
- User CPUs 9 and 11 (internal 6 and 4) are in both the Game and the SYSTEM set.
- The user-to-internal map is `internal = 15 - user` (ps5/KNOWN_FACTS.md 28; `~/ps5_module_loader/util.c` `pin_to_core`: the raw syscall mask bit is `15 - cpu`). The kernel cpuset objects, and so `cpuset_setthread` (raw 0x847710, docs/ps5_p3/cpu_affinity.md), use the INTERNAL numbering: the one constant in `core/include/lkl_target.h` is the USER mask (`LKL_TARGET_GAME_CORES_USER_MASK 0x1fff`), the kernel mask is derived (`LKL_TARGET_GAME_CORES_MASK`, 0xfff8).
- Not established: SMT sibling pairs (the usual `(0,1) (2,3) .. (14,15)` user numbering is from public homebrew measurements, PS5LM, not from the image) [INFERENCE]; which CPUs the `lkl` kproc's threads have today (the kproc constructor `0x92ae20` hands them a global mask the image does not show; docs/PS5_SCHEDULER_RE.md open item 1). The test's counters measure it (`cur`, `or`, `and`).
- **A cpuset that accepts a CPU does not make the thread runnable there** (KNOWN_FACTS 30): Sony's CPU-mode admission predicate (`0x712ee0`) is a second filter. In the captured normal mode a **class 0** thread (special flag clear, override sum <= 0) is refused internal CPUs 4 and 6, class 2 is admitted everywhere, bits 0x30 pass, class 0x40 runs nowhere (docs/PS5_CPU_RESEARCH.md section 6). The policy models this gate (section 3).

## 2. What is restricted

- **LKL kthreads** apply the Game policy on their own native thread via `lkl_host_cpu_hook` before their body. PREPARE starts `lkl-irq` before BOOT chooses the policy; in Game mode it applies the same hook on its own thread at BOOT, before any Linux or device kthreads start.
- **Every native endpoint process / thread** is created from a restricted creator (fork1 from the `lkl-spawn` kthread; a clone thread from the creating thread) and `sched_fork_thread` (0x6d0140) gives the child the creator's cpuset (docs/PS5_SCHEDULER_RE.md section 5). The proc layer calls the hook after the scheduler was told, before the thread can run; the policy READS the child's set, counts it (`inside` / `outside`) and gives a thread that holds exactly the Game set a title's CPU-mode class (below): **no kernel call is made on a thread that is not running** (the reconsideration of an INACTIVE target is unproven). `outside > 0` on the fork1 / thread lines would mean the inheritance did not hold; a follow-up would then apply the mask explicitly.
- **Guest threads run on all 13 Game CPUs**: class 2 at `td+0x384`, the value Sony's exec hook writes for every thread of a title (10.60 `0x714f01`, 13.60 `0x6f9ef3`), so the admission predicate treats them as a title's threads on internal CPUs 4 and 6. A thread on any other set, and every thread under `PS5WL_CPUS=all`, keeps class 0: a native SIGKILL writes `0xfff8` into a class 2 thread's cpuset object in place, and the object is shared. How the PS5's own threads get the pair: docs/PS5_SCHEDULER_RE.md section 2.
- Nothing else: no call names another process or thread (the tid is the caller's own), the loader, compositor and gpud are untouched.

## 3. The request and the fail-soft rules (`core/target/ps5/ps5_cpu.inc`, included by `ps5_pri.c`)

`request = current & game` where `current` is read from the thread's own td (`td+0x60 -> mask`; the saved set at `td+0x608` while `sched_bind` has it bound). The thread therefore only ever asks for a SUBSET of what it has (the kernel refuses bits outside the parent cpuset with EAGAIN). Then, in order: no readable set -> `nomask`; already inside the Game cores -> `inside` (nothing asked); a CPU-mode class the gate model does not cover (0x40, ...) -> `class` (never narrowed blind); fewer than `LKL_TARGET_GAME_CORES_MIN` (2) CPUs left that the gate model admits (`request & eligible`) -> `toofew` (and `gate` when the cpuset alone would have taken it); otherwise ONE call: `0` -> `applied`, else `refused` + the errno. **A refusal keeps the old set, is never retried, and the thread runs on.** With the knob off nothing is bound, counted or printed.

The 16-CPU floor uses a local bit count: `__builtin_popcountll` lowered to libgcc's unresolved `__popcountdi2` in the freestanding core without `-mpopcnt`. `ps5/release/build-core.sh` uses `core.env`'s PS5 flags without `-mpopcnt`; the local count works with that release path and leaves FreeBSD core flags unchanged.

## 4. Counters (memory only; the 15 s dump and the exit dump print them; never from a fork / mm / thread-creation path)

```
ps5: cpu-game bind text=.. setthread=.. game_mask=fff8 user_mask=1fff min=2 (no text read)     (once, at bind)
ps5: stats: cpu-game state=game mask=fff8 user=1fff min=2
ps5: stats: cpu-game <class> seen= inside= applied= refused= toofew= gate= class= nomask= outside= errno= req= cur= or= and=
```
Classes: `kthread-irq` (the anchor), `kthread-task`, `fork1` (endpoint main threads), `thread` (endpoint clone threads); `req` = the last mask asked for, `cur` = the last set read, `or` / `and` = the union / intersection of every set read (what the kproc really hands its threads), `errno` = the last refused call's errno.

## 5. Tests (host)

`tests/ps5_cpu_host.py` (Game/all, the guest threads' class, policy mutants), `tests/core_cpu_hook_mutation.py` (three call sites and seven mutants), `tests/core_host_ops_host.c test_cpu_hook` (kthread hook), `core/proc/test/proc_host.c t_threads` (endpoint hooks), and `tests/ps5_text_noread_guard.py`. See `docs/PS5_AFFINITY_ARGUMENT.md` for starvation and killability.
