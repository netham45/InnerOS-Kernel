# PS5 guest disk path: map, measurements, ranked changes

Sources: `core/dev/dev_blk.c`, `core/dev/dev_blk_file.c`, `core/dev/dev_internal.h`, `core/include/lkl_target.h`, `docs/PS5_BLK_WRITEBACK.md`; kvmhost `/tmp/s68b.log` (Steam, 16 s blkdiag windows, 179 of them), `/tmp/s68.log` (Warframe, 116 windows), per-window aggregation `/tmp/blkagg.py` -> `/tmp/s68b.agg`, `/tmp/s68.agg`. Figures below are read from the `blkdiag` / `ft blk.*` lines; pf `MEM_BLK_*` span decoding was NOT done in this first pass. Guest-side virtqueue size / `max_sectors` / mount options were not located in the repo, so the guest request sizes are inferred from the device side. Items tagged [INFERENCE] are unproven.

## 1. Path, file:line

| Stage | Where | Fact |
|---|---|---|
| guest request | virtio-blk driver, `seg_max` advertised `DEV_BLK_MAX_SEGMENTS` = 254 (`dev_internal.h:236`, `dev_blk.c:2244`) | up to 254 segments per request; FLUSH advertised (`dev_blk.c:2228`), no FUA/WCE-toggle/discard/MQ-by-default feature; so every guest fsync/jbd2 commit/preflush = one virtio FLUSH |
| enqueue | `blk_enqueue` `dev_blk.c:1806` | writes with `bytes <= DEV_BLK_WB_MAXREQ` (64 KiB, `dev_internal.h:360`) go to the 4 MiB write-back ring (`LKL_TARGET_BLK_WB_BYTES`, `lkl_target.h:89`; `blk_wb_alloc` :371, `dev_blk.c:1847`) and are ACKed early; larger writes are write-through |
| scheduler | `pick_runnable` :1097, `blk_pick_write` :870, `blk_pick_read` :824 | per-part FIFO + ready list; FLUSH is a two-way barrier (`:874` `barrier = running->is_flush`, :893, :990); `blk_write_blocked` :404 |
| fan-out | `blk_fanout` :1272, `blk_piece_run` :1225 | a request is split per stripe piece; stripe unit 64/256/1024 KiB per set (`dev_blk_file.c:469`); the live disk shows `host_write_kib max=64`, i.e. 64 KiB stripes |
| workers | `DEV_BLK_WORKERS` 5 (legacy); striped: `DEV_BLK_STRIPE_HOST_CALLS` 8 per disk (7 writers + 1 short-read lane; fan-out/flush pieces borrow idle workers, never the lane). At the time of this analysis it was `writer_cap`=nparts, live `stripe parts=40 writer_cap=40` | at the time: up to 40 concurrent pwritev; now at most 7 |
| host calls | `file_io` `dev_blk_file.c:~120-215` | **synchronous**, one `kern_pwritev`/`kern_preadv` per piece on a kthread of kproc "lkl", UIO_SYSSPACE iov directly over guest RAM (so there is **no data copy** on the file path; the only copy is guest->wb ring for <=64 KiB writes, `dev_memcpy`); no O_DIRECT/O_SYNC seen; no alignment requirement beyond 512 |
| flush | `dev_blk_file.c:334-346` | `for each part (40): kern_fsync(kfd, fullsync=1)`, **sequential on one worker**, flush-all-shards even if one fails; FLUSH waits for every older write to finish (barrier) and holds all later writes and reads |
| profile | `dev_blk.c:2364-2460`, per-part line `dev_blk_file.c:93` | `blkdiag` fields: read_queue/read_to_host/host_preadv, write_queue/host_pwritev, `idle_queue` reasons (admission/part/overlap/barrier/unexplained), pwritev size buckets, `enq/take` counts |

## 2. Measurements

### 2a. Steam download (s68b), the two busy phases (t=700-1200 s, 2900-3366 s)
Per 16 s window, vda:

