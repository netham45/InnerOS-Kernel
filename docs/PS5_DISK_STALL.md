# A slow or stuck host disk must only slow the processes that wait for it

User, 2026-12-20: "disk I/O stalls can still cause full system stalls. this has been a long-standing issue that's got better but never been resolved."  This note names, from the
collector log, which path froze the guest each time; lists what was audited and what was changed; and describes the VM proof (a modelled slow / stuck disk with an interactive
workload running).  Everything about the console is from `collect-pf95b-20261214T222032Z/logs-9530.log` (27 GB, about 120 guest boots, 14-20 Dec); nothing here ran on the console.

## 1. What froze the guest, from the log

The log has no wall clock; a "session" is one guest boot, `T` its compositor clock in seconds.  `blk hostwait` samples the core's host I/O threads every 250 us (what each one sleeps
on in Sony's kernel), `blkdiag` is the per-disk 15 s summary, `lease-long` is the CPU-lease watchdog (the holder of a CPU token that kept it more than 250 ms: what its host thread did meanwhile).

| episode (session, T) | what the host I/O threads did | what the guest saw | path that froze it |
|---|---|---|---|
| 62, T 198-700 s (the 93 s wedge) | an fsync of the swap disk asleep in `getblk` (7 threads, 85 %), then every read, write and fsync thread 100 % in `vmwait` (`msleep <- vm_wait <- vm_page_grab <- allocbuf <- getblk`); `host_pwritev` and `host_preadv` max 92.99 s; afterwards 4 host threads stayed in `vmwait` for another 5 minutes | `lease-long cpu=9 owner=kthreadd held_ms=92658 blocked_ms=92651`: the guest's kernel-thread creator held a CPU token while its host thread slept; 16 `lkl-task` carriers waiting on the lease word (`word_lost`, 10 s ladder), rcu stall, hung tasks, `eptwatch` `init`, `systemd`, `sh` stranded 60-100 s on a host semaphore; `blkdiag idle_queue barrier=69895` per 15 s for 4 minutes (41 writes queued behind one FLUSH that never ended) | **host page famine**; the CPU lease was held across a host allocation / kthread creation (`copy_thread` -> `thread_create`, `init_ti` -> `sem_alloc`), the new processes waited for their native endpoints |
| 101, T 1020-1440 s (BL4 load) | 43 four-second windows with 50-100 % `vmwait`; `host_preadv` max 5.25 s on root and swap, `host_pwritev` max 5.07 s on swap | `lease-long kthreadd` 255 ms -> 3274 ms in four steps (blocked 3265 ms), `kcompactd0` 2262 ms blocked, `runq_wait` up to 1957 ms, `eptwatch` `sh` 64 s | same: famine, lease held across a host sleep |
| 86 (T 7618), 47 (T 218) | 5 / 1 famine windows | `Renderer` lease blocked 2.2 s (112), `eptwatch` 10 s | same |
| 0 (the first 9 h session) and 41, 115, 112, 108, ... | `BfsClSs2` 22 %, `bfstmpbu` 9.6 %, `nsid1_wa` 7.2 %, `BfsIpInd` 3.3 %, `a53iowcm` 2.3 % of all samples, host writes 13-31 ms | `blkdiag` `barrier=` (workers idle while the write queue was non-empty and a FLUSH ran): 8.7 M worker-ms in the whole log, 377 intervals above 10 s; writes queued behind a slow fsync | **slow, not stuck, disk**: only what waits for it (the writers and the fsyncing processes) |
| 50 (T 18940), 80, 94 | no host I/O involved | `wine64-preloader`, `sh`, `apt` threads stranded 60-5100 s in state `RUNQ` (`wk=0`, `td ... cpuset admit elig`); lease-long `apt-check desched_ms` | **host scheduler stranding, not disk** (docs/PS5_LEASE_HOLDER_PREEMPTION.md); the `held_ms` above the session's age are a time-base artefact, not evidence |

Totals over the log: 15 978 hostwait windows; 149 of them (4 sessions: 62, 101, 86, 47) have `vmwait` as at least half of the samples.  Of 18.6 M host I/O thread samples 98.6 % are asleep in Sony's
kernel, 1.37 % run, **0.03 % are runnable but not on a CPU** (`runq` / `canrun`): the core's I/O threads are not starved by the 680/700 guest threads, so priority inversion between them is not
a cause.  Long lease holds (>= 250 ms, 335 in the log): 163 on a CPU, 61 descheduled, 43 asleep in the host (kthreadd, kcompactd0, systemd, Renderer, readlink, rcu_exp_gp_kthr, awk); the asleep ones are the severe ones.

