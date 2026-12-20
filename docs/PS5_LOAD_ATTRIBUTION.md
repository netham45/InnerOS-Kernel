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

`ps5wl_boot_core.c`: a swap-disk guest gets **`virtio_blk.read_ahead_kb=128`** on the BOOT command line (it was 32, set on a VM whose disk answered in microseconds; 128 is the kernel's own default).  Kill
switches: `PS5WL_READ_AHEAD_KB=32` or `read_ahead_kb` in `cmdline.extra` (which wins).  VM effect on a latency-bound sequential read: 91 -> 241 MB/s (2.7x) at 64 KiB calls, 67 -> 230 (3.4x) at 4 KiB; a 1.47 GB
HL2 read volume at the observed ~30-90 MB/s would take 16-50 s, at 240 MB/s ~6 s.  Host test: `tests/ps5_boot_recipe_host.c` (three variants, three mutants fail it).

**Trade-off, stated plainly:** `docs/PS5_GUEST_MEMORY_TUNING.md` found 32 KiB 2.8x faster than 128 KiB for a squeezed *mapped random + streaming* workload in a VM with a free disk.  With the console's read latency
a larger window is worth 2.7-3.4x on every sequential read, and the kernel's miss counter limits what a random mapped file wastes, but BL4 (mapped paks, squeezed guest) has not been re-measured with it.  If BL4 loads
get worse, `virtio_blk.read_ahead_kb=32` in `cmdline.extra` restores the old behaviour.

## Not done / next

* On this install: remove the kill switches from `cmdline.extra` (`lkl_vma_lock=0`, `blk_read_lanes=2`, `ps5_unlend=0`, `lkl_park_fast=0`, `lkl_lend_once=0`) unless they are there on purpose; the console cannot be edited from here.
* The thrash (4.7 GB of 7.2 GB read is a re-read) needs more usable memory, not a knob: idle anon (Discord, steamwebhelper, plasma) is ~1.5 GiB of the 5.7.
* Guest user CPU needs a charge-ticks or per-thread-time sampler to separate the game's own work from GPU waits.