| | typical busy window | peak |
|---|---|---|
| host pwritev calls | 4,000-4,800 | 8,630 |
| pwritev size | avg 59-60 KiB, max 64 KiB (`size_le64k` 3949 of 4085; `gt256k`=0) | |
| bytes written | 215-390 MiB / 16 s = **13-24 MB/s** (matches the 125 Mbps download) | 522 MiB/16 s = 32 MB/s |
| host_pwritev latency | avg **38-46 ms**, max 98-196 ms (one 362 ms), ~99 % > 10 ms; `ft blk.host_pw64k` avg 44.7 ms, p99 <=168 ms | |
| same call idle/ light load | avg 1.6-3 ms (windows t=1300-2800 s, ~50-100 calls) and 8 ms for 4 KiB | |
| achieved write concurrency (calls x avg / 16 s) | 7-16 in flight | 24 (cap 40) |
| guest write requests that reach the queue (`write_queue n`) | 300-670 / window; **avg size = KiB / n = ~630 KiB** (`ft blk.wr>256k` n=242-290 per sample) | |
| write queue time (`write_queue`/`ft qw_wr`) | avg **0.2 s-4 s**, window avgs 1.2-4.1 s; max 16 s; p99 <=16.7 s; `blk.total` avg 388-473 ms, max 16 s | |
| virtq backlog `#blk.qdepth` | avg 21-25, max 559, p99 <=127 | |
| write-back ring | `wb` hits are tiny: 29-163 wb writes/window, `wb_live` avg 14-16, `wb_batch` avg 1 (nothing to merge); ring answers only the <=64 KiB metadata/journal writes | |
| flush | **18 FLUSH/16 s (~1.1/s)** during the download (fl=18, 6, 66 in other windows; 66-123/16 s at t=534-566 s); `ft blk.flush` avg 29.6 ms (= 40 x `host_fsync` avg 0.74 ms, max 19-24 ms); but `qw_flush` (queue wait of the flush) avg 85-154 ms, **max 12.9 s** | |
| barrier serialization | `idle_queue barrier=` 43,000-170,000 pick-misses/window during writes (e.g. 170,422 at t=1094; 26,926 in the last window), `part=` busy-part misses 75-83 k; `running_avg` only 1-2 while `ready_avg` 7-19 | |
| reads in the same window | `host_preadv` avg 8.8 ms (vs 0.9 ms on Warframe-idle disk), 123 of 454 > 10 ms; `read_queue` avg 90 us | |

Little's law check: 40 ms x ~11-24 in flight = ~250-540 pieces/s x 60 KiB = 15-32 MB/s. The pwritev latency rises ~15-20x between the idle and busy windows, so the host file layer throughput saturates near ~30 MB/s on this stripe set and the extra concurrency only adds latency (more parallelism does not raise the ceiling) [INFERENCE: cause unknown; candidates are FreeBSD dirty-buffer throttling (`bwillwrite`), the vnode/FS lock, or the underlying device; not measured here].

So the 125 Mbps ceiling is host write bandwidth, and the guest sees multi-second queue times because 630 KiB write-through requests (10 x 64 KiB pieces, all of which must finish to complete the request) sit behind each other at 40 ms per piece.

### 2b. Warframe loading (s68, Orb Vallis crash)
- Reads dominate: windows with up to 28,781 read enqueues/16 s (1,800 IOPS); `host_preadv` avg 0.9-1.5 ms; `ft blk.rd<=16k` n=2329, avg 0.53 ms; `rd<=256k` n=1598, avg 1.5 ms; p99 <=5 ms; `read_queue` avg 83 us; the queue is not the problem (`#blk.qdepth` avg 1-4, p99 <=7).
- During the loads the same writer problem appears only in short bursts (e.g. t=918: 3,654 writes at 4.1 ms avg, 169 MiB; t=1206: 20.9 ms avg, wq 142 ms): while a burst runs, `host_preadv` rises to 10-23 ms avg (t=2918: 23 ms) - reads share the host with the writer burst.
- flush: 8-14 per sample, same 29-30 ms each (40 fsyncs x 0.72-0.75 ms).
- Read size: mostly <=16 KiB (59 %) and <=256 KiB (40 %): page-fault/readahead-sized, issued one synchronous `kern_preadv` each; no merge/readahead in the core (reads are not coalesced in `blk_pick_read`).

## 3. Bottlenecks, with numbers

