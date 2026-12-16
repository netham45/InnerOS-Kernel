# Direct-memory pool blobs (`LKL_CTL_DMEMPOOL`, v1)

**Problem (g25 hwgl12 core18h2, GravityMark, `...gravitymark-first-9530.log:58329`).** Every Venus HOST_VISIBLE allocation was backed by a FreeBSD SHM object (`RESOURCE_CREATE_BLOB` -> one `DTYPE_SHM` descriptor, `RESOURCE_MAP_BLOB` -> `lkl_win_import_fd_at`: `shm_map` into `kernel_map`, wired, charged to the compositor's ~409 MiB flexible budget). A 32 MiB allocation failed with ENOMEM at 1080p. Direct memory the controller owns is not chargeable that way and no SDK call turns it into an SHM descriptor, so the core maps **physical runs** into the guest window instead.

## Roles
* The **controller** (the ps5wl compositor process; gpud runs in it, same PID) allocates and maps a Venus pool once at startup (`sceKernelAllocateDirectMemory` + `sceKernelMapDirectMemory`, write-back, 16 KiB aligned) and **exports** it with `LKL_CTL_DMEMPOOL`. gpud sub-allocates blobs from it.
* The **core** records the physical runs (nothing is mapped, no page-table page is used), validates and references slices, and resolves guest pages by physical address.
* Lifetime is the controller's: the existing process-exit handler already kills the guest before the kernel frees the controller's direct memory; HALT and that handler drop every slot and pool first.

## ABI (core/include/lkl_core_abi.h, `LKL_CTL_DMEMPOOL = 19`, `LKL_CTL_OP_MAX = 20`)
`struct lkl_ctl_dmempool_args { size, cmd, flags(=0), pad, va, len, handle, pool_bytes, npools, nslots, nruns, why, why_va }`.

| cmd | in | out |
|---|---|---|
| `EXPORT` | `va`, `len` (16 KiB multiples, one VA range of the CALLER's pmap) | `handle` (generation<<16 \| slot, nonzero), `nruns` |
| `RELEASE` | `handle` | EBUSY while a blob slot maps the pool, ENOENT stale, EPERM another process |
| `QUERY` | - | counters |

Every command fills `pool_bytes`, `npools`, `nslots`, `why`, `why_va`. EXPORT refusals use the donation's codes: EINVAL (arguments, not plain), EFAULT (not mapped), ENOTSUP (not write-back), EPERM (kernel RAM, or **the caller is not the bound controller**), EEXIST (overlaps a donation or another pool), EFBIG (> 64 runs, > 4 GiB, > 8 pools). The walk is `ps5_ram`'s (`walk_one`): every page present, writable, unmanaged, write-back, 16 KiB-aligned physical memory the kernel's allocator does not own. A donation over a pool's memory (and a pool over a donation) is refused.

Contract on the caller: the VA range stays mapped (no munmap / ReleaseDirectMemory / protection change) until RELEASE returned 0 or the core is HALTed / the controller exited. A buggy caller that frees pool memory under a live guest mapping would corrupt memory Sony reuses: there is no way for the core to intercept the release.

## vtest wire (private, `VT_PARAM_DMEM_BLOB = 0x10A3`; 0x10A2 is another series)
`GET_PARAM(0x10A3)` -> `[valid=1, value=1]` enables it per Venus connection. Then every Venus `RESOURCE_CREATE_BLOB` reply is `[res id]` (one word, as before) plus a 24-byte record `{u32 kind, u32 reserved=0, u64 pool_handle, u64 pool_offset}`: kind 0 = one descriptor message follows (today's SHM blob); kind 1 = a slice `[pool_offset, +roundup(size,16 KiB))` of the pool, no descriptor. Kind 1 is only valid for a MAPPABLE blob without SHAREABLE / CROSS_DEVICE, `pool_offset` 16 KiB aligned; anything else loses the context (contract violation), like every other protocol error. Without the probe the wire is byte-for-byte today's. UNREF is unacknowledged on the wire: the core has already removed the guest slot before it sends it, and the server frees the slice when its ordered handler processes it.

## Window slot (core/bridge/window.c, `LKL_TARGET_DMEM_POOL`)
`lkl_win_import_pool_at(pool, poff, wbase, wlen, &info)`: a slot over physical runs; `lkl_win_pa()` answers `run PA + offset` (the PS5 projector maps by PA and needs no vm_page, `ps5_ram_enter_pa`), `lkl_win_page()` / `lkl_win_kva()` fail ENODEV, `lkl_win_export()` ENOENT, execute EACCES, nothing counts against the 1 GiB wired budget. The guest region offset must be 16 KiB aligned (the projector's owner granule; `MAP_BLOB` refuses otherwise). The slot holds a reference on the pool (`lkl_target_dmem_pool_ref/unref`), released at UNMAP_BLOB / UNREF / `lkl_win_drain`. The pool table is `ps5_ram.c`'s (`S.lock`); `LKL_TARGET_DMEM_POOL` is 0 on FreeBSD (no pool code is compiled; the blob is unchanged).

## What v1 does not do (v2 plan, Main requires it)
A kind-1 blob has no descriptor: the S2 bridge export (`lkl_gpu_blob_export`) finds nothing (ENOENT), `SET_SCANOUT_BLOB` refuses it (`r->fd < 0`), `lkl_win_kva` fails, so every blob the Wayland compositor or the scanout must read stays kind 0 (SHM). v2 = a typed direct-pool export: S2 carries `(pool handle, offset, len)` instead of a descriptor to the ps5wl Wayland server (same process, same pool VA), the scanout reads through a bounded core mapping; both need an ABI the Wayland peer and WineVenus agree on and are not in v1.

## Tests
`tests/core_window_host.py` (pool slots: overlap, alignment, revoke, release once, drain, budget untouched; both configurations), `tests/core_mm_host.py --ps5` (`test_dmem_pool`: export, every refusal, overlap with donations and pools, 64-run / 8-pool limits, references, release, drop at HALT / exit, the ctl entry), `tests/core_gpu_host.py` (`test_dmem_blobs`: kind 1 map / resolve / unmap / unref accounting, shareable stays kind 0, S2 export refused, contract violations lose the context, teardown drains, an old server keeps the wire; `--no-dmem` builds the FreeBSD value), `tests/core_entry_host.c` (op 19 is ENOSYS on FreeBSD).


## Independent Venus BO registrations

`LKL_CTL_DMEMPOOL / EXPORT_BO` registers one contiguous, independently allocated
native RADV buffer. `QUERY_BO` probes support and reports BO-only bytes,
registrations and mapped slots. The table is separate from the eight legacy
pools: it holds up to 16,384 registrations (the guest window's slot limit)
and 4 GiB of registered bytes. The controller owns the allocation; the core
registers it but does not allocate it or suballocate it.

The existing kind-1 reply carries the BO handle and zero offset. A BO maps from
offset 0 and only as itself: the length must round up to the registered 16 KiB
size (gpud registers the 16 KiB rounded allocation; the guest blob and its
window slot stay 4 KiB granular, so the slot covers the blob and never the
registration's tail), anything else is refused. `RELEASE` still returns `EBUSY` while a
guest mapping, including a revoked one on disconnect, can resolve its pages.
The owner can unmap or release the native allocation only after `RELEASE`
succeeds or the core has torn down the registration. No FD or scanout export
is added.

Focused fixture: `python3 tests/core_mm_host.py --ps5 --dmem`.

## virgl HOST3D blobs on the pool (2026-11-22, hwgl13i; same wire, same ABI)

Superposition's GLParticles vertex buffer (a virgl HOST3D blob, MAPPABLE only, 0x2d000 bytes) failed with the server's `shm-map errno=12` (flexible-memory budget exhausted by SHM blob maps; the core's blob trace line `gpu blob refused by server ctx=3 res=2555 size=2d000 fl=1 mem=2 errno=12`). v1 only negotiated and parsed the pool path for Venus contexts. Now (`dev_gpu.c` probe on every context, `dev_gpu_vtest.c vt_blob_create`): the core sends GET_PARAM(0x10A3) on every gpu context's vtest connection, virgl included; on a pool-enabled connection a successful virgl RESOURCE_CREATE_BLOB reply (seven-word request) is `[res id == the virgl_res_id sent]` followed by the 24-byte kind record, exactly as for Venus; the `[0, errno]` refusal reply (words == 2) is unchanged and has no record. Kind 1 is only legal for a MAPPABLE, non-SHAREABLE, non-CROSS_DEVICE blob; the slice reserves ceil16K(size) from a 16 KiB aligned pool offset; a pool blob has no descriptor, so it can be neither a scanout source nor imported into another context (v2: token-fd S2 export for shareable/scanout blobs). Host test: `tests/core_gpu_host.c test_dmem_virgl_blobs` (mutation-checked: without the vtest change it fails 16 checks).
