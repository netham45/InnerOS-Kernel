# GPU memory from guest RAM: the guest's virtio-balloon lends 16 KiB groups to RADV

Status: implemented and host-tested; the FreeBSD VM tier binds the stock Linux driver and drives inflate / GET / PUT / deflate (`scripts/core-balloon.py`).
**Not run on the console.**  Everything below tagged *read* comes from the source in this tree (the Linux driver is `vendor/lkl/drivers/virtio/virtio_balloon.c`).

User rulings (USER-RULINGS.md, "Balloon"): use the existing virtio_balloon; two threads; frontend and Linux share a lifetime.

## What it is for

The guest's RAM is a fixed, exclusive donation of direct memory.  When the title has taken the direct pool, the driver's own small buffers (SotTR: a 593 KiB descriptor
pool, `RADV_BO_PRIORITY_DESCRIPTOR`, flags 32BIT) cannot be placed and the Venus ring dies.  The balloon turns idle guest RAM (mostly page cache) into direct memory
RADV can map: a buffer the pool cannot place is backed by 16 KiB groups the guest has inflated.  Order of placement in `radv_ps5_memory_alloc_bo`:
direct pool, scatter, balloon, flexible spill (0103).  It is **not** a host heap: free direct memory already backs a heap without the guest, and the
reserve is small-buffer memory (buffers over 16 MiB are not balloon-backed).

## Pieces

| piece | where |
|---|---|
| guest driver | stock `virtio_balloon`, `CONFIG_VIRTIO_BALLOON=y`, `# CONFIG_BALLOON_COMPACTION is not set` (`config/lkl-systemd.config`, pinned in `config/required-kernel-options.txt`) |
| device | `core/dev/dev_balloon.c`: virtio-mmio id 5, inflate / deflate / stats queues, features `STATS_VQ` only |
| ownership | `core/dev/balloon_track.h` (header only): per 16 KiB group the inflated bits, the READY queue, the LOAN list, `pos`; used by `core/target/ps5/ps5_ram.c` and by the test owner |
| ctl | `LKL_CTL_BALLOON` (op 20): TARGET, GET, PUT, QUERY; bound donor only |
| core worker (thread 1) | `balloon_worker` in `dev_balloon.c`: guest-pressure policy, deflate completion |
| gpud policy (thread 2) | `gpu-server/core/ps5_balloon_policy.h` + `balloon_policy_main` in `gpud.c`: the standing reserve |
| RADV | patches 0061 (loans, retirement) and the window32 / starvation / budget patch after it |

## The stock driver, read

* `fill_balloon`: up to 256 order-0 pages per round, `__GFP_NORETRY | __GFP_NOMEMALLOC` (an inflate never kills a process and never dips into reserves), `msleep(200)` when
  an allocation fails, then the work item runs again.  `leak_balloon` takes pages from the **head** of the balloon list, and `balloon_page_enqueue` adds at the head: the balloon is a
  **stack, the most recently inflated pages are deflated first**.  The host cannot choose which pages a deflate names.
* Inflate and deflate share one work item (`update_balloon_size_func`).  A deflate that names a lent page waits in `tell_host` for the device's ack, and nothing else
  (including an inflate) runs meanwhile.
* The stats buffer is held by the device; completing it makes the driver post a fresh snapshot (`stats_request`).  The core completes it every tick while the balloon is in use.
* `F_DEFLATE_ON_OOM` is **not offered**: the OOM notifier would deflate the newest pages and wait for an ack the GPU may not be able to give.  `F_REPORTING`, free-page hinting and poisoning are not offered
  (all mean "the host may drop the pages"; the opposite of ownership).  `BALLOON_COMPACTION` is off: migration inflates a new page and deflates the old one, with the page locked.

## Ownership: 16 KiB groups, oldest first, and the deflate floor

A loan is one SDK direct-memory page: four aligned 4 KiB guest frames, all inflated.  `balloon_track.h` keeps for each group the inflated bitmask, a `ready` flag (all four set, the owner can map it),
a `lent` flag, an epoch and `pos`, the balloon's depth in 4 KiB pages when the group became complete.

* GET lends the **oldest ready group** (a queue; a returned group goes back to the head).  Lent groups therefore sit at the bottom of the driver's stack.
* `bt_floor()` = deepest lent `pos` + one 256-page driver batch (capped at what the balloon holds): the smallest size a shrink may ask for without the guest reaching a lent page.  The core
  clamps every TARGET to it (`owner.floor`).  The stack model is `tests/balloon_track_host.c`; without the floor the same random schedules reach lent pages.
