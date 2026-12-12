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

## Tests

`tests/core_host_ops_host.c test_wake_watch` injects each pathology (a store without its wake, a unit added without its grant, an unlock without its wake, a woken thread kept away from
its CPU through `mock_resume_delay_ms`, a timer that runs late) and checks kind, attribution (a wake of another channel is not attributed), the ladder, the event budget (deferred, not
dropped), the record budget and cursor, and a healthy handshake / semaphore / mutex workload scanned continuously (no event).
