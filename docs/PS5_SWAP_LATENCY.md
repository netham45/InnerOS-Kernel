# Swap-in cost against a console-like host read: concurrency, read-ahead, and where the host time goes

BL4 wants more memory than the guest has, so it swaps; a swap-in is a synchronous guest page fault that waits for one host read.  On the console that read is 0.5 ms (<= 16 KiB) to 1.5 ms
(~256 KiB), 0.6-2.4 ms in the BL4 log, with 1-3 reads in flight (`docs/PS5_BLK_PATH_ANALYSIS.md` section 7); a native NVMe does a 4 KiB read in ~0.08 ms at queue depth 32+.  This note is what the
LKL VM shows with the host read time modelled, what was changed because of it, and what could not be tested here.  **Nothing in it ran on the console.**

## Method (reproducible on kvmhost, slot 4)

* `core/dev/dev_blk_file.c` `file_test_read_delay` (core-test blob only, never a release): guest command line `blk_read_delay_us=N blk_read_jitter_us=J blk_read_kib_ns=K blk_read_delay_unit=U` make
  every host read of disk unit U (0 = vda) sleep `N + U(0..J) us + K ns per KiB` on its worker.  The real workers, read lanes, virtqueues (one per vCPU) and the guest's block layer are in the path;
  only the device time is modelled.  Used below: `500 + U(0..1000) us + 4 us/KiB` (4 KiB read 0.5-1.5 ms, 128 KiB read 1.0-2.0 ms), unit 2 (vdc).
* `fixtures/blk_probe.c swapin` + `scripts/core-swapin.py`: make a swap device of vdc, fill N MiB of incompressible anonymous memory, `MADV_PAGEOUT` it until `mincore` says < 1 % is resident
  (clean swap-cache copies are mapped and paged out again, otherwise the touch phase is minor faults), then T threads touch every page once; zswap off.  Patterns: `seq`, `rand` (random permutation),
  `run16` (random 16-page runs), `slotseq` (pages evicted one by one in a random order and touched in that order: consecutive swap slots, scattered addresses).  Reports pages/s, touch latency,
  `pswpin`, `swap_ra`, `swap_ra_hit`.
  `SWAPIN_DELAY_US=500 SWAPIN_JITTER_US=1000 SWAPIN_CMDLINE="blk_read_kib_ns=4000" python3 scripts/core-swapin.py --slot 4 --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1024 --smp 4 --ncpus 4 --output artifacts/swapin.jsonl`
  (private core: `python3 core/build/private.py --name N --core-test 1 --target freebsd --smp 1`).  4 vCPUs, 1 GiB guest, 128 MiB per run (64 MiB for the concurrency runs).

## 1. Concurrency

| | threads | pages/s | mean touch | |
|---|---|---|---|---|
| QD1, random | 1 | 876 | 1.14 ms | one miss = one host read; 0.9 k/s is the ceiling of a single faulting thread |
| 16 faulting threads, 5 host workers (plain disk, before) | 16 | 4,700 | 3.4 ms | 5 workers x 1/1.07 ms: the guest has 16 outstanding, the core serves 5 |
| 16 / 32 / 64 threads, `blk_read_lanes=2` (7 workers) | | 6.8 k / 6.8 k / 6.8 k | 2.3 / 4.7 / 9.4 ms | saturated at 7 |
| 16 / 32 / 64 threads, 20 read lanes (25 workers) | | **15.0 k / 24.1 k / 24.3 k** | 1.05 / 1.30 / 2.6 ms | 16 threads: no queueing; 32+: saturated at 25 |

