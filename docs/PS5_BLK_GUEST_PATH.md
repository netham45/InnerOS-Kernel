# Guest block-read path of the LKL virtio-blk device: what the guest path itself costs

`fixtures/blk_probe.c` + `scripts/core-blkprobe.py` (stage `blkprobe`, FreeBSD 14 tier, slot 4, 1 GiB guest, `lkl-core.bin` built from the tree of 2026-12-18 with `LKL_CORE_TEST=1`; ledger `artifacts/blkprobe-14-4.jsonl`).  The probe reads a 1 GiB data disk (a file image on the VM's disk, written once with the probe first) through the guest's own block layer: O_DIRECT random and sequential reads at queue depth 1..32, page faults on the mapped device, buffered sequential reads at `read_ahead_kb` 128..4096.  Native baseline: the same static binary on kvmhost against a 512 MiB file (ZFS, 5700G; the host was at load average 9-12 during both runs, so absolute numbers are noisy).

This measures **what the guest path adds to a host read**, not the console's storage: the VM's image sits in the FreeBSD VM's page cache, so the host call is a few microseconds.  The console's host read is 0.3-1.1 ms (`docs/PS5_BLK_PATH_ANALYSIS.md` section 7).

| guest-visible | VM (LKL guest on FreeBSD) | native Linux, kvmhost file |
|---|---|---|
| 4 KiB random, QD1 | 34.3 k IOPS, mean 29 us (p50 24, p99 96) | 4.3 k IOPS, mean 233 us |
| 4 KiB random, QD2 / 4 / 8 / 16 / 32 | 61.6 / 61.7 / 64.8 / 70.0 / 61.0 k IOPS | 9.0 / 17.7 / 22.8 / 20.8 / 23.7 k |
| 16 KiB random, QD1 / QD8 | 33.4 k (548 MB/s) / 56.2 k (921 MB/s) | 4.8 k (79 MB/s) / - |
| 128 KiB random, QD1 / QD4 | 25.8 k (3.4 GB/s) / 33.9 k (4.4 GB/s) | 4.7 k (618 MB/s) / 18.5 k (2.4 GB/s) |
| 1 MiB sequential, QD1 / QD4 | 5.7 / 6.5 GB/s | 2.0 GB/s |
| mapped device, random page touch, 1 / 4 threads | 48 k / 102 k faults/s, 21 / 39 us per fault | 2.2 k / 12.8 k, 460 / 314 us |
| buffered sequential 1 MiB reads, `read_ahead_kb` 128 / 512 / 2048 / 4096 | 2.9 / 3.0 / 2.9 / 2.6 GB/s | - |

Reading: the guest path costs about **25-30 us per request at queue depth 1** and tops out at about **65 k requests/s** (one request ~15 us of serialised completion work: virtqueue kick, host worker hand-off, IRQ, lease, wake).  Against the console's 0.6-1.1 ms host read per 4-16 KiB call (and 1.3-1.7 k requests/s seen in BL4) the path is 3-5 % of a request and 2-3 % of the observed rate: it is not the gap.  `read_ahead_kb` made no difference on a cached image (it can only matter when the host call is expensive, which is the console case).  The VM numbers are not console evidence.

Run: `python3 scripts/core-blkprobe.py --slot N --tier 14 --blob build/<private>/core/lkl-core.bin --ram-mib 1024 --output artifacts/blkprobe-14-N.jsonl` (about 4 minutes once the VM is up; `BLKPROBE_SECS` sets the seconds per run).
