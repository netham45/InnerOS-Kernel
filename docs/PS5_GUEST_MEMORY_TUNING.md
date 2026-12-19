# Guest kernel memory-pressure settings (zswap pool, swap read-ahead, watermarks, disk read-ahead)

The guest runs a title (BL4: 8-9 GB wanted) in 3.8-4.9 GB of RAM.  In the `collect-pf95b` log the guest swaps 3.7 GB out and 1.65 GB in during a 330 s load, 1,340 major faults a second,
PSI io 25 %, vCPUs 6 % busy (the CPU is idle: it waits for swap and file faults), and its zswap pool is at the kernel's default cap (`Zswap` 785,432 kB = 20 % of a 3.8 GiB guest, holding
2.0 GiB, ratio 2.2-2.6).  This note is the measurement of the stock Linux knobs against that, and what is set where.  Only kernel config, the kernel overlay and the BOOT command line change;
nothing in the guest image.

## How it was measured

`fixtures/thrash_probe.c` + `scripts/core-thrash.py` with `THRASH_KNOBS` (kvmhost VM tier, the real guest kernel, 1 GiB guest, swap disk with zswap in front):
a game thread makes random accesses, 70 % to a 300 MiB mapped hot set of a block device and 30 % to 800 MiB of anonymous memory (pages 50 % random bytes, so zstd gets about 2x:
`fill=50`, not a memset: same-filled pages would be free), while a loader streams 600 MiB of the same device through a mapping.  Fixed work (1 M accesses), the game thread's elapsed
time and the `/proc/vmstat` deltas, the latency of every anonymous access over 50 us (a swap-in).  **Every run starts from a fresh boot** (`THRASH_REBOOT=1`): the same squeeze takes
2.6 s on a fresh boot with a lighter shape and 30-75 s in a guest a previous run has used, so a sweep that reuses one boot compares the runs' order, not the knobs.  Two repeats per set,
sets alternating order; the medians below agree between repeats to a few percent (the per-run rows are in `artifacts/thrash-knobs-summary.jsonl`, which is git-ignored like the other artifacts; rerun with `THRASH_KNOBS=... THRASH_REBOOT=1 scripts/core-thrash.py`).  The tier is a VM and the data disk is sparse: a miss costs the
guest's fault path and the host's read, not a console SSD read.  Not console evidence.

## Result (game-thread elapsed, median of 2, lower is better; the stock kernel is 48.5 s)

| knob | value | elapsed | note |
|---|---|---|---|
| `read_ahead_kb` of the data disk | 128 (stock) / 64 / 32 / 16 / 0 | 48.5 / 29.7 / 17.4 / 14.4 / 11.3 s | 13x fewer bytes read at 0; a cold sequential `read()` of 512 MiB: 1.8-1.9 GiB/s at 128, 64, 32 and 16, **0.3 GiB/s at 0** |
| `read_ahead_kb` 512 | | 94 s | the other direction |
| `zswap.max_pool_percent` | 20 (stock) / 35 / 40 / 50 | 48.5 / 29.3 / 27.8 / 28.5 s | 35-50 all write nothing (or almost) to the swap disk; the pool holds 0.6 GiB of the 0.8 GiB |
| `vm.watermark_scale_factor` | 10 (stock) / 50 / 100 / 200 | 48.5 / 41.2 / 36.0 / 38.5 s | direct reclaims 500 k -> 350 k at 100 |
| `vm.page-cluster` | 3 (stock) / 0 | 48.5 / 46.6 s | the mean swap-in miss 211 -> 194 us |
| `vm.swappiness` | 60 (stock) / 100 / 140 / 180 | 48.5 / 54.3 / 52.7 / probe crashed | no gain, slightly worse |
| `zswap.shrinker_enabled` | N (stock) / Y | 48.5 / 62.6 s | worse |
| all four | pool 40 + ra 32 + wsf 100 + pc 0 | 21.7 s | worse than `read_ahead_kb` 32 alone (17.4) in this shape: with the read-ahead waste gone the machine is no longer squeezed so much and the pool takes RAM the page cache wanted |

Not available in this kernel, so not measurable and not changed: **MGLRU** (`CONFIG_LRU_GEN`, measured 4-35x worse in `docs/PS5_BLK_WRITEBACK.md`: no hardware accessed bit, it cannot tell a hot
mapped page from a streamed one), **KSM** (not built; it only merges madvised ranges, a game does not madvise), **THP** (not built for this tier; the 2 MiB leaf work is separate), **lz4 for zswap**
(`zswap.compressor=lz4` is refused: only zstd is built; the CPU is idle in the BL4 log, so zstd's better ratio costs nothing, and lz4 would need `CONFIG_CRYPTO_LZ4` and a kernel build).

## What is set, and where

* `virtio_blk.read_ahead_kb=32` (module parameter, default 32; the overlay `kernel/drivers/block/virtio_blk.c` sets the disk's `bdi->ra_pages` after `device_add_disk`; 0 keeps the block
  layer's default; a write to `/sys/block/vdX/queue/read_ahead_kb` still overrides it).  The guest's mapped paks fault at random: each fault read 32 pages.  Needs the next kernel build; it is the
  largest single effect measured here and is not covered by the command-line arguments below.
* BOOT command line (`ps5/app/ps5wl_boot_core.c` `mem_tuning`, only with a swap disk, like `zswap.enabled=1`): `zswap.max_pool_percent=35`, `sysctl.vm.page-cluster=0`,
  `sysctl.vm.watermark_scale_factor=100`.  `sysctl.*` boot parameters work in this kernel (6.12; read back in the guest from a boot with these arguments: page-cluster 3 -> 0, watermark_scale_factor 10 -> 100, pool 20 -> 40 for the 40 that was tried).
  Each is skipped when the operator's `cmdline.extra` names it; `PS5WL_MEM_TUNING=0` turns all three off; `PS5WL_ZSWAP_POOL_PERCENT`, `PS5WL_PAGE_CLUSTER`, `PS5WL_WATERMARK_SCALE_FACTOR`
  change a value.  They work with the kernel already shipped (no rebuild).
* Left at the kernel's values: `vm.swappiness` (60), `zswap.shrinker_enabled` (N), `zswap.compressor` (zstd), `zswap.zpool` (zsmalloc), `accept_threshold_percent` (90).

## Caveats

A heavier squeeze (1 GiB of anonymous memory, 0.6 M accesses; sweep E2 in `thrash-knobs-summary.jsonl`): stock 29.6 s, `read_ahead_kb` 32 alone 16.5 s, plus pool 30 % 14.8 s, plus pool 40 % 16.0 s, pool 40 % alone
21.0 s: the pool still pays under more pressure, with read-ahead already cut its effect is inside the run-to-run spread (35 sits between 30 and 40).  The BL4 log's pressure is heavier still (anonymous
memory 2-3x what the guest has, the pool at its cap), so the cap is where a larger value should help most; the shipped 35 % is the middle of the range that measured as good, not a tuned optimum.
The numbers are one workload on a VM tier; the settings are the ones that moved in it, each a stock Linux control.  `vm.swappiness=180` was tried once and the probe died (exit status 11) in that
run; it was not repeated and the swappiness is left at 60.
