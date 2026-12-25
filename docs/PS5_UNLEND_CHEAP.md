# Cheap unlend of the lease ceiling (firmware RE for 10.60 and 13.60, the recipes, the path, the kill switch)

Why: every guest syscall lends its thread the real-time level (680) while it holds the lease and ends the lend at the release.  Raising is a store; **lowering the current thread is the kernel's whole resched tail**: `ps5: pri ceiling cycles lock_avg=345 end_avg=3,370` over 242 M pairs in the pf117 BL4 log, about 0.5 core-seconds per second at 300 k syscalls/s (docs/PS5_SYSCALL_TIMING.md 13.1).  This replaces the tail by what it provably does in the common case, with every other case handed to the kernel unchanged.

## What the kernel does (read from `kernel_1060.bin` and `kernel-13.60-live.bin`; raw offsets; 13.60 in brackets)

`sched_unlend_prio(td, 0x3ff)` 0x6d1480 [0x6b67a0]: target `b` = td_user_pri (+0x3c8) when `td_base_pri` (+0x3c2) is in the timeshare band [0x300, 0x380) (`and ecx,-0x80; cmp ecx,0x300`), else td_base_pri; `b <= 0x3ff` so it clears TDF_BORROWING (td_flags bit 0), clamps to 255 when `[td+0x5a8] < 0`, and tail-calls `sched_thread_priority(td, b)`.

`sched_thread_priority(td, prio)` 0x6d03d0 [0x6b56d0] (the same instruction sequence, same td offsets, on both firmwares):
1. `td_priority` (+0x3c4) == prio: return.
2. `SCHEDULER_STOPPED()` 0xb03360 [0xb078d0] (two compares of one global against 3 and 4); if true call the hook 0xae090 [0xb7880].
3. `td_state` (+0x400): 4 (RUNNING) continues, 3 (RUNQ) re-queues, else just stores.
4. RUNNING: if `[td+0xed] & 0x80` the SMT-sibling cached-priority path (array at data 0x3799280 [0x3915280], `0x829810(cpu,0xb)` [0x81e4d0]); then if `td_priority >= prio` store and return (a raise).
5. Lowering: store `td_priority`, `or byte [td+0xe6],1` (**TDF_NEEDRESCHED**, td_flags bit 16), then for `td == curthread` tail-jump to `sched_resched` 0x6d19e0 [0x6b6cf0]; for a remote running thread raise the pending byte and IPI.

`sched_resched(td)` 0x6d19e0 [0x6b6cf0], thread lock taken recursively:
1. stats switch `[0x3799380] [0x3915380]` set and this CPU's pending byte set: IPI latency accounting 0x6d1ba0 first;
2. clear the pending-resched byte `B + 0x4ca0 + cpu`; (`B` = run queue base 0x3794358 [0x3910358]);
3. runq lock (`0x3798bf0` [0x3914bf0]): store the cached priority `u16 [B + 0x4d38 + cpu*16] = td_priority`; `best = peek(cpu)` 0x6d2110 [0x6b7400], which returns NULL at once when the CPU's summary word `[B + cpu*0x88]` is zero, and otherwise walks the queued threads applying the affinity test and the admission check; unlock;
4. `best_prio < my_prio` (NULL = 0x3fe): preempt: `mi_switch(0x60b / 0x60c)`, or `td+0x108` bit 0 when `td_critnest >= 2`;
5. else `admit(td, cpu, td[0x602], &flag)` 0x712ee0 [0x6f7dd0]: nonzero = stays, and `td[0x108] = (td[0x108] & 0xfb) | ((flag != 0) << 2)`; zero = preempt as in 4.

So with nothing better queued for this CPU the tail's only effects are: the cached priority and pending byte, `td+0x108` bit 2, and a stale TDF_NEEDRESCHED.

**The stale flag is a forced yield.**  The syscall return tests `td_flags & 0x10800` (0x252b67) and calls `ast`, which clears it and calls `mi_switch(0x207)` (0x511b07); `sched_switch` requeues a switch without SW_PREEMPT at the TAIL of its priority (0x6d086c).  So with the flag left set, every lease release put the thread behind every queued equal-priority thread: in SotTR about 300 times a frame.