* **virtio-blk is already multi-queue**: `boot.c` gives every disk `ncpus` queues (`nqueues = bargs.ncpus`, `VIRTIO_BLK_F_MQ`, depth 1024 each, the guest's per-queue depth 64): the guest path is not
  the limit (`docs/PS5_BLK_GUEST_PATH.md`: 25-30 us per request, 65 k requests/s).  Nothing to add there.
* **The core's host-read concurrency was the limit** once the guest has more than a few threads faulting: a plain disk ran 5 host calls (4 bulk + the short-read worker), a striped one 7-8 writers + 2
  read lanes.  `DEV_BLK_READ_LANES` is now 20 and applies to every disk (`dev_blk.c` `blk_read_lanes`; `blk_read_lanes=N` on the command line overrides it, 2 = the old striped value): up to 25
  (plain) / 28 (striped) reads at once, limited by the 32-bit idle word of the workers.  The lanes are read-only; the writer caps (`DEV_BLK_STRIPE_HOST_CALLS`, `writer_limit`, which the PS5 crash
  history is about) are untouched.  Sub-block reads that fill a cache image are still bounded by `FILE_READ_FILLS` (10) so the image cache's sizing proof holds; a read beyond it goes to the host for its
  own bytes, as it does when no slot is free.
* **Unproven on the console:** that Sony's BFS serves 20+ concurrent reads at the same per-call latency.  The BL4 log only ever had 1-3 in flight, and the measured BFS ceilings are for writes.  If
  read latency rises with depth there, `blk_read_lanes=` is the knob (no rebuild: `cmdline.extra`).

## 2. Read-ahead (page-cluster)

Pages/s, 128 MiB, `vma_ra` at the kernel default (virtual-address read-ahead), model above:

| pattern | threads | page-cluster 0 | 3 (stock) | 5 |
|---|---|---|---|---|
| seq | 1 | 876 | 6,058 | **17,235** |
| seq | 4 / 16 | 3.4 k / 4.7 k | 22.8 k / 29.9 k | **39.1 k / 75.6 k** |
| run16 | 1 / 4 / 16 | 876 / 3.4 k / 4.7 k | 5.1 k / 19.1 k / 24.9 k | **9.9 k / 33.5 k / 43.9 k** |
| rand | 1 / 4 / 16 | 872 / 3.4 k / 4.7 k | 877 / 3.5 k / 4.7 k | 874 / 3.5 k / 4.7 k |

* The window adapts to the hit rate: for random faults `swap_ra` is 90-260 reads in 32,768 (<= 0.8 %), so a larger ceiling costs nothing.  Sequential faults read 128 KiB per fault (one request
  after merging).  page-cluster 4 (seq, 1 thread): 10.6 k, between 3 and 5.  Not shipped: the setting belongs to the guest distribution, and it also applies to the distribution's own swap devices (zram).
* `vm.page-cluster` is not the only dial.  With `/sys/kernel/mm/swap/vma_ra_enabled=0` the kernel reads by swap slot (pages evicted together) instead of by address:

| 1 thread | vma_ra on (default), pc 5 | vma_ra off, pc 3 | vma_ra off, pc 5 | vma_ra off, pc 6 |
|---|---|---|---|---|
| seq | 17.2 k | - | 17.1 k | **24.9 k** |
| run16 | 9.9 k | - | 16.5 k | - |
| slotseq (slots consecutive, addresses scattered) | **877** (no benefit) | 6.2 k | 17.1 k | - |
| rand | 874 | - | 887 (736 read-ahead reads in 32,768) | - (4 threads, pc 6: 3,597 vs 3,502) |

  Slot-order read-ahead wins where the pages that were evicted together are touched together; address-order wins where neighbours in the address space are.  Which one BL4's heap does is not in
  the logs, so `vma_ra_enabled` stays at the kernel default; it is a one-line `cmdline.extra`/sysfs experiment once there is a console run to decide it.  (The 4-thread slotseq rows are not
  usable: every thread's pages are scattered over the whole region, so any read-ahead is eventually useful in a full-coverage benchmark.)

## 3. Where the host read time goes (BL4 `blk hostwait`, static reading of the 10.60 image)

Console samples (live pf95b log): a host read sleeps on `BfsClSs2` 34-74 % (BFS waiting for a block read it queued), `bfstmpbu` 30 % (waiting for a BFS temporary buffer), `BfsIpInd` 13 %
(waiting for an indirect block), `nsid1_wa` 8-12 % (the NVMe wait), `getblk` 7-30 %.  New, from the image (`kernel_1060.bin`, nothing run, [INFERENCE] as to how often it happens):

* `0xb351a0` is BFS's block-map lookup (file block -> device block).  The inode's `+0xc8` is the map kind: 1 = 32 direct entries (files up to 2 MiB), 2 = single indirect, 3 = double indirect.  A
  block is 64 KiB (`shl 0x10`).  For kind 2, entry `block >> 14` of the inode names a **64 KiB leaf block** holding 16,384 four-byte entries, i.e. **one leaf maps 1 GiB** of the file.
* The leaf is read with a temporary buffer from a fixed pool (`0xca7aa0`; its wait is the `bfstmpbu` wmesg), a 64 KiB NVMe read (`0x8a6e00`, the `nsid1_wa` wait; the wait for it on another
  thread's read is `BfsIpInd`), and then kept: `0xb39110` stores it in a per-inode cache of **two windows** (`+0x170..` and `+0x198..`, window start `block & ~0x3fff`, length `0x4000` blocks), under a
  global LRU of 128 inodes (`limit` 128 in the live image's data).  `0xb38ff0` is the lookup.
* So random reads inside a file that spans more than **2 GiB** miss that cache with probability (leaves - 2) / leaves and pay an extra 64 KiB read plus a temporary-buffer wait on top of the data
  read: a 4 GiB part misses half the time, an 8 GiB one three times in four.  Stripe parts are `ceil(size / 8 GiB)` (minimum 8, `LKL_BOOT_STRIPE_MAX_PART_BYTES`, `ps5wl_boot_core.c` `expected`):
  **the swap set (8 parts) is under the line while the swap is <= 16 GiB (1.5 GiB per part at 12 GiB)**; the root set of the BL4 log has **40 parts** of up to 8 GiB, i.e. up to 8 leaves per part
  against two cached windows.  That fits the 43 % of read wait that is `bfstmpbu` + `BfsIpInd`.
  **Corrected 2026-12-29:** the second place only takes maps of type 2 (the upper level of a kind 3 file), so a file has **one** window of 1 GiB, and a 2 GiB part misses too.  The core now keeps
  copies of the maps and hands them back (`docs/PS5_BLK_WRITEBACK.md`, "Block maps").
* **Limit found on the console (pf197):** a 320 GiB root made as 160 parts of 2 GiB plus swap wedged the install: from ~2 minutes in, every host write stayed asleep in BFS (`bfstmpbu`, `BfsClSs2`,
  `nsid1_wa`, `a53iowcm`), `blkdiag` froze with `running_calls=7 posted=24 deferred=16`, no host call completed for over 46 s.  That is more than the 128 files the map cache holds; the core now refuses
  more than `LKL_BOOT_STRIPE_MAX_FILES` (120) part files at BOOT, the launcher keeps a root to 96 files (part size grows from 2 toward 8 GiB: 320 GiB = 96 parts of ~3.3 GiB), swap to 16, growth to 104 in all.
  The mechanism of the stall is not proven (the 128 limit is a static reading); the count is.
* The lever, **done as a layout** (launcher + core, console A/B still to do): new installs, imports, grown sets and swaps larger than 16 GiB use parts of **2 GiB**, or the smallest size that keeps the file budget (feature `disk_stripe_v2`).
  A set's part count is `ceil(size / 2 GiB)` (minimum 8) instead of `ceil(size / 8 GiB)`; the core's validators (`ps5wl_boot_core.c`, `dev_blk_file.c`) accept every count from that of 8 GiB parts to that of 2 GiB parts
  (`lkl_boot_stripe_parts_ok`, `lkl_core_abi.h`), so existing installs boot unchanged; the launcher records a set's part size as `part` in its layout and refuses a 2 GiB layout on a bundle
  without v2.  2 GiB is the size at which a part is exactly two cached windows; smaller is worse because the cache is also capped at 128 files (one file per 2 GiB: 128 x 2 GiB = 256 GiB of parts
  cached at best; a 320 GiB root as 160 parts would still miss on its tail, 1 GiB parts would cache only 128 GiB).  Console test: a new BL4 install, compare `blk hostwait` `bfstmpbu` /
  `BfsIpInd` shares and `host_preadv` averages with the 40-part root of the pf95b log.

Not found, and why: a faster read API.  The core already reads with `kern_preadv` on `O_DIRECT` files, zero-copy into guest memory; BFS marks `IO_DIRECT` buffers `B_NOCACHE|B_RELBUF` after the copy
(`docs/PS5_BLK_WRITEBACK.md`), so nothing is cached host-side.  Raw NSID1 access (`0x4ff010`) exists, but block allocation belongs to BFS, and `/dev/ssd0.swap`/`.swapx2` are the system pager's devices:
neither is safe without a console experiment (`docs/PS5_SWAP_RE.md`).  Sony's own page-level swap (64 KiB bios, rounds of 12) is the system pager's path; the guest's swap file is a BFS file read through
`kern_preadv`, so that fact does not apply to it, though page-cluster 4-5 (64-128 KiB, merged) matches it.

## 4. What changed

| change | where | default | switch |
|---|---|---|---|
| 20 read-only host workers per disk (plain and striped) | `core/dev/dev_blk.c`, `dev_internal.h` | on | `blk_read_lanes=N` |
| a swap disk writes on one queue of 64 requests and reads on the others: a read never waits for a write's tag | `kernel/drivers/block/virtio_blk.c` | on | |
| a page fault without a free page reclaims with no lock held | `kernel/mm/memory.c` `vmf_make_room` | on | |
| a thread that sent pages to the swap disk waits for those instead of sending more | `kernel/mm/vmscan.c` `wait_for_swap_out` | on | |
| a page fault waits only for an invalidation of its own address | `kernel/arch/lkl/kernel/ext_user/inval_ranges.h` | on | |
| test-only host read latency model | `core/dev/dev_blk_file.c` (core-test blob) | off | `blk_read_delay_us=` ... |
| swap-in probe and driver | `fixtures/blk_probe.c swapin`, `scripts/core-swapin.py` | | |

Host tests: `core/dev/test/run.sh -DLKL_CORE_TEST=1` (`t_read_lanes_plain_disk`: peak 25 host reads on a plain disk; the nworkers and short-read-backlog expectations moved to `5 + DEV_BLK_READ_LANES`;
a mutant restricting the lanes to striped disks fails two checks).

## Open

* Console: reads at depth 10-25 (does BFS hold its latency?), `vma_ra_enabled`, and the 2 GiB part experiment.  The model is `0.5-1.5 ms` flat: a
  device that slows down with depth would show less of the concurrency gain.
