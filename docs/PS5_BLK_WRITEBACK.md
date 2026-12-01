# virtio-blk write-back cache (PS5)

The host tests (`core/dev/test/run.sh`) exercise write-back and write-through. The original 2 MiB PS5 ring was verified on the console (see the drain proof below); the widened 4 MiB ring and batches still need a console comparison. `LKL_TARGET_BLK_WB_BYTES` remains zero on FreeBSD and swap stays write-through on both targets.

## Why

Measured on the m3bint / m3bint3 loaded-desktop runs (`docs/PS5_FIRST_CORE_RUN.md`): every host VFS call on the image costs about **0.7 ms regardless of what it carries** (`kern_pwritev` 0.7 ms for 4 KiB and for 16 KiB, `kern_preadv` 0.68 ms, `kern_fsync` 0.78 ms; 95% of the 106k writes in 10 minutes are single 4 KiB blocks), and the host **serialises writers**: with four writes in flight each takes ~3.0 ms, the same 0.74 ms per write as with one.  The guest sees 5-7 ms per request (queue 2.9 ms + service 2.8 ms; the 32-descriptor queue holds ~10 requests).  Parallelism cannot help; fewer host calls and not waiting for them can.

## What it does

* A write of at most `DEV_BLK_WB_MAXREQ` (64 KiB, a multiple of 512) is **copied into a 4 MiB PS5 ring and completed to the guest at once** (status OK). Space comes from a FIFO ring (`blk_wb_alloc`). Cached jobs have their own pool budget on top of the maximum live request chains across all queues, so cached jobs cannot consume space reserved for write-through.
* Workers may write disjoint ranges concurrently. Consecutive runnable writes with adjacent sectors merge into a single `pwritev` (at most 254 vectors / 4 MiB per batch). Adjacent cached spans of the ring share one host vector; wrapped spans do not. For write-through, including swap, the vectors point to the original guest buffers (direct or indirect descriptors); completion comes only after host I/O. Cached and write-through writes are never merged together. Ring space is reclaimed in allocation order even when host I/O completes out of order.
* **Order**: overlapping writes keep issue order. A FLUSH starts only after all earlier writes finish and later writes cannot pass it.
* **Reads** run concurrently with everything, except that a read never starts while a write (cached or not) touching its sectors is incomplete (`dirty[]`: 1024 buckets of 128 sectors, a counter per bucket; collisions only delay a read).  A read therefore always sees the data the guest wrote.
* **FLUSH** = drain every earlier write to the host file, then `fsync`.  It is answered after that.
* **HALT / teardown**: `blk_shutdown` drains the cache (bounded, 10 s) before the descriptor is closed.  Under **DEAD** (the guest is gone; completing a request would run Linux) the workers still write the cached data (it was already acknowledged: no Linux needed) and drop the not-yet-acknowledged jobs.

## Crash-consistency argument

The device advertises `VIRTIO_BLK_F_FLUSH`, so the guest driver treats it as a disk with a **volatile write cache**: it must issue FLUSH (or preflush/postflush around a barrier) whenever it needs durability or ordering, and ext4/jbd2 (and any journalling fs) does exactly that.  The cache keeps the contract of such a disk:

