# Zero-staging virgl backing (in-place guest RAM, bounded per-resource windows)

**Why.** A virgl resource's guest backing used to be mirrored in the vtest server (gpud): `ATTACH_BACKING` (0x104) makes the server allocate a renderer-owned staging buffer of the full
resource size (`mmap(MAP_ANON)`), and every `TRANSFER3D` copies the bytes over the socket (`STAGING_PUSH` 0x106 / `STAGING_PULL` 0x107). On the PS5 the compositor's private anonymous
and shared maps are charged against a ~409 MiB flexible budget; the 66,355,200-byte staging mmap of a Superposition resource returns ENOMEM (`ps5: gpu virgl backing refuse ...
reason=server status=12`, core quota passed). The guest backing already IS guest RAM, so the server can use those pages in place and hold no memory of its own.

`RESOURCE_CREATE_BLOB` is a different path: HOST3D blobs import one SHM
descriptor (or a Venus direct-memory pool slice), not a guest-memory backing
list. Their size limits (256 MiB virgl HOST3D, 1 GiB Venus) do not constrain
`RESOURCE_ATTACH_RUNS`; only ordinary 3D `RESOURCE_ATTACH_BACKING` entries
become RAMMAP runs. Linux builds the virtio backing descriptor array from its
scatterlist; the core reads that request and sends at most 128 runs per vtest
message, while the gpud accumulates them until the last chunk.

## Guest RAM layout (facts, from `core/host/host_mem.c`, `core/mm/mm_proj.c`, `core/target/ps5/ps5_ram.c`)
* Guest RAM is one contiguous range `[lkl_host_ram_base(), + lkl_host_ram_size())` in the core's address space. A virtio backing entry's address is inside it.
* **Frame offset** = address - `lkl_host_ram_base()`. This is the `physical_offset` space of the memory projector and of `LKL_CTL_RAMMAP`. Frame index = offset / 4096.
* It is built from 16 KiB physically contiguous blocks (four 4 KiB frames), concatenated in allocation order; not physically contiguous across blocks. In DMAP mode the donor's own views
  are gone before BOOT, so **no user process has guest RAM mapped by default**: the server has to map what it uses.

