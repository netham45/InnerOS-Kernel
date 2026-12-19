# Guest page-fault path: where a fault's time goes (pf117 BL4 gameplay) and the split counters that finish the answer

Source: the 1786 s pf117 BL4 log (`collect-pf95b-20261214T222032Z/logs-9530.log`), the last `ps5: lease: fault*`, `ps5: fext ms` and `guest-sample /proc/vmstat` samples (cumulative since BOOT; TSC 1.6 GHz).  The guest takes **21 k native page faults/s** (37.7 M in 1786 s; 23.0 M writes, 21.5 M file-backed, 2.5 M major, 1.7 M VM_FAULT_RETRY).  `LKL_FAULT_SPLIT=1` is set in `ps5/release/core.env`, so the split counters below were live.

## Per-fault cost, from the counters that already existed

| part | per fault | how derived |
|---|---|---|
| transport: lease queue | 0.7 us (1.1 k cycles) | `fext ms queue` 24.8 s / 37.7 M |
| transport: bind | 0.7 us | `bind` 25.9 s |
| transport: release (park + lease put) | 2.4 us (3.8 k cycles) | `release` 90.2 s |
| transport: tail (resume / register export) | 0.5 us | `tail` 18.5 s |
| **transport total** | **4.2 us (6.7 k cycles)** | |
| project_fault_page (native apply) | 3.0 us avg per fault (5.0 k cycles per call; anon-write 3.4 k, file-exec 10.5 k, file-read 10.6 k, fault-around 7.6 k per call) | `fault2 project=38.2 M/189 G` |
| handle_mm_fault, **major** faults (2.5 M) | 4.1 M cycles = **2.6 ms each**, 10.4 T cycles = 6,480 s in total = 3.6 threads blocked on average | `fault2 major`; the wall, sleeps included (the lease is released while the task sleeps) |
| handle_mm_fault, **minor** faults (35.2 M) | **43.8 k cycles = 27 us avg** | `mmfault` minus `major_cycles` |
| in the lease but outside handle_mm_fault and project | 23 k cycles = 14 us avg per fault | `lease` - `mmfault` - `project`: mmap_read_lock waits, VMA lookup, retry loops |
| whole fault (`fext ms total`) | 220 us avg; 51 us per non-major fault | 8,287 s / 37.7 M |

What this says:

* The transport (the part the syscall work removes) is **4.2 us of the 51 us non-major fault, 8 %**.  Deleting it altogether would not change the fault cost materially.  What is left is inside the lease: `handle_mm_fault` itself and the `mmap_lock`, as **wall time**.
* A CPU-bound minor fault on Linux costs 1-3 us; 27 us average means the minor bucket contains **sleeping** faults, not CPU work.  The candidates are exactly the ones the existing counters cannot tell apart: a fault that finds its page locked under readahead (VM_FAULT_RETRY after `__folio_lock_or_retry`, 1.7 M of them, counted in the minor bucket because it did not start the IO itself), the `mmap_lock` rwsem (Mesa / Wine / allocators mmap and munmap concurrently), and direct reclaim.
* Direct reclaim is not it: `allocstall` is 15-45 stalls/s and 1-4 k pages scanned/s in steady state (445 stalls/s only in the first 80 s of load), `compact_stall` 0.3-30/s.  At the observed 2.6 ms per major fault and `pgmajfault` 1-5 k/s the disk path (docs/PS5_BLK_PATH_ANALYSIS.md; the guest path itself costs 25-30 us per request, PS5_BLK_GUEST_PATH.md) is the dominant sink: a thread waiting for readahead blocks every other thread faulting the same file pages.

## The new counters (pf118)

`ps5: fsplit mm mf=n/ms ms=n/ms rf=n/ms rs=n/ms` and `ps5: fsplit io jf= js= lf= ls= ff= fs= thr_us=` (cumulative, `n/ms` pairs; kernel `lkl_ext_user_fault_split_snapshot`, ext_user.h `LKL_FSPLIT_*`).  Each group has a fast half (the call took less than 2^16 cycles = 40 us) and a slow half; slow is by construction time spent asleep.

| key | group |
|---|---|
| mf / ms | handle_mm_fault returned neither RETRY nor MAJOR: fast / slow |
| rf / rs | handle_mm_fault returned VM_FAULT_RETRY (waited for a locked page with the mmap lock dropped): fast / slow |
| jf / js | MAJOR (it did the IO or swap-in): fast / slow |
| lf / ls | `mmap_read_lock` acquisition, per attempt: fast / slow |
| ff / fs | the whole lease-held part of the fault: fast / slow |

Decision rule for the cut (read the last two lines of a BL4 log):

* `ms` (slow minor) a large share of the minor time: the minor faults sleep on page locks, i.e. on the in-flight readahead.  The fix is on the IO side: the file-fault path must not serialise on the first reader (fault-around / readahead sizing, `LKL_READAHEAD_KB`) or the read itself must be faster (the disk path, 0.6-2.4 ms per host call).
* `rs` large: the retry waits on a locked page; same remedy.
* `ls` large: `mmap_lock` convoys; the remedy is per-VMA locking for the fault (Linux 6.x `lock_vma_under_rcu`, which `lkl_kernel_page_fault` does not use: it always takes `mmap_read_lock`), which is allowed by the "match amdgpu/Linux behaviour" rule because it is what Linux does on x86.
* `ff` ~ all of the minor time with `ms`/`rs`/`ls` small: the fault really is CPU-bound and the in-lease code between `handle_mm_fault` calls is what to profile next.

