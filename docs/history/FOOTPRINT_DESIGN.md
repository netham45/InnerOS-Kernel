# Runner native-footprint redesign (review §5 stage 3, decisions U-1/U-2)

Plan of record, with implemented stages and observed gates documented below.
It implements `MEMORY_ARCHITECTURE_REVIEW.md` §5 stage 3 (cited below as
"review"), under the user's decisions of 2026-10-27 (`REPO_RULES.md:416-426`):

- the runner, island, heap, pool, alias and image *policy* must be redesigned;
- threads of one process should share one island set;
- one bounded P1 budget probe was authorized, and it has been run (`artifacts/ps5/20261027T235824Z-budget-p1/`, recorded in `INTEGRATION_16K.md:1497-1528`).

Code citations are to the tree as read on 2026-10-27. `runner_trampoline.c` and `worker.c` were being edited concurrently, so their line numbers may be off by up to about 30 lines; function names are given as well. Claims not read directly are marked **[INFERENCE]**.

**Targets** (`REPO_RULES.md:419-422`):
- an idle runner costs about 1 MB of native overhead;
- an active runner costs in proportion to what it uses: threads, translated code and translator metadata;
- stock Ubuntu reaches multi-user plus ssh within 60 s.

---

## 0. What stays fixed

Everything below changes *policy*: sizes, counts, ownership, lifetimes and release points. None of these concepts change:

| Fixed concept | Where it lives today | How this design keeps it |
|---|---|---|
| Zygote route: the pre-LKL zygote forks every runner, the runner enters the inherited image, and the supervisor is never forked | `REPO_RULES.md:91-121`; `runner_zygote.c:765`; `zygote_client.c:107-170` | Unchanged. The zygote still forks every runner. It only holds less (§D7) and stops pre-forking a second full image (§D5) |
| Executable translation storage is a PS5 JIT object created in the executing runner: `sceKernelJitCreateSharedMemory(RWX)`, then `…AliasOfSharedMemory(RW)`; RW view mapped first, then the RX view, both `MAP_SHARED\|MAP_FIXED` inside a Linux-reserved range; descriptors closed | `runner_trampoline_local_code_map` (`runner_trampoline.c:1754-1856`); `ps5/README.md:659-669,1134-1151` | Unchanged code path. Only the *length argument* and *how many* objects a process holds change. No ordinary `SHM_ANON` executable alias is ever introduced (`ps5/README.md:1252-1256`) |
| An island is one power-of-two Linux reservation near the guest code it serves, with RX view then RW alias at `+R/2` | `reserve_translation_range` / `new_island` (`translation_worker.c:2195-2307,2335-2489`); LKL 0175, 0229 | Unchanged shape. The reservation size R becomes per-island instead of always 32 MiB (§D2, gated) |
| Linux mm is authoritative: it grants each CODE island's VA before the runner claims that range and fixes its RX/RW JIT views | `rt_reserve_kind`, `rt_preflight_island`, `control_island_event` | Model D (`NATIVE_OWNERSHIP_DESIGN.md` §2): the claim excludes projection while JIT views are installed. No native `PROT_NONE` pre-map, guard fallback or `MAP_EXCL`; fixed mappings must lie in an owned Linux grant. N1 found `MAP_GUARD` unavailable and `MAP_EXCL` unable to prevent overwrites |
| Guard-free execution: a native fault kills the runner; no emulation, ptrace or signal recovery | `REPO_RULES.md:149-173,313-321`; review §2.3 | Unchanged. Every off-console test treats a runner `CPU_FAULT` on managed memory as a failure (review §2.3) |
| No persistent or cross-process translation cache | task constraint | An island set is shared by the threads of one *process* (one mm) only, and dies with the process or at exec |
| Runner exit protocol | `REPO_RULES.md:410` | Unchanged: no new messages, waits, reaps or timeouts. Thread retire does strictly *less* native work (§D1.8) |

---

## 1. Cost model this design is measured against

Two numbers are given for every item:

- **mapped**: what the census counts. That is the `KERN_PROC_VMMAP` end − start sum (`control_page.c:249-346`), the basis of `REPO_RULES.md:419`.
- **private**: private anonymous *virtual size* across native runners, including untouched RW and `PROT_NONE`; this is the observed budget signal, not resident pages. N2 (`artifacts/ps5/20261028T084152Z-flexible-charge/07-all-RESULT-FAIL-EXIT.log`, EXIT 0) held six 1 GiB private chunks and failed the seventh identically for RW and `PROT_NONE`; `munmap` returned the charge immediately, while `mprotect` did not. A single 6 GiB `PROT_NONE` map succeeded and native fork with 2 GiB held succeeded. P1's private-map fork failure remains real (`INTEGRATION_16K.md:1518-1527`); fork alone does not determine the cap.
- **shared/JIT charge unknown**: N2 mapped 2 GiB shared and a 256 MiB JIT object with RX+RW aliases, but did not measure their charge against the private cap. The cap is approximately 6–7 GiB of private anonymous VA in N2's payload. Whether the cap is per-process or system-wide is **unknown**; [INFERENCE] Ubuntu's small-runner failures at about 10.7 GiB aggregate mapped favor a shared budget.
- **flexible-memory API is not a signal**: N2's `sceKernelAvailableFlexibleMemorySize` stayed at 8,555,331,584 bytes throughout; neither controller nor gate may use it to judge private-map pressure.

Every stage below must report mapped and native private-anonymous size separately; no improvement in one proves an improvement in the other. Where they diverge (RW aliases, shared views), the table says so.

### 1.1 Corrections to the review's facts found while designing

These change *what* has to be fixed. They are not crash investigations.

1. **Native fork island copies do not run in the Ubuntu path.**
   - Linux `fork` without `CLONE_VM` claims a *fresh pool runner* (`worker_process.c:4537-4541`).
   - `CLONE_VM` children, both threads and vforks, become native *slots* in the parent's runner (`guest_worker_spawn_external_thread` → `guest_worker_clone(…, GUEST_CLONE_VM | GUEST_CLONE_THREAD, …)`, `worker.c:12158-12171`). That is the only production caller of `guest_worker_clone`.
   - The island-copying native fork, `RUNNER_REQUEST_FORK` → `runner_translator_fork_child` → `runner_trampoline_local_code_clone_range` (`runner_trampoline.c:1882-1944`), is reachable only through `freebsd_control_fork` (`control_page.c:2339`), called from the unreachable non-thread branch of `guest_worker_clone` (`worker.c:12035`) and from `probes/freebsd_native_worker_clone.c`.
   - So review §0.3 "Per fork" and the attribution of runner 819 to island copies (review:92) do not describe production. The copy code is dead weight (§D4).
2. **vfork children are threads of the parent runner** until they exec. On exec they claim a pool runner and their slot retires. This is why snapd's slot-owned islands keep growing (review:125). A per-process island set removes that growth by construction.
3. **The heap allocator has a growth race** [INFERENCE from code]: two LWPs that both see less than 8 MiB free each grow, and the second commit overwrites `cursor`/`limit`, abandoning the first new region (`runner_translator.c:497-499,512-519`).
4. **The projection LWP can block on locks held by guest LWPs.** When a pending-list realloc fails, the projection LWP calls `rt_realloc`, which needs `rt_heap.lock` (`runner_translator.c:1302-1330`), while every guest LWP is parked in the barrier. [INFERENCE] If a parked LWP holds `rt_heap.lock`, the barrier cannot finish. §D1.5 makes the projection LWP allocation-free and lock-free.
5. **The stop mechanism is cooperative.**
   - In `RUNNER_LOCAL_TRANSLATION` builds, the pause signal handler only sets `pause_pending`. The LWP parks at the next dispatcher block boundary or runner service point, from exact guest state (`runner_trampoline.c:4511-4519`).
   - A parked LWP is therefore never inside translator C code.
   - The thread-safety argument in §D1 depends on this. Test T-D1-6 asserts it.
6. **Emitted code and dispatchers do not embed the context address.** Context accesses are `%gs:`-relative (`translation_emit.c:305-307,1244,1263-1268`), and the dispatcher builder discards `context_pc` (`translation_dispatch.c:162`). So one copy of translated code is already correct for every thread whose GS base points at its own context. Sharing islands needs no emitter change.
7. **`ps5/README.md:1153-1165` ("Runner metadata heap") describes a slab allocator that does not exist.** The code has 16 MiB bump regions (`runner_translator.c:249-520`). §D3 replaces both the code and the text.

---

## D1. One island set per process, shared by its threads (U-2)

### D1.1 Current cost (review §0.3, §0.4)

- Every runner thread slot owns a translator worker with up to 16 islands, and each island is a 32 MiB reservation (`translation_worker.c:17-19,32`; `runner_translator.c:55-56`, "one protected code island per runner thread slot").
- "Every thread adds at least 32 MiB" (review:124). snapd holds about 16–18 islands across 6 threads plus 3 vfork slots (review:116,125).
- Rank 1 waste is about 3–4 GiB tree-wide [INFERENCE] (review:133).
- The same guest code is translated once per thread and stored once per thread. The process-wide record cache only relocates templates into each worker's own islands (`translation_worker.c:4975,5057`).

### D1.2 Design

Split today's `struct freebsd_translation_worker` (`translation_worker.c:497-580`) into two parts.

**Process code space `CS`.** One per runner process, i.e. per Linux mm. It is created on the first translation and destroyed at exec or exit. It owns:
- the island list (all islands of the process);
- the shared dispatch table and its shadow (`entries`, `entry_blocks`, `incoming`);
- `blocks[]` and the metadata arenas;
- the source-page index;
- the link graph;
- the per-island recovery indexes;
- the fastcall table;
- the pending-invalidation ring and sequence number (§D1.5);
- one translator stack (§D1.3);
- the code lock `cs_lock`.

**Thread state `TS`.** One per runner slot, created lazily when the slot first translates and kept for the slot's lifetime (§D1.8). It owns:
- the context page and the 16 KiB private stack: the GS target, with the same layout and offsets as today's island 0 support pages (`translation_worker.c:2353-2391`);
- the IBTC/RAS fastpath (`runner_translator.c:1222-1227`);
- `seen_seq`: the last invalidation sequence number this thread applied.

The bootstrap context switch at fork and reimage (`runner_trampoline.c` `fork_child_enter`, REIMAGE) is unchanged.

Every context (TS) stores the same `{table, mask, generation}` values for CS. Emitted code and dispatchers already address the context only via GS (§1.1 item 6), so blocks, dispatchers and links in CS islands are valid for every thread.