* A deflate that does name a lent page is never acked: the request waits (`reclaim_off` names the group in QUERY) until the PUT.  The floor makes this unreachable in practice; the VM test removes the
  floor (`lkl_balloon_test=nofloor`) to prove the wait and the release.

## Two threads

* **gpud policy** (raises).  Every 250 ms: free direct bytes, live Venus contexts, bytes the allocator could not get (`ps5wl_radv_balloon_take_starved`), loans.  Reserve (held, unlent) 128 MiB with a context and
  at least 2 GiB free, 256 MiB below 2 GiB, 512 MiB below 1 GiB, 768 MiB below 256 MiB or for a minute after a starved allocation; plus a sixteenth for partly inflated groups, plus the loans.
  Raised at once; lowered 64 MiB per 2 s after 10 s of calm memory; given back 30 s after the last context.  If the core kept a lower target than asked (cap, pressure hold) it asks again after 10 s.
* **core worker** (lowers; the guest always wins).  Cap: 25 % of guest RAM.  A snapshot every 250 ms while the balloon is in use; the stats the Linux driver reports stand in for PSI.
  * *Hard pressure*: an OOM kill, MemAvailable under half its floor (the larger of 256 MiB and 6 % of MemTotal), the guest swapping IN (8 pages in a snapshot: a fault waiting on the swap disk is the stutter), or 2 direct-reclaim stalls in a snapshot.  The whole balloon but what is on loan goes back at once
    (this is what `F_DEFLATE_ON_OOM` would do, from the host's side), and no raise is accepted for 30 s, doubling up to 8x when it recurs within two minutes.  VM: 192 MiB deflated 0.83 s after a guest hog started (it was 3 s+ at 64 MiB a tick).
  * *Soft pressure*: MemAvailable under its floor, or 1 MiB swapped out in a snapshot: the balloon halves, no raise for 10 s.
  * *Raise guard*: a raise takes at most half of MemAvailable above the guard (the larger of 768 MiB and 15 % of MemTotal), never more; below the guard none.  An inflation in progress stops where it is when MemAvailable falls under the guard (the driver's allocations run the guest's reclaim).
  * A shrink is clamped to the floor under lent groups.  RADV's allocator never sets the target.
  gpud's policy backs off from a clamped raise: 10 s, then 20, 40, 80 s while the core keeps refusing.

## RADV

* `RADV_PS5_BALLOON_GPU_PROVEN` is 1.  Without a ctl from the compositor (no donated-RAM balloon in the session) the balloon path returns false and the spill decides.
* The groups are mapped one SDK call each (`sceKernelMapDirectMemory`, CPU RW + GPU RW, `MAP_FIXED`, 16 KiB alignment) back to back into one range: the device-memory region (2 MiB VA granules) or, for a 32-bit window buffer,
  the window's arena (64 KiB granules; the range is reserved again after each group's unmap so the kernel cannot place another mapping in the hole).  No physical contiguity beyond 16 KiB is needed.
* Retirement: only the deferred-free reaper, after the submission marker, unmaps and PUTs; a refusal keeps the buffer and the loan (`ps5_balloon_heap.h`).
* Budget (honest): heaps and budget are what the direct pool has left; lent groups are already in the device's usage and add no headroom, the reserve behind them is not promised to large allocations.

## Lifetime

HALT is refused with EBUSY while a group is lent and GETs stop (`quiesce`); gpud's stop retires and PUTs first.  The exit path waits for lent views before it restores the DMAP (`exit_wait_balloon_views`).

## Tests

* `tests/balloon_track_host.py`: queue order, epochs, floor against the LIFO model.
* `tests/core_balloon_host.py` (`core/dev/test/dev_balloon_host.inc`): protocol, cap, floor clamp, guest-pressure shrink and hold, pattern checks on a guest write into the balloon, deflate waiting on a loan.
* `tests/core_mm_host.py --ps5 --donation`: `ps5_ram.c` over the tracker.
* `gpu-server/tests/ps5-balloon-policy.c`, `ps5-balloon-heap.c`.
* `scripts/core-balloon.py` (FreeBSD VM, real guest kernel): inflate, lend/return, floor, pressure from a guest hog, deflate waiting on a loan, HALT with a loan.

## Not proven on the console

GPU read/write through a mapped group and the order of retire / unmap / PUT against the GPU's last write (the retire marker must include a write-back of the GPU's L2 for system-memory writes).  Inflate throughput
and the share of inflated pages that complete a 16 KiB group on a long-running guest are measured by the VM test only on an idle guest.