**Who else sets the flag** (all `or byte [td+0xe6],1` sites of 10.60 and 13.60): the priority setters, `sched_userret`, the slice expiry of `sched_clock` and the affinity reconsideration, each under the target's thread lock, and the local add paths on their own CPU.  Signals and suspension use TDF_ASTPENDING and their own bits.  A remote CPU that enqueues a better thread does not set it: it raises the pending byte and sends IPI_PREEMPT, whose handler is `sched_resched`.

## The path (`core/target/ps5/ps5_pri.c unlend_cheap`, SMP, at the lease release `ceiling_end`)

Done under the thread lock the caller already holds (interrupts off; every other writer of the reschedule flag waits for it): (a) refuse (nothing changed; the caller calls the stock `sched_unlend_prio`) when the scheduler is stopped, the thread is not RUNNING, has the SMT bit, is capped (`+0x5a8 < 0`), the stats switch is on, or the target is the sentinel; (b) the kernel's field writes (BORROWING cleared, `td_priority`, pending byte, cached priority), **without** TDF_NEEDRESCHED; (c) a full fence; (d) the run queue lock word: owned (any bit above `MTX_FLAGMASK`) calls `sched_resched`; (e) the CPU's bitmaps: a strictly better priority queued (a summary bit of a lower word, or a lower bit in the priority's own word) calls `sched_resched`; (f) otherwise `admit()`; refused calls `sched_resched`; accepted stores `td+0x108` bit 2.  `sched_resched` is the kernel's own decision under the lock, and a preemption it takes happens at the thread unlock.  Raises and equal priorities are the same plain store as in the kernel.

The path clears no flag, so a request that was already pending (slice expiry, affinity or priority change) is kept.  Equal priorities then rotate by the RR slice (4 ms).  A FIFO thread has no slice, so when an equal priority is queued for its CPU the path sets the flag itself: it yields as before.

**The guest's `sched_yield`** used to reach the host scheduler only through that forced yield, and the lease-free answer never did.  Both now ask the policy after the call (`LKL_PRI_ROLE_YIELD`: the lease-free answer in `vec_fast.c`, the ordinary entry at the end of `vec_handle`, x86-64 and i386): with a thread of an equal or better priority queued for this CPU it calls `kern_yield` (`mi_switch(0x106)`, to the tail of its priority); otherwise it costs the read of the CPU's summary word and, when something is queued, one detail word.

**A held run queue lock** (9 % of the releases of a desktop session, `locked=`): the release waits for the holder (at most 32 looks at the lock word) instead of queueing for the lock itself. Once the word is free or names another holder, the enqueue that was under way is in the bitmaps, and a later one took the lock after our fence. Only a holder that outlasts the wait still leads to `sched_resched`.

**Ordering against an enqueue.**  `sched_add` holds the run queue lock from the insert until its CPU chooser has read every candidate's cached priority.  The release stores the lowered priority, fences, then reads the lock word.  Free: every enqueue that released the lock is visible in the bitmaps read afterwards, and every later one acquires it after the fence, so its chooser sees the new priority and interrupts this CPU.  Held: the kernel decides.  Without the lock word read, the enqueuer's bitmap stores can still be in its store buffer while it reads the old priority (x86 store/load reordering), and both sides miss each other.

## Recipe facts (`ps5/fw/registry.d/sched_unlend.json`, recipes in `sync_time` / `layout_thread` / `layout_other` / `constants_ps5`; helpers `h.sync_time.sched_tprio`, `h.sync_time.runq_peek`)

| ID | 10.60 | 13.60 | how it is found |
|---|---|---|---|
| `ps5.func.sched_stopped_check` | 0xb03360 | 0xb078d0 | the call after the equal-priority return in `sched_thread_priority` (matched by its 60-byte prologue, unique in text) |
| `ps5.func.sched_resched` | 0x6d19e0 | 0x6b6cf0 | the `rdi = td` tail jump of `sched_thread_priority` |
| `ps5.func.sched_admit` | 0x712ee0 | 0x6f7dd0 | the call in `sched_resched` with the `td+0x602` byte argument |
| `ps5.data.sched_runq_base` | 0x3794358 | 0x3910358 | the `lea r12,[rip+B]` before the pending-byte clear in `sched_resched` |
| `ps5.data.sched_runq_lock` | 0x3798bf0 | 0x3914bf0 | the `lea rdi,[rip+x]` of the spin lock call in `sched_resched` |
| `ps5.data.sched_ipi_stats_flag` | 0x3799380 | 0x3915380 | the `cmp dword [rip+x],0` after the CPU id load |
| `ps5.off.td_runq_cpu` / `td_sched_bits` / `td_smt_byte` / `td_nr_byte` | 0x602 / 0x108 / 0xed / 0xe6 | same | displacements in the same two functions |
| `ps5.off.runq_pending` / `runq_cached_prio`, `ps5.size.runq_cpu_stride` | 0x4ca0 / 0x4d38, 0x88 | same | displacements in `sched_resched`; the stride is `const 0x88` proved by the `shl 7; lea [rcx+rax*8]` pair in the peek |
| `ps5.size.runq_cached_stride` | 0x10 | same | the `shl rax,4` immediately before the cached-priority compare in `sched_resched` (it was a bare `* 16u` in the first version of `unlend_cheap`, found by the literal lint) |
| `ps5.const.td_smt_bit` / `td_nr_bit` / `td_sched_bits_keep` / `td_sched_bits_shift` / `pri_band_size` / `pri_band_base` | 0x80 / 0x1 / 0xfb / 0x2 / 0x80 / 0x300 | same (band base: 13.60 compares `cx`, an alternate) | immediates of the same instructions |

Verified with the host engine: `tools/ps5-fw-gate.py` resolves them on both images with 10.60 equal to the golden values entered in the registry, and the 13.60 values are the ones read by hand above.  Every added ID changes the table's ID-set digest (and the cache key), so a 10.60 console rediscovers once and an old loader refuses the new table (docs/PS5_FW_DISCOVERY_SPEC.md 2.2).

## Switch and counters

* Guest command line (recipe `cmdline.extra`): `ps5_unlend=0` is the stock path, forced yield included; `1` (default) is the path above.
* `ps5: pri unlend mode= calls= hit= queued= plain= yield= gyield=` and `ps5: pri unlend fallback stopped= state= smt= stats= capped= band= locked= better= admit=` (cumulative) next to `ps5: pri ceiling cycles ... end_avg=`.  `hit` counts releases the path finished itself, `queued` those of them with an equal or worse priority queued; `yield` counts releases (in either mode) that left the reschedule flag set; `gyield` counts guest `sched_yield` calls that gave the CPU away.  Judge: `yield` a small share of `calls`; `locked + better` a few percent of `calls`.  Per thread: `ps5: wrec m ... yld=` (docs/PS5_LOAD_ATTRIBUTION.md).
* A firmware change that moves any of the facts is a discovery failure (nothing installed), never a silent misread.

## Tests

`tests/ps5_pri_unlend_cheap_host.py`: a C transcription of the five kernel routines above (from both images' disassembly: identical control flow) against the cheap path over 200,000 random scenarios (bands, queued priorities better / equal / worse / none, some refused by admission, the lock held or free, FIFO / RR / timeshare classes, SMT, state, stats, stopped, capped, the sentinel, pending requests and signal / suspension bits): the same preemptions and the same end state, and the reschedule flag differs only as described above.  It then walks every x86-TSO interleaving of the release with another CPU's enqueue: a better thread is never left without the kernel tail or an interrupt.  Mutants (each guard and store, the fence, the order of the reads, the lock word, the classification) all die.  `tools/ps5-fw-gate.py` / `tests/ps5_fw_golden_gate.py` (images) for the recipes.

`tests/ps5_sched_yield_host.py`: a guest spinning on `sched_yield` through the real dispatcher and lease-free path over the real policy on a model CPU: a queued equal or better thread runs at the first call on both paths and both ABIs; a worse one or none costs no scheduler call; other calls still release without yielding.

**Not proven:** nothing here ran on a console.  The model is the disassembly, not the machine.  If the console misbehaves in the scheduler, `ps5_unlend=0` restores the stock path with no rebuild.
