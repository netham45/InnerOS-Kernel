# How the PS5 kernel swaps (kernel_1060, offline) and what the guest's swap can take from it

Owner: BalloonHeapReview.  Source: `~/ps5_kernel/kernel_1060.bin` (raw offsets; data pointers resolve with the image's own base, see `docs/PS5_MEMORY_MAP.md`).  Nothing here ran on the console.
**V** = read from instructions, strings or tables; **I** = inference.

## 1. Two swap systems, not one

1. **The page-level swap** (V): stock FreeBSD `swap_pager.c` (the build path string is in the image) on top of a Sony device **`swapdev`** (`/dev/ssd0.swap`, `/dev/ssd0.swapx2`, attached through
   `swapongeom`).  It is what pages out any process's pageable memory, including our title's flexible memory (the 1 GiB the host heap lives in: the "vmwait" deaths are this pager running).
2. **Application swap, "APPSWAP"/"SWAPSSD"** (V): whole-app suspend/resume.  `appswap_swap() -> appswap_flush_raw()`, `[APPSWAP] Request: in_appid= out_appid=`, `app_pre_swapout`, `a53mm_app_post_swapin`,
   the `A53MM_STATE_PROC_SUSPEND / SWAPPING_IN / APPRING_SUSPEND` states.  The saved memory is encrypted with a per-swap random key (`sceSblAppSwapSetRandKey` / `...ClearRandKey`) and LZ4-compressed
   by **13 worker threads** (`SceAppswapComp0..12`, each with a 144 KiB buffer and a 128 KiB context, plus two 18 MiB staging buffers, `comp_buf`; init at 0x705ed0) and written by one I/O thread
   (`SceAppswapIo`) to virtual partitions (`vpar`) of **NSID3**.  Reads decompress on `DCMPIN%d` threads (`LZ4_decompress_safe() failed ... vpar_off ... SSD_BLK_SIZE`, 0x7074f9).  The budget is
   `swap_ssd_expand_budget / shrink_budget` ("Application Swap").  This path serves a suspended title, not the running one.

## 2. The storage underneath (V)

* The SSD exposes NVMe namespaces: **NSID1** = the normal data namespace (BFS file system, `/dev/ssd0`), **NSID2** = logical partitions ("LPAR", atomic blocks) for game writers, **NSID3** = a **SLC-cache**
  logical-partition space (`scf_slc_create/activate/deactivate/delete_logical_partition`, `scf_slc_write_blocks`, `[SWAPNSID3]`, `nsid3_appswap_sb_num`).  A request to NSID3 may not exceed 512 blocks of its
  superblock (`too large request (0x%zx blks > 512 of NSID3 SB)`, 0x8b2d36).
* **a53mm / a53io**: an ARM A53 co-processor in the I/O complex runs the SSD commands; the kernel talks to it through rings (`a53mm_input_ring.c`, `a53mm_command.c`, `a53io_wait_completion`).  BFS reads
  (`bfs_device_nsid1_read`) and swap use the same lower layer.
* The SSD block unit is **64 KiB**: `(vblkno * SSD_BLK_SIZE)` is `vblkno << 16`, and `swapdev` works only in 64 KiB units.

## 3. `swapdev`, the page-level device (V, functions 0x519a60-0x51c500)

* Threads `SceSwapDev` (main) and `SceSwapDevGc` (garbage collector); registers `swapdev`, `swapdevgc`; bio commands 1 read, 2 write, 3 delete (trim); any other command panics.
* **Every bio must be exactly 0x10000 bytes (64 KiB = four 16 KiB pages)** (`unexpected bio length for swapdev`, 0x51b081).  Bios are queued in an array of **at most 12** (`push over max`, 0x51b07b), i.e.
  one round is up to 12 x 64 KiB = 768 KiB, and per-round batch-size histograms are kept (0x968-0x988 counters).
* A read round issues each 64 KiB bio to NSID1 as its own block request (`0x4ff010(blkno, buf, flags 0x80010001 / 0x80010100, 1 unit)`), plus per-LPAR groups through `0x8a1510` for the lpar-backed
  parts, then waits for the batch.  No VFS, no buffer cache, no BFS file in this path: it is **raw NSID1 block I/O with its own offset table** (`_swapdev_offset_delete`, `swapdev: illegal nsid1 blkno(%ld)
  for read`, `cannot overwrite valid entry`, `access invalid offset`).
* The device is **log-structured with garbage collection**: space comes from NSID1 on demand (`swapdev: nsid1 used : a -> b (total c)`), deletes become trims (`trim NSID1, blks=`), and the GC runs on
  fullness tiers (the comparisons at 0x51a3d7-0x51a3f2 and 0x51afb4-0x51afc7: 50 %, 69 %, 89 %, 94 %, 100 %), with a forced full GC when "swap space fully used" (0x51c1fe).
* Pager sysctls (V): `vm.dmmax` (max swap block, 32 pages at the time of the dump), `vm.swap_async_max`, `vm.swap_idle_enabled` ("Allow swapout on idle criteria"), `defer_swapspace_pageouts`,
  `disable_swapspace_pageouts`, `v_swapin/v_swapout` counters, `kern.maxswzone`, `nswbuf`.

## 4. What this means for the guest's swap

Our guest swap is a file (or stripe set) in BFS written with `kern_pwritev` and read with `kern_preadv`: it goes through the VFS and the buffer cache and lands in Sony's write-back timer, which is what
exhausts host pages during a BL4 load.  Sony's own swap does none of that.

| Idea | Status | Note |
|---|---|---|
| Use `/dev/ssd0.swap` or `.swapx2` for the guest swap | **do not**: V that they are the system pager's devices, I that unused regions exist; writing them corrupts the system swap | Needs a console experiment to read the geometry first (open read-only, `lseek(SEEK_END)`, never write). |
| Raw NSID1 block I/O from the core | V that the primitive exists in the kernel (`0x4ff010`, the a53io ring); I that blocks can be reserved without BFS knowing | The core runs in kernel context, so it can call it; the open question is block allocation (`fs_device_nsid1_*` is BFS's), a corruption risk. |
| 64 KiB granularity | V | Sony submits only 64 KiB bios; our launcher's swap stripe is already 64 KiB (`IO_DEFAULT_STRIPE_BYTES`, "measured best"). Align guest swap I/O to 64 KiB: `vm.page-cluster=4` (16 x 4 KiB = 64 KiB, aligned in swap-offset space) and `read_ahead_kb` 64 are the obvious test. |
| Depth | V | 12 outstanding 64 KiB requests per round (768 KiB). A guest swap-in that keeps fewer than about 12 x 64 KiB in flight under-uses the device. |
| Compression | V that app swap uses software LZ4 on 13 threads; no compression in `swapdev` | Nothing to borrow in hardware for the page-level path. LZ4 is cheaper than the guest's zstd zswap (which is now off), but the guest kernel here refuses `zswap.compressor=lz4`. |
| Hardware decompression | V that a hardware inflate engine exists (`zlib_cdev`, ioctls 0xc0305a01 / 02 and 0xc0185a03, `sce_zlib_sys`; `a53io_decompress_kblocks` for package files); I that it is inflate-only ("deflated segment is currently not supported") | Decompress only, and for files with a compression attribute: no use for random-write swap. |
| SLC (NSID3) for swap writes | V that Sony's app swap writes there (fast, no TLC penalty) | `scf_slc_*` are kernel-side calls; I that nothing exposes them to a payload. |
| Prefetch / working-set restore | V that resume reads the whole saved image back (`SWAPPING_IN`), no per-page prefetch seen | Not a page-level feature. |

Bottom line: the one transferable "secret" is that the PS5's swap is **raw 64 KiB block I/O in batches of 12, appended log-style and trimmed, without a file system or buffer cache**.  The closest thing we can
do without kernel block-allocation risk is to make the guest's swap I/O look like that (64 KiB aligned, 12 deep) and keep swap writes out of the buffer cache's write-back timer (the existing O_DIRECT opens).
