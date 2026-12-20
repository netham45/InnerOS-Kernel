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

So with nothing queued for this CPU the tail's only effects are: the cached priority and pending byte, `td+0x108` bit 2, and a stale TDF_NEEDRESCHED.

## The path (`core/target/ps5/ps5_pri.c unlend_cheap`, SMP, at the lease release `ceiling_end`)

Done under the thread lock the caller already holds: (a) refuse (nothing changed; the caller calls the stock `sched_unlend_prio`) when the scheduler is stopped, the thread is not RUNNING, has the SMT bit, is capped (`+0x5a8 < 0`), the stats switch is on, or the target is the sentinel; (b) the same field writes as the kernel (BORROWING cleared, `td_priority`, NEEDRESCHED set, pending byte, cached priority); (c) a full fence; (d) the CPU's summary word: nonzero calls `sched_resched` itself (the kernel's tail, unchanged); (e) zero: `admit()`; refused calls `sched_resched`; accepted stores `td+0x108` bit 2.  Raises and equal priorities are the same plain store as in the kernel.  The only difference from the stock path is the missing runq lock around steps (b)-(d): an enqueue that races after the summary read compares against the cached priority stored just before the fence and flags the CPU / preempts us, and the stale TDF_NEEDRESCHED the stock tail also leaves set makes the next return to user mode run the scheduler anyway.  Mode bit 1 (below) removes that second safety net and is therefore a separate switch.

## Recipe facts (`ps5/fw/registry.d/sched_unlend.json`, recipes in `sync_time` / `layout_thread` / `layout_other` / `constants_ps5`; helpers `h.sync_time.sched_tprio`, `h.sync_time.runq_peek`)

| ID | 10.60 | 13.60 | how it is found |
|---|---|---|---|
| `ps5.func.sched_stopped_check` | 0xb03360 | 0xb078d0 | the call after the equal-priority return in `sched_thread_priority` (matched by its 60-byte prologue, unique in text) |
| `ps5.func.sched_resched` | 0x6d19e0 | 0x6b6cf0 | the `rdi = td` tail jump of `sched_thread_priority` |
| `ps5.func.sched_admit` | 0x712ee0 | 0x6f7dd0 | the call in `sched_resched` with the `td+0x602` byte argument |
| `ps5.data.sched_runq_base` | 0x3794358 | 0x3910358 | the `lea r12,[rip+B]` before the pending-byte clear in `sched_resched` |
| `ps5.data.sched_ipi_stats_flag` | 0x3799380 | 0x3915380 | the `cmp dword [rip+x],0` after the CPU id load |
| `ps5.off.td_runq_cpu` / `td_sched_bits` / `td_smt_byte` / `td_nr_byte` | 0x602 / 0x108 / 0xed / 0xe6 | same | displacements in the same two functions |
| `ps5.off.runq_pending` / `runq_cached_prio`, `ps5.size.runq_cpu_stride` | 0x4ca0 / 0x4d38, 0x88 | same | displacements in `sched_resched`; the stride is `const 0x88` proved by the `shl 7; lea [rcx+rax*8]` pair in the peek |
| `ps5.size.runq_cached_stride` | 0x10 | same | the `shl rax,4` immediately before the cached-priority compare in `sched_resched` (it was a bare `* 16u` in the first version of `unlend_cheap`, found by the literal lint) |
| `ps5.const.td_smt_bit` / `td_nr_bit` / `td_sched_bits_keep` / `td_sched_bits_shift` / `pri_band_size` / `pri_band_base` | 0x80 / 0x1 / 0xfb / 0x2 / 0x80 / 0x300 | same (band base: 13.60 compares `cx`, an alternate) | immediates of the same instructions |

Verified with the host engine: `tools/ps5-fw-gate.py` resolves all 18 on both images with 10.60 equal to the golden values entered in the registry, and the 13.60 values are the ones read by hand above.  The table gains 18 IDs: its ID-set digest (and the cache key) change, so a 10.60 console rediscovers once and an old loader refuses the new table (the same consequence as every ID addition, docs/PS5_FW_DISCOVERY_SPEC.md 2.2).

## Switch and counters

* Guest command line (recipe `cmdline.extra`): OFF by default since 2026-12-20 (docs/PS5_SYSCALL_TIMING.md 13.3: the boots with it on were SIGKILLed 45-80 s after start; the cause is one of five unproven defaults, this is the prime suspect only by what it writes).  `ps5_unlend=1` is the exact path above, `3` additionally drops the TDF_NEEDRESCHED the call itself raised when nothing needed a switch (saves the stale-flag scheduler pass at the next return to user mode [INFERENCE that it exists]; accepts the race window above until the thread's next syscall), `0` (the default) is the stock path.
* `ps5: pri unlend mode= calls= hit= plain= nrdrop=` and `ps5: pri unlend fallback stopped= state= smt= stats= capped= band= summary= admit=` (cumulative) next to `ps5: pri ceiling cycles ... end_avg=` (which must fall from ~3,370).  Judge: `hit + plain` should be most of `calls`; a large `summary` share means another thread is usually queued on the CPU (the path then costs the stock tail plus ~100 cycles); `end_avg` is the verdict.
* A firmware change that moves any of the facts is a discovery failure (nothing installed), never a silent misread.

## Tests

`tests/ps5_pri_unlend_cheap_host.py`: a C transcription of the five kernel routines above (from both images' disassembly: identical control flow) against the cheap path over 200,000 random scenarios (bands, queued priorities better / equal / worse / none, summary words of other CPUs, SMT, state, stats, stopped, capped, the sentinel, admission verdicts, an earlier NEEDRESCHED): the end state (the whole td image, the whole run queue image, switches, hooks, stats accounting) is identical to the stock path in mode 1; mode 3 differs only by the dropped self-raised request; every call is classified exactly once; 22 mutants (each guard, store, fence-adjacent read, the CPU of the summary read, the classification) all die.  `tools/ps5-fw-gate.py` / `tests/ps5_fw_golden_gate.py` (images) for the recipes; `ps5_fwscan_engine_host.py`.

**Not proven:** nothing here ran on a console.  The model is the disassembly, not the machine; the lock-free read is argued, not exercised against a live scheduler.  If the console log shows `fallback summary` ~ `calls` the idea gains nothing on this workload; if the console misbehaves in the scheduler, `ps5_unlend=0` restores the stock path with no rebuild.