## 2. The paths named in the report, one by one

* **A core I/O thread holding the lease or a CPU token while blocked.**  Not the I/O workers: they run without the lease (`dev_blk.c` header; `blk_worker`, `blk_complete`).  The lease holders that
  block are *guest* threads inside a host call: `host_op_thread_create` (Linux `copy_thread` for every kernel thread: `kproc_kthread_add` allocates a kernel stack, the new thread must be scheduled and
  register before the call returns, up to 60 s, retried 5 s on ENOMEM) and `host_obj_alloc` -> `malloc(M_WAITOK)` (Linux `init_ti` allocates a semaphore for every task, `mutex_alloc`).  Both sleep in `vm_wait`
  while Sony's free pages are gone.  **Fixed here** (section 3).  (`pmap_enter` already runs with `PMAP_ENTER_NOSLEEP`, `core/mm/mm_proj.c`, docs/PS5_MEMORY_PRESSURE_NOTE.md item 2.)
* **Guest writeback / dirty throttling blocking every writer.**  The shipped guest already bounds dirty + writeback at 32 MiB (`kernel/mm/page-writeback.c`, `lkl_dirty_mib`).  Global throttling is
  still real: `wb_position_ratio` returns 0 for every dirtier once the *global* dirty + writeback exceeds the limit (`dtc->dirty >= limit`), whatever device a writer uses.  Measured in the VM (section 4).
* **A completion handled on a thread that also serves other devices or the timer.**  Block completions raise their own irq source on pump 0 (`host_timer.c`: pump 0 = block, last = network, others spread);
  the timer and the GPU never share it.  Completions of the disks share pump 0 (15 us each, 65 k/s).  No evidence of a stall there: `irq.blk` is a lease dispatch, not a wait.
* **The writer cap of 7 with flush ordering.**  `blk_pick_write`: while a FLUSH runs (`barrier = running->is_flush`) nothing else is picked and later writes cannot pass it.  Real (the `barrier=` column above)
  but a slow fsync stalls the guest's journal anyway; a stuck one stalls the writers behind it either way.  Not changed: relaxing it changes the crash-consistency argument of docs/PS5_BLK_WRITEBACK.md
  for no measured gain.  Idle-worker attribution over the whole log: part files busy 10.9 M ms, FLUSH barrier 8.7 M ms, overlap 1.1 M ms, writer cap 1.6 M ms.
* **Swap-out blocking memory allocation in every process.**  Measured in the VM (section 4).
* **Priority inversion between the I/O threads and the 680/700 threads.**  Ruled out above (0.03 % of samples runnable and off CPU).
* **A stuck BFS write holding a Sony lock that our other host calls need.**  Visible as every host thread (reads, writes, fsync, the swap-trim fsync) asleep in the same `getblk` / `vmwait`: the host calls
  that share a part file wait together.  The core cannot release a Sony lock; it keeps the number of host calls in flight bounded (7 writers, 20 read lanes) and the guest's dirty data bounded.  The only
  thing it can do is not make a second lease-holding or process-creating path wait behind them.

## 3. What was changed

1. **Spare kernel-thread hosts** (`core/host/host_thread.c`).  A refill kthread (`lkl-spare`, off the lease; sleeping in `vm_wait` is its job) keeps 12 idle `lkl-task` kthreads parked.
   `host_op_thread_create` (Linux `thread_create`, lease held) hands the function to one with a CAS and a wake: nothing to allocate, no stack, no wait for the thread to start.  The handle is the spare's
   own thread pointer, so join / detach / exit / DEAD unwinding are those of any kthread; an empty pool falls back to the old launch.  The pool is stopped by `host_thread_fini`.
2. **Reserve of semaphores and mutexes** (`core/host/host_obj.c`).  `host_obj_alloc` takes a prepared block (refill thread) and `host_obj_free` returns it; the blocks are not in the registry, so the DEAD
   reclaim and the lifetime counters are unchanged; an empty reserve falls back to `malloc(M_WAITOK)`.