Tests: `tests/fault_split_host.py` (the real macro and snapshot text extracted from `mm_fault.inc`; SMP and UP, split on and off), `tests/ps5_prof_host.py` (the two lines, length < 199), `ext_user/mm.c` compile-checked UP and SMP with and without `-DLKL_FAULT_SPLIT=1`.  Not run: a VM guest or the console; the counters are UNPROVEN there.

## Per-VMA lock in `lkl_kernel_page_fault` (pf118; kill switch `lkl_vma_lock=0`)

What Linux does: x86 (and arm64) try `lock_vma_under_rcu()` first and fall back to `mmap_read_lock()` (`CONFIG_PER_VMA_LOCK`).  `lkl_kernel_page_fault` always took `mmap_read_lock`, so one thread in `mmap` / `munmap` / `mprotect` (a writer) queued every other faulting thread behind it, and a fault that slept inside `handle_mm_fault` held the lock for its whole sleep.  Now (SMP kernels; `kernel/arch/lkl/Kconfig` selects `ARCH_SUPPORTS_PER_VMA_LOCK` for `LKL_SMP`, which turns `CONFIG_PER_VMA_LOCK` on):

1. `lock_vma_under_rcu()`; no VMA, an access error, `VM_FAULT_RETRY` or an error fall back to the unchanged `mmap_read_lock` path (which redoes the fault and reports every error as before);
2. `handle_mm_fault(..., FAULT_FLAG_VMA_LOCK)`; and the resolved page is **projected under the VMA lock alone**: the projection helpers find the VMA through `lkl_kernel_vma_at()` (`current->thread.fault_vma` while projecting; any address outside the locked VMA gets no VMA, never a maple-tree walk) and everything else they touch is protected by the PTL and the projection protocol, as before.  After `VM_FAULT_COMPLETED` (the lock was dropped for IO) the projection takes `mmap_read_lock` as it always did.
3. Kill switch: `lkl_vma_lock=0` on the guest command line (recipe `cmdline.extra`), or at run time `/sys/module/kernel/parameters/lkl_vma_lock`.  Console lines: `ps5: fsplit mm ... vma=ok/retry/other` (faults handled under the VMA lock / fell back after RETRY / fell back for another reason), and `ps5: fsplit io lf= ls=` (the remaining `mmap_read_lock` waits).

Proof (kvmhost slot 4, FreeBSD 14 tier, the real SMP guest kernel built with `-DLKL_FAULT_SPLIT=1`, 4 vCPUs, `scripts/core-vmastorm.py` + `fixtures/vma_fault_storm.c`: 8 fault threads on anonymous / private-file / protection-flipped regions verifying every value they read, plus 0 / 2 / 4 threads of mmap + touch + mprotect split / merge + munmap churn, 6 s runs, off / on / off / on interleaved; `artifacts/vmastorm-14-4b.jsonl`):

| churn threads | lock | `mmap_read_lock` calls per fault | wait cycles of those calls | slow (> 40 us) waits | churn ops/s | fault p99 | corruption |
|---|---|---|---|---|---|---|---|
| 0 | off | 1.00 | 0.16 G | 17 | - | 115-131 us | 0 |
| 0 | on | 0.000002 | 0 | 0 | - | 115 us | 0 |
| 2 | off | 1.00 | 46.7 G | 250 k | 1.4 k | 131-164 us | 0 |
| 2 | on | 0.015 | 3.8 G (-92 %) | 18 k (-93 %) | 1.5 k | 98-115 us | 0 |
| 4 | off | 1.00 | 128.5 G | 653 k | 2.5 k | 164 us | 0 |
| 4 | on | 0.034 | 12.3 G (-90 %) | 62.7 k (-90 %) | 3.1 k (+25 %) | 98 us | 0 |

(sums over the two runs of each cell.)  A 24 s soak with the lock on (12 fault + 4 churn threads, 96 MiB) ran 3.9 M faults, 97 % of them under the VMA lock, with no corruption and no kernel splat.  What the remaining `mmap_read_lock` calls are: the faults that fell back (RETRY after a wait for a locked page, a missing VMA) and the projection after a COMPLETED fault.  Throughput of the faulting threads is unchanged within noise (this is a VM on a loaded host): the gain is the writers' and the other faulters' waiting, not CPU per fault.

Tests: `tests/vma_at_host.py` (the real `lkl_kernel_vma_at`), `tests/fault_split_host.py` (the counters incl. the VMA ones), `ext_user/mm.c` compile-checked UP / SMP with and without `CONFIG_PER_VMA_LOCK`.  Not run: the console (the BL4 expectation is the `ls` / `lf` counters falling and `vma=` showing most faults).
