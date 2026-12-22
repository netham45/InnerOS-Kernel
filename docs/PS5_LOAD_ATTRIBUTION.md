# Where a Half-Life 2 level load goes (live pf95b collector log, Bazzite guest), and what was changed

Source: the live collector log `collect-pf95b-20261214T222032Z/logs-9530.log` read at compositor uptime 2578 s (HL2, `hl2_linux` pid 22827, running by 1930 s), guest samples (`/proc/vmstat`, `/proc/stat`,
`/proc/pressure`, `guest-procmem`), the core's `blkdiag` windows (15 s), `gpud phase-hist`, `sysprof`, `fsplit`.  Nothing was changed in the guest.  Console numbers are measured; the VM numbers
at the end are a latency model (docs/PS5_SWAP_LATENCY.md), not console evidence.

## The install

`vda` root = 96 part files (the 2 GiB-layout budget), `vdb` swap = 8 parts, guest 5.7 GiB (`mem=6094848K`), balloon `actual=0 lent=0` (no RAM taken), `sysctl.vm.page-cluster=5`.  The guest command
line also carries `lkl_vma_lock=0 blk_read_lanes=2 ps5_unlend=0 lkl_park_fast=0 lkl_lend_once=0` (the install's `cmdline.extra`): the per-VMA fault lock, the 20 read lanes, the cheap unlend, the lock-free
park and the lend-once cut are all **off** on this boot (`fsplit mm ... vma=0/0/0`).  Their measured cost here is small (below), but they are not what the user thinks they are running.

## Attribution

| candidate | numbers (this session) | verdict |
|---|---|---|
| **guest CPU / syscall transport** | 27 k syscalls/s in a load window, transport 1.3-5 us each (`sysprof hist`): ~8 % of one CPU; guest 86-98 % idle, `procs_blocked=0` | not the cost |
| **faults** | 14.4 M faults in 2578 s: `fext total` 194 s over all threads; major 83 k at 0.86 ms (71 s); `mmap_read_lock` slow waits 4994 / 606 ms in total | small; the VMA lock being off costs ~0.6 s of waits |
| **shaders / pipelines** | RADV pipeline compile: 244 pipelines, 3.2 s in the whole session; one `slow pipeline` line (281 ms) | not the cost (guest-side Mesa compile is not visible) |
| **memory** | MemAvailable 1.4-1.8 GiB of 5.7; anon 3.4 GiB (hl2 1.0, steamwebhelper x10 0.73, Discord x7 0.44, steam 0.4, plasma 0.25), swap used 90 MiB of 15 GiB; file pages stolen 5.15 M (19.6 GB) vs anon 23 k (anon scanned 437 k, 5 % taken); `workingset_refault_file` 1.2 M pages = **4.7 GB of the 7.2 GB the guest ever read from disk** | page-cache thrash: two thirds of all disk reads are re-reads of evicted file pages.  Not fixed (see "tried") |
| **disk reads** | `host_preadv`: 0.65 ms idle, 1.25-2.5 ms in the busy windows; in flight 0.6-1.7 (calls x latency / window); `read_queue` 13 us, `read_to_host` 21 us (the core adds nothing); read classes <=16 KiB 0.59-0.74 ms, <=256 KiB 0.69-0.80 ms, >256 KiB 1.4-1.6 ms | **the cost of every sequential load**: latency-bound at queue depth ~1, and a read costs the same up to 256 KiB |
| host writes during loads | 5-7 ms per host pwritev (~180 KiB), `write_queue` 76-167 ms, up to 1.7 GiB written per 15 s in 1776-1870 s (Steam, see below); reads in those windows 1.25-2.5 ms | inflates read latency 2-4x while it lasts |

Windows (15 s): 1780-1870 s is **Steam**, not HL2: `steam` read 2.07 GB in one window (+0.23), `hl2_linux` had not started (iowait 13-58 %, 59 k host reads at 1.4 ms = 83 s of serial read wall in ~92 s,
1.7 GB written).  The HL2 loads: 1930 s (`hl2_linux` read 428 MB in 13 s = 33 MB/s, ~2.6 k host reads = 2.3 s of waiting, guest 98 % idle), 2012 s (248 MB), 2066 s (170 MB), 2161-2190 s (13.8 k + 4.2 k
host reads, 0.65-0.77 ms: 12.5 s of serial read wall in a ~45 s load, iowait 3 %; the per-process counters sampled in that window add up to ~40 MB, so mostly small reads).  `hl2_linux` total: 1.47 GB read from disk, 4.08 GB through `read()`.

**What the log cannot show**: guest *user* CPU.  The guest charges no user ticks (user 0.3 % of 13 CPUs over the whole session; the game threads run on the host), so a CPU-bound loader looks like an idle
guest.  With the disk accounting for 20-30 % of the HL2 load windows and the guest otherwise idle, the remainder is the game's own single-threaded CPU work and GPU waits (`hl2_linux` fence average 12.7 ms,
991 submits) and cannot be split further from this log.