## Translation: `LKL_CTL_RAMMAP` (op 18, already in the ABI; `core/include/lkl_core_abi.h`) and why it must be BOUNDED
The calling thread's process receives frame ranges mapped at a VA it names (4 KiB aligned, inside a **window** it opened with `LKL_RAMMAP_WINDOW_OPEN`), read-only unless `LKL_RAMMAP_F_WRITE`; zero copy and coherent with the
guest; at most 64 segments per call, all or nothing; 32768 live mappings; **any 4 KiB frame**: no owner, adjacency or 16 KiB rule. HALT and process exit remove every mapping (and window) first.
* **Cost.** The pages are entered into page tables **the core owns** (a page directory hung off the window's PDPE, page tables below it), taken from the core's page-table reserve, never from Sony's pool: one PT page per touched
  2 MiB, ~0.2% of the mapped bytes (docs/PS5_OWNED_PAGE_TABLES.md). Mapping all of an 11 GiB guest would need ~5632 table pages from a reserve of >= 24k pages, but the cap below (1 GiB of real bytes per process) is the first line.
* **Guard (host-tested by `test_rammap_budget`, `test_rammap_owned`, `test_ownpt_core` in tests/core_mm_ps5_host.inc).** `ps5_ram_export_map` needs an open window whose PDPE is still ours (`verify`), takes `ps5_ptres_claim(need)` (need + 64 slack
  pages must be free in the reserve) BEFORE the first table page is taken, and returns ENOMEM when it is not: no PTE, no table page, no export slot. A lost anchor (Sony replaced our PDPE) answers ENODEV and nothing is ever written through it.
* **Real backing shapes.** The resources that matter are few big contiguous runs: the 66,355,200-byte Superposition resource has 10-36 entries; the whole live set at that time was ~840
  entries / 91 MB. A later run had ~384 MiB live in 2364 entries (many small resources), and scattered 4 KiB runs were charged 4x under the old 16 KiB rule (33 MB -> 132 MB, 56 MB -> 226 MB, `response 0x1201` on ATTACH_BACKING): the budget now counts the bytes really backed. The core has 32768 export slots and 64 segments per call; a resource
  that does not fit the mapped-byte or reserve budget is REFUSED (the guest resource gets OUT_OF_MEMORY); there is no staging copy on the PS5 route.

## Wire protocol (private vtest commands next to 0x100-0x108)
* `GET_PARAM(0x10A1)` -> reply `[valid, value]`: `valid=1, value=1` only if the server implements `ATTACH_RUNS` AND its start-up RAMMAP self-test passed. **On the PS5 target (`LKL_TARGET_GPU_STAGING=0`) every other answer (`valid=0`, an old server) makes the core CLOSE the anchor connection: virgl is not offered (`ps5: gpu virgl: the server cannot take guest RAM in place ...`); the loader/compositor must not BOOT a virgl guest without a passed self-test.** The FreeBSD tier (`LKL_TARGET_GPU_STAGING=1`) keeps the staging path for old servers. **Every shipped gpud answers valid=0 until the self-test has run on the console.** The core asks once per anchor connection (`virgl_anchor_open`) and logs
  `ps5: gpu virgl backing: in place (...)` or `staged (...)` (FreeBSD only).
* `RESOURCE_ATTACH_RUNS` (0x10A): `[global id, total runs, start index, n]` + n runs of 3 words `(frame offset lo, frame offset hi, length)` -> `[errno]`. `n <= 128` per request; chunks are sent in
  index order from 0 and the first fixes `total`. The core has already bounded every run against the guest RAM size (and the 1 GiB per-resource cap and the entry limits); the server bounds
  again (`len != 0`, `off + len <= ram_size`, overflow-safe, `total <= 1 GiB / 4 KiB`, `start ==` runs so far). At completion `total <= max(2, ceil(backing bytes / 4 KiB))`: the two-run minimum preserves legitimate tiny split transfers while the upper bound grows with the validated backing bytes. **A nonzero errno is a REFUSAL of THAT resource: the server frees the partial table and, on the PS5 target, the core fails the guest's attach with `VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY` (ring line `gpu virgl backing refuse reason=runs-refused-staging`; no copy, no 0x104/0x106/0x107/0x108); on FreeBSD the resource goes through the staging path (`ATTACH_BACKING` + PUSH/PULL, subject to the staging quota)**; a transport failure fails the attach and drops the anchor. The server answers the
  errno of the failing chunk; it maps the resource's runs when the LAST chunk arrives (the whole-resource view is needed to coalesce) and may refuse there (ENOMEM: budget).
* With in-place backing the renderer's iov for the resource points into the mapped window: `TRANSFER3D` (TO_HOST and FROM_HOST) reads/writes guest pages directly; the core then sends **no**
  STAGING_PUSH / PULL / RELEASE and does not block the GPU worker on a sync for the transfer (the guest's own final fence follows the stream in order: vrend executes TRANSFER3D synchronously
  inside submit_cmd and the fence is created after it returns).
* `DETACH_BACKING` (0x105) ends it: the server drops the iov, waits for any in-flight transfer of the resource, **unmaps the window**, and only then replies (the guest may free or reuse the pages
  after the reply; the control queue is in order so the core cannot answer the guest's DETACH/UNREF before). A run is never used after DETACH, resource unref, context loss or the anchor connection closing.
* Accounting: in-place bytes are counted separately (`virgl_inplace_bytes`); the staging quota (`GPU_VIRGL_BACKING_MAX`, bounded by the smaller of guest RAM and 4 GiB) applies to staged bytes only.
  The per-resource cap (1 GiB), the entry caps and the device-wide entry table apply to both.

## gpud side (`ps5/app/ps5wl_rammap.{h,c}`, host test `tests/ps5_rammap_host.py`) - a library, not yet wired into gpud
* `ps5wl_rammap_selftest(ops, &budget, ram_bytes, &t)`: at gpud start, **before** it answers GET_PARAM(0x10A1) with 1: opens a window and maps TWO scattered 4 KiB pages (guest frame 0 and the last frame; read-only map + read + unmap; read-write map, atomic
  fetch-or(0) on the first and last word, a second view of the same frame, both views agree, unmap both). Logs `ps5wl rammap: step N ...`; on any failure everything is unmapped and it logs
  `FAIL step=N ...: the caller must FAIL CLOSED (no BOOT of a virgl guest, there is no staging copy)`. It never writes a value of its own into guest memory.
* `ps5wl_rammap_attach(ops, &budget, ram_bytes, runs, nruns, &res, iov)` at the last ATTACH_RUNS chunk: validates, keeps every run at its own 4 KiB granularity (no rounding), coalesces touching runs in order,
  maps <= 64 segments per call, and returns `iov[i]` = the address of run i's first byte. **Windows, not groups:** the library reserves one 3 GiB, 1 GiB-aligned VA range once (`sceKernelReserveVirtualRange`: two 1 GiB windows + one GiB that
  holds an ordinary anchor mapping, so the PDP page stays alive), gives a window's GiB back (`ops->release`) just before its first `LKL_RAMMAP_WINDOW_OPEN`, and opens the windows lazily (the core inserts its own vm entry over the GiB and installs its own page directory at that PDPE; docs/PS5_OWNED_PAGE_TABLES.md). Every call of every
  resource is placed at the first free 4 KiB page of an open window (a call never straddles two windows); a window the core refuses (EEXIST / ENOENT) is marked bad and skipped. The page-table cost is the core's reserve, charged to nobody's budget.
  **Budget** (process-wide, `struct ps5wl_rammap_budget`: allocate it): `PS5WL_RAMMAP_MAX_BYTES` 1 GiB of **real** mapped bytes (a scattered 4 KiB run costs 4 KiB, not 16 KiB; a 33 MB buffer is charged 33 MB), `PS5WL_RAMMAP_MAX_LIVE_MAPS` 32000 (of the core's 32768 slots),
  per-resource run count <= max(2, ceil(backing bytes / 4 KiB)) (at most 262144 for a 1 GiB backing); bytes/maps are checked BEFORE the first ctl call; the answer is -ENOMEM / -E2BIG (a refusal: the core
  fails THAT guest resource). The segment array is dynamically sized to the validated run count and maps in batches of 64 segments per fixed-size RAMMAP ABI call. All or nothing: a failing call unmaps the calls already made.
* `ps5wl_rammap_detach(ops, &budget, &res)` at DETACH/UNREF/connection close: unmaps every call whole (any 4 KiB range is fine now) and gives the budget back; the windows stay open for the next attach and close at HALT / exit.
* The consumer (WineVenus' gpud) wires this library; the answer valid=1 is given only after the self-test passed on the console.

## BOOT gate and preflight (RAMMAP exists only from inside BOOT)
* The guest RAM frame table is created by `lkl_host_ram_reserve` INSIDE the BOOT ctl (BOOT step 12, before the guest kernel starts); before that RAMMAP MAP is ENXIO (6) and **RAMMAP QUERY returns ENXIO until the reservation is complete** (`dev_up` is published after it, so a partially populated frame table is not advertised).
  Poll QUERY every ~50 ms from a concurrent preflight worker; run the self-test and arm HALT on the first 0. SMP RAMMAP admits MAP and QUIESCE_ARM in BOOTING once `booted` and `dev_up` are set, as well as in RUNNING; requiring RUNNING here deadlocks the BOOT gate, which waits for the preflight before making the guest RUNNING. HALT/failed-BOOT teardown closes admission before revoking the frame table.
* **BOOT gate (zero-copy targets, `gpu_staging` = 0):** while BOOT caches the capsets (`capset_fetch`, device setup, RAM reserved, guest kernel not started) and the server offers virgl, the core polls
  `GET_PARAM(0x10A1)` (and `0x10A4` when zero-copy presentation is on) every 100 ms for up to `GPU_VIRGL_GATE_MS` (10 s) on its own connection; if the server never answers valid=1 the BOOT is REFUSED
  (`ps5: gpu virgl: the server did not become ready for zero-copy ... BOOT refused`). So the guest's first virtio-gpu probe can never meet a server that says no later (no silent llvmpipe guest), and the
  server's preflight worker must run concurrently with BOOT (its RAMMAP calls are not serialized behind the BOOT ctl). A Venus-only server (no virgl capset) is not gated.

## A refused backing must not poison the guest context (transfer skip)
virglrenderer latches `ctx->in_error` on the FIRST context error for the rest of the session (`vrend_report_context_error_internal`). On the zero-copy target a refused ATTACH_RUNS leaves that resource without backing; a guest TRANSFER3D /
COPY_TRANSFER3D that names it would be an error in vrend, and failing the WHOLE SUBMIT_3D drops the CREATE_OBJECT / state commands around it so the next streams hit "Illegal handle" and latch the same error (the Superposition cascade). So
(`gpu_staging == 0`) `virgl_submit_run` leaves out ONLY that command: the bytes before it are sent, the command itself is stepped over on the `sent` cursor (never sent), the commands after it are forwarded unchanged and in order
(`VSR_AFTER_SKIP` for the pending-status resume). Ring line `ps5: gpu virgl transfer skipped ctx=N res=M op=O reason=no-backing` (first 16), counter `gpu_skipped_transfers` (core-internal). The guest's data for that resource is
undefined (it already got the failed attach); the staging tier (FreeBSD) keeps the old behaviour (the stream is rejected). Host test `test_virgl_skip_unbacked_transfer` (first / middle / last position, bytes before the skipped
command, staging tier unchanged; a mutant without the skip fails 13 checks).

Which resource decides: for TRANSFER3D it is the resource itself (`v[0]`); for COPY_TRANSFER3D (opcode 45) the guest side is the STAGING BUFFER (`v[11]`) and the destination `v[0]` is a host resource that never has backing, so only an unbacked `v[11]` is skipped (a COPY into an unbacked host texture from a backed buffer must run: Mesa/glamor uploads all go this way).  `test_virgl_skip_unbacked_transfer` covers both COPY directions; `test_virgl_context_lifetime` (copy cycles through a backed stage) caught the first version that looked at `v[0]` for both.

## HALT barrier and EOF hold (the zero-copy safety proofs)
* **HALT barrier** (`LKL_RAMMAP_QUIESCE_ARM/DONE/FAIL` = 4/5/6, `quiesce` out bits `ARMED 1, REQUESTED 2, DONE 4, FAILED 8` on every RAMMAP call): the controller ARMs after the self-test; when the guest HALTs, the core
  (before it frees guest RAM) waits up to `LKL_TARGET_RAM_QUIESCE_MS` (5 s, PS5) for the armed process to unmap every window and send DONE; DONE is accepted only when the core's own export table
  shows NO live mapping of that process (EBUSY otherwise, EPERM from another process). Not answered in time: HALT returns EBUSY and the guest RAM is NOT released. The process-exit handler does not wait
  (the process is being destroyed; the core removes its windows itself). Library: `ps5wl_rammap_quiesce_arm/state/done/fail`.
* **QUERY remains readable during HALT:** entering DEAD closes admission of new MAP/ARM calls but does not revoke the armed process's windows. QUERY continues to report the live export count, byte total and quiesce bits while a published frame table or live export remains. A frontend must not interpret `ENXIO` as proof of revocation: it may discard local tokens without UNMAP only after the core accepts `QUIESCE_DONE`, which verifies zero exports in the armed pmap.
* **EOF hold:** if the gpud anchor connection is lost while resources are in place, the guest's DETACH_BACKING / UNREF of an in-place resource is HELD (not answered, the pages stay the core's) while the core's export table
  still has live windows (`lkl_host_ram_exports_live`); it is answered when none remain (the gpu worker rechecks every 250 ms while jobs are held). Without a lost anchor nothing is held (the server confirms its own unmap).

## Core change (`build/ps5core-spin/ZS-0002-...patch` on top of WaylandBridge 0011 + VenusImport 0001)
`core/dev/dev_gpu.h` (command/param numbers, `vt_probe_runs`, `vt_virgl_backing_runs`, `struct gpu_res.inplace`, `gpu_dev.virgl_runs`/`virgl_inplace_bytes`), `dev_gpu_vtest.c` (probe, chunked send),
`dev_gpu_virgl.inc` (probe at anchor open, attach via runs with per-resource fallback to staging, in-place TRANSFER3D path with no push/pull/release), tests: the fake server implements
0x10A/0x10A1 with the test guest RAM as its iov; `test_virgl_inplace_backing` covers a four-run resource (TO then FROM host, no 0x106/0x107/0x108), 300 runs = three chunks with a full-frame
round trip, a refused chunk (zero-copy target: that resource alone gets OUT_OF_MEMORY with no 0x104/0x106/0x107, the next attach is in place), delayed in-place transfers (fence after the transfer) and a DETACH right behind one.
The staging tests (`use_staging()`, FreeBSD value `LKL_GPU_STAGING=1`, `core_gpu_host.py --staging/--no-dmem`) cover the old-server fallback; `test_inplace_orphan_hold` covers the EOF hold; `test_rammap_many` (core_mm_host --ps5) 64 segments per call, 300 live calls and the 1 GiB cap; `tests/ps5_rammap_host` the packed arena.

## Residual risk
A server holding a read-write window of guest RAM can write any guest page in it (RAMMAP is per process and gpud is trusted host code like the other bridges); the window is only the runs of attached
resources, rounded to 16 KiB, for the life of the attach. A buggy gpud that keeps a stale window after DETACH would corrupt Linux memory: the detach contract above is the only protection.
