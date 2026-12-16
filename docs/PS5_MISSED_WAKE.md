# Missed-wake tracking (core)

User order (Nov 9, repeated Nov 21): every event/IPC wait in the core, the host layer and the devices that ends by TIMEOUT (or by a SIGNAL) and then finds its work already pending is a
missed wake.  Count it per wait site with the delay it cost, surface it in the periodic dump, and fix the wake.  A timeout is never shortened or removed to hide one.

Files: `core/host/lkl_mw.h` + `core/host/host_mw.c` (counters, in `CORE_SOURCES` next to `host_ft.c`), `core/target/ps5/ps5_mw_stats.c` (`ps5_mw_stats_line()`, PS5 block of `core.mk`),
host tests `tests/core_mw_host.{c,py}` and the additions to `tests/core_host_ops_host.c` / `tests/core_host_mock.h`.

Sleeps that are still going (a lost wake that never ends in a timeout or a signal) and tasks that were woken onto a guest runqueue but never run are covered by the independent wake watchdog:
docs/PS5_WAKE_WATCHDOG.md (`ps5: wakewd ...`).

## Counters (lkl_mw.h)

One static table of `LKL_MW_SITES` (64) sites, all-zero at load (RESET zeroes it with every cached site id).  Hooks are O(1) atomic adds: no lock, no allocation, no printing, any thread
context (a DEAD-unwinding thread included).  The last id is the shared overflow bucket `mw.overflow`.

| call | meaning |
|---|---|
| `lkl_mw_site(name)` | stable id, idempotent by pointer or string, CAS on the table; `LKL_MW_SITE("x")` caches it per call site |
| `lkl_mw_wait_done(site, ns, timed_out)` | a timed wait returned: `waits++`, `wait_ns += ns`, `timeouts++` when the timer expired |
| `lkl_mw_missed(site, delay_ns)` | after a timeout the waiter FOUND the work a wake should have delivered: `missed++`, `missed_ns`, `missed_max_ns` |
| `lkl_mw_missed_sig(site, delay_ns)` | a SIGNAL (EINTR/ERESTART/PCATCH return, kill) ended a wait whose condition was ALREADY TRUE: `missed_sig`, `sig_ns`, `sig_max_ns` (printed `sig=<n>`) |
| `lkl_mw_latency(site, ns)` | a LATENCY site (no wait with a timeout exists: an event waits for its service): `waits++`, `wait_ns`, `timeouts++` when `ns >= 5 ms`, `missed++` when `ns >= 100 ms` |
| `lkl_mw_pend_set/clear(site, since)` | a latency site's live view: the oldest event still waiting (shown by the dump once it is >= 100 ms old: the stall while it lasts) |
| `lkl_mw_snapshot(out, max)` | copies the used sites; fields are read in the reverse of the hooks' write order, so `waits >= timeouts >= missed`, `missed_ns >= missed_max_ns` hold in one snapshot |

Timed waits with accounting (`host_wait.c`; same return values, DEAD/signal rules and timeouts as `lkl_host_wait_ms` / `_teardown` / `_intr`):
`lkl_mw_wait_ms(&w, word, val, ms)`, `lkl_mw_wait_ms_teardown`, `lkl_mw_wait_ms_intr`, with one `struct lkl_mw_w w = LKL_MW_W(LKL_MW_SITE("name"))` per waiting loop.
The plain `lkl_host_wait_ms*` account into the catch-all sites `host.wait_ms`, `host.wait_ms_teardown`, `host.wait_ms_intr` (waits/timeouts only: no producer is known, so
they never claim a missed wake) - an un-named wait still shows its timeouts.

### Detection rules (and their false-positive window)