## What was tried

* **Read-ahead** (VM, host read modelled at 0.55-0.85 ms + 1.5 us/KiB, `core-swapin.py SWAPIN_RA`): buffered sequential read of 256 MiB in 64 KiB calls, MB/s at `read_ahead_kb` 32 / 64 / 128 / 256 / 512 =
  **91 / 137 / 241 / 393 / 569**; in 4 KiB calls (an `fread`) 67 / 132 / 230 / 365 / 522.  Random mapped reads (MADV_RANDOM) are unchanged by it (20.6 MB/s, 5,000 touches/s, device volume 69 MB
  for 82 MB used: no amplification).  The kernel stops reading around a file after ~100 net mmap misses, so a random mapped workload pays at most ~100 windows per file.
* **Cold anonymous memory next to a file read again and again** (VM, 1 GiB guest, 450 MiB idle anon, 750 MiB file, 4 passes, `SWAPIN_COLD`): swappiness 10 / 60 / 100 / 180 all re-read the whole file on
  passes 1-2 (192 k pages each, 3.3-3.6 s per pass); the idle anon only starts leaving in pass 2-3 and costs 3.2 s (sw 10) / 7.0 s (60) / 8.2 s (100) to wake again.  **No swappiness setting is a win**: it moves the
  cost from the file re-reads to waking the idle programs.  Left alone (as `docs/PS5_GUEST_MEMORY_TUNING.md` found for squeezed VMs).
* Console-side read cache for the small reads, more read lanes: not needed, the guest only ever has 0.6-1.7 reads in flight.

## Change

`ps5wl_boot_core.c`: read-ahead is **opt-in only**, default unchanged (32 KiB): `PS5WL_READ_AHEAD_KB=N` adds `virtio_blk.read_ahead_kb=N` for a swap-disk guest and a `read_ahead_kb` in `cmdline.extra` wins.
It was first made 128 by default and reverted: the HL2 log does not show a reader limited to 32 KiB (the 1930 s load read 428 MB through ~2.6 k host reads, ~160 KiB each), and the squeezed mapped case that
`docs/PS5_GUEST_MEMORY_TUNING.md` measured (17.4 s at 32 against 48.5 s at 128, on a VM with a free disk) was not re-measured with the console's latency.  What the model does show is only that a plain
sequential `read()` is latency-bound: 91 / 241 MB/s at 32 / 128 KiB.  Host test: `tests/ps5_boot_recipe_host.c` (opt-in variants).

## Not done / next

* On this install: remove the kill switches from `cmdline.extra` (`lkl_vma_lock=0`, `blk_read_lanes=2`, `ps5_unlend=0`, `lkl_park_fast=0`, `lkl_lend_once=0`) unless they are there on purpose; the console cannot be edited from here.
* The thrash (4.7 GB of 7.2 GB read is a re-read) needs more usable memory, not a knob: idle anon (Discord, steamwebhelper, plasma) is ~1.5 GiB of the 5.7.
* Guest user CPU needs a charge-ticks or per-thread-time sampler to separate the game's own work from GPU waits.

## Where a thread waits: the per-thread wait recorder (2026-12-20)

