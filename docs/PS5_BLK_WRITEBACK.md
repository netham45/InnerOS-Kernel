# virtio-blk write-back cache (PS5)

Status: implemented in `core/dev/dev_blk.c`, host-tested (`core/dev/test/run.sh`, two builds), **not run on the console**.  Target switch: `LKL_TARGET_BLK_WB_BYTES` in `core/include/lkl_target.h` (PS5 2 MiB, FreeBSD tiers 0 = write-through: their behaviour is unchanged).

## Why

Measured on the m3bint / m3bint3 loaded-desktop runs (`docs/PS5_FIRST_CORE_RUN.md`): every host VFS call on the image costs about **0.7 ms regardless of what it carries** (`kern_pwritev` 0.7 ms for 4 KiB and for 16 KiB, `kern_preadv` 0.68 ms, `kern_fsync` 0.78 ms; 95% of the 106k writes in 10 minutes are single 4 KiB blocks), and the host **serialises writers**: with four writes in flight each takes ~3.0 ms, the same 0.74 ms per write as with one.  The guest sees 5-7 ms per request (queue 2.9 ms + service 2.8 ms; the 32-descriptor queue holds ~10 requests).  Parallelism cannot help; fewer host calls and not waiting for them can.

## What it does

* A write of at most `DEV_BLK_WB_MAXREQ` (64 KiB, a multiple of 512) is **copied into a 2 MiB ring and completed to the guest at once** (status OK).  Space comes from a FIFO ring (`blk_wb_alloc`), the job from a pool of `DEV_BLK_WB_JOBS` (128) on top of the ordinary `DEV_BLK_QUEUE_DEPTH` jobs, so write-through requests can never starve.
* The worker threads write the cached data to the host file **later, in issue order, one host call at a time**.  Consecutive cached writes whose sectors continue each other exactly (and nothing else between them in the queue) are **merged into one `pwritev`** (at most 16 writes / 256 KiB).  Anything else ends the batch.  A write that does not fit (too big, ring or job pool full, read-only disk, unaligned) takes the ordinary write-through path.
* **Order**: writes and flushes still form one sequence executed one at a time, in issue order; a FLUSH starts only when everything before it has completed and nothing behind it starts before it ended.
* **Reads** run concurrently with everything, except that a read never starts while a write (cached or not) touching its sectors is incomplete (`dirty[]`: 1024 buckets of 128 sectors, a counter per bucket; collisions only delay a read).  A read therefore always sees the data the guest wrote.
* **FLUSH** = drain every earlier write to the host file, then `fsync`.  It is answered after that.
* **HALT / teardown**: `blk_shutdown` drains the cache (bounded, 10 s) before the descriptor is closed.  Under **DEAD** (the guest is gone; completing a request would run Linux) the workers still write the cached data (it was already acknowledged: no Linux needed) and drop the not-yet-acknowledged jobs.

## Crash-consistency argument

The device advertises `VIRTIO_BLK_F_FLUSH`, so the guest driver treats it as a disk with a **volatile write cache**: it must issue FLUSH (or preflush/postflush around a barrier) whenever it needs durability or ordering, and ext4/jbd2 (and any journalling fs) does exactly that.  The cache keeps the contract of such a disk:

1. **What a completed FLUSH guarantees**: every write that was *completed before the FLUSH was submitted* is in the host file and `fsync` returned (the flush executes after all earlier writes, in order).  This is the only guarantee a write-cache disk gives and the only one the guest relies on.
2. **What is lost on a console crash / power loss without a flush**: the writes acknowledged since the last completed FLUSH, still in the ring or in the host's own page cache.  Not worse than the same event on a real disk with a write cache; the host already had this exposure (an acknowledged `pwrite` is not durable until `fsync`).  The writes reach the host file in issue order, so a crash exposes a *prefix* of the post-flush writes (tighter than a real disk's cache, which may reorder).
3. **Barrier order is kept**: journal block, FLUSH, commit block, FLUSH: the commit record cannot reach the file before the journal data (writes execute in issue order, a FLUSH is a full barrier both ways).
4. **A failed deferred write** (the host `pwritev` returned an error after the guest was told "written"): the next FLUSH answers `IOERR` (and clears the condition), so the guest learns that its durability point failed (ext4 aborts the journal / remounts read-only, as for a flush error on a real disk).  Counted in `blk_errors`.
5. **Read-after-write coherence**: see above; a read of a sector with an incomplete write waits for it.
6. **Normal shutdown**: the guest unmounts (writes + flush); `blk_shutdown` drains anything left; nothing acknowledged is dropped.  **Forced HALT** with the guest still writing: the not-yet-acknowledged writes are dropped (as before), the acknowledged ones are written (the new behaviour makes this *safer* than the write-through path, which dropped queued writes the guest had not been answered for anyway).
7. **Memory**: bounded 2 MiB ring + 160 jobs per disk, allocated at `dev_blk_add`; a failed allocation leaves the cache off.

Residual risk: the guest might (incorrectly) treat the completion of a write as durability without a flush (e.g. an application `O_DIRECT` write without `O_SYNC`/flush); on a real write-cache disk that is equally not durable, so nothing is weaker than the hardware being modelled.

## Measuring it on the console (next blob)

New ring markers: `ps5: ft #blk.wb_batch` (writes per host call; > 1 = merging works), `blk.host_batch` (host call time), `blk.wb_dirty` (ack-to-host-write time of a cached write), `#blk.wb_live` (cached writes outstanding at enqueue), `#blk.wb_nocache` (writes that did not fit the cache), and the existing `blk.host_pwritev` count against `blk.wr<=4k` count (calls vs requests).  Expected on the loaded desktop: guest-visible write latency (`blk.total` of writes) falls from ~5 ms to the ring copy time; `host_pwritev` calls per second fall with `wb_batch` average > 1; the host stays the throughput limit at ~1.3 calls/ms.

## Console proof of the drain (m3bint7, 600 s, Ps5Runner-2)

Prior-exit ring of the m3bint7 run (`artifacts/ps5-loader-review/g24-m3bint7-drainproof-prior-exit-ring-decoded.log:1943-1950`): `blk wb drain begin live=0 cached_writes=292348 cached_bytes=1267765248 written_bytes=1267765248 dead=1`, then `drained live_left=0 written_bytes=1267765248 of cached_bytes=1267765248 (1267765248 at begin) deferred_write_errors=0 waited_ms<=100 -> OK`, BEFORE the PT43774 return, the 11 GiB UC DMAP restore, the RAM audit (CLEAN) and HALT0 state 5.  Every acknowledged byte reached the host image before the loader returned; no deferred write error.  58,848 host pwritev calls over 38 windows, 937 us average (the cached 292k writes were merged into them).  The guest's next-boot `EXT4-fs: 10 orphan inodes deleted, recovery complete` is the normal result of a guest that is powered off without unmounting (the forced app kill), seen with write-through blobs too; no I/O error.