1. **What a completed FLUSH guarantees**: every write that was *completed before the FLUSH was submitted* is in the host file and `fsync` returned (the flush executes after all earlier writes, in order).  This is the only guarantee a write-cache disk gives and the only one the guest relies on.
2. **What is lost on a console crash / power loss without a flush**: the writes acknowledged since the last completed FLUSH, still in the ring or in the host's own page cache. As on a real disk, disjoint writes can reach the file out of issue order; `FLUSH` is the durability boundary.
3. **Barrier order is kept**: journal block, FLUSH, commit block, FLUSH; the commit block is never written before the first FLUSH finishes.
4. **A failed deferred write** (the host `pwritev` returned an error after the guest was told "written"): the next FLUSH answers `IOERR` (and clears the condition), so the guest learns that its durability point failed (ext4 aborts the journal / remounts read-only, as for a flush error on a real disk).  Counted in `blk_errors`.
5. **Read-after-write coherence**: see above; a read of a sector with an incomplete write waits for it.
6. **Normal shutdown**: the guest unmounts (writes + flush); `blk_shutdown` drains anything left; nothing acknowledged is dropped.  **Forced HALT** with the guest still writing: the not-yet-acknowledged writes are dropped (as before), the acknowledged ones are written (the new behaviour makes this *safer* than the write-through path, which dropped queued writes the guest had not been answered for anyway).
7. **Memory**: the ring and request pool are bounded and allocated at `dev_blk_add`. SMP disks expose one 1024-entry queue per configured Linux CPU; UP exposes one. A request can use one ring entry plus an indirect descriptor table, so the device allocates one ordinary job per ring entry plus the disk's cache-job budget. Up to 254 data segments are supported; wide requests gather iovecs into reusable worker storage without a payload copy or per-request host allocation. A write too wide for inline scatter/gather uses the original guest buffers until its host call completes. All queues share one disk ordering domain and one file descriptor. Only cache-eligible writes take the extra producer lock, which keeps reservation and publication in the same order without holding the disk lock for the data copy.

Residual risk: the guest might (incorrectly) treat the completion of a write as durability without a flush (e.g. an application `O_DIRECT` write without `O_SYNC`/flush); on a real write-cache disk that is equally not durable, so nothing is weaker than the hardware being modelled.

Linux boot parameters `virtio_blk.num_request_queues=N` and `virtio_blk.queue_depth=D` can cap the active queues and blk-mq tags independently of guest CPU topology. For example, `virtio_blk.num_request_queues=1 virtio_blk.queue_depth=32` lets an 8-CPU guest use 1 active queue with 32 tags. The device still advertises its full descriptor-ring capacity; these options do not change the backing-file concurrency limit.

## Measuring it on the console (next blob)

New ring markers: `ps5: ft #blk.wb_batch` (writes per host call; > 1 = merging works), `blk.host_batch` (host call time), `blk.wb_dirty` (ack-to-host-write time of a cached write), `#blk.wb_live` (cached writes outstanding at enqueue), `#blk.wb_nocache` (writes that did not fit the cache), and the existing `blk.host_pwritev` count against `blk.wr<=4k` count (calls vs requests).  Expected on the loaded desktop: guest-visible write latency (`blk.total` of writes) falls from ~5 ms to the ring copy time; `host_pwritev` calls per second fall with `wb_batch` average > 1; the host stays the throughput limit at ~1.3 calls/ms.

`#blk.wt_batch` reports writes per collated write-through host call (singletons do not emit this marker). Compare `blk.host_pwritev` counts against write-through request counts before and after batching.

## Console proof of the drain (m3bint7, 600 s, Ps5Runner-2)

Prior-exit ring of the m3bint7 run (`artifacts/ps5-loader-review/g24-m3bint7-drainproof-prior-exit-ring-decoded.log:1943-1950`): `blk wb drain begin live=0 cached_writes=292348 cached_bytes=1267765248 written_bytes=1267765248 dead=1`, then `drained live_left=0 written_bytes=1267765248 of cached_bytes=1267765248 (1267765248 at begin) deferred_write_errors=0 waited_ms<=100 -> OK`, BEFORE the PT43774 return, the 11 GiB UC DMAP restore, the RAM audit (CLEAN) and HALT0 state 5.  Every acknowledged byte reached the host image before the loader returned; no deferred write error.  58,848 host pwritev calls over 38 windows, 937 us average (the cached 292k writes were merged into them).  The guest's next-boot `EXT4-fs: 10 orphan inodes deleted, recovery complete` is the normal result of a guest that is powered off without unmounting (the forced app kill), seen with write-through blobs too; no I/O error.