1. **In the wait** (every `lkl_mw_wait_ms*` site, exact): the sleep ended because its timer expired (`_sleep` returned EWOULDBLOCK) and, re-tested under the wait bucket, the word HAD
   moved: the producer stored the new value but the wake never reached the sleeper (no wake / wrong channel).  Counted as a timeout AND a missed wake, delay = what the wait slept.
   Same with a signal-ended sleep (`missed_sig`).  A wake that lands within microseconds of the timer is indistinguishable (the sleep reports whichever won).
2. **At the site** (`lkl_mw_found(&w, &word)`, producer-driven work only): the wait timed out with the word UNMOVED and the waiter's next pass found work pending (queue entry, ring
   byte, open request): the producer published without moving/waking the word.  Delay = the time that timed-out wait slept (an upper bound: producers do not timestamp).  A word that
   moved in the meantime is the ordinary publish-then-bump race and is not counted.  Time-driven work (a deadline, a periodic tick, the presenter frame timer) is never "found".
3. **Untimed sleeps** (host semaphores, host mutexes: `host_sem.c`, `host_mutex.c`): a signal ended the sleep while the grant / the release had already happened: `missed_sig`
   (`host.sem_down`, `host.mutex_wait`; their `waits`/`wait_ns` are the contended sleeps).  Boundary race: a grant landing within microseconds of the signal.
4. **Latency sites** (the lkl-irq thread sleeps untimed, so a lost wake there shows only as delay): `host.irq_pump` = raise of a host irq source -> its dispatch on the lkl-irq thread;
   `irq.ack.<net|blk|gpu|input|snd|virtio>` = first raise after the guest's last acknowledgement -> the guest's INTERRUPT_ACK / ISR read that leaves nothing latched (the guest
   handler ran).  `to` = late (>= 5 ms), `miss` = lost or starved (>= 100 ms: another event finally served it).

## The periodic lines (`ps5_mw_stats_line()`, called from `lkl_target_stats_line` by Ps5Core)

```
ps5: mw <site> w=<waits> to=<timeouts> miss=<missed> ms=<missed_ms>/<max_ms> wait_ms=<wait_ms> sig=<n>
ps5: mw sigdelay <site> ms=<sum_ms>/<max_ms>              (only when sig > 0)
ps5: mw pend <site> age_ms=<n>                            (a latency site whose oldest event has waited >= 100 ms for its service: the stall, while it lasts)
ps5: mw irq pending=0x<mask> oldest_ms=<n>                (host irq sources raised and not yet dispatched by the lkl-irq thread)
ps5: mw total sites=<used> to=<sum> miss=<sum> sig=<sum>
```
Only sites with `to > 0` or `sig > 0`; at most 40 site lines per call (registration order; with more candidates the most `miss`, then `sig`, then `to` first); every line < 199
characters (names cut at 24).  Counters are monotonic since load: differences of two lines are the rates.