This mirrors QEMU linux-user, the closest prior art: one translation buffer shared by all guest threads, code generation serialized by one lock, direct jumps patched atomically, and full flushes run while all vCPUs are quiescent (`async_safe_run_on_cpu`) ([QEMU MTTCG design](https://www.qemu.org/docs/master/devel/multi-thread-tcg.html), "User-mode emulation" and "Translation Blocks"). DynamoRIO measured thread-shared code caches as the memory-scalable choice for many-threaded programs (Bruening, Kiriansky, Garnett, Banerji, "Thread-Shared Software Code Caches", CGO 2006).

### D1.3 Concurrency protocol

Five rules, each checkable by a test:

**R1. `cs_lock` is never held across a supervisor round trip.** Island reservation, table-object reservation, heap-window reservation and the maintenance request (§D2.3) all happen with `cs_lock` released. The existing resolve loop already structures this:
- it calls `rt_heap_ensure` before the attempt;
- it retries up to 8 times when the attempt fails for capacity (`runner_translator.c:1638-1678`);
- it re-checks after island round trips (`:1681-1687`).

The new flow for a lookup miss:
1. On the service stack, with no lock held: ensure that the island set has a candidate island within `ISLAND_REACH` of the target PC with at least `TRANSLATION_MAX_CODE` + 16 KiB of hot room and 64 KiB of cold room. Otherwise create one (round trip, JIT object, both views) as a *private, unpublished* island. Also ensure heap headroom.
2. Take `cs_lock` and switch to the CS translator stack. Publish the pre-created island if one was made. Re-check `seq` (R4), then decode, emit and publish.
3. If emission still runs out of capacity, release and loop.

Today, `new_island` is called from inside resolve (`translation_worker.c:4937`) and makes the round trip mid-translation. Under R1 that call moves to step 1.

**R2. Parking is cooperative, and a parked LWP holds no translator lock.** This follows from §1.1 item 5: translator C code between taking and releasing `cs_lock` contains no park point and no round trip (R1). So whenever the supervisor reports every member stopped, `cs_lock` is free.

**R3. While any thread may run translated code, the dispatch table is insert-only.**
- A new entry goes into an empty slot (`valid == 0`) in a fixed store order: `execution_pc`, then `generation`, then `guest_pc` with `valid` last, with a release store. x86 does not reorder stores with stores.
- The dispatcher probe (`translation_dispatch.S:510-560`) must load the key fields (`valid`, `generation`, `guest_pc`) *before* `execution_pc`. x86 does not reorder loads with older loads, so a thread that sees the new key also sees the new `execution_pc`.
- Entries change or disappear (`generation = 0`, table rehash, relocation) only under R4 or the maintenance barrier (§D2.3).
- Test T-D1-3 checks the load order in the assembled dispatcher.

**R4. No thread enters translated code with a stale view.**
- CS has a monotonically increasing `inval_seq`, and each TS has `seen_seq`.
- Every path from a parked or service state into translated code first compares the two: the resolve hit path, the continuation path (`freebsd_translation_worker_continuation*`, `translation_worker.c:6579-6653`) and the dispatcher restore.
- If they differ, the thread takes `cs_lock`, applies every pending invalidation (§D1.5) if no other thread has already, resets its *own* IBTC/RAS, and sets `seen_seq`.
- A continuation captured under an older sequence is discarded, and execution re-resolves by guest PC.
- Linux invalidation always runs inside the projection barrier with every member stopped (`worker.c:10615-10620` refuses otherwise). So every member passes through this check before it executes again.

**R5. Direct links are patched with one aligned 8-byte atomic store while other threads may execute the patched stub.** This is the existing primitive (`publish_direct_patch`, `translation_worker.c:1937-1966`). Each stub then reads either the old target or the new one, and both are valid. That is QEMU's `tb_set_jmp_target` rule (same QEMU document). [INFERENCE] Intel documents cross-modifying code as needing serialization on the executing core. Like QEMU and HotSpot, this relies on aligned atomic patching giving old-or-new behaviour. Links are unpatched only under R4 or the maintenance barrier, when no thread can be inside the stub.

### D1.4 Emission and dispatch details

- **Island choice.** The rule is unchanged (`translation_worker.c:4914-4938`): the first island within reach that has room. It now scans the process-wide island list.
- **Recovery indexes stay readable without the lock.**
  - Recovery for a native PC inside retired code is still needed: the dispatcher continuation and `pc_info` read `recovery_block_at` (`translation_worker.c:5845-5878`).
  - Today `blocks[]` and the per-island recovery arrays grow by realloc, which moves them (`translation_worker.c:5171-5207`).
  - In CS they become *segmented append-only arrays*: fixed 4096-entry segments under a fixed-size segment directory. A count is published with a release store, and segments never move.
  - Island cursors only increase between flushes, so each island's hot and cold recovery indexes are sorted by address, and binary search works.
  - A flush resets them only inside the maintenance barrier.
- **Fastcall table** (1024 × 24 B, today at island 0 + 80 KiB): one per CS, allocated with the heap's large-object path (§D3), and referenced from every context.
- **`generation`.** The table generation that every context compares (`translation_dispatch.S:510-560`) becomes a CS value. It is written into all TS contexts during the maintenance barrier.

### D1.5 Invalidation (pause/revoke)

- **Producer.** The projection LWP, handling `RUNNER_PROJECT_TRANSLATION_INVALIDATE` inside the barrier (`worker.c:10592-10609,15097-15130`; `runner_trampoline.c` projection op handler), pushes ranges into a **preallocated fixed ring** in CS (256 ranges), using atomic indices only.
  - On overflow it sets `cs.flush_all = 1`.
  - It increments `inval_seq` with a release store.
  - It takes no lock and allocates nothing. This removes §1.1 item 4 and the per-slot `pending_lock` and realloc (`runner_translator.c:1245-1345`).
- **Consumer.** The first thread that takes `cs_lock` with `seen_seq != inval_seq` drains the ring (or flushes everything when `flush_all` is set). It does this with the existing `worker_invalidate` effect (`translation_worker.c:6925-7093`): unlink incoming and outgoing links, set table `generation = 0`, mark blocks retired, keep recovery records.
- **Why this is correct.**
  - The native revoke (block `UNMAP`/`RESERVE`) happens inside the barrier, before any member resumes. That part is unchanged.
  - Translated code that could reach revoked guest code is retired before any thread dispatches (R4).
  - A thread that was parked in a round trip mid-resolve re-checks `seq` after the round trip, as it does today.
  - A block translated from bytes read *before* the barrier and published *after* it lies inside a queued range, so it is retired when the ring drains, before anyone dispatches.
- **Unchanged hazard, not introduced here.** The translator's guest-code fetch through the descriptor table (`runner_translator.c:921-928`) has the same exposure as today. Sharing does not change which thread reads guest bytes or when.

### D1.6 Per-thread cost after sharing

| Per thread | Bytes | Kind |
|---|---|---|
| Runner slot: control view + service and signal stacks | 1,376,256 (unchanged; review:65, `control_page.h:35-47`) | 1,179,648 shared view of a supervisor memfd + 196,608 private |
| TS: context 16 KiB + stack 16 KiB, with unmapped 16 KiB holes as guards (§D3) | 32 KiB mapped | private |
| TS fastpath, IBTC 1024 + RAS 32 (16,896 B) | 16,896 B → 32 KiB small class (§D3) | private |
| Translator stack | 0: one per process (D1.3 step 2) | — |

Today each thread also pays at least one 32 MiB island and roughly 3 MiB of heap objects: a 512 KiB stack class, 512 KiB of entries, 512 KiB of scratch, a 256 KiB publication buffer, a 1 MiB arena and more (review:83; HeapScout table). After the change, those objects exist **once per process**.

### D1.7 Fork and exec semantics

- **Linux `fork` without `CLONE_VM`** claims a fresh pool runner, which starts with an empty CS (unchanged path, `worker_process.c:4541`).
- **`CLONE_THREAD`, and `CLONE_VM` vfork children**, become new slots in the same runner (`worker.c:12158-12171`). They get a new TS and share the parent's CS. That is correct, because they share the mm, so the same guest PCs mean the same bytes.
- **Exec of a vfork child** claims a pool runner. The child's slot retires (§D1.8). The parent's CS is untouched and stays correct, because the parent's mm did not change.
- **Exec in place (REIMAGE)** discards CS entirely: `runner_translator_reimage` unmaps every live CODE RX/RW JIT view and HEAP native extent and releases the typed claims. The Linux reservations die with the old mm (`worker.c:13677-13690`). It also discards every TS.
- **Native runner fork**, which has no production caller: see §D4.

### D1.8 Thread exit

`runner_translator_slot_retire` (`runner_translator.c:1433-1484`) stops munmapping islands, because islands belong to CS. It keeps the slot's TS (context, stack, fastpath) mapped for the next thread created in that slot, and frees nothing else.

The exiting thread runs no translated code after `runner_thread_exit`, so it never touches its context again until the slot is reused. Slot reuse replaces the owned native channel with `MAP_FIXED` after the old LWP is proved gone (`thr_kill2 == ESRCH`) and reinitializes the context; `MAP_EXCL` is not a collision check on PS5.

TS blocks are released at exec or exit. The bound is 64 slots × 64 KiB = 4 MiB, reached only by a process that has actually run 64 concurrent threads.

On the supervisor side, island ranges become process-owned: `owner = SHARED`, like heap ranges today. The `runner_code` no-heir release path for slots above the projection slot (`worker.c:1223-1230,10534-10563`) is deleted for islands.

This is less native work at thread exit than today, and the exit sequence itself is unchanged: no new messages, waits or reaps (`REPO_RULES.md:410`).

### D1.9 New cost

The island bytes of a process no longer scale with its thread count. With today's 32 MiB islands (before §D2), snapd's ~16–18 islands become the islands its *process* needs. That is at least one per reach cluster: [INFERENCE] the executable cluster near `0x55…` and the library cluster near `0x7f…` are more than 1.75 GiB apart. More islands come only from code volume, and §D2 bounds that.

The per-process `private_ranges` count drops the same way, which matters for the 80-range cap per vm (`worker.c:6307`; `translation.h:118-122`).

### D1.10 Console-risk analysis

**Class A: native pattern unchanged or reduced.**
- The JIT path makes the same calls with the same sizes. There are fewer of them, and the munmaps at thread exit disappear.
- No new syscall, flag combination or object type is introduced.

The risk is **logical**: a concurrency bug could run stale or wrong code, which kills the runner or corrupts guest state. That is exactly what off-console testing can detect, because the host build runs the same code with `shm_open2` standing in for the JIT API (`runner_trampoline.c:1786-1803`).

**Reversible**: one commit series that touches only the files in §8. Reverting it restores per-slot workers.

### D1.11 Off-console proof

All runs use `RUNNER_LOCAL_TRANSLATION=1` on FreeBSD, with runner fault recovery disabled: any runner `CPU_FAULT` or native signal on managed memory fails the test (review §2.3).

| Test | What it proves | Pass criterion |
|---|---|---|
| T-D1-1 shared-island stress (new host harness over the translator core, like `tests/translation_resolve_bench_host.c`) | Concurrent emission, dispatch and linking | 8 threads run a generated guest program with 10⁵ blocks and indirect branches, crossing two reach clusters, for 60 s. Guest checksum equals the native reference. Every block is translated exactly once per CS generation (counter) |
| T-D1-2 invalidation under load | R4 plus §D1.5 | A ninth thread rewrites guest code pages and drives the real barrier (projection-op path) 10⁴ times. Execution observes only post-write semantics after each barrier. A canary block that must never run after its invalidation is never entered (an entry counter in emitted code, test-only) |
| T-D1-3 dispatcher load order | R3 | A check over the assembled `translation_dispatch.S` object (objdump pattern, like `tests/translation_exec_invalidation_host.py`) that the key loads precede the `execution_pc` load. A litmus run with 2 threads, one publishing and one probing, 10⁸ iterations, never jumps to a zero or stale `execution_pc` |
| T-D1-4 TSan on the C side | Data races in CS, TS and the ring | The translator core and `runner_translator.c` host build with `-fsanitize=thread`, run under T-D1-1 and T-D1-2. Zero reports outside emitted code |
| T-D1-5 thread churn | §D1.8 | 10⁴ create/exit cycles over 62 slots with vfork plus exec children. No island munmap at exit (census). TS count ≤ 64. Census equal at start and end of the steady state |
| T-D1-6 park-point audit | R2 | Static check: no `runner_trampoline_island_request`, `rt_reserve*` or park call is reachable while `cs_lock` is held (call-graph script over the translator objects) |
| T-D1-7 host Ubuntu boot in the FreeBSD VM (review §5 stage 3) | End to end | multi-user plus ssh reached. Census: island ranges per runner ≤ reach clusters × islands-per-cluster bound. No runner died with a native signal. Boot time ≤ the stage-0 baseline |
| Existing | No regression | `probes/freebsd_translation_*`, `tests/translation_*_host.*`, `probes/translation_*` |

Model D's narrower source-extracted host proofs:
`make probe-translation-native-owner-host` exercises RLT0 Linux
grant→CODE claim and rollback, real fixed context/stack/fastcall support
pages with empty guard holes, RLT1 HEAP grant/typed claim and one committed
fixed span with remaining native holes, process-wide CODE invalidation
with two parked LWP state images, fixed RX/RW native view retirement,
HEAP survival and idempotent bulk replay, plus reimage unmapping **all**
windows' mapped large HEAP extents before **any** small arena holding
recycled records for another window. It does not exercise the real
supervisor's parking loop or establish T-D1-2/T-D1-7 or a console pass.

---

## D2. Islands sized to use, and space reclaimed instead of appended

### D2.1 Current cost (review §0.3, §0.4)

- Every island is a 32 MiB reservation holding one JIT object of 16 MiB − 80 or 112 KiB, mapped RX and again as an RW alias (`translation_worker.c:17-19`; `runner_trampoline.c:1772-1815`).
- Island 0 reserves an 8 MiB dispatch-table prefix for a 256 KiB live table (review:79). That leaves 3.875 MiB of hot space in island 0 (review:124).
- Invalidation never frees space (`translation_worker.c:6925-7093`). Space comes back only through `flush_code_storage` (`:6323-6447`), triggered when `block_count` ≥ 8192 with fewer than half live, or on `ENOMEM` (`:6466-6480`). In practice that means after 16 islands per thread.
- Single-threaded systemd and apport accumulate 7–10 islands (review:118,124). Review open question 4 suspects 0230 retranslation churn.

### D2.2 Design: reclaim policy (stage S5, independent of sizes)

**Trigger.** When a translation needs room (§D1.3 step 1) and no island in reach has it:
- if `retired_bytes ≥ live_bytes` across the CS islands in that reach cluster, *flush* (§D2.3) instead of creating an island;
- otherwise create a new island.

`retired_bytes` and `live_bytes` are counted per island from the block records that already exist (`valid`, `retire`, code size).

**Bound.** With this rule, island capacity in a cluster at most doubles over what live code needs. Each new island is created only when garbage is below live, and after any flush the cluster holds only live code. Churn from 0230 over-invalidation therefore costs CPU (retranslation) instead of native memory.

**Prior art.** DynamoRIO resizes a code cache only when the ratio of regenerated to replaced fragments shows the working set does not fit, and otherwise reuses space (Bruening & Amarasinghe, ["Maintaining Consistency and Bounding Capacity of Software Code Caches"](https://doi.org/10.1109/CGO.2005.19), CGO 2005). QEMU flushes the whole buffer when it is full (QEMU document above).

### D2.3 Maintenance barrier (flush, table growth)

Some operations rewrite shared code or the table while it is in use: a whole-CS flush, a table rehash or relocation, and retiring an empty island. They need every other thread of the process out of translated code.

**Protocol.**
1. The requester holds no lock (R1). It sends a new `RUNNER_EVENT_ISLAND` kind, `MAINTAIN`, through the existing island round trip (`runner_trampoline.c` `runner_trampoline_island_request`; `control_page.h:160-163`).
2. The supervisor stops every *other* member of the vm with the existing stop machinery used for revoke (`shared_stop_for_revoke`, `worker.c:15097-15103`) and replies `GRANTED`.
3. The requester takes `cs_lock`. This is uncontended by R2.
4. It performs the work:
   - **flush**: reset the cursors, zero the table and its shadow, clear the recovery segments, bump `generation` and write it into every TS context, reset every TS IBTC/RAS. This is the existing `flush_code_storage` body;
   - or a **table swap**: rehash into a table object reserved and mapped *before* step 1, then store `{table, mask}` into every TS context;
   - or an **island retire**: unmap the retired CODE grant's mapped RX/RW views and release its claim and Linux reservation. Unmapped portions stay holes.
5. It releases `cs_lock` and sends `DONE`. The supervisor resumes the members.

Members resume from exact guest state, through R4.

**Cost.** Two round trips plus one stop. That is rare: flushes are amortized by §D2.2, and a table grows log₂(entries/8192) times.

**Why the supervisor and not a runner-local stop.** The supervisor owns the park and resume state machine (`worker.c` stop/resume paths). A runner-local stop would race with it. No new kind of stop is introduced; only a new requester is.

### D2.4 Design: sizing (stage S6, gated by G-JIT in §7)

**Island reservation sizes.** These are per CS and per reach cluster: `R₀ = 2 MiB` for the CS's first island (which holds the table prefix), `R₀ = 1 MiB` for the first island of any other cluster, and then `Rₙ = min(2·Rₙ₋₁, 32 MiB)`.
- 32 MiB is today's size, so no island is ever larger than today's.
- R stays a power of two, as LKL requires (`ext_user/mm.c:2232-2235`).
- The first prior cluster anchor within `ISLAND_REACH` owns a new guest
  address, matching the footprint ledger. Two clusters may overlap in reach;
  only the chosen cluster's existing islands set its next R.

**Layout inside R.** Keep the existing power-of-two reach geometry:
- `[0, 16K)`: unmapped guard hole;
- `[16K, R/2)`: potential RX code, containing the first-island table
  (if present), dispatcher, hot area and cold quarter;
- `[R/2 + 16K, R)`: potential RW aliases for committed RX chunks only.
The Linux CODE grant covers R; the native ranges are absent until first
write, and RX/RW have identical relative chunk offsets (§D2.5).

**Native reservation placement.** Linux grants the complete CODE VMA before
the runner touches its native address. Under the guest-map lock, the runner
checks the process-wide CODE/HEAP claims and exact translator range, waits
until the grant's projection generation has been applied, then records a
CODE claim. It performs no native `PROT_NONE` pre-map or vmmap vacancy
snapshot. The Linux grant and Model D's prohibition on post-birth non-fixed
native maps establish ownership (`NATIVE_OWNERSHIP_DESIGN.md` §2). Only
after the claim does the runner fix used RX and RW JIT chunks into that
range. The initial guard and unfilled hot/cold spans remain native holes.

PS5 `MAP_FIXED|MAP_EXCL` is not a collision check: the
`20261028T070734Z-map-excl-overlap` probe overwrote a live mapping.
Consequently all fixed JIT and heap maps omit `MAP_EXCL`; a nonnegative
result at an address other than the requested one aborts the runner
without unmapping the returned address. Projection cannot enter a
claimed CODE or HEAP range. Releases unmap only live RX/RW views under
the guest-map lock, drop the CODE claim, and then release the Linux VMA
(rule R). A failed native unmap or claim release aborts before exposing
the Linux VA. A claim survives thread exit; reimage or whole-translator
CODE invalidation retires it. The latter retains HEAP and each parked
thread's saved guest CPU/FS/GS state and resolves fresh code on resume
(`NATIVE_OWNERSHIP_DESIGN.md` §3.6).

The owner-page preflight breadcrumb reports the claim before any JIT map.
Later JIT creation and view mapping report their own stages on first
write; failure paths finish each stage before returning.

**Minimum.** `R = 1 MiB` gives `L = 496 KiB`: 16 KiB dispatcher, 124 KiB cold and 356 KiB hot. That clears the selection minimum of 80 KiB hot plus 64 KiB cold (`translation_worker.c:4923-4928`) and the 64 KiB `TRANSLATION_MAX_CODE` (`translation.h:174`).

**Table prefix.** The CS's first island keeps a 256 KiB physical table
prefix (`LOCAL_TABLE_ISLAND_BYTES`), of which the initial 1024 live slots
use 32 KiB. The remaining prefix is still inside the first committed
256 KiB JIT chunk; reducing the physical prefix would be a separate
geometry change. With R₀ = 2 MiB the layout has a 256 KiB table prefix,
16 KiB dispatcher, 252 KiB cold area and 484 KiB hot area.

**Table growth.** The existing relocation path (`resize_dispatch_storage`,
`translation_worker.c`) creates the object before the §D2.3 barrier; tables
double as before. The Linux CODE reservation remains `4 × bytes`. RX and
RW views are fixed into their claimed portions; the discontiguous unused
native spans (the `bytes − 16K` gap and the `bytes` tail) remain holes.
Every TS context is repointed under `MAINTAIN`, but a CODE
`RELEASE` inside the lease can deadlock the supervisor waiting for `DONE`.
Therefore the runner sends `DONE` and releases the old relocated table's
native views and Linux reservation immediately afterwards, before the
initiating guest resumes. The first island's table remains mapped because
it shares the CODE grant with the dispatcher and translated code.

**Caps per CS:** islands ≤ 32, total code-storage offsets ≤ 256 MiB,
and the control-page JIT-view registry holds 512 ranges. At most
32 × 4 = 128 first-MiB chunks plus 224 subsequent 1 MiB chunks can
fit in the code-storage budget (352 views); the remainder covers
relocated tables and native context records. An unavailable registry
slot fails mapping without publishing an unbacked PC.

**RX + RW aliasing.** N2c measured that *every mapped view* costs its
length, even when two views share the same JIT object. A 1 GiB RX view
plus its 1 GiB RW alias charges 2 GiB; unmapped JIT objects cost zero
(`artifacts/ps5/20261028T153413Z-native-charge-model/`). Keep both
views for each committed chunk. Old chunks remain writable: invalidation,
direct-link patching and the shared dispatch table write into arbitrary
older chunks. Temporarily mapping one RW alias would require retaining
every JIT descriptor, synchronizing every patch with map/unmap, and
placing the alias inside the CODE grant without replacing a live chunk.
That change is not part of this layout cutover.

### D2.5 New cost

The Linux reservation still determines reach (1–32 MiB per island) and
charges zero native bytes while empty. A runner-local island maps the
first four 256 KiB chunks of its RX half on first use, then 1 MiB chunks;
the last view is rounded down to the 16 KiB-aligned island end. Each
chunk has an identically sized RW alias at RX + R/2. For a workload
writing N bytes in one contiguous hot region, the native view charge is
at most 2 × (N + 1 MiB) after first-use overhead; holes including the
unused cold quarter stay native holes. A cold suffix near the island end
can commit one additional chunk without mapping the intervening gap.
The 256 KiB first-island table and its dispatcher commit two 256 KiB
chunks (1 MiB total mapped across both views), not its full 1008 KiB
RX half (2016 KiB across both views). First-island table growth uses
the existing separate need-sized table views.

The 2026-10-28 Ubuntu census counted about 29.5 MiB RX plus 29.5 MiB
RW per runner. The full 5.3 MiB log has no `translation_footprint`,
`jit_bytes` or emitted-code counters (`code_storage_usage` reports zero
worker high-water), so actual emitted bytes per process are not
recoverable from that artifact. The existing `translation_footprint`
event now includes `island_emitted_bytes` (live + retired block sizes)
and `island_mapped_bytes` (RX + RW mapped views, including relocated
table views) for the next *authorized* runtime census. No post-cutover
console measurement is implied. `tests/translation_island_chunks_host.py`
measures native mapped view length off-console.

### D2.6 Console-risk analysis

Chunk mapping adds `MAP_FIXED` JIT views on first write within an already
claimed Linux CODE grant. Each object uses the existing PS5 JIT create
and alias operations, with 256 KiB or 1 MiB objects instead of full
islands. The writable view is mapped before RX; failure unmaps only its
own partial views, leaving a native hole. Each view is logged in the
registry, so reimage and CODE invalidation unmap all committed chunks
before releasing the claim (Model D rule R). No standalone console
probe is authorized: N3 and N2c console crashes make off-console
source-extracted proof the only gate before Main decides runtime work.

### D2.7 Off-console proof

| Test | Proves | Pass |
|---|---|---|
| T-D2-1 churn bound | §D2.2 | A host harness invalidates and retranslates a 2 MiB working set 10³ times. Total island JIT bytes ≤ 2·C + L₀ + C at every sample. Flush count > 0 |
| T-D2-2 maintenance barrier under load | §D2.3 | 8 threads run while a ninth forces 10³ flushes through the real supervisor stop. Same guest checksum; every TS state word is sampled within the barrier. Stress ten table doublings separately with a **host-only** initial-capacity hook (256 slots), because the production 8192-slot start, 1,048,576-block cap, and 256 MiB code store cannot reach ten doublings. Retired table release occurs after DONE and before guest resume, with no live TS context pointing into the retired object. |
| T-D2-3 layout invariants | §D2.4 | Unit test over `new_island` geometry for every R in {1, 2, 4, 8, 16, 32} MiB: RX and RW inside R, alias = RX + R/2, hot and cold minimums met, `transfer` ownership uses the island's own end (today `contains(start, ISLAND_BYTES)`, `translation_worker.c:1853`) |
| T-D2-4 host Ubuntu boot | End to end | Stage S0 attribution: island JIT bytes per runner ≤ 2·C + L₀ + C, where C comes from the translator's own live counter. No native signal deaths |
| T-D2-5 on-demand views | source-extracted chunk allocator using anonymous fixed host views (no JIT/SHM objects) | 48 KiB and 800 KiB non-first-island code workloads map 256 KiB and 1 MiB per view respectively, never the 1–16 MiB whole-island view; cold writes leave intervening holes, and release drops both views |


---

## D3. Translator heap: one window, contiguous growth, large objects returned

### D3.1 Current cost (review §0.3; HeapScout)

- There is one bump allocator per process. Regions are 16 MiB, `MAP_PRIVATE|MAP_ANON` RW, each with its own Linux METADATA reservation round trip (`runner_translator.c:428-503`).
- A new region is mapped when less than 8 MiB remains, and **the old tail is abandoned** (`:494-496`). Each retired region can strand up to 8 MiB.
- Nothing is unmapped before exec. Thread exit keeps all regions (`:1454`). Frees go to size-class free lists that are never coalesced or returned (`:362-383`). `rt_realloc` leaves every old copy on a free list (`:398-416`).
- The 16 B header doubles every power-of-two request: the 256 KiB stack becomes 512 KiB, entries 512 KiB, scratch 512 KiB, the publication buffer 256 KiB (HeapScout; review:83).
- The growth cap is dead code (`runner_heap_policy.h:11-20`, `reserved=0`).
- Cost: H ≈ 11–13 regions for snapd (review:116), about 1–2 GiB tree-wide [INFERENCE] (review:134). All of it is private, so under P1 it is charged per process and again at any fork.

### D3.2 Design

Staging: Model D first changed native ownership while retaining the
64 KiB→2 MiB small-arena growth sequence. The separate N2 commit changes
only that policy to the just-in-time rule below, so both are bisectable.

**Window.**
- On first use, the CS reserves **one Linux METADATA window** of `W = 256 MiB` through the existing round trip (patch 0229, top-down below `0xF000000000`; `worker.c:6292-6380`).
- Nothing is mapped natively at that point.
- If a window is exhausted, another is reserved. No native memory is abandoned, only Linux VA, which has no native cost.
- At most 2 windows are expected per process [INFERENCE], against the 80-range cap.

**Small arena, for requests up to 16 KiB.**
- It grows upward from the window base by **contiguous** native commits: `mmap(arena_end, step, RW, MAP_PRIVATE|MAP_ANON|MAP_FIXED)` inside a Linux METADATA grant with an active HEAP claim. N2 makes private-anonymous VA the budget signal, so every growth uses `round_up(max(need, 64 KiB), 16 KiB)`, never doubles ahead of demand.
- Because commits are contiguous, the bump cursor simply continues, and **no tail is ever abandoned**.
- A commit is one syscall with no supervisor round trip, so it runs under the heap lock. That also removes the growth race (§1.1 item 3).
- Size classes stay power of two, 32 B to 16 KiB, with the 16 B header.

**Large objects, for requests above 16 KiB.**
- Each one is its own native mapping, carved top-down from the window: length `round_up(size, 16 KiB)`, followed by an unmapped 16 KiB hole as its guard. Address-ordered extent records live in the small arena, with first-fit and coalescing of freed *VA*.
- `free` **munmaps** the extent, which returns the charge immediately.
- `realloc` maps a new extent, copies, and munmaps the old one.
- The header lives in the extent record, so exact power-of-two requests no longer double: the 256 KiB stack maps 256 KiB.
- Prior art: glibc's mmap threshold (`mallopt(M_MMAP_THRESHOLD)`, [mallopt(3)](https://man7.org/linux/man-pages/man3/mallopt.3.html)).

**Guards are holes.** Unmapped VA inside a Linux-reserved HEAP window faults natively, while the HEAP claim prevents projection from occupying it. The hole has no native mapping charge.

The runner's post-birth native maps are fixed and confined to Linux-owned
ranges; it issues no non-fixed `mmap` after the birth census (Model D,
`NATIVE_OWNERSHIP_DESIGN.md` §1–2). A fixed commit is permitted only within
the HEAP claim and never uses `MAP_EXCL`; an unexpectedly displaced result
aborts rather than unmapping an arbitrary returned address. The census
check in T-D3-4 watches for native entries not covered by Linux.

**Exec** unmaps every live HEAP extent and releases each HEAP claim before
the Linux METADATA window is returned. **Exit** releases with the process.

**Thread exit** frees TS large objects only if the slot is retired for good, otherwise it keeps them (§D1.8).

**Caches.** The process caches (record 4 MiB, page image 4 MiB, source identity 128 slots; `runner_translator.c:41-50`) belong to the code-cache replacement track (`REPO_RULES.md:363-369`). This design does not resize them. It requires their memory to be charged to the CS ledger by *class bytes*, not request bytes (today their bound counts `allocation_size`, so real use can reach about 2×; HeapScout §2), so that stage S0 attribution reports them exactly.

### D3.3 New cost

- The committed small arena is about the live small objects plus free-list slack. The window tail is uncommitted VA: zero mapped, zero private.
- Large objects are exactly their live size, rounded to 16 KiB.
- Per thread: TS 32 KiB plus the 32 KiB fastpath class (§D1.6). Per process: one translator stack (256 KiB) plus the CS metadata, in proportion to blocks and pages.
- Hypothetical example [INFERENCE: sizes from HeapScout's consumer table, before cache use]:
  - small process: about 0.25 MiB stack + 0.26 MiB scratch + 0.25 MiB entries + 0.06 MiB link arrays + 0.13 MiB publication + one arena step + decoder ≈ **1.5 MiB**;
  - today: ≥ 16 MiB.

### D3.4 Console-risk analysis

**Class B.**
- The size policy changes but the native primitive is the proven fixed private-anonymous map, now confined to a claimed METADATA window without `MAP_EXCL`.
- A large heap extent is unmapped on free, so native charge is returned mid-life. Thread exit retains shared islands; CODE views are unmapped on reimage or whole-translator invalidation.
- Each live large object occupies one native map entry. [INFERENCE] FreeBSD normally coalesces adjacent compatible anonymous entries, so contiguous small-arena commits may collapse into one entry.
- Fewer entries than today, so it does not add to the "high `vm_map` churn" suspect (review:301).

### D3.5 Off-console proof

| Test | Proves | Pass |
|---|---|---|
| T-D3-1 allocator unit (replaces `tests/runner_heap_policy_host.c`) | No abandoned tails; exact large sizes; just-in-time native commit | Randomized 10⁶ malloc/realloc/free trace drawn from the consumer distribution (HeapScout table). Each small-arena growth commits `round_up(max(need, 64 KiB), 16 KiB)` and never doubles beyond need. Every freed large extent is unmapped (`mincore`/`procstat`). Power-of-two large requests map exactly their size |
| T-D3-2 contention | Lock and growth race | 16 threads allocate across a growth boundary. Exactly one commit per step. No overlap (`procstat -v`) |
| T-D3-3 window exhaustion | Second window | Forced W = 1 MiB. Allocation spills to a new window. Old live objects stay valid. Two Linux ranges in the supervisor's vm list |
| T-D3 fragmentation host proof | Bounded VA reuse | Allocate three adjacent large extents, free two neighbors, coalesce and reuse their combined span without a new 256 MiB Linux window; free all and recover one full contiguous extent |
| T-D3-4 host Ubuntu boot | End to end | Attribution reports native private-anonymous heap bytes as the committed portion of each window, separately from its 256 MiB Linux-only grant. No `NATIVE_MEMORY_UNKNOWN` mapping inside a heap window. No native mapping outside Linux-reserved ranges (census cross-check with the supervisor's private list) |

`ps5/README.md:1153-1165` is rewritten in the same commit to describe this allocator (§1.1 item 7).

---

## D4. Fork-child island copies

**Current.** In production: 0 bytes (§1.1 item 1). The code exists:
- `runner_trampoline_local_code_clone` copies each island byte by byte through a temporary private snapshot of the full object length, then into a new JIT object at the same addresses (`runner_trampoline.c:1882-1919`);
- the child keeps every heap region copy-on-write (`runner_translator.c:1347-1410`).

When it runs (probe only), it makes every island page resident in both processes and adds a full-length private snapshot charge during the copy.

**Design.**
- A native runner fork child always starts with an **empty CS**: it does what today's `PS5_DIAG_FORK_REIMAGE` diagnostic does (`runner_trampoline.c` `fork_child_enter`, ~3206-3215, 3285-3289), unmapping all inherited islands, windows and TS and reimaging the translator.
- `runner_trampoline_local_code_clone*` and `runner_translator_fork_child`'s clone branch are deleted.
- The child already parks at a guest PC with a zeroed bootstrap context (IslandScout §4), so it retranslates on resume.
- The copy was a cache-preservation choice, not a correctness requirement (IslandScout §4: absolute host addresses live only in translator state, never in guest state).

With per-process islands a copy would also be wrong: CS would contain *all* threads' code, and copying it would make a fork cost proportional to the parent's total code.

**New cost:** 0 bytes and 0 JIT objects at fork, in production and probes alike.

**Correctness.**
- Translation: the child resolves from guest PC into a fresh CS, the same path as a pool runner.
- Pause/revoke: there is no inherited translated state to invalidate.
- Exec: unchanged.

**Console risk.** Class A on the production path (dead code). The probe path loses a byte-copy loop over `MAP_SHARED` memory.

**Proof.** `probes/freebsd_native_worker_clone.c` (the only caller) passes with its child retranslating. A census of the child shows no inherited island or heap range. T-D1-7 is unchanged.

---

## D5. Idle pool and the zygote's pre-forked idle child

### D5.1 Current cost

- 8 pool runners, refilled one at a time, claimed **LIFO** (`worker_process.c:90,849-894,942`). The 7 oldest are never claimed (review:35).
- The zygote keeps one pre-forked idle child: a second, unreleased 134.7 MB image (`runner_zygote.c:749-822,868-881`; review:34).
- Cost: 8 × 49,414,144 + 134,725,632 ≈ 0.49 GiB mapped (review:136).
- Under P1, every zygote fork also charges the zygote's private image for the child [INFERENCE].
- Refill is fast: 2.3–2.8 ms per runner at boot (`230717:163-175`; ImagePoolScout §5).

### D5.2 Design

**Demand-driven refill target `P`.** This replaces the fixed 8.
- `P` starts at 2, the floor.
- A claim that finds the pool empty raises `P` by 1, up to 8, today's value as the ceiling.
- Every 10 s without an empty claim lowers `P` by 1, down to 2.
- When `P` falls, the controller only **stops refilling**. Idle runners are consumed by later claims, never killed. That keeps kills and the exit protocol out of this change entirely (`REPO_RULES.md:410`).

**FIFO claim**, so the oldest idle runner is used first and no runner sits paged out forever (review:54 shows idle images being paged out).

**The zygote does not pre-fork an idle child.** The refill thread already runs off the claim path. The idle child saved about 1 ms per spawn on that background path (FreeBSD: an 8-fork burst went from 17.5 to 9.8 ms per fork, `abandoned/FORKEXEC_DESIGN.md:306-307`). That latency is hidden by `P ≥ 2`.

### D5.3 New cost

`P` × idle runner. At the floor that is 2 × (§D7 idle size). The duplicate zygote image goes to 0.

At today's idle size the saving is 6 × 49.4 MB + 134.7 MB ≈ 0.43 GiB mapped. After §D7 it is smaller but still nonzero.

### D5.4 Correctness

- A claim is still served from the pool, or waits for the refill as today when the pool is empty (`worker_process.c:915-962`).
- Fork and exec semantics are unchanged.
- Nothing is killed.

### D5.5 Console risk

**Class A.** Fewer forks (−6 at boot, −1 persistent image) and no new call. It removes a long-lived idle process, which is the "~20 live runners" pressure suspect (review:294).

### D5.6 Off-console proof

| Test | Pass |
|---|---|
| T-D5-1 controller replay: a host unit test feeds the claim timestamps from `230717` (pool claims `:184-206` onward) and from a host Ubuntu boot | Empty-claim count ≤ today's. Peak `P` ≤ 8. No kill call (the controller has none) |
| T-D5-2 host Ubuntu boot | Boot time ≤ baseline. The `LKL_WORKER_POOL_PROFILE` stats line (`worker_process.c:976-986`) is enabled and shows claim wait p99 ≤ baseline p99 |
| T-D5-3 zygote | `tests/zygote_reap_host.c` and `tests/zygote_kill_host.c` pass. Census shows one zygote image |

### D5.7 Status

Committed as `e5387f47`: `src/lkl/worker_process.c` now uses a FIFO ring and a demand-driven target of 2–8 (one increment per empty claim, one decrement per idle 10 s, never killing surplus idle runners); `host/freebsd/runner_zygote.c` forks only on SPAWN. `src/lkl/worker_pool_policy.h` and `tests/worker_pool_policy_host.c` contain the policy and replay test. No change to the designed bounds or decay; the profile reports a bucketed **upper bound** `wait_p99_upper_ns`, not an exact percentile.

- **T-D5-1 partial:** host test exit 0; historical PS5 `230717` replay had 161 non-shared child claims, 0 modeled empty claims versus 0 at capacity 8, peak target 2. The available FreeBSD-host journald log had only one such claim (exit 0); a **full host Ubuntu boot replay was not run**. Replay uses completed child timestamps and an [INFERENCE] 3 ms native refill latency, not measured claim-entry times.
- **T-D5-2 not run:** no host Ubuntu boot or baseline/new boot-time and p99 comparison. The PS5 SDK syntax checks on the exact scratch source passed `-Werror` with `RUNNER_LOCAL_TRANSLATION=0` and `=1`; these are not boot tests.
- **T-D5-3 partial:** `tests/zygote_reap_host.c` and `tests/zygote_kill_host.c` each exited 0. A one-zygote-image census was not run on the host.
- **Console exposure (not a D5-specific test).** D5 was in the one authorized `mem=2048M` Ubuntu run. The facts below are from `agent://Run2048`; the D5 commit `e5387f47` is an ancestor of the run's commit `7e002d18`.
  - Artifacts: `artifacts/ps5/20261028T010751Z-ubuntu-init/`, `…T010750Z-ubuntu-ssh/`.
  - Outcome: `basic.target` at 57.9 s; `ssh.service` control process exited 1 at 157.7 s; `multi-user.target` and SSH never ready; payload `EXIT 124 hard_watchdog`.
  - Native deaths: two status-9 runner deaths (Linux PID 350 `snap-seccomp` at 143.7 s, after `worker_vm_failed` `guest_worker_projection_release:14192`, errno 60; Linux PID 398 `systemd` at 158.7 s). No OOM, no supervisor fault, no `external_user_spawn_failed`. The console stayed reachable, and no PIDs were added after the run.
  - Nothing in these artifacts attributes the failure to D5 or excludes it. **D5 has no D5-specific console verdict.**
  - Census, read for D5 [INFERENCE from process sizes and PIDs, not a role field]. At the first periodic census (log line 3032) the tree held one ~37 MB image next to the supervisor (PID 1623) and two ~38–40 MB idle-sized runners (1766, 1767). At line 7931 it held PID 1623 plus two 37.8 MB runners (1935, 1936). There was no second zygote-sized image, which is consistent with the floor of 2 and no pre-forked zygote child. The pool-profile stats line was not enabled, so claim waits were not measured.
  - T-D5-2 (host Ubuntu boot-time and claim-wait p99 comparison against a baseline) **remains unverified**.

---

## D6. The disabled 8 MiB alias arena

**Current:** 8,388,608 B of RW `.bss` in every runner and in both zygote images. It is dead:
- projection IDs 5–7 are retired (`control_page.h:334-344`);
- deltas are rejected (`probes/projection_model_test.c:172-176`);
- no `mmap` ever targets it.

It remains only as a layout and census artifact (ImagePoolScout §3; review:63). Its deletion is already step 8 of `GUARD_FREE_PLAN_V2.md:103`.

**Design: delete the arena completely, in one cutover.** Remove:
- `alias_reservation` and its budget-assert term (`runner_trampoline.c:354-360,377`);
- its use in the private-range bounds (`:1089-1092`), which are recomputed from the remaining arrays;
- the published `alias_start/length` (`:1320-1321`, `:3072-3073`; `control_page.h:742-747,854`; `control_page.c:2286-2287`);
- the stale `vmmap` guard-filter exemption (`worker.c:9069-9106`);
- the attribution category (`memory_attribution.h:34`; `tests/memory_attribution_host.c:30`; `control_page.c:378-381`);
- the stale fixture wording (`fixtures/ext_user_native_mixed.c:2-5`);
- bump `RUNNER_CONTROL_VERSION` (`control_page.h:26`).

**Descriptor table, same stage.** The 1 MiB `descriptor_reservation` (`runner_trampoline.c:361-367`) stays in the layout. Idle runners never write it, and the PROT_NONE / NOBITS question is handled by §D7. The runner-side change is that its pages are not touched before the first `RUNNER_PROJECT_DESCRIPTOR` op. That is already true (ImagePoolScout §6), and it is recorded as an invariant test.

**New cost:** −8,388,608 B mapped and private per runner and per zygote image.

**Correctness.** No code path reads or writes the arena. The private-range bounds still cover every remaining runner-private range, and Linux keeps them reserved (`worker.c:9257-9278`).

**Console risk: Class A** (a reservation removed), plus an image layout shift. Every later `.bss` address moves by 8 MiB. That is the same kind of shift every build already produces.

**Contrast with banned `a6999afe`.** That commit set `RUNNER_ALIAS_ARENA_BYTES` to `RUNNER_LAYOUT_BYTES`, kept a 16 KiB guard, and kept the wire fields and exemptions (`git show a6999afe`). This design deletes the arena and every consumer in one versioned ABI change. It is gated on stage S0 proving zero native mappings inside the arena range across a host Ubuntu boot, and it is built and tested alone (§7).

**Proof:**
- `tests/control_page_layout_host.c` updated for the new version;
- `tests/memory_attribution_host.c` with the category removed;
- host Ubuntu boot: census shows idle runner = previous − 8,388,608 exactly, and zero `NATIVE_MEMORY_UNKNOWN` growth.

---

## D7. The inherited payload image: what runners actually need

### D7.1 Current cost (review §0.3; ImagePoolScout §1-2)

**The payload is one ELF.** Every zygote child inherits all of it (`runner_zygote.c:621-627,787-791`; `build-console-stages.sh:172-246`). The `lklfb-ubuntu-init.elf` segments (`readelf -lW`):

| Segment | Flags | Size | Contents |
|---|---|---|---|
| 0 | RWE | 9,936,096 B | text |
| 1 | RW | 6,866,904 B | rodata, `.data.rel.ro`, GOT |
| 2 | RW | 2,672,244 B file / 102,348,689 B memory | `.data` plus `.bss` |

Segments 1 and 2 together are the zygote's 109,248,512 B RW entry (review:34).

**The idle runner's 49,414,144 B close exactly** (ImagePoolScout §2):

| Piece | Bytes |
|---|---|
| Text entry plus ~4.42 MB of other pieces (main stack and loader pieces, **unattributed**) | 14,368,768 |
| System-library segments (`other`) | 2,719,744 |
| Inherited `PROT_NONE` (§D8) | 8,388,608 |
| Time page | 16,384 |
| Image RW remainder: LKL/supervisor `.data`/`.bss` and runner statics | 11,288,576 |
| Alias arena + descriptor table + 442,368 B other `.bss` | 9,879,552 |
| Slots 0 and 1 | 2 × 1,376,256 |

**What runners need**, from object sizes in `build/ps5/console-stages/objects` [INFERENCE: summed `size -A` of function sections]:
- runner-side code: runner, runner_translator, translation_{worker,emit,dispatch,libc}, x86_decoder, trampoline, elf_loader, handoff;
- about **0.22 MB** text plus 0.02 MB rodata;
- Capstone: **2.19 MB** of rodata (decoder tables) plus 0.06 MB text (`build/ps5/capstone/libcapstone.a`). This matches M2Zygote's ~2.18 MiB finding.
- Runner statics: `runtimes[64]`, `runner_signal_slots`, `runner_jit_ranges`, `rt_*` tables, the zygote guard tables used by `elf_loader.c` (ImagePoolScout §1). Well under 0.5 MB.
- **Zygote-only** statics that runners inherit and never use: `runner_zygote_vmmap` 1 MiB and `reap_before` 128 KiB (`runner_zygote.c:113,127-128,673`).
- **Supervisor/LKL** data, text and rodata that runners never execute or read: everything else (ImagePoolScout §1, "Need by role").

### D7.2 Design: four separate steps, each with its own stage

**D7a: the zygote releases the runner NOBITS arrays (stage S7).**
- Right after the payload→zygote fork, before serving any spawn, the zygote munmaps the five runner arrays: control, service and signal slots, and the descriptor table (75,497,472 + 6,291,456 + 6,291,456 + 1,048,576 B; the alias arena is already gone after §D6).
- The supervisor already releases them in its own image (`runner_trampoline.c:1236-1248`).
- Runners already start with slots 1–63 unmapped and activate slots with `MAP_SHARED|MAP_FIXED` inside the runner-private Linux reservation. With this step **slot 0 activates the same way**, and the descriptor table is mapped by the projection LWP before its first DESCRIPTOR op (`apply_descriptor`, `runner_trampoline.c:2617-2641`).
- The Linux side is unchanged, because the whole runner-private range is still reported runner-native (`worker.c:9257-9278`).
- The zygote makes no post-birth non-fixed `mmap`; that is checked statically (T-D7-2). Every slot and descriptor activation fixes a map within an owned private range. PS5 `MAP_EXCL` cannot provide collision protection (Model D, `NATIVE_OWNERSHIP_DESIGN.md` §0.1).

**D7b: zygote-only statics are released in each child at start (stage S7).**
- `runner_zygote_vmmap` and `reap_before` move to one 16 KiB-aligned zygote-only section, which the child munmaps in the same place it already munmaps slots (`release_idle_thread_slots`, `runner_trampoline.c:1210-1231`).

**D7c: image trim (stage S8).**
- A linker script for the payload groups:
  - runner-reachable `.text.*`, `.rodata.*` and `.data/.bss.*` input sections (runner, translator, decoder, Capstone, trampoline, `translation_libc`, zygote) into 16 KiB-aligned **retained** output ranges, keeping today's three PT_LOAD segments;
  - everything else (LKL, supervisor, launcher, config, ps5log server-side) into **released** ranges.
- After the payload→zygote fork, the zygote munmaps the released ranges **once**, so every child inherits the trimmed image with no per-spawn work.
- **Proof obligation, a build-time gate, not a review claim.** A new `scripts/check-runner-image-closure.py`:
  - computes the relocation closure over the final link, using the `-Map` file plus `objdump -r` of the inputs;
  - starts from every runner and zygote entry: `mapped_child_entry`, `runner_child_main`, the signal handlers, the dispatcher templates, and every function pointer stored in a retained table;
  - fails the build if any symbol in the closure lies in a released range.
- The relocation closure over-approximates reachability (it follows address-taken functions), so passing it is sufficient.

**D7d: shared read-only decoder tables (stage S9).**
- Capstone's 2.19 MB of rodata is the largest piece a runner really needs.
- In the payload, before the zygote fork (single-threaded, pre-LKL: `zygote_client.c:107-170`), copy the relocated `.rodata.capstone*` range into one `SHM_ANON` object.
- Then replace the private range with `mmap(same VA, PROT_READ, MAP_SHARED|MAP_FIXED, shm)`.
- Fork inherits it as a shared view, so the tables are charged once for the whole tree [INFERENCE: shared-object charge per P1] instead of once per runner.
- The view is **never executable**. Read-only shared views are the guest-projection mechanism, used thousands of times per run (review §2.1). The executable-SHM hazard (`ps5/README.md:1252-1256`) does not apply.

### D7.3 New cost (idle runner)

| Piece | Today | After S1 (§D6) + S7 + S8 + S9 | Kind after |
|---|---:|---:|---|
| Runner text and rodata excluding Capstone, runner data and bss | inside 14.37 MB + 11.29 MB + 0.44 MB | ≈ 0.25 MB text + ≈ 0.5 MB data [INFERENCE] | private |
| Capstone tables | inside the RW entry | 2.19 MB | shared view (S9) |
| Alias arena | 8,388,608 | 0 | — |
| Descriptor table | 1,048,576 | 0 idle (mapped on first DESCRIPTOR) | — |
| Zygote-only statics | 1.16 MB | 0 | — |
| Slots 0 and 1 | 2,752,512 | 2,752,512 (§D9 lowers this) | 2.36 MB shared view + 0.39 MB private |
| Time page | 16,384 | 16,384 | — |
| Unattributed 4.42 MB in the text/stack entry | 4.42 MB | **unchanged until stage S0 attributes it** | ? |
| System-library segments | 2,719,744 | unchanged (needed: libkernel JIT symbols, `runner_trampoline.c:238-255`) | ? [INFERENCE: text likely file-backed, data private] |
| Inherited `PROT_NONE` | 8,388,608 | §D8 | private, object-backed |

So the attributed per-runner overhead goes from **≈ 34 MB to ≈ 6 MB mapped and ≈ 1.2 MB private**. The remaining 15.5 MB is the three items whose identity is not yet known. **The ~1 MB private target is met once §D8 and the 4.42 MB unattributed piece resolve to releasable.** Neither is released before it has been identified (§D8, §7).

The zygote goes from 134.7 MB to 134.7 − 97.5 (S7) − 8.4 (S1) − trimmed ranges (S8) ≈ **under 20 MB** [INFERENCE], and its idle duplicate is gone (§D5).

### D7.4 Correctness

- Translation is unaffected: it reads only retained code and data, as the closure gate proves.
- Pause/revoke is unaffected.
- Fork: the zygote still forks every runner, and the children inherit a smaller image.
- Exec: reimage does not touch image ranges, except remapping the descriptor table, which is unchanged (`runner_trampoline.c:3670-3679`).
- Thread exit: slots are unchanged.

### D7.5 Console risk

- **S7: Class B.** munmap of NOBITS in a single-threaded process, a pattern the supervisor and every runner already run. Slot 0 activation uses the slot ≥ 1 path.
- **S8: Class C** for the *layout*: a payload linker script, and munmap of executable image ranges. The PT_LOAD count and flags stay identical, so elfldr sees the same segment shape [INFERENCE: the loader is not in the repo, ImagePoolScout §2]. The munmap itself is ordinary. S8 is gated on the closure check and on an identical-layout host run (T-D7-3).
- **S9: Class B.** A read-only `MAP_SHARED` replacement of a private range, before fork, in a single-threaded process.

### D7.6 Off-console proof

| Test | Pass |
|---|---|
| T-D7-1 (S7) host Ubuntu boot with the embedded-image runner configuration (`RUNNER_ZYGOTE_EMBEDDED`, `runner_zygote.c:620-643`) | Census: zygote −97.5 MB exactly; idle runner unchanged except −1 MiB descriptor; zero spawn `EEXIST` |
| T-D7-2 (S7) static | No non-fixed `mmap` is reachable in a runner after birth (call-graph check). Slot and descriptor maps require an owned private range and omit `MAP_EXCL` |
| T-D7-3 (S8) closure gate | `check-runner-image-closure.py` passes on every stage ELF (`build-console-stages.sh`). A host build with the same linker script runs T-D1-7 and the existing probes with released ranges unmapped. Any reference into them faults, and the test fails (fault recovery off) |
| T-D7-4 (S9) | Byte-compare the decoder tables before and after the remap. `tests/translation_*_host` and decoder probes (`probes/freebsd_x86_decoder_reuse.c`) pass. Census shows one shared object across all runners |

---

## D8. The inherited 8 MiB `PROT_NONE`

**Current:** 8,388,608 B per process, at fixed VA `0x8_FF80_0000–0x9_0000_0000` in every run, already present in the supervisor and in the single-threaded zygote. It has a VM object (it survives the objectless-guard filter, `worker.c:149-160,9101-9106`). It is not created by repo code, not libthr, not `MAP_GUARD` (ImagePoolScout §4). Its origin is unknown; a PS5 loader or system-library reservation is the likeliest [INFERENCE].

**Design: identify first, release only on a positive identification.**
1. **Diagnostic (stage S11a, Class A).** The supervisor, before preinit, logs the full `kinfo_vmentry` for that entry: `kve_type`, `kve_flags`, `kve_offset`, `kve_protection`, `kve_ref_count`, `kve_shadow_count`, `kve_resident`, `kve_vn_*` (control_page.c census code, owned by CensusAttrib). This runs in the next authorized Ubuntu console run and changes no mapping.
2. **Release (stage S11b, Class C, gated G-ID).** Only if step 1 shows an anonymous, never-resident, unreferenced reservation that no runner, library or loader path touches. The zygote then munmaps it once after the payload→zygote fork, behind an **exact runtime predicate**: same start, length, type and protection. If firmware changes anything, nothing is released.

**New cost:** 0 if released, otherwise unchanged and reported as the largest remaining fixed item.

**Contrast with the rejected M2 brief,** which proposed releasing it without identification (`agent://M2Zygote`: "can't be classified from its size alone").

**Proof:** none is possible off-console, because the mapping is PS5-specific. That is why this item is gated and its release is a separate console step.

---

## D9. Control channel of the projection slot

This is needed for the idle target, although the request did not list it.

**Current.** Every runner has slot 1, the projection LWP, with a full 1,179,648 B control memfd, mapped in both the supervisor and the runner (`control_page.h:35-47`; `projection_service_start`, `worker.c:4108-4162`). 1 MiB of it is the 16 × 64 KiB bulk copy area, which is used by guest-memory copies (`control_page.c:1687-1702,1819-1844`; `runner_trampoline.c:2413-2418`). [INFERENCE: not read in full] The projection LWP serves projection ops from the fixed part's projection ring (`control_page.h:42-43`) and never needs bulk slots.

**Design.**
- The projection channel memfd and its view are `RUNNER_CONTROL_FIXED_BYTES` (131,072 B).
- Bulk-copy entry points reject projection channels with `-EINVAL`, which an assertion test checks.
- The layout of every other channel is unchanged.

**New cost:** −1,048,576 B in the runner view and in the supervisor memfd, per runner.

**Console risk: Class B.** Same calls, smaller length, the same kind of change as any slot length.

**Proof:**
- `tests/control_page_layout_host.c` extended for a fixed-only channel;
- a host Ubuntu boot with a counter showing zero bulk-slot use on projection channels across the boot (stage S0 counter), *before* the change is made.

**Named residual, not designed here.** Guest-thread channels keep 16 × 64 KiB of bulk per LWP: 1.18 MB in the supervisor plus the runner view, per thread. Stage S0 must report bulk-slot high-water per channel. Any redesign (for example a per-process bulk pool) belongs in its own document, because it changes the copy protocol.

---

## 5. Resulting budget

Formulas [INFERENCE: C, the live code per cluster, and the heap metadata per block are not yet measured; stage S0 measures them]:

```
idle runner      mapped ≈ 6.0 MB attributed (+ 15.5 MB unidentified until §D8/§D7 S0)
                 private ≈ 1.2 MB attributed
per thread       mapped ≈ 1.376 MB slot + 64 KiB TS        private ≈ 0.26 MB
per process code mapped ≈ 2·Σclusters(2·C + L₀ [+ C with churn]); layout guards are holes
per process heap mapped ≈ 1.5 MiB + metadata ∝ blocks + caches (code-cache track)
descriptor       1 MiB once the process runs code (unchanged)
```

Worked comparison for 60 live runners plus `P = 2` (hypothetical: average C = 3 MiB in one cluster plus 0.2 MiB in another, 3 threads, 2 MiB of caches):

| Item | Today (review §0) | After S1–S10 |
|---|---:|---:|
| Idle pool + zygote duplicate | 8 × 49.4 + 134.7 MB | 2 × ≈ 6 MB (+ unidentified) |
| Per active runner: baseline | 47.1 MiB | ≈ 6 MB (+ unidentified) |
| Per active runner: code | ≥ 32 MiB × islands × threads (review:123-124) | ≈ 15 MiB, independent of threads |
| Per active runner: heap | ≥ 16 MiB × H | ≈ 3.5 MiB |
| Per active runner: threads | 1.31 MiB × (t − 1) | 1.44 MB × (t − 1) (TS + slot) |
| 60 active runners, mapped | 6.90 GiB for 23 runners (review:36) | ≈ 60 × 28 MB ≈ 1.6 GB |
| 60 active runners, private (P1 model) | most of the above | ≈ 60 × (1.2 + 0.5 + 3.5) MB ≈ 0.3 GB, plus JIT objects if the PS5 charges shared objects (≈ 60 × 7.5 MB) |

Both models stay inside a ~6 GiB tree together with the 1 GiB guest RAM. The "couple hundred MB" goal for private native overhead is met under the P1 model **if** JIT objects are charged as shared objects (not determined by P1, `INTEGRATION_16K.md:1520`) and the §D8/unattributed items resolve. Otherwise the remaining levers are named: R₀, the §D2.2 garbage threshold, and the code-cache track's cache bounds. Stage S0 replaces every [INFERENCE] number in this table before stage S6 is sized.

---

## 6. Contrast with the banned work, so that nothing is revived

`REPO_RULES.md:406-414` bans five commits, the exit-protocol rework, and the M1–M4 redesign once specified in `PLAN_60S.md`. The user later required a real redesign of the same policy areas (`REPO_RULES.md:423-424`) and said the concepts were never the issue (`history://Main:113,135`). The goals therefore overlap by necessity. The mechanisms, ordering and proofs do not:

| Banned item (verified with `git show`, or from the agent briefs for M1–M4) | What it did | This design | Material difference |
|---|---|---|---|
| `94f05761` | `PROCESS_WORKER_POOL_CAPACITY` 8 → 4, nothing else | §D5: a demand controller (floor 2, ceiling 8), FIFO, no kills, and the zygote's duplicate image removed | Policy driven by a measured signal (empty claims), replay-tested (T-D5-1). A static 4 kept LIFO and its never-claimed runners |
| `8bb54adf` | Heap region 16 → 8 MiB, cap 64 → 32 MiB | §D3: one Linux window, contiguous native commits, large objects munmapped on free | No region abandonment exists to tune. Native memory is decoupled from Linux reservations. No region-size constant remains |
| `1b333e1c` | Heap region size from cumulative reservation (8 → 8 → 16 → 32 MiB) | §D3 | Same as above. Growth is by contiguous commit, not by new regions |
| `37f787ed` | **Per-thread** island 0 reduced to a 16 MiB reservation (8 MiB object + alias), table prefix 4 MiB, hot/cold 6/2 MiB; heap headroom 8 → 4 MiB | §D1 makes islands **per process**. §D2 adds reclaim by garbage ratio and a geometric ladder per reach cluster with a 256 KiB table prefix | Ownership changes first (S4, at today's sizes). Sizes change only after reclaim (S5) and the JIT small-object gate (G-JIT). Each is a separate console step. 37f787ed changed geometry alone, unmeasured, batched with four other changes |
| `a6999afe` | Alias arena 8 MiB → a 16 KiB guard, keeping the wire fields | §D6: delete the arena and every consumer, with an ABI version bump | Removal gated on S0 proving the range unused, run alone |
| Exit-protocol rework (`7381a1e6`, `096bdf99`, `424a0d00`, `557ab6a1`) | Changed runner exit, reaps, waits and timeouts | Untouched. §D1.8 *removes* island munmaps from slot retire. §D5 never kills | No exit, reap or wait path is edited |
| Rejected M1 (from the M1Slots brief) | Remove slot `.bss`; map slots at thread creation and **unmap at thread exit**; delete the alias arena; size the descriptor table on demand | §D7a: the zygote releases the arrays once. Slots activate with fixed maps inside the owned private range and are **never** unmapped at thread exit. The descriptor stays 1 MiB, mapped on first op | No thread-exit unmap (exit path untouched). No per-thread map/unmap churn. The descriptor ABI is unchanged |
| Rejected M2 (M2Zygote brief) | Per idle fork, in the child, release payload ranges; release the 8 MiB `PROT_NONE` and the 2.59 MiB `other` | §D7c: release **once in the zygote**, behind a link-time closure gate. §D8: identify before release, with an exact runtime predicate. System-library segments are kept | No per-spawn munmaps. Proof is mechanical. Unknown mappings are never released blind |
| Rejected M3 (M34Translator brief) | One per-process code store grown in ~256 KiB steps by **extending the adjacent reservation** with `MAP_FIXED\|MAP_EXCL` plus matching JIT-object growth | §D1/§D2: independent, whole islands. Each is one reservation plus one JIT object, never extended. Geometric sizes ≥ 496 KiB of object. ≤ ~12 objects per process | No adjacency or in-place extension. JIT object count stays bounded and low (the opposite of 256 KiB steps). The JIT call path is byte-for-byte today's `runner_trampoline_local_code_map` |
| Rejected M4 (M34Translator brief) | 256 KiB heap regions through the existing per-region Linux reservation, with tail-list reuse; caches sized to the working set | §D3: one Linux reservation, native commits and extents inside it. Cache sizing is left to the cache track | One Linux round trip per process instead of one per 256 KiB. No region list |
| Process: the banned wave | Five memory commits and the exit rework landed between two console runs (`history://Main:1181`; reflog order `94f05761 … 1b333e1c`), so no change was ever isolated | §7: one stage per console run, each stage revertable alone, and each stage's off-console proof done before its run | Any console regression is attributable to exactly one stage |

---

## 7. Console-risk method

Why the banned constant-shrinking builds crashed is unknown and must not be investigated (`REPO_RULES.md:412`). The design therefore makes every step attributable and reversible:

1. **Stage classes.**
   - **A**: removes or reduces existing native patterns.
   - **B**: reuses console-proven calls at new sizes or counts.
   - **C**: introduces a call, size range or layout never run on the console.
2. **One stage per console run.** The census and attribution are on. Nothing else changes between the last good run and the new one.
3. **Abort criteria for a stage's console run.** Any of these sends the stage back to off-console work, reverted by its own commit series:
   - any runner killed by a native signal;
   - any native `ENOMEM` or `EEXIST`;
   - census or private ranges above the previous stage's;
   - console unreachable.
4. **Gates.**
   - **G-JIT (S6): console-qualified for the tested sizes and counts.** The bounded plain-payload probe (`INTEGRATION_16K.md`, G-JIT retry) created/aliased/mapped RW then RX, executed `ret 42`, unmapped and closed each JIT object at 496 KiB, 1, 2, 4, 8 and 16 MiB. It also completed 160 sequential 16 MiB objects (2.5 GiB cumulative) in one process and 102 simultaneously live 16 MiB objects across three children (1.59375 GiB backing, 3.1875 GiB RX+RW mapped views), without JIT error or observed child death. This qualifies the specified native API sizes/counts, **not** arbitrary larger counts, adjacent 16 KiB coalescing, 4,096 objects or production island geometry; S6 still depends on S0/S4/S5, off-console proof and its own one-stage console run.
   - **G-ID (S11b):** the §D8 diagnostic shows a releasable mapping.
   - **G-S0:** stages S1, S6, S8 and S10 need the S0 numbers they cite.
5. **Native allocation failure stays visible to Linux.** Island, heap, table and TS allocation failures return the existing `-GUEST_ENOMEM` resolve result. They are routed into the stage-2 governor (review §5 stage 2; GovernorAudit), so they reach Linux as an ordinary error instead of a runner death. This design adds no failure path that bypasses it.

---

## 8. Staged implementation plan

The order follows dependencies and puts risk last. "Reversible" means the stage is one commit series that reverts alone. Owners are roles; current agents who hold some of these files are named. Cross-file changes go to that owner as exact hunks.

| Stage | Content | Depends on | Files (owner) | Class | Off-console proof | Console |
|---|---|---|---|---|---|---|
| **S0** Measure | Per-entry attribution (review §5 stage 0), plus translator counters: per-cluster live, retired and JIT bytes; flush count; heap committed vs live by class; translator-stack high-water; bulk-slot use per channel kind; island count per process | — | `control_page.c` census, `memory_attribution.h`, `scripts/vm-native-memory-census.py` (**CensusAttrib**); `translation_worker.c`, `runner_translator.c` counters (translator owner) | A | `tests/memory_attribution_host.c`; host Ubuntu boot: attributed = census per process | with the next authorized run |
| **S1** Alias arena removal (§D6) | Delete the arena and consumers; ABI version bump; descriptor first-touch invariant test | S0 (arena proven unused) | `runner_trampoline.c`, `control_page.h`, `control_page.c` (non-census), `worker.c` guard filter (**GovernorAudit** holds `worker.c`: send hunks), `memory_attribution.h` (**CensusAttrib**), fixtures/tests | A | T-D6 (§D6 proof list) | one run |
| **S2** Pool controller (§D5) | Refill target P, FIFO, no zygote idle child | — | `src/lkl/worker_process.c` (**GovernorAudit**), `runner_zygote.c`, `zygote_client.c` (**GovernorAudit**) | A | T-D5-1..3 | one run |
| **S3** Heap window (§D3) | Window, small arena, large extents, exact large sizes; README rewrite; remove `runner_heap_policy.h` and its test, replaced by T-D3-1 | — | `runner_translator.c`, `runner_heap_policy.h` (deleted), `translation_worker.c` consumers, `x86_decoder.c` (Capstone via `rt_runtime`), `ps5/README.md:1153-1165`, `tests/runner_heap_policy_host.c` → new allocator test | B | T-D3-1..4 | one run |
| **S4** Shared island set (§D1) + fork copy removal (§D4) | CS/TS split; R1–R5; lock-free invalidation ring; per-process translator stack; slot retire keeps TS and leaves islands alone; islands process-owned in the supervisor; delete the clone path | S3 | `translation_worker.c`, `translation_worker.h`, `runner_translator.c`, `translation.h` (range budget, slot assert), `translation_dispatch.S` (only if T-D1-3 finds the load order wrong), `runner_trampoline.c` (projection invalidate, clone deletion, retire), `worker.c` ownership/heir and `control_page.c` fork (**GovernorAudit** for `worker.c`), probes | A (native) | T-D1-1..7, T-D4 | one run |
| **S5** Reclaim policy (§D2.2–2.3) | Garbage-ratio trigger; `MAINTAIN` event; maintenance barrier | S4 | `translation_worker.c`, `runner_translator.c`, `runner_trampoline.c`, `control_page.h` (event kind), `worker.c` (stop + grant: **GovernorAudit**) | B | T-D2-1, T-D2-2 | one run |
| **S6** Island and table sizing (§D2.4) | Geometric R per cluster; 256 KiB table prefix; unused relocated-table spans remain native holes; per-island geometry in `transfer` and `private_range` | S4, S5, **G-JIT**, S0 numbers | `translation_worker.c`, `runner_translator.c` (claim-only CODE and mapped-view teardown) | **C** | T-D2-3, T-D2-4 | one run, only after G-JIT |
| **S7** Zygote releases NOBITS arrays; zygote-only statics released in the child (§D7a–b) | — | S1 | `runner_zygote.c`, `zygote_client.c` (**GovernorAudit**), `runner_trampoline.c` (slot 0 and descriptor activation) | B | T-D7-1, T-D7-2 | one run |
| **S8** Image trim (§D7c) | Linker grouping; closure gate; zygote releases unreachable ranges | S7, S0 | `ps5/build-console-stages.sh`, new `ps5/payload.ld`, new `scripts/check-runner-image-closure.py`, `runner_zygote.c` | **C** (layout) | T-D7-3 | one run |
| **S9** Shared decoder tables (§D7d) | Capstone rodata into a shared read-only view before the zygote fork | S8 | `ps5/build-console-stages.sh` (section placement), `zygote_client.c` preinit (**GovernorAudit**) | B | T-D7-4 | one run |
| **S10** Projection channel fixed-only (§D9) | Fixed-only projection channel; bulk APIs reject it | S0 (zero bulk use proven) | `control_page.c` (channel creation, non-census), `control_page.h`, `worker.c` `projection_service_start` (**GovernorAudit**), `runner_trampoline.c` | B | §D9 proof | one run |
| **S11a / S11b** 8 MiB `PROT_NONE` | Diagnostic / gated release | S0 / **G-ID** | census (**CensusAttrib**) / `runner_zygote.c` | A / C | — / none possible | with the next run / one run |

**Parallelism.** S1, S2, S3, S7 and S10 touch disjoint code and can be implemented in parallel. They are still console-tested one at a time. S4 → S5 → S6 and S7 → S8 → S9 are chains.

The original S0–S11 footprint stages used existing CODE/METADATA reservations (LKL 0175, 0229). The later Model D ownership cutover additionally requires LKL patch 0250 to defer whole-translator CODE-grant releases outside the Linux mmap lock (`NATIVE_OWNERSHIP_DESIGN.md` §3.6); it is not a new footprint-stage reservation primitive.

**Every stage's documentation** (`ps5/README.md` runner sections, `INTEGRATION_16K.md` census notes) is updated in that stage's own commit.

### 8.1 S0 translator counters as emitted (worker.c, 2026-10-27)

GovernorAudit implemented the S0 counter consumer. The runner fills `page->translation` in `runner_translator_publish_counts` (`runner_translator.c:1261-1319`), which runs at thread exit, `RUNNER_REQUEST_EXIT`, `RUNNER_REQUEST_THREAD_EXIT` and before REIMAGE (`runner_trampoline.c:458,3606,3748,3765`). The supervisor prints two JSON trace records from `trace_runner_translation_footprint` (`worker.c:2645-2683`), compiled only with `RUNNER_LOCAL_TRANSLATION`:

- **image phase:** from `trace_translation_image` with phase `"exit"` or `"reimage"` (`worker.c:4874,9123,13823`). It is printed once per worker, only when the worker translated something, and only in `PS5_HOTPATH && RUNNER_LOCAL_TRANSLATION` builds (`:2686-2704`).
- **terminal phase:** after `terminal_runner_translation`, using the terminal trace's phase (`:2889-2927`).

**`translation_footprint`**, one record per call:

| Key | Meaning | Source |
|---|---|---|
| `phase`, `native_worker`, `linux_pid` | phase string, native runner pid, Linux pid | `worker.c:2654-2655` |
| `heap_bytes` | heap bytes committed natively | `rt_heap.committed_bytes` (`runner_translator.c:1285`) |
| `heap_live_bytes`, `heap_small_live_bytes`, `heap_large_live_bytes` | live heap bytes: total, small classes, large extents | `:1286-1288` |
| `heap_class_live[10]` | live bytes per small class, 32 B … 16 KiB including the 16 B header (index *i* = 32·2^*i* B) | `runner_heap_window.h:14,44`; `runner_translator.c:1289-1290` |
| `island_count` | islands of the publishing slot's worker | `translation_worker.c:7365` |
| `island_jit_bytes` | JIT object bytes of those islands plus the dispatch-table objects | `:7383-7389` |
| `island_live_bytes`, `island_retired_bytes` | code bytes of valid / invalid blocks | `:7390-7402` |
| `translator_stack_high_water` | high-water of the slot's translator stack, from the `0xa5` fill | `runner_translator.c:1001,1293-1302` |
| `service_stack_high_water`, `signal_stack_high_water` | 64-bit-canary used-byte maxima over native service/signal stack interiors, aggregated across the process at normal LWP retirement/exit; filled again on slot reuse, with fork-child maxima reset. These are separate from the translator stack above; inherited stack content can conservatively overcount | `runner_trampoline.c:runner_stack_watermarks_publish`, `worker.c:trace_runner_translation_footprint` |
| `cluster_count`, `clusters_published` | reach clusters found / records printed (at most 32) | `worker.c:2650-2651` |

**`translation_cluster`**, one record per published cluster, with keys `phase`, `native_worker`, `linux_pid`, `index`, `guest_anchor`, `live_bytes`, `retired_bytes` and `jit_bytes` (`worker.c:2672-2682`).

- A cluster's `guest_anchor` is the guest anchor of the first island in it. Each later island joins the first cluster whose anchor lies within `ISLAND_REACH`, otherwise it starts a new cluster. S6 permits at most 32 islands and 32 reported clusters; the control-page ledger and supervisor trace publish every such cluster.
- The dispatch-table JIT bytes are added to cluster 0 (`:7386-7389`).
- This is the *C* of §D2.5 (`live_bytes`), the churn input of §D2.2 (`retired_bytes`) and the JIT cost (`jit_bytes`).

Native service and signal stack interiors remain 64 KiB each; their 16 KiB
guards already remain native holes after Model D. The off-console
`tests/runner_stack_watermark_host.py` exercises canary scanning, guard holes,
slot refill and per-process maxima. Their actual Ubuntu high-water cannot be
measured off console; in a **separate** reversible commit after the authorized
Ubuntu run, size each writable interior to twice the measured process maximum
rounded to 16 KiB, with a 16 KiB floor. Do not shrink either on conjecture.

**How to read these before S4.**
- Until S4 lands, the island and cluster figures describe **one slot's worker**, not the process: per-process island counts are the sum over a runner's slots.
- The heap figures are process-wide already (one `rt_heap`).
- `heap_bytes` and the class figures are a single snapshot under `rt_heap.lock`. The island figures come from the same call but not under that lock.

**Design-listed S0 counters not in these records:**
- The flush count is already emitted separately as `code_flushes` in `guest_worker_translation_image` (`worker.c:2741,2760`).
- Bulk-slot use per channel kind, which §D9/S10 needs, is not emitted yet.
- A per-process island count waits for S4, or is derived by summing slots as above.

---

## 9. Gate evidence and remaining prerequisites

1. **G-JIT is qualified within the bounded tested range** (§7, `artifacts/ps5/20261028T043716Z-jit-g1-ack/`). All six planned sizes executed successfully; 2.5 GiB cumulative create/close and 1.59375 GiB concurrently live backing across three children reached their caps without error. This is **not** proof of an unlimited lifetime or aggregate limit, native alias charge, adjacent 16 KiB coalescing, or 4,096 objects. S6 still requires S0 measurements, S4/S5 and its off-console tests before the separately gated production run.
2. **S8 changes the payload link layout.** It is a Class C step with a mechanical closure proof, but the loader is outside the repo [INFERENCE: PT_LOAD shape preserved].
3. **The unattributed 4.42 MB and the system-library segments** (§D7.3) need S0 attribution before anything is designed for them. They are not counted as savings anywhere above.
4. **Charging of JIT objects** (one object, two views) is still unknown after P1 (`INTEGRATION_16K.md:1520`). §5 states both outcomes.