1. **Host `pwritev` 64 KiB = 40-46 ms under load** (idle 2-3 ms). 7-24 in flight. Ceiling ~30 MB/s. This is the Steam limit; 4,085 calls x 42 ms = 172 s of host time per 16 s window.
2. **Write-through of large requests.** The wb ring only takes <=64 KiB writes (`DEV_BLK_WB_MAXREQ`), so ~630 KiB data writes (the bulk) wait for 10 serialized-by-completion host calls: guest sees 0.2-4 s per write; qdepth reaches 559.
3. **FLUSH = 40 sequential fullsync fsyncs on one worker**, ~30 ms each when clean, plus the barrier drain (wait for all in-flight 40 ms writes) and a hold on everything behind it: `qw_flush` avg ~0.1 s, max 12.9 s. ~1.1/s during the download = ~3 % of time in fsync itself but the barrier means 43-170 k pick misses/window and `running_avg` 1-2 around a flush.
4. **fsync of every part regardless of dirtiness**: with 40 parts and a download writing everything, most parts are dirty so savings are small there; in Warframe/idle windows (writes 20-100/window, fl=4-7) every flush still pays 40 fsyncs = 30 ms for ~3 dirty parts.
5. **Read latency under write bursts** 0.9 ms -> 9-23 ms: reads share the same host path.
6. **Copy path**: file backend is already zero-copy (UIO over guest RAM). Only the wb ring copies (<=64 KiB, 4 MiB); not a bottleneck (`wb_dirty` avg 17 ms is ring-full waiting, 197 events).
7. No readahead/merging in the core; adjacent 64 KiB stripe pieces to the same part are not merged (stripe = 64 KiB, so a 630 KiB request is 10 separate calls to 10 files; stripe unit is the max host call size).

## 4. Proposals, ranked

