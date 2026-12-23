# GPU memory from guest RAM: the guest's virtio-balloon lends 2 MiB blocks to RADV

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
| device | `core/dev/dev_balloon.c`: virtio-mmio id 5, inflate / deflate / stats queues, features `STATS_VQ`, `F_LKL_RUNS`, `F_LKL_GTT`, `F_LKL_KEEP` (required) |
| ownership | `core/dev/balloon_track.h` (header only): per 16 KiB group the inflated bits and the READY queue; used by `core/target/ps5/ps5_ram.c` and by the test owner |
| ctl | `LKL_CTL_BALLOON` (op 20): TARGET, GET, PUT, QUERY; bound donor only |
| core worker (thread 1) | `balloon_worker` in `dev_balloon.c`: guest-pressure policy |
| gpud policy (thread 2) | `gpu-server/core/ps5_balloon_policy.h` + `balloon_policy_main` in `gpud.c`: the target is what is needed |
| RADV | patches 0061 (loans, retirement), 0128-0137 (the wait), 0193 (need, progress, budget, free-memory walk) |

## The stock driver, read

* `fill_balloon`: up to 256 order-0 pages per round, `__GFP_NORETRY | __GFP_NOMEMALLOC` (an inflate never kills a process and never dips into reserves), `msleep(200)` when
  an allocation fails, then the work item runs again.  `leak_balloon` takes pages from the **head** of the balloon list, and `balloon_page_enqueue` adds at the head: the balloon is a
  **stack, the most recently inflated pages are deflated first**.  The host cannot choose which pages a deflate names.
* Inflate and deflate share one work item (`update_balloon_size_func`).  The stock deflate names pages and the device can only take them or make the request wait; `F_LKL_KEEP` (below) is why a deflate here never waits.
* The stats buffer is held by the device; completing it makes the driver post a fresh snapshot (`stats_request`).  The core completes it every tick while the balloon is in use.
* `F_DEFLATE_ON_OOM` is **not offered**: the OOM notifier would deflate the newest pages and wait for an ack the GPU may not be able to give.  `F_REPORTING`, free-page hinting and poisoning are not offered
  (all mean "the host may drop the pages"; the opposite of ownership).  `BALLOON_COMPACTION` is off: migration inflates a new page and deflates the old one, with the page locked.

**The driver here is not quite the stock one**: `kernel/drivers/virtio/virtio_balloon.c` is the upstream file (Linux 6.12) with three additions, all gated on the device offering the vendor feature
`F_LKL_RUNS` (virtio balloon feature bit 20; a stock driver or a device without it behaves exactly as described above): (1) `fill_balloon` takes whole **2 MiB blocks** (`alloc_pages(order 9)`, `split_page`,
the same `__GFP_NORETRY | __GFP_NOMEMALLOC`; a failure falls back to order-0 pages and is not retried for a second) and sends up to 512 PFNs per request instead of 256; (2) the stats report one extra
tag, 16 = `WORKINGSET_REFAULT_FILE` (pages); (3) nothing else: deflate, the list, the work item are upstream's.  The balloon is still the stock list and stack.

## Ownership: 16 KiB groups, oldest first, and deflate around the loans

A loan is one SDK direct-memory page: four aligned 4 KiB guest frames, all inflated.  `balloon_track.h` keeps for each group the inflated bitmask, a `ready` flag (all four set, the owner can map it),
a `lent` flag and an epoch.

* GET lends the **oldest ready group** (a queue; a returned group goes back to the head).
* A deflate carries a second, device-writable buffer (`F_LKL_KEEP`, vendor feature bit 22): a bitmap in which the device marks the PFNs that are lent.  It releases the others, and the driver puts the marked
  pages back at the old end of its list and takes the next ones.  A loan never blocks a deflate, and one old loan no longer pins everything inflated after it (on the console 8 MiB of loans held 535 MiB of guest RAM).
* `bt_floor()` = the pages on loan.  The core clamps every TARGET to it (`owner.floor`).  Model: `tests/balloon_track_host.c`.

## Two threads