3. **Counters**: the trail's `host thr=...` line gets `sp=<hit>/<miss>` (thread_create answered by a parked spare / launched the slow way) and `rs=<hit>/<miss>` (semaphore / mutex allocations answered by the
   reserve / by the allocator).  On the console a healthy run has `miss` small and flat; a famine shows `lease-long ... blocked_ms` only for a miss.
4. **Root disk host-dirty trim** (`dev_blk_file.c`): `trim_cap` for every writable disk, see the last section of 4.
5. **Guest kernel** (`kernel/mm/page-writeback.c wb_position_ratio`): a wb below half of its own share is not stopped by the global limit that other devices' pages filled.
6. **Test blob only** (`LKL_CORE_TEST`, never a release): the disk model (`core/dev/dev_blk_file.c file_test_model`: write / fsync latency, stall windows armed by a doorbell read, `blk_delay_mask`),
   the famine coupling (`core/host/host.c`: sleeping host allocations and kthread creation wait for the stall window), `blk_wb_kib=4096` (the PS5's write-back ring on the VM tier) and `host_pool_off=1` (the
   "before" of the A/B).  The guest command line is passed through unchanged.

## 4. The proof: a modelled stuck disk, an interactive workload

`scripts/core-diskstall.py` (stage `diskstall`, fixtures `fixtures/stall_probe.c`): a native FreeBSD tier, the real guest kernel, the real core; vdc (ext4) and vdd (swap) are stalled for 8 s of every 20 s
(three windows, the console's host calls were 5-93 s), the write-back rings are on (`blk_wb_kib=4096`), and while a load hammers the stuck disk the probes that never touch it run:
`timer` (1 ms nanosleep), `spin` (busy loop gaps), `alloc` (mmap + touch), `thread` (pthread_create + join), `fork`, `exec`, `tmpfs`, `rootrd` (a cached file of the root disk), `kthread`
(a loop device attach: the guest's kernel-thread creation), `otherfs` and `otherbulk` (a healthy disk: write + fdatasync / 1 MiB buffered writes).  The verdict is the longest latency of an operation
that overlapped a window.

Results (VM, `artifacts/diskstall-*.jsonl`, longest latency of an operation that overlapped a window; "A" = `host_pool_off=1`, "B" = pool and reserve on; ring on in both unless noted):

| probe, fs scenario (8 s stalls of the ext4 disk, famine coupled) | no ring, no pool (base-3) | A | B (pool-2) | B + kernel dirty fix (pool-5fs) |
|---|---|---|---|---|
| `timer` (nanosleep 1 ms) | **8011 ms** | **7984 ms** | 197 ms | 24 ms |
| `spin`, `alloc`, `tmpfs`, `rootrd` | 55-78 ms | 178-204 ms | 161-298 ms | 16-30 ms |
| `otherbulk` (1 MiB buffered writes to the healthy disk) | 217 ms | **8461 ms** | **6823 ms** | 130 ms |
| `otherfs` (write + fdatasync on the healthy disk) | **7986 ms** | 671 ms | 410 ms | 64 ms |
| `thread` / `fork` / `exec` | 8.0 s | 8.0-8.2 s | 8.0 s | 8.0 s |

* The pool and the reserve remove the whole-guest stall of the famine model (the nanosleep thread, 8 s -> 0.2 s): the lease holder no longer sleeps in the host allocator.
* The kernel change (`wb_position_ratio`: a wb inside half of its own share is not stopped by another device's dirty + writeback pages) removes the healthy disk's bulk writer stall
  (6.8-8.5 s -> 130 ms).  Without it a stuck disk (or swap writeback, which is NR_WRITEBACK too) stops every writer of every device at the maximum pause.
* `thread` / `fork` / `exec` still take the whole window: the new process's native endpoint needs host pages (section 5).  Only the creator waits.
* Swap scenario, pure disk stall (famine off, `diskstall-nofam-1`): `timer`, `tmpfs`, `rootrd` unaffected (< 105 ms); `alloc`, `thread`, `fork`, `exec`, `otherfs`, `otherbulk` wait 6-6.4 s: kswapd and the
  direct reclaimers sit in `swap_writepage -> submit_bio -> wbt_wait` (`blk_mq_get_tag` with blk-wbt off, `diskstall-nofam-nowbt-3`): a stuck swap disk blocks whoever needs memory, with or without wbt.  That is
  the one thing a stuck swap disk may do to a process that needs a page; it is not removable without failing swap writes.
* **Not identified: the swap stall with the famine model on** (`diskstall-pool-5swap`, `poll-A`): `timer` and `spin` froze for the window while the lease snapshots showed every CPU token free.  It does not
  reproduce reliably with the same blob and options: `timer` max in-window was 8.1 s (`poll-A`, harness reading the core log and console every 0.5 s), 0.14 s (`trace-2`, same polling), 2.4 s (`trace-4`) and 0.11 s
  (`thr-2`, sparse polling), so the polling interval is not the switch.  Evidence gathered with the test-only gate trace (`core: famine gate site=... token=... ctl=... n=...`, printed when the model is
  disarmed; offsets are into `__core_text_start`): in `trace-2` the gated calls were `ft_op_mem_alloc` (2833, the proc layer's `mem_alloc`, creators) and `lkl_host_ctl_budget_set` (198, the ctl thread's
  host record), both with `ctl=0` -- the kernel's control lock (the lock every unbound lease acquisition, the irq pumps included, queues behind) was **not** held across a gate.  A rule making the control-lock
  owner's allocations `M_NOWAIT` was tried and withdrawn: the first run with it lost the FreeBSD test VM's ssh for >30 s, and the trace did not show the hypothesis it was meant for.  What remains
  unexplained is a guest-side or scheduler-side pause with free tokens; it is a property of the model run (1 GiB guest swapping 600 MiB, 4 vCPUs, one lklctl process every 0.5 s), and the guest's own
  direct-reclaim in `swap_writepage` (every task needing a page sleeps in `wbt_wait` / `blk_mq_get_tag` while the swap disk is stuck) reproduces it without the famine coupling for `alloc` / `fork` / `exec`.

### The root disk's host dirty data (the Steam shader-replay freeze)

The part files are opened `O_DIRECT` (since cd441d730, 18 Dec; `docs/PS5_BLK_PATH_ANALYSIS.md` "no O_DIRECT seen" predates it).  BFS honours `IO_DIRECT` for reads only (`B_NOCACHE|B_RELBUF` after the
copy-out, still a transient 64 KiB `getblk` buffer per read); writes ignore it and stay delayed-write dirty buffers in Sony's buffer cache.  The core bounded that for swap only (`file_trim_dirty`, fsync at
32 MiB); a root disk waited for the guest's FLUSH, and the guest FLUSHes only at a journal commit or an fsync.  Steam's shader replay (about 7 GB at 30-50 MiB/s for 190 s) therefore filled the host buffer cache
with dirty root buffers, free pages ran out (`vmwait` at 330-354 s), and every host call then slept in `nsid1_wa`, `a53iowcm`, `BfsGrabF`, `BfsClSs2`, `getblk`.  `file_trim_dirty` now covers every writable disk
(`dev_blk_file.c`; host test `t_root_trimmed`, mutant "root never trimmed" fails it): at most 32 MiB of host-dirty root data between syncs.  Writes cannot bypass the cache on this BFS.

## 5. Not solved here

* The host page famine itself.  When Sony's free pages are gone every host call (read, write, fsync) of the core sleeps in `vm_wait` until the page daemon catches up, and the core cannot make a page.
  The guest can be kept out of it only by leaving the host headroom (a smaller guest, a balloon that follows the host's free pages: docs/PS5_MEMORY_PRESSURE_NOTE.md item 3, not built).
* Process creation under a famine: the native endpoint of a new process (`lkl-spawn` -> `fork1`, the vmspace) still waits for the host's pages; the parent waits for it (the stranded `init` / `systemd` /
  `sh` of session 62).  Only the creator waits, but systemd is the creator of everything.  A pool of pre-forked endpoints would remove it; it is a larger change to `core/proc`.

## 6. Console check (next run)

`blkdiag disk=vda trim` lines (root now trims) and `blkdiag dur ... unsynced_ms` of vda staying under a few seconds during a long write; no `vmwait` windows during Steam shader replay;

`ps5: trail host ... sp=<hit>/<miss> rs=<hit>/<miss>` present and `sp` hits growing; in a famine (`blk hostwait ... wmesg=vmwait` windows) `lease-long ... comm=kthreadd` with `blocked_ms` > 250 ms must be
gone or coincide with a `sp` / `rs` miss.