| # | Change | Expected effect | Risk |
|---|---|---|---|
| 1 | **Find out why host pwritev is 40 ms** (decode pf `MEM_BLK_*` host spans: is the time in `bwillwrite`/vnode lock/device? vary `writer_cap` 8/16/40 on one run). Ranked first because every other fix is bounded by it. If it is dirty-buffer throttling, the cure is fewer/larger/more sequential host calls (#2) or a lower concurrency (latency falls, throughput same). | decides whether >30 MB/s is possible at all | none (measurement) |
| 2 | **Larger stripe unit / merged pieces**: 256 KiB or 1 MiB stripe (already supported by the recipe, `dev_blk_file.c:469`) or per-part merge of adjacent pieces into one `kern_pwritev` with a longer iov. 630 KiB request -> 3 calls (256 KiB) or 1-2 (1 MiB) instead of 10. | ~3-10x fewer host calls (4,000 -> ~500-1,300/window); removes per-call overhead (idle 2-3 ms/call) and the multi-piece completion tail; if latency is per-call-bound throughput ~2-4x, if bandwidth-bound ~0 | stripe size is persisted in the image recipe: needs a new image / migration; larger pieces raise per-call latency and read-modify stripe locality; no integrity impact |
| 3 | **Cache large writes in the wb ring / raise `DEV_BLK_WB_MAXREQ` and ring size** (4 MiB -> 32-64 MiB like swap, `BLK_SWAP_WB_MULTIPLIER`) and ACK early; write-back drain then merges to the host at its own rate. Guest queue time (0.2-4 s) drops to ~ring-copy time; sustained speed is still host-bound, but the guest stops blocking. | Steam: guest write latency 1-4 s -> sub-ms until the ring fills; no throughput gain at saturation. Lets the download burst through at 125+ Mbps if the average is below host ceiling | **integrity**: acknowledged writes are lost on a PS5 crash/panic (both s68, s68b ended in crashes): up to ring size of acked data lost, the FS journal ordering is kept only because FLUSH drains the ring (`docs/PS5_BLK_WRITEBACK.md` contract, a FLUSH still answers after drain); 64 MiB = up to 64 MiB stale at crash, ext4 recovers via journal, game data files may be truncated |
| 4 | **Flush only dirty parts**: keep a per-part dirty bit set in `file_io` write path (cleared by flush); skip clean `kern_fsync`. Optionally fsync dirty parts in parallel on the idle workers instead of one at a time. | idle/Warframe: 30 ms -> ~1-5 ms per flush (3 dirty of 40, ~0.75 ms each); Steam: 30 ms -> ~8 ms if 4 parallel. Removes the barrier tail (`qw_flush` avg 85-154 ms) | low: dirty tracking is exact because every write goes through `file_io`; wb-ring drain must set the dirty bit before ack/at drain time; fsync failures still must be reported to the guest |
| 5 | **Overlap flush with reads**: the barrier currently blocks reads too; reads only need to avoid overlapping an in-flight write. Allow reads during flush. | read latency spikes of 10-23 ms during flushes/bursts reduced; Warframe load stalls | low (reads never started against overlapping incomplete writes already: `blk_read_blocked` :615) |
| 6 | **Read merge + sequential readahead** for the host side (coalesce adjacent <=16 KiB reads into one 128-256 KiB `kern_preadv` into a small cache); Warframe: 59 % of reads <=16 KiB at 0.5 ms avg, 1,800 IOPS peak | cuts host read calls 2-4x on sequential loads; page-fault bound loads get the second page free; random page-fault reads gain nothing | memory for cache; stale-read invalidation against wb ring (already has cache_full/partial machinery) |
| 7 | **FUA / non-flush durability**: not applicable today: the device does not advertise FUA, the guest only uses FLUSH (preflush/postflush). Advertising `VIRTIO_BLK_F_CONFIG_WCE` or FUA would let jbd2 commit blocks use FUA (one write + per-request sync instead of whole-disk 40 x fsync). | would replace 18 flushes/s with per-commit-block syncs; large win only on flush-heavy loads (t=534-566: fl=66-123 per window) | needs per-request O_SYNC-equivalent pwritev + device feature plumbing; medium |
| 8 | Zero-copy for the wb path (map guest pages instead of `dev_memcpy` into the ring) | negligible: ring traffic is <=64 KiB x ~300 writes/window | not worth it |

Suggested order: 1 (measure), 4 + 5 (small, safe, cut flush tail and read stalls), 2 (largest call-count cut), 3 only with an explicit data-loss-on-crash decision (both captured sessions ended in PS5 crashes).

## 5. Not covered / next measurements
- pf `MEM_BLK_*` per-request spans (issue-to-ack per request type with FLUSH split from write) via `pf_analyze.py` `read_kinds`/`read_run`; the figures above are the core's own windowed histograms.
- Guest virtqueue size, `max_sectors_kb`, `nr_requests`, filesystem mount options (commit interval, barrier) and who issues 630 KiB writes (Steam/ext4 writeback) - infer from guest config.
- Whether the s68b crash correlates with the write storm (host pwritev 40 ms for sustained minutes while 4 MiB+ is outstanding): no PS5 dump available.

## 6. Implemented (c65622c..)
- **Correction to proposal 5:** reads were never gated by a FLUSH (`blk_read_blocked` ignores flush jobs, `blk_pick_read` has no barrier check); only writes were. The new host test `t_read_not_blocked_by_flush` pins that.
- **Flush:** per-part `wgen`/`sgen` in `dev_blk_file.c` (`file_sync_part`): a part is fsynced only if a write completed since its last successful sync; the first flush after open syncs every part once. On striped disks the FLUSH job fans out one piece per part through the existing `blk_fanout` machinery, so idle workers run the fsyncs concurrently. The barrier is unchanged: a FLUSH starts only after every older write (including write-back ring entries) has finished and holds younger writes.
- **FUA:** vendor feature bit 40 (`DEV_BLK_F_FUA`) and request flag `DEV_BLK_T_FUA` (1<<30) ORed into a WRITE. The write bypasses the ring and is pwritev + fsync of the touched parts only. **Inert until the guest virtio-blk driver is patched**: stock Linux virtio_blk has no FUA support (no `BLK_FEAT_FUA`, no spec feature bit), so it keeps sending PREFLUSH/POSTFLUSH, which are now cheap.

## 7. BL4 gameplay under pf117 (live log, uptime 930-1785 s): where the host read time goes, and why loading is latency-bound

Source: `ps5: blk hostwait` (the host-wait sampler: the sleeping BSD thread's `wmesg` and its stack, per host call), 341,411 read samples, and `ps5: blkdiag` 15 s windows of the same session; guest `/proc/vmstat` / PSI samples.

| host read call sleeps on | share | what it is (stack frames in the 10.60 image) |
|---|---|---|
| `BfsClSs2` | 34.1 % | BFS waiting for its queued block read to complete (`bfs_vop_read` -> 0xa1e324) |
| `bfstmpbu` | 30.3 % | BFS waiting for a **temporary buffer** (a fixed pool inside Sony's BFS, taken by the read path 0xca7b27) |
| `BfsIpInd` | 13.2 % | BFS waiting on the file's **indirect block** (metadata of the image file) |
| `nsid1_wa` | 12.1 % | the NVMe namespace wait under the above (the device itself) |
| `getblk` | 6.9 % | buffer cache block lookup / allocation |
| `bfs` | 2.5 %, running 0.9 % | |

(The wmesg strings and the percentages are measured; the meanings in the third column are read from the names and from where the frames sit in the BFS read path (0xc4b4f0), [INFERENCE] until the BFS code is read in full.)

So at most ~46 % of the host call is device time; 30 % is waiting for a BFS temp buffer and 13 % for indirect-block metadata: the per-call cost (0.6-1.1 ms for 4-16 KiB, native NVMe in the kvmhost baseline 0.2 ms) is mostly Sony's BFS, not our queueing (`read_queue` avg 5-150 us, `read_to_host` 60-170 us).  Writes: `BfsClSs2` 68 %, `bfstmpbu` 15 %, `bfs` 12 %.

Concurrency: in-flight host reads (calls x avg latency / window) were 1.9, 0.9 and 2.8 in the busiest windows while the guest had ~10 tasks in D state (load 10-15), PSI io some 10-56 %: the guest keeps only 1-3 requests outstanding, so throughput = outstanding / latency = 1.3-1.7 k IOPS (the observed ceiling).  Native Linux on kvmhost scales linearly to QD 8 (`fixtures/blk_probe.c`: QD1 4 KiB 0.19 ms, QD8 22.8 k IOPS).  The guest side is thrashing (MemAvailable 150-600 MB of 3.9 GB MemTotal, 1-5 k major faults/s, file refaults up to 17 k pages/s = 68 MB/s, `Zswap` 690 MB holding 1.5 GB): every fault is one synchronous read, so loading time is (faults) x (BFS latency).  The core's I/O threads are LKL kthreads at 680 (`pri thr`), above gpud's 700: priority is not why reads stall during compile storms; the host-side waits above are.

Not changed: nothing in the core's read path limits this (reads have 8 + 2 lanes, FIFO within size class).  Candidates that need console A/B, none built: `LKL_READAHEAD_KB` (the guest's `read_ahead_kb`, never set; larger sequential reads amortise the 0.3-0.5 ms fixed cost, at the price of page cache the guest does not have), 64 KiB-aligned reads to see whether BFS then skips the temp buffer.

## 8. A game's 256 KiB reads: why one at a time, and what changed

Borderlands 4 reads through one thread, 256 KiB at a time.  From its traces (2,600 such reads) and a live look at the thread:

* A read that starts somewhere new takes 1.4 ms (median): 0.03 from the guest to Sony's call, 1.2 in that call, 0.01 back.  One that continues the last takes 0.24, Sony having read ahead.
* The guest sends each read as one request, and the core makes 1.1 calls of it.  Nothing is split or queued; there is one read under way because the thread asks for the next after the last is done.
* The game hands the thread a list: 60 % of its reads came in runs of four or more without a pause between them, each into another buffer.  Windows runs those side by side.  Wine has `read()`.
* Sony's side takes them in parallel: 370 MB/s with one read of 256 KiB or more under way, 600 to 735 with two.  Reads of 64 KiB stop at 240.

The core lets eight reads of 256 KiB run at once instead of three.  `read()` returns when its piece is there, as Linux's does.

A `read()` of a big piece that returned before the disk had answered was in v0.1.369 and v0.1.370 (82f326413) and is out again: when the disk failed, the program had been told that all was well and got a
signal and zeros, and Borderlands 4's main thread waited for ever for a page of such a read on the console.  What it had won in the core VM, on the disk model with the times above: pieces from everywhere 150 -> 393
MB/s, the game's mix 200 -> 424, pieces that follow each other 304 -> 551.  An error can only be returned by a read that waits for its data.  `scripts/core-game-reads.py` measures the three orders and cuts the disk short.
