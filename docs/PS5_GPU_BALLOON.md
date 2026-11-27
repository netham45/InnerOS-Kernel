# GPU memory from guest RAM: a virtio balloon between the guest and gpud (design, BalloonS 2026-11-23)

Status: **implemented and host-tested (core device, ctl op, guest config, 20 mutants); FreeBSD VM run and PS5 run: see section 9.** Owner: BalloonS (core device, guest kernel config, tests); core integration: Ps5Core; gpud/RADV/session side: WineVenusS.
Facts below are tagged *read* (source/doc read this session) or **[INFERENCE]**.

## 0. Why and what changes

Today the guest gets a fixed donation (8 GiB of the app's 12 GiB direct memory, `LKL_CTL_RAM` DONATE) and gpud, RADV and Venus live in what is left
(Superposition High: `radv_bo_total` 2.9 GB, direct-live budget refusals). Goal: **no fixed split.** The app donates (nearly) all of its direct memory to the guest;
the GPU borrows 2 MiB windows of it back, on demand, through a stock virtio-balloon; the guest keeps a free-memory floor; idle GPU chunks go back and the guest deflates.

Nothing about *who owns the direct memory in Sony's books* changes: the app allocated it (`sceKernelAllocateDirectMemory`), keeps owning it, and the core only records
its physical runs (`docs/PS5_FULL_SYSTEM_RAM_DESIGN.md`). A balloon lend is a *loan inside the same owner*: the extent is already allocated to the app, so gpud maps it again with
`sceKernelMapDirectMemory(offset)` exactly as the donor mapped it before donating; it is **never freed to Sony** while the guest lives.

## 1. Pieces and ownership

| piece | where | note |
|---|---|---|
| guest driver | stock `drivers/virtio/virtio_balloon.c` (Linux 6.12) | `CONFIG_VIRTIO_BALLOON=y` in `config/lkl-systemd.config`-layer fragment; no source change |
| device | `core/dev/dev_balloon.c` (virtio-mmio id 5, queues inflate/deflate/stats) | BOOT-only device like input/snd |
| window table | same file: one record per 2 MiB window of guest RAM | the ownership state machine (section 3) |
| gpud API | `LKL_CTL_BALLOON` (op 20): GET / PUT / QUERY / CONFIG | controller process only (same rule as DMEMPOOL) |
| policy | core: floor, stats refresh, safe deflate (runs from QUERY / PUT: no core thread). gpud: when to GET / PUT, idle trim | section 6 |

## 2. Wire protocol (virtio, stock driver side)

* device id **5**, virtio-mmio, `VERSION_1`. Offered features: `STATS_VQ` (bit 1), `MUST_TELL_HOST` (bit 0, so "tell the host before reusing" is contractual, not incidental).
  **Not offered:** `DEFLATE_ON_OOM` (the guest could then take lent pages back from its OOM handler without the host's consent), `FREE_PAGE_HINT`, `PAGE_POISON`, `REPORTING`
  (all are "the host may drop the pages", the opposite of ownership).
* queues: 0 inflate, 1 deflate, 2 stats. Config space (16 bytes): `num_pages` (host target, 4 KiB units, le32), `actual` (guest, le32), two unused words.
* inflate buffer = up to 256 le32 PFNs (4 KiB units, guest PFN). *read:* the stock driver sends them and **waits for the host to use the buffer** before it continues (`tell_host`). The core completes inflate
  buffers inline (it only records ownership).
* deflate buffer = PFNs the guest wants back. The driver frees the pages **only after the host completed the buffer** (`leak_balloon`: tell_host, then `release_pages_balloon`; *read*, 6.12).
  **This is the ordering lever: the core completes a deflate buffer only when none of its PFNs lies in a window that is still lent to gpud.** The device is `async` (the completion comes from the ctl PUT thread).
* stats: the driver primes the queue with one buffer (a snapshot of `{tag u16, val u64}` pairs: MEMFREE 4, MEMTOT 5, AVAIL 6, CACHES 7, ...) and posts a new one only after the host *completed* the previous one.
  The core holds the buffer and completes it (= "refresh please") at its own pace; the next kick brings the new snapshot.
* The guest reads `num_pages` on a config-change interrupt (`dev_virtio_config_changed`) and inflates/deflates by the difference (`towards_target`). A deflate takes the **most recently inflated pages first**
  (*read:* `balloon_page_enqueue_one` list_add at the head, `balloon_page_list_dequeue` from the head: LIFO). Section 3.4 uses that.
* Device reset (status 0) happens only if the driver is removed; built in, so only at guest teardown (HALT). Windows still lent at that moment are counted (`reset_lent`), stay lent until PUT and then go back to the guest.
* **PFN width.** The driver's PFN is a `__virtio32` (4 KiB units) but a guest physical address in LKL is a host address (the RAM is mapped at host KVA, `lkl_host_ram_base()`), so the PFN arrives with its top bits cut. The core restores them from the RAM's own base
  (the page in [base, base+ram) whose low 32 PFN bits match) and counts anything else as `bad_pfn`.

## 3. Ownership model

### 3.1 Window states (2 MiB, guest-RAM-offset aligned; 6144 windows for 12 GiB, 80 bytes each: a 512-bit inflated mask, count, state, seq)

```
GUEST    count < 512 (0 .. 511 pages of the window inflated: "dust" if > 0). Never lent.
BALLOONED count == 512, idle, held by the core (the guest cannot touch it: it is not in the guest's free lists).
LENT     handed to gpud by GET (all 512 pages stay inflated: the guest still believes they are in the balloon).
REVOKING a deflate buffer named a page of a LENT window: gpud must give it up before that buffer is completed.
```
Transitions: inflate adds bits (GUEST->BALLOONED at 512); GET: BALLOONED->LENT; PUT: LENT->BALLOONED (or, when a deflate waits on it, the pending deflate completes and its bits clear: ->GUEST);
a deflate PFN in GUEST/BALLOONED clears its bit immediately (BALLOONED->GUEST); in LENT: LENT->REVOKING (completion deferred) and `revoke` is raised to gpud (QUERY). A deflate PFN not inflated, or an inflate PFN already inflated /
outside guest RAM, is counted (`bad_deflate`, `bad_inflate`, `bad_pfn`) and ignored (a hostile or broken guest cannot gain host memory: it can only lose its own).

### 3.2 Invariants (each has a host-test mutant, section 8)

1. **One owner.** A window is LENT to at most one GET result; GET never returns a LENT/REVOKING window; a LENT window has all 512 bits set.
2. **Release before ack.** A deflate buffer is completed (used ring) only after every window it touches has been PUT (not LENT/REVOKING). While pending, its windows stay LENT/REVOKING in the table.
3. **Nothing lent is freed or handed back.** The core never returns balloon memory to the guest or to Sony except through (2); HALT drops the table (section 5).
4. **No touch after PUT.** gpud unmaps its mapping *before* PUT; the core's PUT is the point of no return (afterwards the guest may write the memory). Fake-gpud test asserts every window it touched was mapped by it at the time.
5. **Dust is never lent**, and a window with a pending deflate is never lent again until the deflate finished.

### 3.3 What a lend is (the "direct-memory handle")

GET returns runs `{off, len, pa}`: `off` = byte offset in guest RAM (`guest physical - lkl_host_ram_base()`, the `physical_offset` space of RAMMAP/ATTACH_RUNS), `len` multiple of 2 MiB (windows adjacent in RAM AND physically consecutive are coalesced into one run, so a run never spans a physical gap, e.g. two donated extents that are not adjacent in the direct-memory space; at most 64 runs/call),
`pa` = physical address of the first byte (PS5 target; 0 on FreeBSD).
A window is lendable only if its 128 16 KiB groups are physically consecutive (always true for the GiB-aligned donated extents; the target hook `lkl_target_ram_window_ok` refuses a window that is not).
gpud turns `off` into a direct-memory **offset** with its own donation table: the donated extents are concatenated in donation order into guest RAM (*read*: `LKL_RAMMAP_F_DONATED` doc, `ps5wl_donation.ext[]`),
so `dmem = ext[j].phys + (off - cumulative_len_before_j)`, and then `sceKernelMapDirectMemory(&va, len, RW, 0, dmem, 2 MiB)`; the GPU mapping (RADV winsys / Venus pool) is built from the same dmem offset, i.e. the
**same path an ordinary direct-memory allocation takes**, only the `AllocateDirectMemory` step is replaced by `GET`. The core gives `pa` so gpud can check its table: `pa` is a physical address and `dmem` a direct-memory offset, which differ by one constant per extent (the area's physical base); gpud learns that constant from the first window of an extent and requires every later window of the extent to agree (a mismatch is a bug: refuse the window and PUT it back).
`session_ps5_balloon.c` does that and cuts runs at extent boundaries (the next extent is not dmem-contiguous).

**Pools over lent windows (Venus pool growth):** `LKL_CTL_DMEMPOOL` EXPORT of a range that lies in donated guest RAM is accepted only where the guest lent the covering windows, and the exporting pool *pins* them (`lkl_dev_balloon_pin`): a PUT of a pinned window is refused with EBUSY until the pool's RELEASE (the guest cannot be given a window while a guest blob could map it). The controller therefore RELEASEs a chunk before it PUTs the windows.
No RAMMAP pmap_enter is used for GPU chunks (it costs Sony page-table pages, `PS5WL_RAMMAP_MAX_PT_PAGES`); RAMMAP stays the zero-copy path of *guest backings*.

### 3.4 The LIFO problem and how the core stays safe

The stock driver deflates the *newest* ballooned pages first, but gpud's idle chunk may be an old one. The core therefore (a) never relies on LIFO for safety (section 3.2 rule 2 holds whatever the guest names), and
(b) uses it only for *liveness*: every inflated page gets a tick of the **inflation clock** (the order of the guest's balloon list), every window keeps the clock of its oldest and newest page. The target is lowered by N only when the newest N pages
of the balloon cannot belong to a lent window: `safe_deflate_pages()` = the pages of windows that lie entirely above the newest page of any lent window (a window whose clock range straddles it counts as unsafe).
**Old dust is not "newest"**: the first real-guest run (2026-11-23, FreeBSD VM, stock driver) lowered the target by the 512 dust pages of a half-filled window while 384 MiB were lent; the guest's deflate then took 512 pages of a lent window and the
controller was asked for it back (revoke). Dust is only safe when it was inflated after every lent window (test `t_bl_old_dust_is_not_safe`, mutant `relax_counts_old_dust_as_newest`).
GET hands out the **oldest** idle windows first (smallest newest-page clock), so the newest idle ones remain deflatable. Idle-but-buried windows are reused by the next GET before the guest is asked to inflate more.
If the guest nevertheless names a lent window (a misprediction, kexec, a future driver), the REVOKING path asks gpud to release it; the guest's balloon worker waits (not the OOM path, not user tasks).

### 3.5 Contiguity (CMA)

Windows need 512 consecutive inflated pages. The stock driver inflates one 4 KiB page at a time. Two guest-side configurations are tested (section 7): (A) `BALLOON_COMPACTION=n`: balloon pages are `GFP_HIGHUSER` (unmovable,
*never migrated* by compaction: "Linux never touches pages handed to the balloon"), the page allocator's pageblock grouping makes the driver consume whole 2 MiB pageblocks one after another; (B) the user's design: a CMA region reserved
at boot (`lkl_balloon_cma=` in our overlay, `cma_declare_contiguous`) with `BALLOON_COMPACTION=y` so that balloon pages are movable and prefer CMA; migration of balloon pages is then possible (`virtballoon_migratepage` = inflate new + deflate old)
and is handled as an ordinary inflate+deflate pair, so a migration of a LENT page would stall compaction until gpud releases: (B) needs an overlay guard against that. Which one ships is decided by the measured dust ratio (windows
completed per page ballooned) in the VM test; the core copes with either (dust is bounded by `dust_max_pct`, GET fails ENOMEM past it).

## 4. ctl ABI (core/include/lkl_core_abi.h, `LKL_CTL_BALLOON = 20`, `LKL_CTL_OP_MAX = 21`; ENOSYS when the blob has no balloon, i.e. `LKL_TARGET_BALLOON` 0)

**ABI diff against the sealed header (append-only):** `LKL_CTL_BALLOON = 20`, `LKL_CTL_OP_MAX 20 -> 21`, `LKL_ENOENT 2`, `LKL_EAGAIN 35`, `LKL_BALLOON_*` constants, `struct lkl_balloon_run`, `struct lkl_ctl_balloon_args`; test header
`lkl_core_test_abi.h`: `LKL_CTL_TEST_BALLOON = 0x1027` (test blobs only). **No BOOT args change**: the device is enabled with `CONFIG` before BOOT, so an old compositor boots exactly as before. Target knob: `LKL_TARGET_BALLOON` (PS5 default 1, FreeBSD default 0,
`make CORE_BALLOON=1` / `private.py --balloon 1` for the native test blob). On `LKL_TARGET_BALLOON_CONTROLLER_ONLY` targets (PS5) GET / PUT / CONFIG need the bound controller process (`ps5_ram.c: lkl_target_balloon_caller_ok`, the DMEMPOOL rule).

```
struct lkl_balloon_run  { u64 off, len, pa; };       /* off: guest RAM byte offset (guest physical - lkl_host_ram_base()), ascending, disjoint, len a multiple of 2 MiB; pa: assertion value only */
struct lkl_ctl_balloon_args { u32 size, cmd, flags, timeout_ms, epoch, nruns; u64 bytes; CONFIG fields; out: state, counters, guest statistics, stat[16]; struct lkl_balloon_run run[64]; };
```
* `CONFIG` (any time; `enable` only before BOOT): floor (default 2 GiB), reserve (64 MiB), idle_ms (2000), dust_max_pct (25), stats_max_age_ms (2000), enable (bit 0), contig (bit 1: PS5 sets it, only physically consecutive windows are lent).
* `GET{bytes, timeout_ms, flags}`: admit against the floor (6), reuse idle windows (oldest first), otherwise raise `num_pages` and wait (host wait, no spin) until enough windows are whole or the deadline. Returns `nruns`/`run[]`, errno 0, partial grants allowed (`bytes` out < wanted).
  `F_NO_RAISE`: idle windows only, never raises, never waits. EAGAIN = nothing granted (floor / stale statistics / nothing idle for NO_RAISE), ENOMEM = the guest cannot supply (dust cap, 1.5 s without inflation), ENXIO = no device / driver not up.
* `PUT{run[]}`: the caller has unmapped them. All-or-nothing, no side effect on error: ENOENT = a window is not lent (or a stale epoch: tell them apart by `reply.epoch`), EINVAL = malformed / misaligned / duplicate / out of RAM. Completes pending deflate buffers.
* `QUERY`: counters, statistics, `reclaim_bytes` (a request, not a promise) + `PRESSURE` state bit, `revoke_windows` and the windows themselves in `run[]` (recomputed on every call: still listed = still wanted), `stat[DEFLATE_WAIT_MS_MAX]`.
* Every reply carries `epoch` (changes at BOOT and at HALT/RESET); a call with a nonzero stale epoch fails ENOENT with nothing changed and the caller drops its mappings WITHOUT PUT.
* The controller polls `QUERY` from its trim timer (250 ms while anything is lent, else 1 s). **The policy runs from QUERY / PUT**: statistics refresh, pressure, relaxing the target. No thread in the core, nothing waits on gpud.

## 5. Lifetime, HALT, failure paths

* **HALT / process exit.** The guest is stopped first (existing barrier), then the core clears the window table and bumps `epoch`; gpud sees the epoch change on its next QUERY / PUT (`-ENOENT` + new epoch) and must drop its mappings *without* PUT
  (same rule as DMEMPOOL RELEASE after HALT); the app releases the direct memory only after gpud drained, as today. A BOOT after HALT starts at epoch+1 with an empty table.
* **gpud dies / never PUTs while a deflate waits:** the guest's balloon worker stays blocked; the guest keeps running with the memory it has. Console safety: the core never waits on gpud under the CPU lease and never spins; the deflate completion is
  event-driven (PUT). A watchdog counter (`deflate_wait_ms_max`) is exported; there is no timeout-ack (that would be double ownership).
* **Guest cannot inflate (no free memory):** the driver's allocations are `NORETRY|NOWARN` and it retries after 200 ms; GET times out with the partial grant. The floor keeps this from reaching the guest's own needs.
* **Guest hostile / buggy:** out-of-range / repeated PFNs are ignored and counted; a guest that never deflates simply holds memory it lent.
* **Reset while lent:** counted, epoch bumped, windows kept LENT until PUT then dropped (never re-lent until the next BOOT).

### 3.6 Floor

`floor_bytes` (default 2 GiB, BOOT-configurable). GET admits `need` only while `avail - need >= floor` with `avail` = stats AVAIL (MEMFREE when AVAIL is absent) of a snapshot not older than `stats_max_age_ms`; a stale
snapshot makes GET request a refresh first (bounded wait). No stats at all: GET is refused (EAGAIN): a core without the stats feed never inflates blind.

## 6. Policy (who decides what)

* **Inflate:** only on GET (GPU demand). `num_pages` target = ballooned pages + shortfall, bumped again if dust leaves the grant short (at most 8 rounds).
* **Deflate:** (a) pressure: stats show `avail < floor` -> the core first deflates its own idle windows (`safe_deflate_pages`), then publishes `reclaim_bytes` for gpud's idle chunks (gpud trims immediately, ignoring its idle timer),
  (b) relief: after PUT the core lowers `num_pages` by the idle windows beyond `reserve` (default 64 MiB) once they have been idle `idle_ms` (default 2 s) - the existing gpud trim timer (10 s idle) decides *when chunks come back*.
* **Stats refresh:** the held statistics buffer is completed (= "refresh please") by QUERY / GET when the snapshot is older than half `stats_max_age_ms`; the guest answers within a workqueue run.
* gpud: Venus pool growth and RADV BO allocation go through one arena `ps5wl_dmem_alloc/free` (WineVenusS): `GET` when the arena has no fitting block, SDK direct memory only as the fallback when the balloon is absent; the idle trim returns chunks with `PUT`.

## 7. Guest kernel

`config/lkl-ps5.config`: `CONFIG_VIRTIO_BALLOON=y` (selects `MEMORY_BALLOON`, `PAGE_REPORTING`, neither activated: the features are not offered) and variant A `# CONFIG_BALLOON_COMPACTION is not set`. The kernel cmdline adds nothing for A.
`core/build/kernel.py` requires `CONFIG_VIRTIO_BALLOON=y` for `--quartet` builds. Variant B (CMA) is only adopted if the VM measurement says A's dust is too high (section 9).

## 8. Tests

* **Host (user space, `tests/core_balloon_host.c`/`.py`, the real `dev_balloon.c` on the real `dev_virtio.c` with a fake guest virtio driver, same harness as `core_snd_host`):**
  fake guest inflates/deflates in the stock driver's batching and LIFO order; fake gpud (ctl calls through the same entry the blob uses) GETs far past the old 1 GiB/4 GiB caps, "maps" every window in a shadow ownership table, PUTs;
  asserts: no window double-owned, every touched window mapped at touch time, deflate ack only after PUT, partial/dust handling, floor, stats staleness, HALT epoch, hostile PFNs, concurrency (TSAN).
  **Mutants** (python driver patches the source, expects the suite to FAIL for each): lend an already LENT window; complete a deflate before the window is PUT; clear bits of a LENT window on deflate; GET lends dust; PUT of a non-LENT window accepted;
  skip the floor check; lend without all 512 bits; ack deflate of a REVOKING window on timeout; forget `epoch` on HALT; stats age ignored.
* **gpud side (WineVenusS):** the arena over a fake balloon (ctl faked) allocates past the old cap, never maps a window it did not hold, unmaps before PUT, handles revoke/reclaim/epoch; mutants for each.
* **Native FreeBSD VM** (KvmOpsH slot): the real core + the real guest kernel with the balloon: inflate/deflate cycles with a guest-side memory hog and `MemAvailable` sampling, GET/PUT from a ctl client on a canary pattern (lent windows stay untouched while the guest runs a memory stressor; the guest stays healthy: `dmesg` clean, processes alive, floor respected).
* **Console:** Superposition High preset, by Ps5RunnerH, only when Main orders it.

## 5b. Console safety argument (scheduling / starvation / killability)

* **No new thread, no new host call, no scheduling change.** The balloon runs on threads that already exist: the guest's CPU-lease holder (virtio queue kicks: `enqueue`) and the controller's own ctl threads (GET / PUT / QUERY / CONFIG). Nothing sets a priority, an affinity or calls into another process.
* **Locks.** One short `lkl_host_hlock` per device protects the table. Nothing sleeps, allocates, prints, completes a virtqueue buffer or raises an interrupt while it is held (completions, `lkl_host_wake` and `config_changed` are issued after it is dropped). Hold times:
  buffer processing <= 256 pages (~microseconds); the widest section is the policy tick (one pass over <= 6144 windows plus, only when something is lent AND the relaxing conditions hold, one sort of the whole windows: ~100-200 us, at most once per QUERY, i.e. per 250 ms).
  The CPU-lease holder can therefore wait on the controller's thread for at most that long even if the controller's thread is descheduled inside the section (the same hlock pattern as virtio-input / virtio-gpu, whose producers are controller-class threads too).
* **GET waits without holding anything** (`lkl_host_wait_ms` on a word, <= 200 ms slices, woken by every inflate / deflate / statistics event and by HALT). It is interruptible like every ctl wait (signal / kill ends it; HALT sets `stopping` and wakes it; teardown waits for in-flight callers via `bl_users`).
* **The guest's balloon worker may wait for gpud, nothing else does.** A deflate buffer naming a lent window is not acknowledged until PUT; only the guest's `virtio_balloon` workqueue item waits (the stock driver's `tell_host`), not the OOM path (`DEFLATE_ON_OOM` is not offered), not user tasks, not the lease. If gpud never PUTs the worker stays blocked for ever: the guest keeps running with what it has, the core never acknowledges early
  (that would be double ownership), `deflate_wait_ms_max` shows it. HALT clears the table and bumps the epoch; the existing controller-exit handler already stops the guest before the kernel frees the donated memory.
* **Killability.** Killing the controller: the process-exit handler (ps5_exit.c) halts the core as before; `dev_balloon_fini` runs in HALT/teardown, wakes any GET and waits (bounded 100 ms slices, wake-driven) for ctl callers to leave. A core in DEAD state completes no buffers (`lkl_host_is_dead()` checked before every completion).
* **No busy waiting:** none of the loops spins (bounded `for` loops over <= 6144 windows / 256 pages / 128 queue slots only).

## 9. Status and evidence (update with every run)

* Host: `python3 tests/core_balloon_host.py --mutants` (24 mutants, all killed), `--asan` clean (21687 checks); the suite is part of `tests/core_host_suite.json` (`core_balloon_host`) and of `core/dev/test/run.sh` (the `core-dev-host` / `-asan-ubsan` units).
* Native FreeBSD VM (real guest kernel + stock driver): `scripts/core-balloon.py` (see its docstring).
* PS5: not run (no console action by BalloonS; Ps5RunnerH, only when Main orders it).
