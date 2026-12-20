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

**The driver here is not quite the stock one**: `kernel/drivers/virtio/virtio_balloon.c` is the upstream file (Linux 6.12) with three additions, all gated on the device offering the vendor feature
`F_LKL_RUNS` (virtio balloon feature bit 20; a stock driver or a device without it behaves exactly as described above): (1) `fill_balloon` takes whole **2 MiB blocks** (`alloc_pages(order 9)`, `split_page`,
the same `__GFP_NORETRY | __GFP_NOMEMALLOC`; a failure falls back to order-0 pages and is not retried for a second) and sends up to 512 PFNs per request instead of 256; (2) the stats report one extra
tag, 16 = `WORKINGSET_REFAULT_FILE` (pages); (3) nothing else: deflate, the list, the work item are upstream's.  The balloon is still the stock list and stack.

## Ownership: 16 KiB groups, oldest first, and the deflate floor

A loan is one SDK direct-memory page: four aligned 4 KiB guest frames, all inflated.  `balloon_track.h` keeps for each group the inflated bitmask, a `ready` flag (all four set, the owner can map it),
a `lent` flag, an epoch and `pos`, the balloon's depth in 4 KiB pages when the group became complete.

* GET lends the **oldest ready group** (a queue; a returned group goes back to the head).  Lent groups therefore sit at the bottom of the driver's stack.
* `bt_floor()` = deepest lent `pos` + one driver batch (256 PFNs; 512 once the driver negotiated `F_LKL_RUNS`) (capped at what the balloon holds): the smallest size a shrink may ask for without the guest reaching a lent page.  The core
  clamps every TARGET to it (`owner.floor`).  The stack model is `tests/balloon_track_host.c`; without the floor the same random schedules reach lent pages.
* A deflate that does name a lent page is never acked: the request waits (`reclaim_off` names the group in QUERY) until the PUT.  The floor makes this unreachable in practice; the VM test removes the
  floor (`lkl_balloon_test=nofloor`) to prove the wait and the release.

## Two threads

* **gpud policy** (raises).  Every 250 ms: free direct bytes, live Venus contexts, bytes the allocator could not get (`ps5wl_radv_balloon_take_starved`), loans.  Reserve (held, unlent) **64 MiB at every level of free direct memory, with a Venus
  context or without** (user ruling 2026-12-20: "1GB balloon reserve is kind of nuts, it should be 64MB"; it was 256 MiB / 384 / 512 / 1024 MiB by tier, and SotTR on a 5 GiB guest held 1,088 MiB idle for the whole run while the guest swapped 1 GB),
  raised by a starved allocation for a minute (up to 2 GiB) and by the measured drain (BL4: ~2 GiB in 90 s) - both follow demand, not how low the pool reads.  The cost of the small reserve is that a game's first 64 MiB buffer is served at once and the next waits
  for the guest to inflate (host model `deps/mesa/tests/radv-balloon-place.c`: the 2nd 64 MiB buffer waited 860 ms at 100 MiB/s inflation, a cold start 900 ms);
  plus a sixteenth for partly inflated groups (none with 2 MiB blocks), plus the loans.  Raised at once; lowered 64 MiB per 2 s after 10 s of calm memory; down to the 64 MiB floor (not to nothing) 30 s after the last context.  If the core kept a lower target than asked (cap, pressure hold) it asks again after 10 s.
