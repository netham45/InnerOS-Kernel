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
  that share a part file wait together.  The core cannot release a Sony lock; it keeps the number of host calls in flight bounded (6 blocks of reads and 2 writes over all disks, docs/PS5_BLK_WRITEBACK.md) and the guest's dirty data bounded.  The only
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
* **The swap stall freezing `timer` / `spin` / `tmpfs` / `rootrd` while every CPU token was free: found and fixed in `kernel/arch/lkl/kernel/ext_user/uaccess.c`.**  It was not the host (the `lkl-fzwatch`
  thread, `blk_freeze_watch=1`, kept its 100 ms beat and the guest clock kept running; `eptwatch` at 1.5 s named no stranded endpoint; the famine-gate trace showed no gate under the control lock or a
  token), it was the guest's `mmap_lock`.  Hung-task reports of the freezing runs (`T4-3`): the stuck `timer` thread sat in `sys_clock_nanosleep -> get_timespec64 -> raw_copy_from_user ->
  lkl_ext_user_cached_address -> __lkl_ext_user_map_page -> down_read` (rwsem slow path), every other thread of the process in `lkl_kernel_page_fault -> down_read` or a syscall copy, and the threads of
  the same process that held the lock in `pageout -> swap_writepage -> wbt_wait` (direct reclaim, the swap disk stalled).  Every user-memory access of the guest, a one-byte read included, took
  `mmap_read_lock` (the translation of a user address to a kernel-addressable page needed it; the uaccess cache is reset at each syscall entry, so each syscall's first access misses): one thread
  holding `mmap_lock` for write while it sleeps in reclaim (`fork` -> `dup_mmap` allocates page tables and VMAs under it) stopped every other thread of the process at its next syscall touching user memory.
  A native Linux thread that only sleeps never takes the lock.  `lkl_ext_user_map_lockless` now serves a present, accessed (and, for a write, writable and dirty) ordinary RAM page from the page table under
  the PTL alone, which the existing path already retains through the transfer; the cache-hit path only try-locks.  Anything else (swap / none PTE, a PMD leaf, window, hostshm and host-physical
  PFNs, a write to a read-only PTE) falls back to the mmap_lock path as before.  Proof (swap, famine=1, 8 s stalls x3, 4 vCPUs, the reproducer froze `timer` in about 6 of 10 runs: 2.7, 3.9, 10.6, 6.5, 3.3,
  3.5 s ...): with the fix `timer` max in window 13, 32, 20 ms and `tmpfs` / `rootrd` 0-10 ms (3 of 3 runs that completed), and the mm fixtures (`core-mm4k.py`: page_probe, cow_stress, fork_race,
  fault_loop, futex_mmap_race, shared_dirty_race, ...) pass, 332 assertions.  What still waits during a stall is what needs memory or faults: `alloc`, `thread`, `fork`, `exec`, `tmpfs` writes (one 8.9 s) and
  a `spin` thread that page-faults while a `fork` of its own process holds `mmap_lock` for write (`lkl_kernel_page_fault -> down_read`; the per-VMA first step cannot lock a VMA that fork's dup_mmap has
  write-locked), the same as native Linux with a stuck swap disk.

### The root disk's host dirty data (the Steam shader-replay freeze)

The part files are opened `O_DIRECT` (since cd441d730, 18 Dec; `docs/PS5_BLK_PATH_ANALYSIS.md` "no O_DIRECT seen" predates it).  BFS honours `IO_DIRECT` for reads only (`B_NOCACHE|B_RELBUF` after the
copy-out, still a transient 64 KiB `getblk` buffer per read); writes ignore it and stay delayed-write dirty buffers in Sony's buffer cache.  The core bounded that for swap only (`file_trim_dirty`, fsync at
32 MiB); a root disk waited for the guest's FLUSH, and the guest FLUSHes only at a journal commit or an fsync.  Steam's shader replay (about 7 GB at 30-50 MiB/s for 190 s) therefore filled the host buffer cache
with dirty root buffers, free pages ran out (`vmwait` at 330-354 s), and every host call then slept in `nsid1_wa`, `a53iowcm`, `BfsGrabF`, `BfsClSs2`, `getblk`.  `file_trim_dirty` now covers every writable disk
(`dev_blk_file.c`; host test `t_root_trimmed`, mutant "root never trimmed" fails it): at most 32 MiB of host-dirty root data between syncs.  Writes cannot bypass the cache on this BFS.

### The host pool that runs out bounds the dirty limits (host op `host_dirty_cap`)

The pool whose allocations sleep in `vmwait` is VM domain 0: an ordinary page allocation there succeeds while `free + cached > reserve` (the counters `+0x80`, `+0x94`, `+0x74` of `vm_page_alloc`, both
firmwares) and sleeps otherwise.  `core/target/ps5/ps5_hostbe.c` `lkl_target_host_d0` reads them (plain loads, no lock, never sleeps), and `core/host/host.c` `host_op_dirty_cap(bytes)` (a host op,
`lkl_host_operations.host_dirty_cap`) turns them into a limit: unchanged while the pool has anything above its reserve, or when the counts are unknown (FreeBSD tier); an eighth (never below 1 MiB, never
above the caller's own figure) when it has nothing.  The counts are cached for 100 ms.  Before, the free pages of every domain were summed and compared with 64 MiB and 512 MiB, lines the famine in domain 0
never reached.  No line above zero is chosen: a session with a famine must show how `d0=` and `d0lo=` move before it.  One caller:

* the guest: `kernel/mm/page-writeback.c` `domain_dirty_limits` applies it to `vm_dirty_bytes` and `dirty_background_bytes` (32 MiB / 8 MiB by default, or the sysctl values), so `nr_dirty_threshold` falls as the
  console's pool runs out and the guest throttles its writers.

The core's disk trim (`dev_blk_file.c` `file_trim_dirty`, 32 MiB, every writable disk) is not scaled: a smaller line meant more fsyncs exactly when each one was slowest (pf276: from 9-30 ms to 0.4-1.2 s).

The trail's `host` line carries `d0=<free>+<cached>/<reserve>/<system-class threshold> d0lo=<lowest free+cached-reserve since the last line> tight=<limits tightened>` (16 KiB pages).

Tested: host test `test_dirty_cap` (`tests/core_host_ops_host.c`: unknown / plenty / cached pages count / at the reserve / 1 MiB floor) and `t_trim_ignores_host_free_pages` (`dev_blk_trim_host.inc`: with the op
reporting an eighth the same writes still trim once).  Test blobs take `host_d0_short=1` (the pool reports nothing above its reserve) and `host_d0_stall_short=1` (the same inside the stall
model's windows).  The cost is throughput under writers, once the limit applies: a 60 s fs load wrote 89.7 GB at 32 MiB and 21.0 GB at 4 MiB.  [INFERENCE] The counters are read only on the PS5: nothing
in the VM exercises `lkl_target_host_d0`.

### Process creation: pre-forked children (`core/proc/proc_core.c`)

A guest `fork` / `clone` of a new process waited for `lkl-spawn`'s `fork1` (kstack, vmspace, pmap pages) and so, in a famine, for the host's pages: the stranded `init` / `systemd` / `sh` of session 62.
Now `lkl-fork` (a kthread of the kproc) keeps `PROC_SPARES` (8) RFSTOPPED children parked (`fork_stopped_child`: fork1, PASID given back, credentials set, nothing else), and `do_fork` takes one
(`spare_take`; a miss forks as before).  `lkl-fork` and a missing `do_fork` call `fork1` one at a time (`fork_gate`: the PASID table is read by fork1 and returned before the next).  Parking starts once the
kproc catches signals (the first creation).  A parked child is not a live process (`live` does not count it, nothing lists it).

Disposal: `spare_drain` (first thing in `lkl_proc_fini` and in `proc_dead_sweep`) closes parking and `spare_dispose`s every parked child: it gets `spare_exit` as its fork handler and a run-queue slot, so it
runs `exit1` as the plain FreeBSD process it still is, and `nstray` makes `lkl-reap` (and `proc_fini`, `proc_dead_sweep`'s reaper check) wait for the zombie, which the reaper frees without a live record.
The assignment named a leak of stopped children in `spawn_fail`; there is none: every failure after `fork1` returns is a child that is already gone or not the unborn state `fork1` hands over
(`pinned != p2`, `td_state != 0`), and `lkl_endpoint_start`'s own failure runs `exit1`; `spare_dispose` declines the same cases.

Tests (host, `core/proc/test`, 11.4 and 14.4 layouts, `LKL_CORE_TEST` 0 and 1, ASan+UBSan, `--native-vm-retry`): `t_prefork` - two parked, fork1 asleep (the model of a famine), two guest forks are served and
`fork1` is not reached by them, the pool refills when fork1 returns, `lkl_proc_fini` disposes the parked ones and every child the kproc made is reaped.  Every other test runs with `proc_test_spares = 0`.
VM (`blk_stall_famine=2`: only page-sized allocations, kthread creation and `fork1` wait for the window; `diskstall-forkB1` pool on vs `forkB0` `proc_spares=0`, ext4 disk stalled 8 s x3): the probes that do not
create processes (timer, alloc, thread, tmpfs, rootrd, otherfs) are unaffected in both (max in window < 75 ms); `fork` completed 218 times in the windows against 137 and `exec` 45 against 28, with one fork /
exec held 7.6 s against two.  The pool buys the first few creations of a stall, no more: once the parked children are used `fork1` sleeps with the host.  Thread creation (`proc_new_thread`) is not covered.
Production has no switch (AGENTS.md: fixes are unconditional); `proc_spares=0` exists in test blobs only.

### The uaccess stress (`stall_probe uastress`, probe token `uaccess`)

Checks the lockless user-copy path of `kernel/arch/lkl/kernel/ext_user/uaccess.c` (`lkl_ext_user_map_lockless`) against every change a page can undergo.  Threads copy to and from user memory with
`pread` / `pwrite` / `preadv` / `pwritev` / `futex` (private and shared) while other threads `mprotect` (PROT_READ <-> RW), `madvise(PAGEOUT / COLD / DONTNEED)`, `munmap` + `mmap(MAP_FIXED)`, `mremap` away and back,
`fork` (COW) and write `compact_memory`, under the swap scenario's memory hog.  Region A (anonymous) is written only by the kernel, region B is a private file mapping whose page p is a function of p and is never
touched by a user thread; each call must return the full length with exactly the right bytes, a short count whose prefix is right, or EFAULT (futex: its documented results), and a SIGSEGV or SIGBUS anywhere is
a defect.  The fork check: the child's COW snapshot equals what the parent wrote, a kernel write into the child's COW page reads back zero, and the parent's page is unchanged afterwards.  A failed or short
kernel write may leave a page half-written (it was protected mid-copy, as on any Linux), so only a full read is checked.
* Oracle: native Linux (workstation, 30 s): 0 violations in 10.3 M reads, 4.5 M EFAULTs, 80 k futex waits, 1428 forks.
* Old kernel (`dstall18`, every copy under mmap_lock) vs the lockless path (`dstall21`), swap scenario, 66 s, 3 runs each: 0 violations in all six; per run 2.4-2.8 M of each of read / write / readv / writev, 1.4-1.6 M EFAULTs
  on read-only slots, 5.2-5.9 M file-mapping reads, 0.9-1.1 k forks, 280-420 k page migrations (`pgmigrate_success`), 0.9-1.3 M swap-ins and 1.1-1.5 M swap-outs, 5-7 k PAGEOUTs, 12-23 compaction stalls.
* Sensitivity (mutant `dmut1`: the lockless path without its write-permission check): every fork run reports `fork-parent-page-changed` (948 of 948 forks; the kernel wrote through a COW-shared PTE into the parent's
  page) and `read_efault` collapses from 1.5 M to 201 (the kernel wrote into read-only pages).  The fixture therefore sees the failure the check exists for.
* Not covered: THP-backed pages (the lockless path falls back on a leaf PMD), the PS5 kernel, and stalls of the disk at the same time (`DISKSTALL_STALL_MS=0` here).

## 5. Not solved here

* The host page famine itself.  When Sony's free pages are gone every host call (read, write, fsync) of the core sleeps in `vm_wait` until the page daemon catches up, and the core cannot make a page.  The
  dirty limits above keep the guest from causing it with writes; a guest that fills the host some other way (RAM it holds, the GPU) is not bounded by them, and the guest's GPU pages (docs/PS5_GPU_GUEST_MEMORY.md) are donated RAM
  the GPU server maps, not pages returned to Sony's pool.
* Thread creation under a famine: `proc_new_thread` -> `kern_thr_new` makes the thread in the creator's own FreeBSD process, so a parked spare cannot serve it.

**What direct memory costs domain 0 (10.60 image, static).**  Claiming a segment (`0x403b10`) takes one UMA / `malloc` node; mapping it takes a `vm_map` entry (`vm_map_insert` `0x317370` ->
`uma_zalloc` `0x47b440`); `dmem_pmap_enter` `0x40c6c0` -> `0x8f2d80` reaches no allocator: its table pages come from the fixed page-table pool (`0x8f7460`), and the pages are unmanaged (no
`vm_page`, no pv entry).  So the cost is per allocation and per mapping, not per page, and a large game allocation does not by itself empty the pool.

**Why O_DIRECT reads still wait.**  BFS has no raw read path (no `rawread` code or strings): every read goes through `getblk` -> `allocbuf` -> `vm_page_grab`, and with `IO_DIRECT` the buffer's pages
are released after the copy (`B_RELBUF`), so each read allocates again and sleeps in `vm_wait` while domain 0 is empty.

## 6. Console check (next run)

`ps5: trail d0rec+0 ...` / `d0rec+44 ...` (every 15 s, and in a deep dump) are the 34 words of domain 0's counter record from its reserve word (+0x74): +0x80 free, +0x94 and +0x9c as in `d0=`, the rest
the wire, active, inactive and laundry counts.  Compare a line taken while `d0lo` is at or below 0 with a healthy one from the same boot: the field that grew names what took the pool.

`blkdiag disk=vda trim` lines (root now trims) and `blkdiag dur ... unsynced_ms` of vda staying under a few seconds during a long write; no `vmwait` windows during Steam shader replay;

`ps5: trail host ... sp=<hit>/<miss> rs=<hit>/<miss>` present and `sp` hits growing; in a famine (`blk hostwait ... wmesg=vmwait` windows) `lease-long ... comm=kthreadd` with `blocked_ms` > 250 ms must be
gone or coincide with a `sp` / `rs` miss.
