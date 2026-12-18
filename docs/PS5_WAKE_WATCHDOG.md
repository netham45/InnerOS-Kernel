# Wake watchdog (core/host/host_wait.c, core/entry/wakewd.c)

Always on, no knob.  One native kthread (`wakewd.c`, 250 ms tick, DEAD-agnostic sleep) that takes neither the CPU lease nor a guest token and never calls into Linux, so it keeps
reporting while the guest is stalled, while the core is DEAD and while teardown is stuck.  It complements `lkl_mw` (docs/PS5_MISSED_WAKE.md): `lkl_mw` counts a missed wake only
after the wait ended by timeout or signal; the watchdog looks at sleeps that are still going.

## What is registered

Every sleep on a host wake-protocol object arms the sleeper's thread record (`host_wd_arm`, under the wait bucket, `wd_tsc` published last) and links it into the bucket's list
of armed sleepers; `host_wb_leave` disarms.  Covered: host semaphores (`host_sem_down`, the carrier wait), host mutexes (including the SMP CPU-transition mutex, which waits without a
DEAD registration), every word wait (`lkl_host_wait_ms*`, `lkl_mw_wait_ms*`, `host_wait_ne*`, thread joins) and the lkl-irq pump's untimed sleep.  Not covered: the `park_word`
sleep of a thread parked for good after DEAD (it is not a wake protocol), and kernel-owned waits (soreceive, kqueue) which never reach the host buckets.

A waker (`host_wake_one/all`, a semaphore grant) walks the armed list of its bucket under the bucket lock and stamps every armed sleeper **of its channel**: time, thread, count.  A
wake of another channel that merely shares the bucket never counts.  `sem_up` stamps the semaphore (last up time/thread, count).

## What is reported (predicates, not guesses)

| kind | line `<kind>` | meaning |
|---|---|---|
| WORD_LOST | `word_lost` | asleep on a word although `*word != value slept on` for >= 100 ms, seen by 2 consecutive visits: the wake never came, went to another channel, or was delivered and the thread never ran (`sig_n` tells which) |
| TIMER_LATE | `timer_late` | a timed sleep still asleep >= 100 ms after its deadline |
| MUTEX_LOST | `mutex_lost` | asleep on a host mutex that is FREE |
| SEM_OWED | `sem_owed` | queued on a semaphore that holds units (every `up` dispatches under the bucket: a grant that was never made) |
| SEM_GRANTED | `sem_granted` | a unit was handed to the sleeper and `wakeup()` called >= 100 ms ago and the sleeper has not run since; `rs=` is the host thread state (1 asleep, 2/3 runnable, 4 on a CPU) |

Each sleep is reported at 100 ms, 1 s, 10 s ... of age (ladder kept in the thread record).  A scan visits at most 256 thread records from a persistent cursor and emits at most 16
events; the rest stays pending in the records (`deferred=`), nothing is dropped.

### Wake-one pools (WORD_LOST is not raised for a sleeper a wake_one passed over)

`host_wake_one` wakes ONE sleeper of the channel but stamps every armed sleeper as addressed.  A pool that sleeps on one word and posts one wake per job (the 16 net workers on `N.kick`, `net_kick` = word + `lkl_host_wake_one`) therefore always has sleepers with `*word != value slept on` and a wake "addressed" to them: that is the protocol working (the woken worker drains the queue), not a lost wake.  Before this rule one such pool produced 355 / 423 / 170 `word_lost` events in the three BL4 logs of 17-18 Dec (16 `lkl-task` threads, tids 102388-102403, all on one core word, `a` one or a few below `b`, `sg=` with 1-14 wakes), plus the `wakewd-sched` lines they trigger, and the "burst in the final second" of 09:05 was that pool's idle sleep.  [INFERENCE: the log prints the word's address, not its name; that it is `N.kick` rests on 16 = `lkl_host_irq_pump_count()` net workers, thread ids created back to back by `net_init`, one shared word, and wake_one being the only wake `net_kick` makes.  Nothing else in `core/` has sixteen `thread_create` sleepers on one word.]

A wake_one with two or more sleepers armed on the channel now marks each of them `wd_wake_shared`; `WORD_LOST` is not raised for a marked sleep.  A wake_all, or a wake_one with a single sleeper (it must wake it), clears the mark, and a store with no wake at all was never marked: those are still reported (`tests/core_host_ops_host.c` test_wake_watch: pool case, lone wake_one, wake_all after wake_one, the earlier lost-wake and woken-but-not-run cases).  A true lost wake_one in a pool of two or more is not distinguishable from a pass-over and is not reported.

## Lines

```
ps5: wakewd <kind> l=<n> tid=<n> <name> obj=<addr> age=<ms> a=<hex> b=<hex> sg=<ms>/<n>/<td> rs=<n>
ps5: wakewd ok scans=<n> passes=<n> armed=<n> max_age_ms=<n> ev=<n> deferred=<n> word=<n> timer=<n> mutex=<n> owed=<n> granted=<n>
```

* `a`/`b`: WORD_LOST value slept on / value now; TIMER_LATE ns past the deadline; MUTEX_LOST lock state / owner; SEM_*: semaphore state (`count | waiters << 32`).
* `sg=<ms>/<n>/<td>`: the last wake / up **addressed to this sleep** - how long ago (ms), how many were made, and the waking thread (`0/0/0`: none since the sleep began, i.e. the wake was never
  sent to this channel).  For a semaphore, the latest `up()` of the semaphore.  `l` is the ladder step (0 = 100 ms, 1 = 1 s ...).
