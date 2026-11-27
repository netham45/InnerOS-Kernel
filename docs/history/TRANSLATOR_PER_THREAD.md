# Per-thread translators without a process-wide lock (design)

Status: historical per-thread translator design, not a description of the
current JIT permission path. The runner-local translator still has `rt_code.lock`;
the JIT_VALIDATE, SDK kernel-protect, and map-gate runtime paths described
below were removed in favor of runner-native `mmap` and `mprotect`.

## 1. What exists today (verified in the source)

One `struct freebsd_translation_worker` per runner *process*, shared by all guest threads (LWPs) of it.
`rt_code.lock` (runner_translator.c) serialises everything that touches it:

| state in the worker | readers | writers (under rt_code.lock) |
|---------------------|---------|-------------------------------|
| dispatch table (32-byte entries `guest_pc, execution_pc, generation, valid`) + shadow `entries[]`, `entry_blocks[]`, `incoming[]` | **native dispatcher code of every LWP, lock-free**: probe stops at the first `valid==0` slot, skips entries whose `generation != ctx->generation`; table pointer, mask and generation are read from the per-LWP context | `publish_table_batch`, flush, invalidation |
| `blocks[]` (cached_block: guest range, execution, exits[], instruction maps, valid/retire) | resolve, stop recovery (`recovery_block_at`) | install, invalidation, flush |
| per-island bump cursors, JIT chunk map state, link-slot cursor, recovery arrays (append-only, sorted by native address) | recovery, install | install, `ensure_island_code_mapped` |
| source-page index (guest page -> live blocks) + snapshots | resolve, invalidation | install, invalidation |
| incoming-link lists (token = source*MAX_EXITS+exit) | link refresh, invalidation | publish, link refresh |
| link slots (8-byte, one per direct exit; the exit stub always jumps through it) | **native code, lock-free** | one atomic 8-byte release store (already lock-free for local code) |
| publication buffer, metadata arenas, decoder scratch | translator only | translator |
| `maintenance_active`, flush, table growth | all | MAINTAIN holder |

Historical hazards behind the original design proposal:

1. The lock was held across a supervisor round trip (JIT_VALIDATE; M92 deferred the chunk map).
2. The **guest-map lock** is held across the JIT_VALIDATE rendezvous (it must exclude the runner's own
   mmap/munmap/mprotect while the supervisor `kernel_mprotect`s the runner) -> the MAINTAIN holder's flush
   blocks on it while the supervisor withholds the validator's reply (M97/M98; M100 defers via the fault window).
3. `rt_spin_lock` (non pausable) in `rt_finish_maintenance` and `rt_resolve_wrapped(granted)`.
4. Stop recovery (`runner_translator_stop`) takes the lock for every trap class except PAUSE.

The translator is single-threaded per process by construction; two LWPs missing on the same PC are serialised and
the second finds the block (hit). That, and memory safety, is all the lock buys.

## 2. Goals / non-goals

* No lock is held across a supervisor round trip, a wait on another thread, or a pausable park. Anything that
  remains is a leaf spin lock held for tens of instructions, never nested.
* Each LWP translates with private decoder/emitter scratch, a private code-chunk bump region, private pending batch.
* One block is translated once per generation (claim per guest PC); the loser waits event-driven on the claim or
  translates its own copy and loses the publication race.
* Publication and link patching are atomic and lock-free.
* Flush/invalidation use epochs, not a stop-the-world under a lock.
* Non-goals: emitted code, dispatcher template, table entry ABI, supervisor protocol (the MAINTAIN barrier stays
  available for supervisor-driven native map ops).

## 3. Data structures (translation_cache.[ch], then the worker)

```
struct tc_table   { entries[] (ABI entries), claims[] (parallel, 64-bit), mask, generation, wake[256] }
struct tc_domain  { epoch, threads[64], retired list }            /* QSBR */
struct tc_thread  { quiescent epoch | OFFLINE, pause ctx }
tthread (runner)  { decoder/emitter scratch, hot/cold private chunk, pending batch, publication buffer }
```
`cached_block` is immutable after publication except `valid` (atomic) and link bookkeeping.

## 4. Claim protocol (one translator per guest PC)

`claims[s]` = 0 free | `pc<<1` claimed | `pc<<1|1` published. The ABI entries are untouched: a claimed slot
still has `valid==0`, so native probes treat it as empty (miss -> service loop), exactly as for a free slot.
Insertion-only open addressing (a valid slot never becomes free except by generation change), so a claim only ever
takes a slot that was free for every native probe chain through it.

```
acquire(pc): s = hash(pc)
  loop over probe chain:
    if entry[s].valid && entry[s].guest_pc == pc            -> HIT  (lock-free, what the dispatcher does)
    c = claims[s]
    c == 0              : CAS(claims[s], 0, pc<<1) ok -> CLAIMED(s)  (reload on failure)
    c>>1 == pc          : someone else is translating pc:
                            WAIT: sleep on wake[h(s)] (bounded slices, pausable: pause_pending -> RETRY)
                            COPY: translate privately; publish_copy() loses if a HIT appears first
    else                : next slot
publish(s): entry.execution_pc, generation, guest_pc stored; release-store valid=1; claims[s]=pc<<1|1; wake
abort(s):   claims[s]=0; wake (waiters re-race; the translation failed or the thread was flushed)
```
Default WAIT for the demand block, COPY for translate-ahead (a speculative block never waits). Waiters are
pausable so a barrier can always stop them; a claim is never held across anything but translate+publish.