**The dump is driven by the guest's tick programming** (`host_op_timer_set_oneshot` -> `host_periodic_stats`): a stalled guest that sits idle (tickless, waiting for the lost
interrupt) prints nothing.  `ps5_mw_stats_line()` is lock-free and safe from any kthread: call it also from a host thread with its own timer (the lease sampler's tick, or a 1 s thread)
so that `pend`/`irq pending` lines appear WHILE a stall lasts.

## PRIORITY: the virtio-blk path end to end (apt stall of ~15 s while reading the package lists from disk; Ctrl-C, rerun completes at once)

| step | code | wait / wake | measured by |
|---|---|---|---|
| guest kick | `dev_virtio.c virtio_write(QUEUE_NOTIFY)` -> `dev_virtio_process_queue` -> `process_one` -> `blk_enqueue` | none (lease holder); EVENT_IDX `avail_event` is set, then the avail index re-tested after a full fence | - |
| queue -> worker | `dev_blk.c blk_enqueue` publishes the job under `b->lock`, then `blk_kick`: it claims ONE idle worker's bit in `b->idle_mask`, bumps that worker's private `wake` word and `lkl_host_wake`s it. A worker sets its bit BEFORE it scans for work (Dekker with the kicker's full fence), and `blk_busy` passes on a wake that claimed an already-busy worker; a worker that took a job kicks the next idle one when more work is queued | worker idle wait `lkl_mw_wait_ms_teardown(&worker->wake, seen, wait_ms)`: `BLK_IDLE_MS`=5000 safety bound, or the time to the earliest swap-linger deadline; `seen` is read BEFORE the bit is set and the queue tested | `blk.worker` (`found` on open/close request or runnable job after a timeout) |
| fan-out piece / stop | `blk_piece_finish` bumps `b->fan_kick` (all fan-out parents) and kicks one idle worker for the next stripe; open, close and stop use `blk_kick_all` | parents wait on `b->fan_kick` | `blk.worker` |
| host I/O | `dev_blk_file.c file_io`: synchronous `kern_preadv/pwritev/fsync` in the worker | none (a slow PS5 file system is a long `take->done`, not a lost wake) | FnTimers `blk.rd/wr/flush`, `blk.submit_to_host` |
| completion | `dev_virtio_req_complete`: used entry, used idx (release), FULL fence, then `used_event`/`avail` tests, `deliver_irq` | none | FnTimers `blk.complete_to_irq` |
| irq raise | `deliver_irq_bits`: `int_status |= bits`, fence, `lkl_host_irq_raise(src)` = `irq_pending |= bit`, `host_wake_all(&irq_pending)` | lkl-irq thread sleeps UNTIMED on `irq_pending` (enter bucket, test word, sleep: Dekker-safe) | `host.irq_pump` latency + `ps5: mw irq pending` |
| irq dispatch | `host_irq_main` -> `irq_fire` -> `lkl_trigger_irq` (kernel: `lkl_cpu_try_run_irq`) | takes the lease or leaves the irq pending for the lease holder | `irq.ack.blk` (raise -> guest ACK), `ps5: mw pend irq.ack.blk` |
| guest handler | `virtio_mmio_interrupt` reads INTERRUPT_STATUS, writes INTERRUPT_ACK (`dev_virtio_irq_acked`) | - | `irq.ack.blk` |
| task wake | Linux (`blk_mq_complete_request`, `wake_up_process`, sched_sem `sem_down`/`sem_up`) | host semaphore, strictly FIFO | `host.sem_down` (`sig=` when a signal ended a sleep whose unit was already granted) |

Result of the review of every core hop (no execution on the PS5): **no producer in the core publishes without waking on this path** and no waiter registers after the wake without a
re-test: the worker, `host_wait.c`, `host_sem.c`, `host_mutex.c` and the irq pump all publish-then-wake with the waiter's test under the bucket; the used-ring/EVENT_IDX protocol re-tests
after full fences.  Nothing is claimed beyond that: the PS5 run decides.  What the new lines separate, in one dump taken during or after a stall:

* `ft blk.rd*/wr*` max large, `irq.ack.blk` small  -> the host file I/O was slow (not a wake).
* `host.irq_pump` large, or `ps5: mw irq pending oldest_ms` large -> the lkl-irq thread was not woken / starved / head-of-line blocked behind another source's long handler.
* `irq.ack.blk` large (or `pend irq.ack.blk` age) with `host.irq_pump` small -> the irq was dispatched but Linux did not run its handler: the kernel deferred it.  Reading of the kernel
  side (not changed here): `lkl_trigger_irq` -> `lkl_cpu_try_run_irq` returns 0 when the lease is free but RESERVED for a handoff to a woken sleeper (`cpu_lease.inc` `__cpu_try_get_lock`:
  `!cpu.owner && cpu.handoffs && !woken` before `lkl_cpu_handoff_expired()`); the irq then stays in `irq_status`/`cpu.irqs_pending` until that sleeper (or any later lease holder) runs
  `lkl_cpu_put` / an irq-enable transition, and nothing retries it.  A reserved sleeper that is starved by the host scheduler delays every pending irq for as long.  This is the
  suspect to prove or clear with `irq.ack.blk` + the kernel's `defer` counters; it is kernel code (`kernel/arch/lkl`), outside this change.
* everything small -> the wake was lost after the interrupt (Linux scheduler / task wake): `host.sem_down sig=`.

## Real lost wake found and fixed

* `lkl_host_entry_drain(keep, ms)` (`host_dead.c`): `entry_left` woke only when the open-entry count reached ZERO.  A drain with `keep > 0` (the caller inside its own entry) was never
  woken by a leaver that left the count above zero and slept to the end of its 100 ms timed slice, every time.  Fix: `entry_left` wakes whenever a drain is in progress (`draining`),
  the drain re-tests `nentry > keep` on every wake.  Timeout and slice unchanged.  Test `tests/core_host_ops_host.c test_entry_drain_keep` (a leaver after 20 ms, `keep` 1: the drain
  must return within 70 ms; with the former `host_dead.c` it returns after ~100 ms and the check fails).  No in-tree caller used `keep > 0` (the blob called it with 0): latent.

## Sites ("by design" = a periodic or slice timeout; `miss` is claimed only by the rules above)

| site | file / function | word / predicate | work that is pending | timeout | can miss |
|---|---|---|---|---|---|
| `blk.worker` | dev_blk.c `blk_worker` | `worker->wake` (one per worker) | job runnable, open/close request | 5 s idle (or the linger deadline) | yes (word + found) |
| `blk.req_wait` | dev_blk.c `blk_wait_req` | `b->done` | request state 3 | 100 ms slices | yes |
| `gpu.worker` | dev_gpu.c `gpu_worker` | `g->kick` | event queue entry, inbox job, open request (the presenter frame timer is time-driven) | idle / frame deadline | yes |
| `gpu.open_wait` | dev_gpu.c `gpu_wait_open` | `g->done` | open_req 3 | 100 ms slices | yes |
| `snd.worker` | dev_snd.c `snd_worker` | `d->kick` | event queue entry, inbox job, open request (the playback completion timer, tx pacing and deadlines are time-driven) | next deadline (`next_wait_ms`, <= 10 s) | yes (word + found) |
| `snd.timer_late` | dev_snd.c `snd_worker` | the same wait | latency site: how much later than asked the worker got going again after a full timeout (host timer + scheduler lateness the audio pacing sees; `to` >= 5 ms, `miss` >= 100 ms) | - | late / lost by delay |
| `snd.open_wait` | dev_snd.c `snd_wait_open` | `d->done` | open_req 3 | 100 ms slices | yes |
| `snd.pa_recv`, `gpu.vtest_recv` | dev_snd_pa.c `spa_recv_some`, dev_gpu_vtest.c `vt_recv_some` | blocking `soreceive` with `SO_RCVTIMEO` = one 100 ms slice | waits = receives, `to` = slices that ran out (EAGAIN), `wait_ms` = time blocked | 100 ms | no (the kernel's sbwait owns the wake) |
| `lease.sampler` | lease.c `sampler` | `wd.stop` | periodic tick by design (SAMPLE_MS) | SAMPLE_MS | only the stop word |
| `lease.ctl_wait` | lease.c `ctl_wait` (`lkl_mw_wait_ms_intr`) | `ctl_word` | the lease was released (kernel `cpu_ctl_notify` moves the word at every release with a waiter) | the control budget (10 s) | yes + signal case |
| `net.worker` | net_sock.c `net_main` | `N.kick` | queued guest call, a released strand with a queued call, STOP, DEAD, a software TCP_USER_TIMEOUT or ICMP deadline (worker 0) | none when idle (an untimed sleep; worker 0 sleeps to its next deadline); 100 ms while DEAD waits for in-flight direct calls | word only (an untimed sleep cannot time out, so `found` cannot fire; a lost kick would show as a stuck call: net q / oldest_ms in the stats line) |
| `bridge.worker` | bridge.c `br_main` | `B.kick` | queued bridge call | 100 ms idle | yes (word + found) |
| `bridge.call_wait` | bridge.c `submit` | `c->done` | call finished | 1 s slices | yes |
| `console.read` / `console.write` | console.c `op_read` / `op_write_in` | ring `seq` | bytes / room in the ring | caller's `timeout_ms` | yes (word + found) |
| `host.linux_quiet` | host_dead.c `lkl_host_wait_linux_quiet` | `quiet_word` | Linux stopped (lease free) | 50 ms slices | yes (word + found) |
| `host.entry_drain` | host_dead.c `lkl_host_entry_drain` | `nentry` | entries <= keep | 100 ms slices | yes |
| `host.thread_start` | host_thread.c `host_thread_create_named` | `l->started` | thread started | 100 ms slices | yes |
| `host.thread_join` | host_thread.c `host_thread_join_handle` | `r->flags` | DONE / record released | 100 ms slices | waits only (the word also carries PARKED, set without a wake) |
| `host.sem_down`, `host.mutex_wait` | host_sem.c, host_mutex.c | grant / mutex word | unit handed over / mutex free | untimed | signal case |
| `host.irq_pump` | host_timer.c `host_irq_main` / `lkl_host_irq_raise` | `irq_pending` | raised irq source | untimed (latency site) | late / lost by delay |
| `irq.ack.*` | dev_virtio.c `deliver_irq_bits` / `dev_virtio_irq_acked`, dev_vpci.c ISR read | `int_status` | completion posted | none (latency site) | late / lost by delay |
| `host.wait_ms`, `host.wait_ms_teardown`, `host.wait_ms_intr` | host_wait.c | catch-all for un-named callers | - | - | waits/timeouts only |

Un-named callers that therefore land in the catch-alls (by design, no producer): HALT watchdog (`boot.c halt_watchdog`, one 60 s wait), console/frame fini drains (`users`, wake only at 0),
`gx_wait_ms` / `ptx_word` / `shortage_word` 1-5 ms naps (nobody changes the word), the PS5 probe loops (`ps5_epladder.c`, `ps5_proctest.c`, `ps5_blkprobe.c`: bring-up probes, some "nobody
wakes it" pauses).  Pure `pause_sbt` poll loops have no wake channel at all: `boot.c` teardown polls (10 ms), `host_thread.c` create retry and `lkl_host_leavers_gone` (1 ms),
`proc_core.c` reaper (10 ms), `vec_fast.c` (1 ms).  Untimed kernel waits (kqueue `LKL_KQ_WAIT` timeout -1 in the gpu/snd pumps, `kern_wait6` in the reaper) cannot time out.

## Paths without a wait site of their own

* `vec` syscall blocking paths: the only host sleeps of an endpoint thread are the `host_wb_sleep` family (word waits, host semaphores, host mutexes), all accounted above; the PCATCH
  sleep and how a signal ends it is `wb_sleep` -> `lkl_vec_sleep_interrupted` (`vec_dispatch.c`); a signal that ends a sleep whose condition was already true is `sig=` on `host.sem_down`,
  `host.mutex_wait` or the named word site.
* net host-socket readiness: `net_upcall` (sockbuf upcall, any context) -> `lkl_host_irq_raise(N.src)` -> `net_irq_fn` on the lkl-irq thread -> `lkl_trigger_irq` -> the kernel's host-socket
  driver, which polls through the `LKL_HOST_SOCKET_POLL` call served by `net.worker`.  The raise->dispatch delay is `host.irq_pump`; a call queued without a wake is `net.worker` (`found`).
  `net_irq_fn` drops a raise while `N.irq <= 0` (before the driver registered its irq: nothing to deliver to).
* futex / pipe waits are Linux-internal (they reach the host only through the host semaphore: `host.sem_down`).