The sampling profiler (pf) shows a thread's CPU and `sysprof` sums every thread's syscalls, so the log could not say where ONE guest thread (the HL2 main thread, ~70 % of its load time unattributed) blocks.
`core/vec/vec_wrec.h` + `core/entry/wrec.c` add an always-on, bounded recorder.  `vec_handle` (the one door of every syscall, fault, trap and signal resume that reaches Linux; the fast tables
answer without Linux and never block) is bracketed by two TSC reads, and the duration is noted in the thread's own record: no lock, no allocation, no print on the thread's side (the record is the
thread's, one writer, plain 8-byte stores; the wake watchdog copies it).  Cost: two `rdtsc`, one cached-slot check and ~25 stores per entry.  1024 thread records (~770 KiB static; a thread takes the
first free one at its first entry and gives it back when its ktask is unregistered; only when all 1024 are live threads' is the coldest by total time of 16 probed slots evicted and counted in `evict=`).
The first console run (pf158, 512 records probed 8 at a time) showed why: 358 live threads thrashed it (claims 13,917, evict 8,341) and the top list was all idle futex / epoll waiters.

Per thread: every entry (count, total, longest); an entry of >= 2^18 TSC cycles (~164 us at 1.6 GHz) also makes a row, in the call's own key: **syscall rows** (number; 6), **futex-wait rows** (address and op; 4: FUTEX_WAIT,
WAIT_BITSET, LOCK_PI, WAIT_REQUEUE_PI, LOCK_PI2 and futex_waitv: a wake is a syscall row, never a wait), **ioctl rows** (fd and request; 3); **faults** are always counted (count, time, longest, address of the longest; a fault
never makes a row); the entry the thread is **in right now** (kind:number, age, first two arguments); a full row table keeps the longest keys (a new key replaces the smallest row when it is longer, the replaced time goes to `other`).
Entries of >= 2^28 cycles (~168 ms) that are not voluntary waits are events in a ring of 64 with the thread, the call and its arguments: the 0.5-1 s stalls one by one.
**Every syscall by number (count rows).** The rows above need an entry of >= ~164 us, so the calls that are short and numerous were invisible: on pf230 the HL2 main thread made 560,000-818,000 entries a 15 s window
(~4 us each: 2-3 s of its `busy_ms`) and no row said which call.  Each record also keeps 6 counters keyed by syscall number (space-saving: a number takes the counter it has, else a free one, else the counter with the fewest
calls, whose count and time it inherits; a number that makes more than 1/6 of the thread's calls always has one, and n / us may exceed the truth by at most what the least counter held), of any length, faults and other
kinds excluded; printed as `c` rows (the 3 most frequent of the window, us).
**32-bit processes.** `hl2_linux` is a 32-bit (i386 table) process: its entries are noted as `1024 + the i386 number` (futex 1264, poll 1192, ioctl 1078, read 1027), with the arguments in **ebx / ecx** (the first
two of the call, as the futex address and op, the ioctl fd and request); the first console run (pf158) read rdi / rsi, which are the 5th / 4th arguments there, and printed its futex waits as `a0=0 a1=<timeout pointer>`.
The row tables key the i386 futex (240 and futex_time64 422), ioctl (54) and futex_waitv the same as the x86-64 ones; `s` rows of an i386 call print `nr=1024+number`.
**Idle vs busy.** A voluntary wait (futex wait ops, epoll_wait / pwait / pwait2, poll / ppoll / select / pselect6, nanosleep / clock_nanosleep, pause, wait4 / waitid, rt_sigtimedwait / sigsuspend, accept / recv /
semop / msgrcv / io_getevents and the ia32 equivalents) is a thread with nothing to do, **whatever its length**: its time is `wait_total` (printed `wait_ms`), is ranked out of the thread's busy time and is no ring event
(Steam's 200-250 ms futex timeouts filled the ring with 36,000 events).  A first version counted only waits of >= 42 ms as idle and left shorter ones (a thread waiting for another) as busy; the first pf226 HL2 window showed
why that was wrong: event loops (pipewire, steamwebhelper, lkl) and the game's job-pool threads wait in calls of 1-20 ms, 5,000-30,000 a window, so every one was "busy" 15 s of 15 s with `wait_ms=0`, and hl2_linux's three
pool threads (futex waits of ~21 ms on 57f9ec60/64, a poll of ~21 ms) sat above its main thread, which was not listed at all.  What a thread waits FOR is kept in its futex rows.  **Parked reads.** Threads blocked for the whole
window in `accept4` (nr 288) and `read` (a command pipe) ranked as busy: accept / accept4 / recvfrom / recvmsg / recvmmsg / semop / msgrcv / io_getevents are voluntary waits, and one `read` / `readv` entry of >= 2^30 cycles
(~0.67 s) is idle time too (parked in its pipe), though it stays an event of the stall ring (a file read that stalls 1 s is a stall); an ioctl never is (that is the GPU wait to find).

Printed from the wake watchdog's 250 ms tick (the core trail's thread, independent of the guest), at most 16 lines a tick:

```
ps5: wrec win seq=N ms=15000 live=<records> busy=<threads with busy time in the window> busy_ms=<their busy total> top=<8 ranked + up to 3 main threads> claims= evict= slow=<ring events so far> qdrop=
ps5: wrec t seq=N tid= tgid= <comm> busy_ms=<non-wait time this window> wait_ms=<voluntary wait time this window> usr_ms=<window - busy - wait> n= max_ms=<longest ever> cum=0|1 flt=<n>/<ms>/<longest ms>@<addr> other=<ms> cur=<kind>:<nr>/<age ms>/<a0>/<a1>|-
ps5: wrec s seq=N tid= nr= n= ms= max_ms=            (its 3 longest syscalls of the window)
ps5: wrec c seq=N tid= nr= n= us= max_us=            (its 3 most frequent syscalls of the window, of any length)
ps5: wrec f seq=N tid= addr= op= n= ms= max_ms=      (its 2 longest futex waits; op 256 = futex_waitv)
ps5: wrec i seq=N tid= fd= req= n= ms= max_ms=       (its 2 longest ioctls)
ps5: wrec m tid= mig=<cpu>/<ccx> vmig= yld= same=<n>/<us> ccx=<n>/<us> xccx=<n>/<us>      (where it ran, this window)
ps5: wrec slow tid= tgid= <comm> k= nr= a0= a1= ms= ago_ms=      (an entry of >= 168 ms, at the next tick)
```

`m` lines answer whether a thread's migrations cost it cache.  A user interval is the time between two recorded entries (calls answered by the lease-free fast paths, preemption and time off the CPU are inside it).  It is classed by the physical CPU the entry that ends it finds the thread on against the CPU the entry before found it on: `same`, `ccx` (another CPU of the same CCX; 0-7 and 8-15 are the two) or `xccx` (the other CCX).  `mig=` is CPU changes / CCX changes, `vmig=` entries that ended on another vCPU than the one before, `yld=` entries that returned to user mode with the host reschedule flag set.  A longer mean interval in `xccx` than in `same` for one thread is the cost of the move, but an interval with time off the CPU is longer too: check `run_ms` (`x` line) against `usr_ms`.

`t` lines are the 8 threads with the most BUSY time (time in entries that are not voluntary waits or parked reads) since the previous window (longest first), then the MAIN thread (tid = tgid) of the process of each of
them when it is not among them (up to 3: the game's main thread spends its window in user code and short waits and is not the busiest in syscalls); their rows are the window's against a copy of that thread's record kept
from the previous window (cum=1: the thread is listed for the first time, its rows are since it started).  An entry is noted when it ENDS; the printer therefore credits the window with the part (in the window) of the
entry the thread is in at the print, as busy or wait time by its kind, and takes that back when the entry ends (a thread blocked a whole window in one call is all `busy_ms` or all `wait_ms`: before this, pf233 printed
`usr_ms=15060` for threads parked in futex_waitv for minutes); a listed thread's `cur` shows what it is in at the print (`cur` is last on the line so a cut line loses only it).  `busy_ms` = time in calls that are not waits (ioctl, read, mmap, ...) and faults; `wait_ms` = time in voluntary waits;
`usr_ms` = the window minus both = time OUTSIDE any entry into Linux = the thread running its own code (or not scheduled).  How to read a load: find `hl2_linux`'s main thread (tid = tgid), look at `usr_ms` (the game's own
CPU), `wait_ms` and its `f` lines (which futex address, and how long: an address that is a guest mutex/condvar waits for another thread: look at the `t` lines of the other threads), its `i` lines (DRM ioctl requests: GPU
waits), its `s` lines (read/pread/mmap: disk and memory waits), its `c` lines (the numerous short calls) and `flt=` (page-fault wait, the guest's own faults).
**First console read (pf230, kernel pf165; HL2 loaded at 4,615-4,670 s, then SEGV in MatQueue0).** The game's main thread is `tid=9909 tgid=9909` and its comm printed `lkl` in all four windows (the name is the host
thread's, not the guest's; the pool thread of the same process printed `hl2_linux`, so a search for `hl2_linux` finds only the pool threads, as in pf226): find the main thread by tid = tgid.  Its four windows (seq 47-50, 15 s each):
usr 12.1 / 4.7 / 6.8 / 5.6 s, busy 1.0 / 3.3 / 7.2 / 2.9 s, wait 1.9 / 7.1 / 1.1 / 6.6 s: about half of its time in its own code (the game and the guest Mesa), a quarter in Linux, a quarter in voluntary waits (futex
56b1137c / 56b11380 of 110 ms at most, 5-7 s of poll with 13.7 ms a call in seq 50, clock_nanosleep of 1 s).  What Linux was busy with: virtgpu WAIT (`i fd=15 req=c0086448`: 2,809 calls / 1.8 s in seq 49, 1,262 / 1.4 s in
seq 50, a third of the first -EBUSY), `read` (1,843 calls / 1.9 s in seq 49), page faults (114,286 / 1.3 s in seq 49), resource create (`c0386444`: 144 / 0.25 s); the rest of 3.3 s (seq 48) and ~2 s (seq 49) was
hundreds of thousands of short entries no row named: the reason for the `c` rows.  Unproven until they are read.
Host tests: `tests/core_wrec_host.py` (the record logic, the pool, the wait classification, parked reads, the main threads and the printer, 42 mutants killed) and `core/vec/test/vec_host.c` `t_wrec` (the real dispatcher:
rows from a slept syscall, futex, ioctl, fault, a 300 ms epoll_wait that is idle time and no ring event, a 300 ms pread64 that is a ring event, the record freed at unregister).