* **core worker** (lowers; the guest always wins).  Cap: 25 % of guest RAM.  A snapshot every 250 ms while the balloon is in use; the stats the Linux driver reports stand in for PSI.
  * *Starved floor* (2026-12-20, the SotTR OOM): even while the GPU is starved the balloon takes only MemAvailable above the larger of 384 MiB and 10 % of MemTotal (`BALLOON_STARVED_FLOOR_*`); **free swap is not counted as room**.  The old
    floor (5 % / 64 MiB, MemAvailable + free swap) let an inflation run a 4.7 GiB guest down to MemAvailable 277 MiB with the free blocks all order 0-1 (buddyinfo `7208 3539 0 0 ...`): a plain `sh` asked for an order-3 GFP_KERNEL
    allocation, reclaim could not make one, and the OOM killer took Steam with 13.7 GiB of swap free.  The guest driver enforces the same headroom itself (`lkl_gtt_headroom` in virtio_balloon.c: the 2 MiB, 16 KiB and single-page loops stop and sleep 200 ms
    when `si_mem_available()` would fall under it), so a target the core accepted cannot push the guest under it between snapshots.  The GPU waits for the balloon or spills (Mesa 0128); host test `core_balloon_host.py` (free swap gives no room).
    **Fragmentation** (same report): the pages the balloon pins are never migrated (`CONFIG_BALLOON_COMPACTION` is off, and a page the host lent to the GPU by frame number cannot be moved: the lent mapping is by PFN), so the driver asks for them UNMOVABLE
    (`LKL_BALLOON_GFP`: `GFP_HIGHUSER`, not `_MOVABLE`: the allocator groups them in unmovable pageblocks instead of scattering them across the movable ones compaction needs), and in GTT mode takes no single page while a whole 16 KiB group is
    wanted (a group that cannot be had after reclaim and compaction ends the round: "GTT inflation waits"; only the remainder under a group, at most 3 pages, is taken singly).  VM proof (`tests/virtio_balloon_gtt_qemu.sh`, 2 GiB guest, churn thread keeping
    scattered single free pages, 4096 order-3 GFP_KERNEL allocations after an over-ask): the headroom guard is what keeps the guest alive (guard removed: `Kernel panic - System is deadlocked on memory`, the OOM kill of its only task); see the test
    header for what the movable / singles changes did and did not change there.
  * *Hard pressure*: an OOM kill, MemAvailable under half its floor (the larger of 256 MiB and 6 % of MemTotal), the guest swapping IN (8 pages in a snapshot: a fault waiting on the swap disk is the stutter), or 2 direct-reclaim stalls in a snapshot.  The whole balloon but what is on loan goes back at once
    (this is what `F_DEFLATE_ON_OOM` would do, from the host's side), and no raise is accepted for 30 s, doubling up to 8x when it recurs within two minutes.  VM: 192 MiB deflated 0.83 s after a guest hog started (it was 3 s+ at 64 MiB a tick).
  * *Page-cache refault* (statistic 16, pages a second between snapshots, by the core's own clock): 2048 pages/s is hard pressure, 1024 pages/s soft.  A guest streaming a game's assets from a page cache the balloon
    squeezed refaults 4-8k pages a second with MemAvailable still high (the cache counts as available), which none of the other inputs sees; the whole unlent balloon goes back and the reserve is not held.  VM: a sparse
    file larger than the guest's RAM read over and over (`balloon_probe refault`), MemAvailable far above its floors, the balloon emptied by the refault rate alone.
  * *Soft pressure*: MemAvailable under its floor, 1 MiB swapped out in a snapshot, or refaults at the soft rate: the balloon halves on each snapshot while it lasts, no raise for 10 s.
  * *No oscillation*: an AIMD **ceiling** on what a raise can reach (starts at the cap; hard pressure halves what the guest held, soft takes a quarter off; +64 MiB per 30 s of quiet), so a raise right after
    pressure cannot take back what the guest just needed; an inflation that stops progressing for 2 s gives up at what the guest holds; ticks follow the clock, and a TARGET wakes the worker.  Hard, soft and refault
    inputs all feed the same ceiling.  The ceiling regrows **by the clock** and never closes below 64 MiB (an empty balloon has no ticks: a tick count left it shut for 100 s+ in the VM), a snapshot older than 5 s
    allows one 64 MiB probing raise (snapshots flow only while the balloon is in use: the last one under a guest hog would otherwise refuse every raise for ever), and pressure that simply continues is ONE
    hold episode (the 8x backoff counts new episodes, not snapshots).
  * *Raise guard*: a raise takes at most half of MemAvailable above the guard (the larger of 768 MiB and 15 % of MemTotal), never more; below the guard none.  An inflation in progress stops where it is when MemAvailable falls under the guard (the driver's allocations run the guest's reclaim).
  * ***GPU starved* (`LKL_BALLOON_F_STARVED`, 2026-12-19)**.  Everything above makes the guest win, which is exactly wrong when the guest is swap-bound and the game's buffers have nowhere else to go (BL4 at a 3.9 GiB guest: the
    policy asked 278528 pages, the core kept 0 or 16384, RADV logged `balloon gave up after 609 ms: can lend 0 target 0` and the allocation fell through to the flexible spill or failed [the log has 8 such lines in that session]).  gpud's policy now flags a TARGET `STARVED` for 60 s after
    an allocation could not be served (`PS5_BALLOON_STARVED_MS`), and sends the same TARGET again every 5 s while the guest holds less than it (the core's own window is `BALLOON_STARVED_TICKS` = 60 s).  While the window is
    open the core: caps at **60 %** of guest RAM (2 GB of VRAM on a 12 GiB console is a ~8.5 GiB guest giving the GPU ~3.9 GiB = 46 %; 512 MiB of VRAM needs 54 %), ignores the hold, the AIMD ceiling and the MemAvailable raise guard, treats low MemAvailable, swapping, refaults, direct-reclaim stalls and a swap-in as nothing (no shrink, no hold), and
    does not give an inflation up that the driver cannot move (the driver keeps retrying: that is the guest reclaiming, swapping, to make room).  An OOM kill in the guest still gives the whole unlent balloon back at once.  What it does NOT ignore is what the guest can
    give without losing a process: **MemAvailable + free swap** (the driver's vendor statistic 17) above a floor of 5 % of RAM (at least 64 MiB).  A starved TARGET is limited to what the guest holds plus that room, the worker raises toward the asked target (`want_starved`) as the room grows
    (a starved TARGET also asks for a fresh snapshot), and an inflation that reaches the floor pauses at what the guest holds (not deflated, not abandoned).  The VM end-to-end test found why: a policy asking ~1 GiB of a guest with ~200 MiB to give let the GTT driver take
    every free page, and kthreadd's order-3 allocation invoked the OOM killer, whose victim was the workload.
    A core without the flag answers EINVAL and gpud sends without it.  Host tests: `tests/core_balloon_host.py` (`t_balloon_starved`, `t_balloon_starved_lapses`), `gpu-server/tests/ps5-balloon-policy.c` (`poll_starved`).  Not run on the console.
    The trade is deliberate: the GPU's memory comes out of a guest that is already short, so the guest swaps harder.  It cannot make a guest with less RAM than the game's working set fast; a larger donation can.
  * A shrink is clamped to the floor under lent groups.  RADV's allocator never sets the target.
  gpud's policy backs off from a clamped raise: 10 s, then 20, 40, 80 s while the core keeps refusing.

## RADV

* `RADV_PS5_BALLOON_GPU_PROVEN` is 1.  Without a ctl from the compositor (no donated-RAM balloon in the session) the balloon path returns false and the spill decides.
* The groups are mapped one SDK call each (`sceKernelMapDirectMemory`, CPU RW + GPU RW, `MAP_FIXED`, 16 KiB alignment) back to back into one range: the device-memory region (2 MiB VA granules) or, for a 32-bit window buffer,
  the window's arena (64 KiB granules; the range is reserved again after each group's unmap so the kernel cannot place another mapping in the hole).  No physical contiguity beyond 16 KiB is needed.
* Retirement: only the deferred-free reaper, after the submission marker, unmaps and PUTs; a refusal keeps the buffer and the loan (`ps5_balloon_heap.h`).
* Budget (honest): heaps and budget are what the direct pool has left; lent groups are already in the device's usage and add no headroom, the reserve behind them is not promised to large allocations.

## Runs: exportable blobs from the balloon (`GET_RUN` / `PUT_RUN` / `RUNS`)

The guest/host split is static, and 16 KiB groups cannot back a buffer the renderer **exports** to the guest (a Venus host-visible blob): `ps5wl_radv_direct_export` registers ONE contiguous direct-memory range
(`LKL_CTL_DMEMPOOL EXPORT_BO`).  Guest RAM is one direct-memory donation, so groups that are consecutive in guest RAM are a contiguous range of direct memory; `sceKernelMapDirectMemory` takes a sub-range of an
allocation by its SDK offset (the balloon's own map does it for every group; 48 MiB lent on the console).  The 2 MiB-block driver makes long ready stretches.

* **Core** (`lkl_core_abi.h`, no struct change: the 72-byte `lkl_ctl_balloon_args` is as it was; cmds 5-7, counts in 16 KiB groups): `GET_RUN` lends `target_pages` consecutive ready groups as one unit under one epoch,
  only when the first and last group resolve in ONE donated run (so physical memory and the SDK's offsets are consecutive); `PUT_RUN` returns it; `RUNS` reports the longest ready stretch and the ready groups.
  An old core answers EINVAL.  `bt_find_run` / `bt_lend_run` / `bt_put_run` in `balloon_track.h`.
* **Export**: `dpool_export` refuses a mapping inside a donation as before, except a BO that is wholly lent balloon groups of one donated run; it **pins** them (`bt_pin_range`): PUT / PUT_RUN of a pinned group is EBUSY,
  so the guest cannot take the blob's memory back (a deflate naming it waits).  The registration's release (and `ps5_dmem_drop_all` at HALT / controller exit) unpins.  The ledger (`pgown`) allows a window page on a lent group.
* **RADV** (Mesa 0126): a buffer `ps5wl_radv_direct_export` could export (CPU access + ZERO_VRAM + not interprocess-shared, not window32) that the direct pool cannot place takes one balloon RUN (one GET_RUN, one SDK map,
  `RADV_PS5_BALLOON_RUN`) before the flexible spill; the blob's lifetime is the buffer's: release of the registration, then the deferred BO free unmaps the run and `PUT_RUN`s it.  `ps5wl_radv_direct_fits` also answers yes when
  `RUNS` reports a stretch long enough.  A run is at most 1 GiB.
* Fragmentation: the guest may not have 2 MiB blocks free (a long-running guest); the driver then inflates order-0 pages and long runs are scarce: `RUNS` says so, `fits` says no, gpud routes the allocation FD-backed.

## GTT mode: the guest's RAM as the GPU's system memory (`VIRTIO_BALLOON_F_LKL_GTT`, 2026-12-19)

The ruling: on this platform system RAM and VRAM are the same memory (guest RAM and the GPU's pool come out of the same direct pool), so GPU memory that does not fit the direct pool belongs in the guest's RAM, slower,
the way amdgpu's GTT is system RAM.  The pieces were all here (RADV's placement falls back direct pool -> scatter -> balloon -> flexible spill; the balloon's groups are guest pages the host maps into the GPU's address space
with `sceKernelMapDirectMemory`, 16 KiB at a time, no contiguity beyond the 16 KiB group; a Venus blob that must be exported takes a RUN); what made them not engage was that the guest *refused* (the core's guards,
see "GPU starved") and *could not supply* (the driver's allocations gave up after one reclaim pass).  What a Venus guest cannot do is hand pages to one particular `vkAllocateMemory`: the allocation is executed by the host's RADV
from the command ring, so the guest's pages reach it through the balloon (the only guest -> host page channel), and a Venus blob in this stack is always host-allocated (`blob=0/0/0` in `ps5: vgpu kinds`; the core refuses
`MEM_GUEST` / `HOST3D_GUEST`).

* **Guest driver** (`kernel/drivers/virtio/virtio_balloon.c`): the device offers vendor feature bit 21, `VIRTIO_BALLOON_F_LKL_GTT` (always, `dev_balloon.c`).  Negotiated, (1) inflation allocations **reclaim**: aligned 16 KiB groups
  (`alloc_pages(order 2)`, then single pages) with `GFP_HIGHUSER_MOVABLE | __GFP_NOMEMALLOC | __GFP_RETRY_MAYFAIL` instead of `__GFP_NORETRY`: page cache is dropped and anonymous memory swapped out until the target is met or
  reclaim stops making progress; `__GFP_RETRY_MAYFAIL` skips the OOM killer (`mm/page_alloc.c`, `__alloc_pages_may_oom`), so an inflation fails, it never kills; the stock driver's one pass per page plus `msleep(200)` moved a
  swap-bound guest a few pages per 200 ms.  (2) the pages **stay counted in the guest's RAM**: `adjust_managed_page_count` is skipped on inflate and deflate, so MemTotal does not fall, MemFree and MemAvailable do: GPU memory is
  *used* RAM, as a GPU driver's pinned buffers are on a PC.  The driver logs `GTT mode: ...` at probe.  The 2 MiB-block attempt for runs (F_LKL_RUNS) is as before (NORETRY, opportunistic).
* **Core**: nothing new for the mapping; STARVED (above) lets the GPU's demand win over the guest's protections; the cap while starved is half of the guest's RAM (amdgpu's default GTT size).
* **gpud**: the policy thread sleeps in 10 ms slices and polls the moment a buffer records a demand (`ps5wl_radv_balloon_starved_pending`, Mesa 0137; an older libvulkan leaves the 250 ms tick), at most 20 polls a second.
* **RADV** (Mesa 0138): the GTT-like heap is half of the guest's RAM (was a quarter) and its **budget promises all of it** that is not on loan (was: only the pages the balloon already held, so an empty balloon left a title
  sizing its pools from the direct pool alone at a 10 GiB guest).  A lent group is in the usage already, so the budget does not move when a buffer is placed.  A buffer waits up to 12 s for the guest (0131).
* **Tests**: `tests/virtio_balloon_gtt_qemu.sh` (real Linux 6.12 with lockdep and page poisoning, QEMU's virtio-balloon; `gtt-test.patch` is the only change, a module parameter that stands for the host offering the feature, so the
  same kernel runs GTT mode and the stock driver): a 1 GiB guest with a 640 MiB patterned anonymous hog and 256 MiB of swap, QEMU's balloon asked to leave the guest 640 MiB (the inflation can only succeed by swapping), then 200 MiB
  (more than reclaim can give).  GTT mode: reaches the first target in 1.0-1.5 s (the stock driver: 1.5-3.5 s over runs; the test's clock ticks at 0.5 s and it only requires GTT < 0.8 x stock), MemTotal unchanged at 979888 kB (stock: 586672
  with 384 MiB inflated), swaps (~110 MiB), and on the impossible ask stalls where swap runs out (481 MiB left to the guest, SwapFree 0) with no OOM kill, warning or lockdep report; the hog's data is intact; deflate returns everything
  and MemTotal comes back exactly.  Two clean runs of the whole script at this configuration pass (and two at the earlier 1 GiB-swap one).  Mutants (kvmhost): GTT mode counting the pages out of MemTotal, an unmatched adjust on deflate, an unmatched adjust on inflate
  (each fails the MemTotal checks), allocations with neither `__GFP_RETRY_MAYFAIL` nor `__GFP_NORETRY` (the guest dies in the over-ask: OOM) are all killed; `__GFP_RETRY_MAYFAIL` -> `__GFP_NORETRY` is NOT: the timing is too coarse to tell
  them apart (0.6 x stock against 0.5-0.67 x for the real driver), so that choice rests on the allocator source (`mm/page_alloc.c`: NORETRY gives up after one reclaim pass), not on this test.  The speed gain is measured with
  swap on a RAM disk; `[INFERENCE]` it is larger on a slow disk, where each of the stock driver's failed attempts waits 200 ms.  Also: `core_balloon_host.py` (the feature is offered; clean under ASan/UBSan; TSan reports only the test
  mock's byte-wise config-space write against the worker's atomic read of `config[]` (`dev_balloon.c` tick), a pattern this change did not touch; no TSan baseline run),
  `deps/mesa/tests/radv-direct-memory.c` (capacity, headroom, no double count), `radv-balloon-place.c`, `gpud-radv-symbols.py`.
* **Not proven**: any of it on the console (the driver's behaviour with the Sony-donated RAM, the SDK maps of reclaimed pages, the speed of a PS5 guest's swap), the page alignment of the order-2 groups as seen by the core
  (buddy-allocator guarantee, not measured), and a Venus allocation of real size through all the layers (kvmhost has no console GPU and no Venus guest).  A guest smaller than the game's working set stays slow: the pages are the
  guest's own, so the swap that frees them is the cost; a larger donation is the lever.

## Lifetime

HALT is refused with EBUSY while a group is lent and GETs stop (`quiesce`); gpud's stop retires and PUTs first.  The exit path waits for lent views before it restores the DMAP (`exit_wait_balloon_views`).

## Tests

* `tests/balloon_track_host.py`: queue order, epochs, floor against the LIFO model.
* `tests/core_balloon_host.py` (`core/dev/test/dev_balloon_host.inc`): protocol, cap, floor clamp, guest-pressure shrink and hold, pattern checks on a guest write into the balloon, deflate waiting on a loan, guest-wins and no-oscillation, runs (lend, pin, return, stale epoch, holes), refault pressure.
* `tests/core_mm_host.py --ps5 --donation`: `ps5_ram.c` over the tracker, runs never spanning two donated runs, the BO export of a lent run (refused unlent, pinned, released).
* `gpu-server/tests/ps5-balloon-policy.c`, `ps5-balloon-heap.c`.
* `scripts/core-balloon.py` (FreeBSD VM, real guest kernel): inflate, lend/return, 2 MiB runs (`bl-runs`), floor, page-cache refault (`bl-refault`), pressure from a guest hog, deflate waiting on a loan, HALT with a loan.

## Not proven on the console

A run exported to the guest end to end (the controller's mapping of a donated sub-range registered by `EXPORT_BO`, the guest's window over lent guest RAM, the GPU's access to it); the core's pin and the lifetime are host-tested only.

GPU read/write through a mapped group and the order of retire / unmap / PUT against the GPU's last write (the retire marker must include a write-back of the GPU's L2 for system-memory writes).  Inflate throughput
and the share of inflated pages that complete a 16 KiB group on a long-running guest are measured by the VM test only on an idle guest.