* **gpud policy** (sets the target).  The target is the loans, plus what waiting allocations still need (`ps5wl_radv_balloon_waiting_bytes`), plus a **64 MiB** standing reserve (user ruling 2026-12-20:
  "1GB balloon reserve is kind of nuts, it should be 64MB") and a sixteenth of it for partly inflated groups.  Nothing else: it used to ask for the loans plus twice the last refused request for a minute (one 625 MiB
  buffer drove the balloon to 2.1 GiB with 1.4 GiB idle).  Raised at once (polled within 10 ms of a new demand).  A target the guest has not reached and nothing needs is lowered at once; pages held beyond the need
  for 5 s go back, as much as stayed surplus for the whole time.  If the core kept a lower target than asked (cap, pressure hold) it asks again after 10 s; a waiting allocation does not wait for that.
* **core worker** (lowers).  Cap: 25 % of guest RAM.  A snapshot every 250 ms while the balloon is in use; the stats the Linux driver reports stand in for PSI.
  * *The guest's headroom* (2026-12-20, the SotTR OOM): the balloon takes only MemAvailable above the larger of 384 MiB and 10 % of MemTotal.  An inflation that ran a 4.7 GiB guest down to MemAvailable 277 MiB with the free
    blocks all order 0-1 (buddyinfo `7208 3539 0 0 ...`) failed a plain `sh`'s order-3 GFP_KERNEL allocation and the OOM killer took Steam with 13.7 GiB of swap free.  The **guest driver** enforces it
    (`lkl_gtt_headroom` in virtio_balloon.c): at the floor it **reclaims to get back above it** before it takes more (proactive reclaim on the root group, the `memory.reclaim` path, swappiness 200, while more swap than
    the floor is free), and stops, waiting with a doubling pause, when that makes no progress.  Until 2026-12-21 the core lowered the target to what the guest held instead: nothing in the guest then freed memory, and a
    waiting buffer gave up after 600 ms with gigabytes of swap free.  It logs `GTT inflation held back: reclaimed=N pages ...` at most once in 10 s.
    **Fragmentation** (same report): the pages the balloon pins are never migrated (`CONFIG_BALLOON_COMPACTION` is off, and a page the host lent to the GPU by frame number cannot be moved: the lent mapping is by PFN), so in GTT mode the driver takes
    only whole 2 MiB blocks, from a **movable zone** (the core adds `movablecore=` of 60 % of RAM, the most the balloon may hold, when the guest lends; every other page of that zone can be moved, so compaction can still make a block after hours of use,
    and the loans leave no half-used pageblock behind).  Kernel allocations (slab, page tables, kernel stacks) stay outside it: at least 40 % of RAM and never less than 1 GiB (pf276 SotTR, 2.8 GiB guest: kernel memory peaked
    near 0.4 GiB).  A block that cannot be had after reclaim and compaction ends the round: "GTT inflation waits".  The target is rounded up
    to a block.  VM proof of the headroom guard (`tests/virtio_balloon_gtt_qemu.sh`, 2 GiB guest, churn thread keeping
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
  * ***GPU starved* (`LKL_BALLOON_F_STARVED`, 2026-12-19)**.  Everything above makes the guest win, which is exactly wrong when the guest is swap-bound and the game's buffers have nowhere else to go.  gpud's policy flags a
    raise `STARVED` for 60 s after an allocation waited or was refused (`PS5_BALLOON_STARVED_MS`), and sends the same TARGET again every 5 s while the guest holds less than it (the core's own window is
    `BALLOON_STARVED_TICKS` = 60 s).  **A thrashing guest overrides it** (console, pf276 SotTR: a 2.8 GiB guest reading 500-3000 pages/s back from swap was still being taken from): while the guest swaps in from disk 256 pages/s or more (over at least 1 s, and for 5 s after; zram decompressions are not counted, the driver reports the swap disk's reads apart) no raise is accepted, starved or not, everything not on loan goes back, and QUERY reports no room.  While the window is open the core caps at **60 %** of guest RAM (2 GB of VRAM on a 12 GiB console is a ~8.5 GiB guest giving the GPU ~3.9 GiB = 46 %; 512 MiB of VRAM needs 54 %),
    ignores the hold, the AIMD ceiling and the MemAvailable raise guard, treats low MemAvailable, swapping, refaults, direct-reclaim stalls and a swap-in as nothing (no shrink, no hold), and **keeps the target at what
    was asked**: the driver keeps the guest's headroom itself.  An OOM kill in the guest still gives the whole unlent balloon back at once.  A core without the flag answers EINVAL and gpud sends without it.
    The trade is deliberate: the GPU's memory comes out of a guest that is already short, so the guest swaps harder.  It cannot make a guest with less RAM than the game's working set fast; a larger donation can.
  * A shrink is clamped to the pages on loan.  RADV's allocator never sets the target.

## RADV

* `RADV_PS5_BALLOON_GPU_PROVEN` is 1.  Without a ctl from the compositor (no donated-RAM balloon in the session) the balloon path returns false and the spill decides.
* A buffer's groups are taken 2 MiB at a time (`ps5_balloon_take_blocks`: one `GET_RUN` of 128 groups per block, single groups for the rest), and each block is one `sceKernelMapDirectMemory` call (CPU RW + GPU RW, `MAP_FIXED`) back to back into one
  range: the device-memory region (2 MiB VA granules) or, for a 32-bit window buffer, the window's arena (64 KiB granules; the range is reserved again after each unmap so the kernel cannot place another mapping in the hole).
* Buffers of up to 4 MiB share **slabs** (`radv_ps5_suballoc.h`): 32 MiB of the direct pool (one allocation, one mapping) or, with the pool short, 8 MiB of lent blocks (four mappings).  Exportable, imported, scanout, replayable and
  renderer-exportable buffers never share one.  The console's kernel records follow the bytes, not the buffer count (host test `deps/mesa/tests/radv-suballoc.c`).
* Retirement: only the deferred-free reaper, after the submission marker, unmaps and PUTs; a refusal keeps the buffer and the loan (`ps5_balloon_heap.h`).
* A buffer the direct pool cannot place takes what the balloon holds ready, then the flexible spill, and only then waits for the balloon, while the guest keeps inflating (stall bound 4 s, maximum 10 s); one buffer takes its
  groups at a time.
* Heap sizes: the direct pool's free bytes plus the balloon's capacity (60 % of the guest's RAM), each byte in one of the two heaps.  Budget: the balloon's part is no more than the guest can back now (QUERY's `room_pages`:
  MemAvailable above the floor, swap not counted, plus the unlent pages held); there is no minimum.  Logged once a minute (`radv/ps5: balloon budget: ...`).

## Runs: exportable blobs from the balloon (`GET_RUN` / `PUT_RUN` / `RUNS`)

The guest/host split is static, and 16 KiB groups cannot back a buffer the renderer **exports** to the guest (a Venus host-visible blob): `ps5wl_radv_direct_export` registers ONE contiguous direct-memory range
(`LKL_CTL_DMEMPOOL EXPORT_BO`).  Guest RAM is one direct-memory donation, so groups that are consecutive in guest RAM are a contiguous range of direct memory; `sceKernelMapDirectMemory` takes a sub-range of an
allocation by its SDK offset (the balloon's own map does it for every group; 48 MiB lent on the console).  The 2 MiB-block driver makes long ready stretches.

* **Core** (`lkl_core_abi.h`, no struct change: the 72-byte `lkl_ctl_balloon_args` is as it was; cmds 5-7, counts in 16 KiB groups): `GET_RUN` lends `target_pages` consecutive ready groups as one unit under one epoch,
  only when the first and last group resolve in ONE donated run (so physical memory and the SDK's offsets are consecutive); `PUT_RUN` returns it; `RUNS` reports the longest ready stretch and the ready groups.
  An old core answers EINVAL.  `bt_find_run` / `bt_lend_run` / `bt_put_run` in `balloon_track.h`.
* **Export**: `dpool_export` refuses a mapping inside a donation as before, except a BO that is wholly lent balloon groups of one donated run; it **pins** them (`bt_pin_range`): PUT / PUT_RUN of a pinned group is EBUSY,
  so the guest cannot take the blob's memory back (a deflate keeps it, as any lent group).  The registration's release (and `ps5_dmem_drop_all` at HALT / controller exit) unpins.  The ledger (`pgown`) allows a window page on a lent group.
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

* **Guest driver** (`kernel/drivers/virtio/virtio_balloon.c`): the device offers vendor feature bit 21, `VIRTIO_BALLOON_F_LKL_GTT` (always, `dev_balloon.c`).  Negotiated, (1) inflation allocations **reclaim** and compact: aligned 2 MiB blocks
  (`alloc_pages(order 9)`) with `GFP_HIGHUSER_MOVABLE | __GFP_NOMEMALLOC | __GFP_RETRY_MAYFAIL` instead of `__GFP_NORETRY`: page cache is dropped and anonymous memory swapped out until the target is met or
  reclaim stops making progress; `__GFP_RETRY_MAYFAIL` skips the OOM killer (`mm/page_alloc.c`, `__alloc_pages_may_oom`), so an inflation fails, it never kills; the stock driver's one pass per page plus `msleep(200)` moved a
  swap-bound guest a few pages per 200 ms.  (2) the pages **stay counted in the guest's RAM**: `adjust_managed_page_count` is skipped on inflate and deflate, so MemTotal does not fall, MemFree and MemAvailable do: GPU memory is
  *used* RAM, as a GPU driver's pinned buffers are on a PC.  The driver logs `GTT mode: ...` at probe.  Without GTT mode the 2 MiB-block attempt for runs (F_LKL_RUNS) is as before (NORETRY, opportunistic).
* **Core**: nothing new for the mapping; STARVED (above) lets the GPU's demand win over the guest's protections; the cap while starved is half of the guest's RAM (amdgpu's default GTT size).
* **gpud**: the policy thread sleeps in 10 ms slices and polls the moment a buffer records a demand (`ps5wl_radv_balloon_starved_pending`, Mesa 0137; an older libvulkan leaves the 250 ms tick), at most 20 polls a second.
* **RADV**: heap sizes, budget and the wait are described under "RADV" above.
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

* `tests/balloon_track_host.py`: queue order, epochs, deflate around random loans against a model of the driver's list.
* `tests/core_balloon_host.py` (`core/dev/test/dev_balloon_host.inc`): protocol, cap, floor clamp, guest-pressure shrink and hold, pattern checks on a guest write into the balloon, a deflate over lent pages, guest-wins and no-oscillation, runs (lend, pin, return, stale epoch, holes), refault pressure.
* `tests/core_mm_host.py --ps5 --donation`: `ps5_ram.c` over the tracker, runs never spanning two donated runs, the BO export of a lent run (refused unlent, pinned, released).
* `gpu-server/tests/ps5-balloon-policy.c`, `ps5-balloon-heap.c`.
* `scripts/core-balloon.py` (FreeBSD VM, real guest kernel): inflate, lend/return, 2 MiB runs (`bl-runs`), floor, page-cache refault (`bl-refault`), pressure from a guest hog, deflate around loans (`bl-keep`), HALT with a loan.
* `scripts/core-balloon-gpu.py` (FreeBSD VM): the whole chain (gpud's policy, RADV's wait and claim) at the console's VRAM splits, the guest holding idle anonymous memory just above the floor with a swap disk.

## Not proven on the console

A run exported to the guest end to end (the controller's mapping of a donated sub-range registered by `EXPORT_BO`, the guest's window over lent guest RAM, the GPU's access to it); the core's pin and the lifetime are host-tested only.

GPU read/write through a mapped group and the order of retire / unmap / PUT against the GPU's last write (the retire marker must include a write-back of the GPU's L2 for system-memory writes).  Inflate throughput
and the share of inflated pages that complete a 16 KiB group on a long-running guest are measured by the VM test only on an idle guest.
