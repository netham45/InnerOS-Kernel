# Note for the PS5 plan: the core under host memory pressure (CoreSkeleton, 2026-11-19; not implemented)

Status: analysis of the FreeBSD-VM evidence plus the code; the PS5 behaviour is **[INFERENCE]** (no console run). Owner of the plan item: Ps5Core.

## What the evidence says

- Contract's slot-2 death: `core_lease_trip held_ms 1504, hold_hint 2 (fault), hostop_ph 0, comm d3d12.exe`, on a 4 GiB VM with a 3 GiB guest, host swap exhausted, the Venus server OOM-killed repeatedly (`artifacts/wine-venus/`).
- The fault path calls `pmap_enter(vp->pmap, va, page, prot, flags = prot, 0)` with **no `PMAP_ENTER_NOSLEEP`** (`core/mm/mm_proj.c`, MAP op; the comment says "sleepable"). When the host has no free page for a page-table / pv page, `pmap_enter` sleeps in `vm_wait` / `VM_WAIT`. The CPU lease is held by the faulting thread meanwhile, because the fault entry is a lease hold: every other Linux thread waits behind a host allocation. That is an untagged host sleep (`hostop_ph == 0`), exactly the trip's signature.
- The same wall-clock hold age also grows when the holder is only descheduled: one `rtprio` busy loop on a 2-vCPU host raised `max_live_held_ms` from 12 to 683 ms (`artifacts/lease-squeeze/cpu-hog-run.txt`).
- Guest RAM itself is wired at BOOT in 16 KiB blocks (`core/host/host_mem.c`), so paging never touches it; what is *not* pre-allocated is everything the core asks the host for later.

## Why the watchdog is the wrong lever on the console

A watchdog can only decide *what to do about* a stalled holder. On the PS5 [INFERENCE]: RAM is fixed and wired, there is no swap, so the host's answer to shortage is not paging but a long wait or a kill/panic. A holder asleep in `vm_wait` cannot be "fixed" by any lease policy; the allocation must not happen under the lease, or must fail instead of sleeping.

The watchdog change (trip on the holder's on-CPU time; wall bound max(20 x threshold, 30 s)) stops a loaded host from being reported as a wedged core. It does not remove the stall.

## Mitigations to plan (none implemented)

1. **Pre-wire the core's working set at BOOT.** Account for what a guest of N MiB will ask the host for over its life and take it up front, wired: page-table pages for the native process vmspaces (a bounded pool: the number of concurrently projected pages x PTE overhead; `pmap` has no public pre-allocation, so the realistic form is to warm the pmap by projecting a reserve range at BOOT and keeping it, or to reserve free pages via `vm_page_reserve`-style APIs if the PS5 kernel exports them: **to be checked against the console's kernel symbol table**), the kernel stacks and `struct thread`/`proc` of the endpoint pool (`host_stack.c`, `thread_alloc`), the `kva_alloc` windows (already one reservation at BOOT).
2. **Fail instead of sleeping in the lease-held fault path.** Pass `PMAP_ENTER_NOSLEEP` in the projection MAP; on `KERN_RESOURCE_SHORTAGE` the op returns a distinct error to Linux, the fault entry **drops the lease**, waits for memory outside it (a bounded `pause`/`vm_wait` equivalent on the host thread, not under the lease), and retries (bounded, then SIGBUS the task). This turns "all Linux threads stalled behind a host allocation" into "one task waits". The flag value is tier-specific (14.4 `PMAP_ENTER_NOSLEEP`, 11.x same name in `pmap.h`): a loader-provided constant in `lkl_kabi.h` (`LKL_KABI_CONSTS`) like `SRQ_HOLDTD`, no new symbol.
3. **Bound guest RAM against host free at BOOT.** BOOT already has `--ram-min-mib` (a floor when the host cannot give the request). Add the other bound: refuse (or shrink to the floor) when `free_count` after the grant would fall below a configured reserve (e.g. the larger of 256 MiB and 8 % of RAM), so a 3 GiB guest in a 4 GiB VM fails at BOOT with a clear errno instead of dying under load. The check needs only `vm_cnt`-style counters (a kimport read of `vm_free_count` / `vm_cnt.v_free_count`; both tiers have it; on the PS5 to be checked).
4. **Report pressure.** A host free-page count in `SNAPSHOT core` and the lease trip event (cheap, read-only), so a stall is attributable to memory without a reproduction.
5. **Keep the other allocations out of the lease.** `malloc(M_WAITOK)` in the endpoint/thread creation paths already runs outside the lease; audit `core/proc` (`thread_alloc`, `vmspace` allocation) the same way.

## What would validate it

- FreeBSD VM: reproduce Contract's case deliberately (3 GiB guest in a 4 GiB VM, a host hog that exhausts swap) and show: before = lease held during `vm_wait` (hold age grows, hostop 0), after = the lease released while the fault waits, other tasks keep running, no trip.
- PS5: the same measurement is a console run (Main's decision); until then item 2 and 3 are host-tested only.