## 5. Publication (no global lock)

A thread translates a demand block plus translate-ahead blocks into its private chunk and private batch. The final
code address is known at emit time because the chunk is private (position-dependent emit works). A chunk is carved
from the island cursor with one CAS (`tc_chunk_alloc`; hot grows up, cold down as today). Steps:

1. Chunk is prepared before use (map RW alias + native RX view, then native mprotect): never between emit and publish.
2. Emit into the chunk; release fence.
3. Block record: `idx = fetch_add(next_block)`, fill, release-publish the segment slot.
4. Recovery directory: per chunk (a private chunk is in address order for free); directory append-only with release counts;
   `recovery_block_at` = binary search directory, then chunk. No lock.
5. Source-page registration: per-bucket lock-free push.
6. `tc_publish` (section 4).
7. Direct links: fresh exit -> if target published, release-store the link slot; incoming exits waiting for this PC are
   patched from the reverse list (lock-free push/read) with a CAS `fallback -> target`; idempotent.

Invariants: I1 published entry's bytes complete and validated; I2 key visible before valid; I3 a block record is
reachable only after its fields are complete; I4 nothing published refers to an unvalidated chunk.

## 6. Invalidation and flush: epochs

* **Guest range invalidation** (supervisor-queued ops): the receiving thread clears `valid`... (entries become
  tombstones by generation mismatch), marks `block->valid=false`, resets matching link slots to fallback, bumps the
  source-page generation. Idempotent; a per-op applied word prevents double work.
* **Flush (cache full) / table growth**: build generation g+1 (fresh table, claims, block store, chunk directory), publish with a
  release store of `cur`. LWPs adopt lazily at their next service entry: drop private pending batch and chunk, update
  `ctx->table/mask/generation` (already per-LWP context fields), reset IBTC/RAS, re-resolve. The dispatcher already filters by
  `ctx->generation`.
* **Reclamation of g**: QSBR (`tc_domain`). A thread is quiescent when it enters service, hits the epoch poll (the existing
  pause poll sites; one extra word, zero fast-path cost) or is OFFLINE (parked in a supervisor round trip, not executing code).
  `tc_retire` never waits; whichever thread later sees all online threads past the retire epoch frees g (runner-local
  munmap of its own views). The Linux CODE-claim release is a supervisor round trip done by that thread outside every
  lock via the existing deferred-release list. No stop-the-world, no waiting, hence no cycle.

## 7. Native JIT permissions (supersedes the historical map gate)

The original JIT_VALIDATE protocol used a supervisor `kernel_mprotect` call
and two map gates to exclude concurrent native map operations. It induced
cycles through the supervisor owner, guest-map lock, and projection barrier.
Those gates and validation islands are no longer used in the runner.

The zygote grants the JIT EXEC predicate through bit 61 of the second
`cr_sceCaps` word before forking runners. A runner then requests RX on its
own JIT descriptor with native `mmap` and confirms executable maximum with
native `mprotect(PROT_READ | PROT_EXEC)` before publishing code. If either
syscall fails, the view is not published. The guest-map lock remains pausable
for contended translator mapping. The supervisor performs no JIT VM-map
protection write and no JIT validation reply. See `ps5/README.md` for
firmware-qualification status; this design document is not a console result.


## 8. Stop recovery

`runner_translator_stop` for SYSCALL/FXSTATE/DISCOVERY recovery needs only `recovery_block_at(pc)` and the block's maps:
lock-free reads (chunk directory + immutable records). A stopped LWP is not quiescent until it resumes, so a retired
generation stays readable while anyone can still stop inside it.

## 9. Staging (each stage shippable, `RUNNER_TRANSLATOR_PERTHREAD` default 0 until proven)

| stage | content | removes |
|-------|---------|---------|
| S0 | this document, inventory | - |
| S1 | `translation_cache.[ch]` claims/QSBR/chunk-allocator harness | protocol risk |
| S2 | map gate: removed (code and harness) with the native RX cutover | guest-map cycle |
| S3 | private chunks + native map/protect before use | publish before RX |
| S4 | block store, recovery directory, source-page index, incoming lists lock-free; stop recovery lock-free | rt_code.lock on stop path |
| S5 | per-LWP translate with claims, lock-free publication | rt_code.lock on resolve path |
| S6 | generations/epochs replace MAINTAIN flush and table growth | stop-the-world flush |

`rt_code.lock` is deleted at S5/S6; until then it is a leaf lock for the not-yet-converted parts only.

## 10. Proof plan

The host `translation_cache` harness covers claims, QSBR and the chunk allocator
only. Native JIT authorization requires a PS5 run: host models
can establish syscall arguments, failure propagation and ordering, but not
the 10.60 kernel's executable-maximum predicate.