* The heartbeat (every 10 s) carries the cumulative counters.  `word=0 timer=0 mutex=0 owed=0 granted=0` with `deferred=0` and growing `passes` means only: no sleep on a covered
  host object (see "What is registered") was found with its predicate true for 100 ms in two visits.  It does **not** show that every wake was delivered: Linux futex / scheduler /
  IPI / carrier-credit wakes are outside the covered set (the host semaphore under a task switch is inside it), a sleep shorter than the 100 ms threshold is never judged, and the sweep
  is bounded.  A log with no `wakewd` line at all means the watchdog did not run.
* PF builds also record `PF_WAKE_STUCK` (0x216): a = kind << 32 | level, b = object, c = age of the last addressed wake (us) << 32 | wakes addressed; the span is the sleep so far.

## Runnable waits (the guest side: a woken task that is not run)

Everything above watches host sleeps.  A guest task that Linux woke onto a runqueue but that no CPU token ever runs (lost kick, carrier credit, token grant, IPI) never sleeps on a host
object, so `kernel/arch/lkl/kernel/wait_track.c` keeps a static lock-free, best-effort bounded table (512 slots, each task probes 8; a full window counts in `dropped`) of the tasks waiting on a runqueue (hooks in `enqueue_task` / `dequeue_task` / `prepare_task_switch`,
next to `sched_info`; CONFIG_SCHED_INFO, always on here through PSI / TASK_DELAY_ACCT).  `lkl_wait_track_snapshot()` reads only that table - no task pointer, no RCU, no CPU token - so
the watchdog thread can read it while every guest CPU is idle or stuck (it does not "heal" the stall by taking a token).  Once a second (up to four snapshots, walking the table with the
`next` cursor when more than 16 tasks are overdue) wakewd reports each task that has waited >= 100 ms on a runqueue, at 100 ms, 1 s, 10 s ...:

```
ps5: wakewd runq_wait l=<n> tid=<guest pid> <comm> cpu=<n> age=<ms> tgid=<n>
ps5: wakewd rq calls=<n> tracked=<n> over=<n> over_seen=<n> max_age_ms=<n> dropped=<n> ev=<n>      (with every heartbeat)
```

`tracked` = tasks on a runqueue now, `over` = of those, waiting >= 100 ms, `dropped` > 0 = tasks that found no free slot in their probe window (a coverage failure, never silent): an empty `runq_wait` list is only a clean result when `dropped=0`.  Each slot carries a sequence number so a delete + re-add of the same pid cannot show a mixed entry.  A
task that waits >= 100 ms on a runqueue while a CPU token is free is the "woken but never run" lost wake; the same line under heavy CPU load is plain scheduling latency, so read it with
`ps5: irq-stuck` / the lease lines.  Waits that skip the runqueue (a direct-blocked endpoint woken through its host semaphore) are covered by SEM_GRANTED above.

Tests: `tests/wait_track_host.c` (the kernel file compiled unchanged against stubs: protocol, window overflow / `dropped`, sweep cursor, concurrent add/del/snapshot with TSAN) and
`tests/core_wakewd_host.c` (line format, ladder, cursor rounds).

## Tests

`tests/core_host_ops_host.c test_wake_watch` injects each pathology (a store without its wake, a unit added without its grant, an unlock without its wake, a woken thread kept away from
its CPU through `mock_resume_delay_ms`, a timer that runs late) and checks kind, attribution (a wake of another channel is not attributed), the ladder, the event budget (deferred, not
dropped), the record budget and cursor, and a healthy handshake / semaphore / mutex workload scanned continuously (no event).

## A queued device IRQ on a CPU whose holder does not poll (re-steer)

`lkl_cpu_try_run_irq` (kernel/arch/lkl/kernel/cpu_irq.inc) runs a host-raised device IRQ on any free token in the IRQ's affinity mask, idle carriers first, and queues it to one CPU's
event word only when no eligible token is free; the holder runs it at its next poll point.  A holder that is asleep or descheduled keeps it for as long as it stays off the CPU: the 04:43 UTC
12-18 death had `ps5: irq-stuck cpu=0 age_ms=` growing to 891151 with `events=35 carrier=1` while eleven other tokens were free.  Linux delivers a device IRQ to any online CPU in the affinity
mask, so another CPU running it is the same delivery.

The lease sampler (`core/entry/lease.c`, SMP) now calls `lkl_irq_resteer_cpu(cpu)` (kernel/arch/lkl/kernel/irq.c) for every CPU whose oldest queued IRQ is `LEASE_IRQ_RESTEER_MS` (20 ms) old.
It claims each pending bit of that CPU's status words with an atomic AND (`lkl_irq_claim_pending`, kernel/arch/lkl/include/asm/irq_claim.h: the owner's drain exchanges whole words, so a bit is
delivered by exactly one side) and hands it to `lkl_trigger_irq`, the path a host IRQ takes in the first place: a free token in the mask runs it, otherwise it is queued again.  CPU events
(timer, resched, call IPIs) stay with their CPU.  A core that is quiesced or dead (`lkl_trigger_irq` < 0) leaves the bit queued where it was.  `lease_irq_resteered` counts the IRQs moved.

Tests: `tests/irq_claim_host.c` (the header compiled unchanged: a wedged owner, and the owner's drain racing the claim, exactly once per IRQ per round, 20000 rounds x 16 IRQs across four
words; TSAN clean; three mutants killed), `tests/core_entry_k1_host.c --smp` (the sampler moves an IRQ at 20 ms and not at 19 ms, once per sample; three mutants killed).  Compiled
against the real kernel tree: `irq.o` and `cpu.o` of the SMP configuration.  Console behaviour is [INFERENCE]: that the IRQ queued on CPU 0 in the 891 s case was a device IRQ whose handler
another CPU could run is read from `events=35` and the free tokens, not observed.
