# Code-cache manager: parallel reads plan

Status: plan only. Reviewed against branch `ps5-launch` at `eccc12c`, plus the uncommitted telemetry/profile-ledger edits in the working tree. Line numbers below are from that working tree.

Governing rules:
- `REPO_RULES.md` → "Cache manager concurrency": reads are parallel, served by multiple reader threads, with no global lock on the read path; writes and publication go through one serial writer; only the manager maps the store.
- User, 2026-10-23: "The only things that are off-limits to read are things already being written in which case just wait for write to complete".
- User's dispatch design (verbatim, supersedes the earlier static-pool design): "I think you need a dispatcher thread to own the transport layer and choose which worker also having a static pool is dumb just make it spawn up a thread to do the read and return". Section 3 makes this the dispatch model: one dispatcher thread owns the CACHE transport, spawns a thread per read, and routes writes to the single serial writer.

Evidence baseline:
- **BusyBox, before W0:** 3.600–3.656 guest s (`SPEED_HISTORY.md` item 1).
- **BusyBox, fresh-store warm:** 35.43 guest s (`SPEED_HISTORY.md` row "fresh-store later pair"; `artifacts/ps5/20261024T032634Z-wp14/FINAL.md`). The run had 22,342 hits and 0 misses. All 22,342 hits were journal disk leases, covering 4,905 distinct bundles, with bundle_hits = 0.
- **Cost per request:** 67,026 CACHE requests is 3.00 per hit, at about 474 µs each (`agent://CachePerfReview`).

---

## 1. Review: every serialization point between a CACHE request and its reply

Today a warm hit takes three CACHE exchanges: IDENTIFY, LOOKUP and BATCH_LOAD (`translation_worker.c:1228/1259/1278`). Each exchange makes the following trip:

```
runner cache_exchange_body → publish_event: CAS RUNNING→PARKED, umtx wake (runner_trampoline.c:4203,4009)
 → per-process driver thread wakes from guest_worker_event_await (worker_process.c:3418)
 → guest_process_events_post → the single event owner loop (worker_process.c:3426, 5838)
 → guest_worker_wait → control_wait_event → freebsd_control_wait_event CAS PARKED→SUPERVISOR_BUSY (control_page.c:1026)
 → worker_cache_event: refresh, projection check, cache->lock, identity capture, cc_manager_endpoint + cc_manager_submit (worker.c:6641-6764)
 → owner returns -ETIMEDOUT → doorbell_arm (worker_process.c:5859)
 → the one manager service thread pops the job and runs process() with m->lock held (code_cache_manager.c:1166-1199)
 → ops.complete (global route lock, cache->lock, kick) + ops.kick (second kick) (worker.c:5810-5836, 6337-6361)
 → driver wakes again → posts the event owner again
 → control_wait_event → worker_cache_deliver → freebsd_control_cache_reply, which waits for the runner to reach RUNNING (worker.c:7634, 6407; control_page.c:2932, 1346-1360)
```

Every exchange crosses at least six threads, and five of those hand-offs touch global state.

The table lists each serialization point. "Required?" means required by correctness. The user's rule is that the only legitimate reason a read waits is an in-progress write to the same entry.

| # | Serialization point | Where | What it serializes | Required? |
|---|---|---|---|---|
| T1 | Runner transport: one CACHE event per control page; the runner parks until CACHE_REPLY | `runner_trampoline.c:4203-4228`; reply validation `:3701-3730` | One runner LWP's own exchange | **Required, per runner only.** The runner is synchronous by design, and the user keeps the shm + doorbell + `umtx_wake` transport. It never serializes *different* runners. |
| T2 | `publish_requests(resume=true)` blocks the replying thread until the runner is RUNNING | `control_page.c:1346-1360` | The replying thread for one wake latency | **Per channel only.** Harmless on a reader dedicated to that request. It is harmful today because the *single* owner pays it for every runner in turn. |
| E1 | Single event owner: every CACHE event, from every process, is claimed, submitted and later delivered by one thread | `worker_process.c:5838`; `worker.c:7822`, `6641`, `7634` | All CACHE traffic in the system, interleaved with all other guest events | **Incidental.** CACHE needs no Linux semantic work except identity capture (I1) and the projection barrier check (per-VM; see E3). Both can be done without the owner. |
| E2 | Doorbell chain: driver → owner → manager → completion → kick ×2 → driver → owner | `worker_process.c:3405-3427`; `worker.c:5817,5833,6361` | Each request crosses about six threads. The completion kicks the runner word twice: in `guest_worker_cache_complete` and again in `ops.kick` | **Incidental.** Only the runner → supervisor wake and the supervisor → runner wake are inherent. |
| E3 | `projection_scratch_lock` (per VM) and `resume_lock` (per worker) | `worker.c:6697-6712`, `6427-6432` | A CACHE reply against a concurrent projection of the same VM | **Required, but per VM / per worker.** It must not be widened. |
| E4 | `worker_cache_routes_lock`: global mutex plus a linear scan of all routes on every `worker_cache_pin` | `worker.c:5519-5541`. Pinned by `source_bind`, `complete` and `kick`, so ≥3 pins per request | All CACHE completions and identity binds | **Incidental.** Lifetime pinning can be a per-worker atomic count, with the worker pointer carried by the dispatch. |
| M1 | Manager job queue plus **one** service thread. `cc_manager_create` rejects `reader_threads > 1` (`code_cache_manager.c:1257`); `worker.c:6090` passes 0. Submit and endpoint scan the whole queue linearly (`:1320`, `:1346`) | `code_cache_manager.c:1166-1202`, `1309-1363` | All requests | **Incidental.** (CachePerfReview's "service_threads 3" does not match this tree: there is exactly one service thread, plus the flush and compaction threads.) |
| M2 | `m->lock` held across all of `process()` | `code_cache_manager.c:1167-1199` | The whole manager. This covers: identify (worker.c callbacks under the route lock and route->lock); `select_candidate` (store leases, journal `pread`, SHA-256); `observe` (profile re-encode); `mark_recall` allocation; telemetry; `publish` (which can call `journal_flush_locked` inline: 3 fsyncs + rename, `code_cache_store.c:533-536`); stats; reply allocation. `cc_manager_endpoint`/`submit`/`cancel` take the same lock, so the event owner blocks behind any request in service | **Incidental for reads.** The only shared mutable state a read needs is the published index, and that can be read lock-free. Endpoint state is per runner. |
| M3 | Reads mutate shared state. `touch()` reorders the LRU list on every RAM hit (`:240-249`, `1046`). `observe()` re-encodes the whole module profile, 88 + N×56 bytes with N ≈ 4,905, on every hit (`:489-513`; `code_cache_profile.c`). `mark_recall`, `module_for`, `explain_miss` insert into shared lists. `room()` can **evict** rows from inside a read (`lookup_journal` `:605`, `select_candidate` `:391`, `persisted_group` `:888,928`) | `code_cache_manager.c` | Turns each read into a write | **Incidental.** Replacement metadata, profile learning and telemetry are hints, not read results. Prior art (Caffeine, memcached) records reads lossily and lets the single maintainer apply them. |
| S1 | `journal_lock` covers index queries, frame `pread`, payload `pread` + SHA, append, **and** `journal_flush_locked` (fsync data → write/fsync commit temp → rename → fsync directory) | `code_cache_store.c:513-621`, `164-189` | Every journal read against every append, and against a 100 ms-cadence 3-fsync flush (`code_cache_manager.c:1221-1252`) | **Incidental for reads.** `pread` is thread-safe. Readers need only a published-prefix guarantee: frame fully written before its index entry becomes visible. The index's `realloc`/rehash in `journal_reserve` (`:98-121`) is the only reason readers need exclusion today. |
| S2 | Store `s->lock`: a global mutex plus `malloc` for every lease on every `cc_store_lookup`/`candidate`/`release` | `code_cache_store.c:630-686` | All cdb reads | **Incidental.** Generations are immutable mmaps; only the `current` pointer swap and reclamation need ordering. |
| I1 | Identity capture. On each IDENTIFY, the event owner, holding `cache->lock`, walks the mutable VM registry (`worker.c:5596-5704`). For LKL external sources it calls `ext_cache_identity` (`worker_process.c:999-1121`), which makes two `lkl_ext_user_cache_identity` calls and two `lkl_external_file_release` calls, each an LKL CPU entry, plus `bind_process` if needed | `worker.c:5548-5591`, `6744` | All IDENTIFYs on the owner, and on the LKL CPU, which also serves Linux syscalls | **Required only on first sight of a VMA/file version.** The repeats are incidental: 22,342 attempts for 2 distinct sources in BusyBox warm, 90,515 for 38 in Ubuntu warm (CachePerfReview). The registry must be read consistently, which is why CONTRACTS.txt:212 forbids a manager thread reading it. An immutable snapshot published by the owner satisfies both requirements. |
| H1 | Hashing with byte-at-a-time SHA-256 (`vendor/code_cache_hash/sha256.c`). The 8 KiB window is hashed 3× (client, manager wire check at `:985/1010`, `cc_identity_key`). The bundle is hashed about 4× (journal read in IDENTIFY, journal read in LOOKUP, BATCH_LOAD whole bundle on every chunk at `:1092`, client) | as cited | CPU time inside M2 | **Partly required.** One digest check per trust boundary is required by contract: wire digest, journal frame digest. The repeats are incidental: the IDENTIFY re-read, per-chunk whole-bundle hashing, and re-hashing a bundle already verified on promotion. The slow implementation is incidental too. |
| A1 | About 13 allocations per block (296,251 / 22,342): job, fallback, reply, journal copy (×2), binding, profile re-encode, store lease `malloc`, recall node | `worker.c:5480-5513`; manager | Serialized only because they run under M2 | **Incidental.** The allocator is thread-safe. Most of these disappear once each read thread owns its buffers, replies are built in place and there is no per-hit profile re-encode. |
| L1 | LKL CPU lock for any LKL entry | I1 | Identity capture against Linux syscalls | **Required for LKL work.** Fix by minimizing it: memoize per VMA (Section 5). |

**What correctness actually requires.** These are the only non-negotiable serializations:
- one exchange per runner at a time (T1);
- the per-VM projection barrier and per-worker resume ownership at reply time (E3);
- LKL-bound computation of an external file's identity when it is first seen, or when its version changes (L1);
- waiting for an in-progress write of the *same* key (Section 2.3).

Everything else in the table is incidental.

---

## 2. Read and write concurrency model

### 2.1 Published state is immutable

- **RAM rows.** A RAM row (bundle bytes, member index nodes, decoded header, verified digest) is fully built by the writer, then made visible with release stores into bucket heads. After that it is never mutated except for:
  - `refs`: an atomic lease count;
  - `referenced`: a CLOCK bit, a relaxed store set by readers.
- **Store cdb generations.** These are immutable mmaps, as today. `s->current` becomes an atomic pointer.
- **Journal index entries.** These are immutable once published, with append-only visibility.
- **Profiles.** Each profile is an immutable published snapshot behind an atomic pointer per module. The writer replaces it whole; readers never re-encode it.
- **Source snapshot.** Each VM has an immutable source snapshot (Section 5) behind an atomic pointer. Only the event owner replaces it.

Prior art: Linux RCU (`rcu_assign_pointer`/`rcu_dereference`); LMDB (readers see an immutable committed tree while a single writer builds the next one); QEMU TCG's `qht` (lock-free lookups of translated blocks).

### 2.2 Lock-free read lookup

- **RAM index.** This is a fixed power-of-two bucket array, sized from `row_cap` at create, replacing today's `buckets[64]` and `recalls[64]`. Readers traverse chains with acquire loads. The writer inserts by publishing a fully initialized node at the bucket head with a release store, and unlinks by release-storing the predecessor's `next`. Readers take no lock. A fixed size avoids resize; if resize is ever needed, use relativistic hash-table resize (Triplett, McKenney and Walpole 2011, as used by Linux `rhashtable`).
- **Journal index (single writer, multiple readers).** This replaces `realloc`/rehash in `journal_reserve`.
  - Entries live in fixed-size segments (for example 4,096 entries) that never move. A segment directory is sized for `row_cap`.
  - Bucket heads are `_Atomic uint32_t` in an array that only the writer replaces, by publishing a fully rehashed new array. The old array is retired through the epoch scheme in 2.6.
  - The writer `pwrite`s the frame and payload, *then* fills the entry, *then* release-publishes the bucket head and `journal_count`.
  - Readers can therefore only reach offsets whose bytes are already written.
  - Prior art: LMDB's single-writer/multi-reader model; append-only logs (Bitcask: in-memory keydir over an append log).
- **cdb.** Readers do `g = atomic_load_acquire(&s->current)` inside an epoch, then the existing cdb probe, with no mutex and no `malloc`.
- **Seqlock use.** Use seqlocks only for small multi-word values the writer updates in place: `journal_bytes` with `journal_durable_bytes`, and the stats snapshot for `cc_manager_disk_stats`. Never use them for payloads. Prior art: Linux `seqlock_t`.

### 2.3 Pending-write markers: readers of a key being written wait, all others proceed

- **Marker table.** A small fixed open-addressing table holds slots of `{_Atomic uint32_t state; uint64_t candidate_hash; uint8_t key[CC_KEY_BYTES]}`. Capacity is bounded, for example 64 slots: enough for every in-flight publication. If the table is full, no marker is set and correctness is unaffected (see the last bullet).
- **Setting markers.** The writer sets them. When it dequeues a PUBLISH `CC_LAST` chunk from the dispatcher (Section 4), it first decodes the bundle's demanded root keys, then CAS-inserts one marker per root (state `PENDING`), and only then runs validation and publication. Markers therefore cover the whole validate-and-publish window.
- **Reader protocol.**
  - LOOKUP: look up the index → on a miss, probe the markers by exact key → if the marker reads `PENDING`, `umtx_wait_uint(&marker.state, PENDING)` with **no timeout** → look up the index again.
    - The writer stores `DONE` (release) *before* it calls wake.
    - If the store lands before the wait, the kernel's expected-value check fails and the wait returns at once. If it lands after, the wake ends the wait. No wake is lost either way.
  - IDENTIFY: does the same with the candidate hash, which ignores the source digest and length, so discovery also waits for an in-flight write of the same root.
  - A reader whose key has no marker never waits, even while the writer is busy.
- **Writer ordering.**
  1. Insert the row into the RAM index (release).
  2. Store marker `DONE` (release) and wake all waiters on that word.
  3. Free the marker slot.
  4. Send the PUBLISH reply (Section 4).
  5. Append to the journal and index it.

  Fsync stays off the critical path: the sync helper runs it ≤100 ms later, satisfying the "Runtime cache sync" rule. Readers that waited are therefore guaranteed a hit on their retry, and they never wait for disk.
- **Benign race.** A read whose index probe precedes marker insertion simply misses. That is ordinary cache semantics, and the writer deduplicates the resulting duplicate publication.
- **Prior art:**
  - Linux page cache: readers of a page under I/O sleep on `PG_locked`/`wait_on_page_locked` while every other page stays readable.
  - Varnish "busy objects" and Squid collapsed forwarding.
  - Go `singleflight`.

### 2.4 A single serial writer

There is one writer thread. It is the only mutator of reader-visible state:
- RAM index insert, dedup and eviction (CLOCK sweep over `referenced` bits; it never evicts a row whose `refs > 0`);
- promotion of validated journal/cdb hits into RAM rows (2.7);
- profile updates;
- journal append and journal-index publication;
- cdb generation switch;
- `known_keys` and telemetry inserts;
- marker completion.

Input arrives on a lock-free intrusive MPSC queue (Vyukov) from:
- the dispatcher: claimed PUBLISH events (Section 4);
- read threads: promotion candidates (2.7) and observation-ring drain notices;
- the sync helper: durability progress;
- the compaction helper: a finished cdb build.

Blocking disk I/O does not stall publication:
- The existing journal-sync thread keeps doing `fsync`/commit-rename, under a writer-side `journal_sync_lock` that readers never take.
- The compactor keeps building the cdb from an immutable row snapshot.

Neither mutates reader-visible state. Each posts its result to the writer, which publishes it (durable watermark, new `s->current`). Every mutation therefore stays serial, as "write is serial" requires, but a reader waiting on a marker waits for an index insert, not for an fsync.

Prior art: LMDB (a single writer, with readers never blocked by it); Caffeine (one maintenance thread applies buffered reads and writes); memcached (an LRU maintainer thread, with lookups lock-free of LRU bumps).

Reads that previously wrote now record into a **lossy SPSC ring per epoch slot** (2.6), drained by the writer. Whichever read thread currently holds a slot is that ring's only producer:
- `observe` (profile learning);
- `mark_recall`;
- `module_for`/`explain_miss` telemetry;
- CLOCK `referenced`, which is a relaxed atomic bit and needs no ring.

If a ring is full the observation is dropped and counted; profiles are hints ("optional hints cannot authorize source bytes", `code_cache_manager.c:1028`). The profile becomes a writer-maintained sorted array per module, one insert per new root rather than a full re-encode per hit. It is published as an immutable encoded snapshot at most every K updates or T ms. Stats become cache-line-padded counters per epoch slot, summed on `cc_manager_stats`.

### 2.5 Readers: store and journal reads with `pread`, outside any global lock

- Journal: `cc_store_journal_read` becomes lock-free.
  - Bounds come from the published index entry, and the binary search over published segments uses `journal_count` loaded with acquire.
  - The frame and the payload are each read with a `pread` on the shared `journalfd`. Concurrent `pread`s on one descriptor are safe.
  - The SHA check runs on the reader.
- The journal fd is never truncated below a published offset. Today's `journal_truncate` on a failed append only removes the unpublished tail (`code_cache_store.c:525-529`).
- cdb reads are pointer arithmetic into the leased generation mmap.
- Read-thread buffers:
  - Each spawned read thread allocates three heap buffers when it starts: a request copy of exactly `request_bytes`, a reply buffer, and a read scratch buffer for journal bundles. It frees them before it exits. None of them are on its stack (3.5). The average journal bundle is 2,402.7 B (WP14 FINAL).
  - Bundles that need more than the default scratch reserve budget with an atomic fetch-add against `pending_bytes`. Over budget, the reply is `CC_NOT_STORED`, the existing explicit-pressure status. A read thread never evicts.
  - No read buffer exists while no read is in flight.

### 2.6 Reclamation safety

- **Short-lived references, valid within one request.** Read threads use QSBR epochs (quiescent-state-based reclamation) with a fixed array of `C` epoch slots, where `C` is the read concurrency cap (3.4).
  - The dispatcher assigns a free slot to each read thread it spawns and reclaims the slot after it joins that thread.
  - A read thread publishes `slot.local_epoch = global_epoch` before touching manager state, and `OFFLINE` once `cc_manager_serve` returns, before it takes any transport lock to reply.
  - The writer retires unlinked nodes, old bucket arrays, old cdb generations, old profiles and old source snapshots to a list tagged with `global_epoch`, then advances the epoch. It frees an item once every online slot has observed a later epoch.
  - Long-lived threads (the writer, compaction, journal sync and the background translator) each hold a **helper slot** (`cc_epoch_helper_acquire`, indexes `C`..`C+H−1`), so they never consume one of the `C` reader slots. Reclamation waits on all `C+H` slots.
  - Prior art: liburcu QSBR; Fraser's epoch-based reclamation; Hart et al. 2007 (*Performance of memory reclamation for lockless synchronization*); DynamoRIO's shared-cache fragment deletion, which is delayed until every thread has left the cache.
- **References that outlive a request.** An endpoint holds a lease between LOOKUP and BATCH_LOAD, or between PUBLISH chunks.
  - RAM rows: `refs` is incremented with a CAS loop that fails if the row is `DEAD` (Linux `kref_get_unless_zero` under RCU; memcached item refcounts). Eviction CASes `refs` 0 → `DEAD` before unlinking.
  - cdb generations: an atomic `readers` count replaces `s->lock` + `malloc` lease objects. `munmap` happens only when `readers == 0` and the generation's retire epoch has passed. The lease becomes the generation pointer itself, with no allocation.
- **Endpoint teardown.** Cancel, reimage or exit sets `CANCEL` on the endpoint's atomic state. If a read thread or the writer is `SERVING` that endpoint, it finishes, sees `CANCEL`, and releases. Otherwise `cc_manager_cancel` releases directly. The endpoint struct itself is retired through the epoch.

### 2.7 Journal and cdb hit promotion

After a reader validates a journal or cdb bundle, it posts `{digest, offset, bytes}` to the writer, with the verified bytes if they fit the scratch handoff. The writer inserts a RAM row marked `verified`, and the next hit is a lock-free RAM hit with no `pread` and no SHA. This replaces the 4.6× re-reads of each of the 4,905 BusyBox bundles. The RAM budget and CLOCK eviction bound it.

---

## 3. Request dispatch: one dispatcher thread owns the CACHE transport and spawns a thread per read

### 3.1 The dispatcher thread

- **Creation.** `cc_manager_create` starts exactly one dispatcher thread, alongside the writer, journal-sync and compaction threads. It runs until destroy. The `reader_threads` config field and its `> 1` rejection (`code_cache_manager.c:1257`) are deleted. They are replaced by `read_concurrency` (`C`, 3.4) and `read_stack_bytes` (`S`, 3.5).
- **Ownership.** The dispatcher is the **only** supervisor thread that claims CACHE events from any runner's control page. It replaces both the single event owner's CACHE handling and the per-process driver claiming of the earlier pool design. The event owner's claim mask excludes CACHE (3.2).
- **Wake source.** The runner side is unchanged: each runner `umtx_wake`s only its own control word when it parks, and a FreeBSD umtx wait covers a single address. The existing per-process doorbell drivers, already asleep on each runner's word (`worker_process.c:3406-3418`), therefore stay as **wake relays only**. When a driver is rung, it acquire-loads `state == PARKED` and reads `event.kind`:
  - CACHE: it pushes the worker onto the dispatcher's ready list (3.1a) and does not claim the event or read the request. It then disarms. The thread that sends that event's reply re-arms the relay (`doorbell_arm`, `worker_process.c:3370`) after `freebsd_control_cache_reply` returns.
    - That return comes from `publish_requests(resume=true)`, which waits until the runner is `RUNNING` again (`control_page.c:1356-1360`), so every armed relay waits from `RUNNING`.
    - The runner's next park changes the word, `RUNNING → PARKED`, before `runner_wake` (`runner_trampoline.c:4020-4027`, `2057-2068`).
    - The relay's `UMTX_OP_WAIT_UINT` with expected value `RUNNING` therefore either fails at once (the runner already parked) or is woken by that park.
    - The relay never waits from a transient state, so the 1 ms transient-state cap in `freebsd_control_await_change` (`control_page.c:1082-1089`) is never reached on this path.
    - The existing 100 ms `DOORBELL_AWAIT_MS` stays only as a bound on a stale arming. It is not part of delivering a park.
  - Any other kind: it posts the owner exactly as today.
- **Ready list and dispatch word (3.1a).** The ready list is a Vyukov intrusive MPSC list. Its node lives in `struct worker_cache`, with an atomic `queued` flag: CAS 0 → 1 before the push, cleared by the dispatcher before it claims. A worker is therefore never queued twice. Every producer follows the same order:
  1. Complete the push (release).
  2. `atomic_fetch_add_explicit(&dispatch_word, 1, memory_order_release)`.
  3. `UMTX_OP_WAKE_PRIVATE(&dispatch_word, 1)`.

  The dispatcher waits with `UMTX_OP_WAIT_UINT_PRIVATE` (`FUTEX_WAIT_PRIVATE` on the Linux host, via the `cc_wait.h` shim). Every wait passes the value the dispatcher loaded with acquire *before* it last drained. This is the eventcount protocol. Because the producer bumps the word only after its push is complete, a Vyukov pop that briefly sees an in-progress push as empty still cannot cause a lost wakeup: that producer's bump is still to come, so the dispatcher's next wait fails at once.
- **Other wake sources on the same word:**
  - the done list of finished read threads (3.4);
  - the owner pushing back a request after filling an identity memo (Section 5);
  - a projection's member kick for a pending stale reply (3.3);
  - cancel and shutdown.

```c
dispatcher:
  for (;;) {
    seen = load_acquire(&dispatch_word);      /* 1. snapshot BEFORE draining */
    join_finished();                          /* 2. drain done list: pthread_join, free epoch slot */
    while ((w = ready_pop()) != NULL) {       /* 3. drain ready list completely */
      clear queued(w);
      if (freebsd_control_claim(&w->control, RUNNER_EVENT_CACHE, &event) != 0) continue;
      op = wire header op from bulk slot 0 (136 bytes, read only to classify);
      if (op == CC_PUBLISH) writer_post(w, event);           /* Section 4, no copy here */
      else deferred_push(w, event);                          /* IDENTIFY/LOOKUP/BATCH_LOAD/CANCEL/RELEASE */
    }
    drain owner push-backs and stale-reply kicks;          /* same pattern, same word */
    while (deferred nonempty && free epoch slot) spawn_read(deferred_pop(), slot);
    if (stopping) break;
    if (load_acquire(&dispatch_word) != seen) continue;   /* 4. something arrived while draining */
    umtx_wait_uint_private(&dispatch_word, seen, NULL);   /* 5. no timeout */
  }
```

**Wake guarantee.** A doorbell, or any number of doorbells, that arrives while the dispatcher is busy is served as soon as the dispatcher finishes its current pass, without waiting for any timeout:
- Each push bumped `dispatch_word` after `seen` was taken.
- Step 4 sees the change and loops without a syscall.
- If a bump lands between step 4 and step 5, the kernel compares `dispatch_word` with `seen`, finds them different, and returns at once (EWOULDBLOCK/EAGAIN).
- Any number of pushes coalesce into one extra pass, and that pass drains them all.

There is no timeout anywhere on the dispatcher's wait. Shutdown, cancel, done-list pushes, owner push-backs and projection stale-reply kicks are all producers on the same word and follow the same push → bump → wake order. A read deferred because all `C` slots are busy is spawned on the pass triggered by the finishing thread's done-list bump.
```

For each event the dispatcher does constant work:
- a claim CAS under the per-channel lock;
- a 136-byte header read to classify the op;
- one queue post or one `pthread_create`.

It never copies payloads, never runs manager code, and never waits for a runner to resume. Every reply is sent by the spawned read thread or by the writer.

### 3.2 Claim

A new `freebsd_control_claim(channel, kind_mask, &event)` runs under the per-channel `transaction_lock`, which is uncontended and never global. It performs the same `PARKED → SUPERVISOR_BUSY` CAS, payload validation and `claimed_sequence` update as `freebsd_control_wait_event` (`control_page.c:1020-1064`), and it succeeds only if `event.kind` is in the mask.

- The dispatcher calls it with `RUNNER_EVENT_CACHE`.
- `freebsd_control_wait_event`, used by the owner, becomes a call with `ALL_BUT_CACHE`. If the owner observes a parked CACHE event, it leaves it alone and arms the doorbell.

Exactly one supervisor thread therefore ever owns an event, and `claimed_sequence` is written only by the winner, under the lock. The owner's `worker_cache_deliver` call at the top of `control_wait_event` (`worker.c:7634`) is deleted; its logic moves into the reply helper of 3.3.

### 3.3 Spawned read thread

- **Creation.** `pthread_create`:
  - joinable;
  - `pthread_attr_setstacksize(S)` with the library's default guard page;
  - all signals blocked (the dispatcher blocks every signal, and the child inherits that mask).

  It receives a heap `struct cc_read` of about 100 B containing:
  - the worker pointer, pinned by the per-worker atomic `pins` count (which replaces `worker_cache_routes_lock`);
  - the manager endpoint pointer;
  - the claimed sequence;
  - the epoch slot index.
- **Body.**
  1. Mark its epoch slot online.
  2. Copy the request out of the shm bulk slot into the heap request buffer. This is TOCTOU-safe, as `cc_manager_submit` is today. The runner is parked and the claim is held.
  3. Take the source identity from the per-VM snapshot (Section 5). On a memo miss, push the item to the owner and exit without replying.
  4. Call `cc_manager_serve`, which runs the lock-free read core into the heap reply buffer.
  5. Mark the slot offline.
- **Reply.**
  - Take the worker's `resume_lock`, then the channel `transaction_lock`.
  - Re-check the per-VM projection barrier (`projection_scratch_lock`), and the generations and sequence against the snapshot.
  - Reply via `freebsd_control_cache_reply`, then release.

  This is today's `worker_cache_deliver` logic (`worker.c:6407-6487`), run on the read thread. A projection that intervened turns the reply into the existing STALE reply. If the barrier is active, the thread marks `stale_reply` and leaves the runner parked; the projection's existing member kick (`worker.c:17499`) reaches the dispatcher through the driver relay, and the dispatcher spawns a reply-only thread.
- **Exit.** Free the buffers and the `cc_read`, unpin the worker, push a done node onto the dispatcher's done list, wake `dispatch_word`, and return. The dispatcher `pthread_join`s it on its next pass. The join returns as soon as the thread has finished its last instructions, and that releases the stack (3.5) and the epoch slot.
- **Locks.** No resume, transaction, projection or Linux lock is held while manager work or disk I/O runs, which preserves CONTRACTS.txt:254.

### 3.4 Read concurrency cap

`C = clamp(online CPUs available to the supervisor, 2, 8)` is read once at create: `sysctlbyname("hw.ncpu")` on PS5/FreeBSD, `sysconf(_SC_NPROCESSORS_ONLN)` on the Linux host. `C` is the number of epoch slots, so at most `C` read threads exist at once.

When all slots are in use, a claimed read stays on the dispatcher's FIFO `deferred` list (its runner stays parked, which it is anyway until its reply). The dispatcher spawns it as soon as a done node frees a slot. With no reads in flight, no read thread exists.

`C` bounds the stack and buffer memory (3.5) and the number of runnable read threads competing for cores. In-flight reads are already bounded by the runner LWPs parked in CACHE, because each runner has at most one outstanding request.

### 3.5 Per-thread stacks: sizing, reclamation and budget

- **Sizing.**
  - `S` starts at the existing evidence-selected manager stack, `WORKER_CACHE_STACK_BYTES` = 128 KiB (`worker.c:5466`).
  - Request, reply and scratch buffers are on the heap, so the read path's stack holds only frames and small locals.
  - Stage 4 measures the serve path's stack high-water mark in two ways: the `-fstack-usage` reports (the host flags already emit them, `Makefile:26`) summed along the `cc_manager_serve` call graph, and a painted-stack high-water probe in the host harness.
  - Stage 4 then sets `S = round_up_page(2 × measured maximum)`.
- **Reclamation.**
  - Threads are joinable and are joined by the dispatcher, so a stack is never released while its thread still runs.
  - The thread library then either unmaps the stack or keeps it for reuse. **[INFERENCE: FreeBSD libthr keeps exited thread stacks on a free list for reuse; the PS5 libc behaviour must be measured in Stage 6.]**
  - At most `C` read threads ever coexist, so any cache of reused stacks is bounded by `C × (S + guard)`.
- **Memory per in-flight read:**
  - `S` plus a guard page;
  - the request copy: an IDENTIFY is 136 + 12 + 8,192 = 8,340 B, and any request is at most 65,536 B;
  - the reply: today 136 + 128 or 136 + 40 B; after R1 about 136 + 2.4 KB; at most 65,536 B;
  - journal scratch, about 2.4 KB on average;
  - the `cc_read`, about 100 B.

  That is typically about `S + 11 KiB`, and at most about `S + 196 KiB`. With `S = 128 KiB` and `C = 8`, the peak is about 1.1 MiB typical and 2.6 MiB worst case. All of it is in-use memory, allocated at spawn and freed at join.
- **Against the placeholder budget** (the 500 KB wasted-preallocation rule; CONTRACTS.txt:27, "500000 aggregate slack bytes is a WP6 REVIEW CHECKPOINT"):
  - Permanent allocations: the dispatcher and writer stacks (2 × `S`), the `C` epoch slots (`C` × 64 B), the marker table (about 13 KiB), the `C` observation rings, and the list heads.
  - Per-read memory is not slack.
  - Cached exited stacks *are* slack, up to `C × (S + 4 KiB)`. That is 1.06 MiB at `S = 128 KiB`, `C = 8`, which exceeds the 500 KB checkpoint.
  - Stage 4's measured `S` therefore has to bring `C × (S + guard)` under the checkpoint. With `C = 8` that means `S ≤ 58 KiB`. Otherwise `C` is lowered, or the thread library must be shown to unmap exited stacks. Stage 6 measures the real cached-stack bytes on PS5.

### 3.6 Hop chain, endpoints and contract

- **Per read exchange:** runner → driver (wake) → dispatcher (wake) → read thread (spawn) → runner (wake). Today it is about six thread crossings and four global-lock acquisitions.
- **Endpoints.** Only detached endpoints have a doorbell driver, and CACHE events come only from runner-local translation (`cache_exchange_body`). **[INFERENCE: those endpoints are always detached; Stage 6 asserts it.]** If a non-detached endpoint ever parks on CACHE, the owner's mask skips the event and the owner arms a doorbell relay for that endpoint.
- **Contract amendment** (recorded in Stage 6). CONTRACTS.txt:24 says "No manager worker thread claims/resumes an endpoint", and :253 says "Manager completion merely transfers owned reply and kicks endpoint event owner". Both encode the single-owner model. The amendment:
  - the cache dispatcher thread claims **CACHE events only**, through the kind-masked claim under the channel transaction lock;
  - spawned read threads and the writer resume a runner only by sending CACHE_REPLY, under the worker resume lock and the channel transaction lock;
  - every other event kind stays with the event owner;
  - guards, projection, SHARED_PRE/POST, the zygote and the runner-side transport are unchanged.

---

## 4. Writes: from the dispatcher to the single serial writer

For a claimed PUBLISH event, the dispatcher posts `{worker pin, endpoint, claimed sequence}` to the writer's MPSC queue and moves on. It copies nothing and replies to nothing.

For each PUBLISH item, in queue order, the writer:
1. Copies the chunk out of the shm bulk slot. The runner is parked and the claim is held.
2. Appends the chunk to the endpoint's private receive buffer, with today's cursor, total, transaction and identity checks (`code_cache_manager.c:1095-1119`).
3. **Non-`CC_LAST`:** replies `CC_OK` with the advanced cursor.
4. **`CC_LAST`:** works through the following steps, then replies with today's status (`CC_OK`, `CC_DEDUP`, `CC_NOT_STORED`, or the validation error):
   - verifies the wire digest;
   - decodes the roots and inserts the markers (2.3);
   - runs `cc_bundle_validate` and the root and namespace checks (`code_cache_manager.c:712-735`);
   - deduplicates the bundle and inserts it into the RAM index;
   - stores `DONE` on the markers and wakes their waiters.

   Because publication completes before the reply, OK versus DEDUP keeps today's meaning.
5. Appends to the journal and indexes it, after replying. Fsync stays with the sync helper.

The writer sends replies with the same helper the read threads use: worker `resume_lock`, then channel `transaction_lock`, then the barrier, generation and sequence checks, then `freebsd_control_cache_reply`.

This adds one runner-resume wait per PUBLISH chunk to the writer (`publish_requests(resume=true)`, `control_page.c:1346-1360`). Markers are already cleared before it, so no reader waits on it. Stage 6 counts it as `writer_reply_ns`.

**Endpoint ordering.** Each endpoint has at most one request in flight. Lease-continuing operations (BATCH_LOAD after a LOOKUP lease, CANCEL/RELEASE) are reads and go to spawned threads. A spawned thread or the writer touches an endpoint only while it holds that endpoint's single claimed request. The hand-off between them is ordered by the claim chain: runner park (release) → dispatcher claim (acquire) → `pthread_create` or the MPSC post (both synchronize) → reply (release) → next park.

---

## 5. Identity without the owner: a per-VM source snapshot and a per-VMA memo

The **event owner** remains the only thread that reads the mutable VM registry, satisfying CONTRACTS.txt:212 and :413.

- **Publishing.** On every `worker_cache_advance` (content-generation bump, `worker.c:6199`; callers at `11508`, `16721`, `16751`, `17184`, `17263`) and at activation, the owner publishes an immutable `struct cc_source_snapshot` for the VM. It holds:
  - `{image_gen, mm_gen, content_gen}`;
  - the anonymous region authority;
  - a sorted array of executable PRIVATE mappings with their resolved `cc_source_info`, computed from exactly the logic in `worker_cache_capture_source` (`worker.c:5596-5704`).

  The swap is an atomic pointer swap, and the old snapshot is retired via the manager epoch (2.6).
- **LKL external sources.** Mappings whose source is `WORKER_EXTERNAL_SOURCE_ID` carry a **per-VMA memo** keyed by `{vma_start, vma_end, inode, device, file_offset, size}`. When the new registry still contains an unchanged VMA, its memo carries forward into the next snapshot. The memo is filled by the owner only:
  - on first sight of the VMA, or
  - after the file-change signal below,

  using today's `ext_cache_identity`, with its before/after recheck, `deny_write_access` and digest reuse via `cache_file_digest_lookup`.
- **Memo misses.** A read thread that finds a memo miss for its root does not reply. It pushes its claimed item to the owner (post-event) and exits. The owner fills the memo, republishes the snapshot, and pushes the item back to the dispatcher's ready list as already claimed. The dispatcher then spawns a read thread for it. LKL entries thus drop from about 4 per IDENTIFY to about 4 per (VMA, file version).
- **File-change signal.** This replaces today's mandatory per-IDENTIFY recheck. `source_authority.c:155-156` says "Rechecking a memoized version is mandatory", so it is replaced, not dropped. The LKL pinned-file path (`lkl_ext_user_cache_pin_file`, `patches/lkl/0185-ext-user-cache-identity.patch`) gains a host-readable 64-bit change word per pinned inode. LKL bumps it when that inode's `i_version` is incremented (an in-kernel fsnotify mark for `FS_MODIFY|FS_ATTRIB` on pinned inodes).
  - A reader validates the memo seqlock-style: read the word, use the memo, read the word again.
  - If the word moved, the memo is stale and the request bounces to the owner.

  This keeps the "racing version rejects authority" guarantee without an LKL entry per block. Note that executing a stale-module-scoped translation would still be safe, because every LOOKUP and installation compares all consumed source bytes (`source_match`/`candidate_match`, `code_cache_manager.c:283-328`). The change word protects key scoping and profile/co-load hints, not byte validity.
- **Reader rule.** The reader never calls `source_bind`/`source_info`/`source_version` callbacks. The manager receives a `cc_source_info` value copied from the snapshot together with the request, and the four callbacks are deleted.

---

## 6. Combination with the round-trip reduction (separate stages)

Parallel reads remove serialization *between* runners and shorten each hop chain. BusyBox boot is largely sequential **[INFERENCE from 545 calls across 8 forks and 10 execs]**, so most of its 35 s → 3.6 s gap must come from doing fewer exchanges per block. Those changes are kept as separate stages, after the concurrency stages, so each effect is measured on its own: R1, R3, M1 (initial module load) and M2 (link-depth prefetch). M1 and M2 replace R2 (6.2–6.3).

- **R1: at most one exchange per hit.**
  - IDENTIFY performs the lookup itself, using the key it just computed, and returns the key and, on a hit, the whole bundle inline when it fits one chunk (`CC_CHUNK_BYTES` = 65,400; the average bundle is 2.4 KB).
  - Larger bundles keep the BATCH_LOAD continuation.
  - This stays within the ABI-31 CACHE op framing (136-byte wire, 65,400-byte chunks, ops 1–4, control ops 12/21); only CACHE payload semantics change. `probes/code_cache/contracts/wire_vectors.json` and CONTRACTS.txt get a recorded amendment.
  - This removes 2 of the 3 exchanges per warm block and the per-chunk whole-bundle hashing.
- **R2 is replaced by M1 and M2 (6.1–6.6).** R2's goal was to make warm co-load actually fire, by having the writer pre-build groups off the read path. That goal is kept, but the grouping changes. R2's 4 KiB adjacent-root pairing (`code_cache_manager.c:780-837`, `841-963`) is replaced by:
  - per-module seed groups, built by the writer and co-loaded by module hash (M1);
  - per-hit link-depth prefetch (M2).

  The profile restore that R2 relied on becomes the M1 seed source.
- **R3: translations retained in the runner across fork and reimage.** `runner_translator_reimage` (`runner_translator.c:1445-1454`) destroys the translation worker and domain at both REIMAGE and the fork-child boundary.
  - **Fork:** the child already holds a copy of the parent's domain and JIT memory, so it keeps them, subject to worker-private RX storage being re-authenticated per child.
  - **Reimage:** domain entries whose FILE module digest matches a mapping in the new image are kept as *candidates*. They are revalidated by byte comparison on first dispatch, exactly like a LOOKUP hit, before they become executable.
  - Pre-W0 (`7a0183b`) resolved locally with no IPC; this restores that locality on top of the shared manager.

### 6.1 User direction and the reversed stance

User (verbatim): "I want loading at least a certain depth from the entrypoint at the start added to the plan maybe use module hash to coload too. when a chunk is loaded from the cache outside of initial load we should load a certain depth of links deep from it I think".

This **reverses** the earlier "no Kevin-Bacon depth" stance, under which nothing walked the link graph. That stance is written down in two places, and M1/M2 amend both:
- CONTRACTS.txt:160: "Every member mandatory; no outgoing graph closure".
- `code_cache_manager.c:790-791`: "neither targets nor outgoing graph edges are translated".

The amendment:
- Bundles may carry **speculative** members.
- The runner validates and installs each speculative member independently, and a mismatch drops only that member.
- The link graph (direct exits with `CC_EXIT_TARGET_PRESENT`, `code_cache_contract.h:88,144-147`) may be walked to a bounded depth.

### 6.2 M1: initial module load, co-loaded by module hash

**When it fires.** M1 fires on the first CACHE exchange whose root lies in a FILE-identity executable VMA whose module digest is not yet in the process image's `seeded` set. This is the module's first executed block: the ELF entry for an exec'd binary, `ld.so`'s entry first for dynamic ones, and the first call into a shared library. Seeding at first execution, rather than at `mmap`, means a library that is mapped but never executed costs nothing, and it needs no new runner-side event. The `seeded` set is per process image and is reset at REIMAGE.

**Seed set.** Per module version, in priority order:
1. **Profile roots**, in demand order. These are the module's previously demanded entries, read from the persisted profile row keyed by `(ns, module digest)`. That row is the "co-load by module hash" source: the same file content gets the same profile, across processes and runs.
2. **Static seeds**, kept simple:
   - ELF `e_entry`;
   - `DT_INIT`, `DT_INIT_ARRAY` and `DT_PREINIT_ARRAY` targets;
   - defined `STT_FUNC` symbols in `.dynsym`;
   - this module's own PLT stub addresses;
   - `.eh_frame_hdr` FDE initial locations, as a list of function starts.

   Static seeds are extracted once per module version by the owner (6.4), memoized by module digest, and persisted as profile roots flagged `CC_PROFILE_ROOT_STATIC`. That uses the existing profile `flags` field and does not change the row layout. Warm runs therefore never re-parse the ELF.

   Prior art for static seeding:
   - Rosetta 2 translates a binary ahead of time, cached by binary identity, and keeps JIT only for code it cannot see statically.
   - FX!32 drove background translation from recorded entry points.
   - Static binary translators and disassemblers use `.eh_frame` FDEs and dynamic symbols as function starts (Andriesse et al., USENIX Security 2016).

**The walk (shared by M1 and M2).** Both walks are breadth-first, run over the module catalog, and keep a visited set.

- **Order.**
  - Level 0 is the start set, in priority order.
  - Level `k+1` is built by taking each level-`k` node in order, then each of its direct exits in exit-index order (`CC_MAX_EXITS` = 2, `CC_EXIT_TARGET_PRESENT` only).
  - A target is appended only if its module offset is not already in the visited set. Each node is therefore visited at most once, and the output is exactly the BFS order.
  - Level `d` holds at most `2^d` nodes per start node.
- **Visited set.** A fixed open-addressing table of module offsets, sized `4 × max_nodes`, allocated on the walking thread for the walk's duration.
  - Already-sent and `PENDING` nodes are marked visited and expanded, but not loaded.
  - Uncached nodes are marked visited and queued to the background translator, but cannot be expanded because their exits are unknown.
  - The walk also stops when the visited table reaches `4 × max_nodes` entries, which bounds work per walk.
- **Stop rule.** Before loading the next node in BFS order, the walk checks, in this order:
  1. the node's level is greater than the depth limit;
  2. loaded nodes already equal the node cap;
  3. the node's bytes would exceed the remaining byte cap or the runner's speculative budget.

  If any check fails, the walk **stops**. It does not skip the node, so the loaded set is always an exact BFS prefix. Whichever of depth, nodes, bytes or budget is reached first ends the walk.
- **Counting.** The node cap counts loaded nodes. The M1 demanded root is loaded first and counted. The M2 demanded entry is not counted, because the cap applies to its successors. Uncached nodes queued to the background translator are limited to the same node cap per walk.

**M1 seed walk.**
- One multi-source BFS **per module seed load**, across all seeds combined. Level 0 holds every seed in M1 priority order: profile roots by demand ordinal, then static seeds in the order entry, init, dynsym, PLT, FDE by address.
- Limits: depth `D_init`, `seed_max_nodes` and `seed_group_bytes`.
- On warm runs the profile roots alone usually fill `seed_max_nodes` at level 0. The node cap then selects the earliest-demanded roots, and depth matters mainly on first runs.

**Cached part.** The writer pre-builds each module's **seed group**: one multi-member bundle holding the M1 walk's loaded nodes in BFS order, with the demanded root first. It is an immutable RAM row, rebuilt (debounced) when the module's catalog or profile changes. A read thread serving the triggering IDENTIFY leases that row and returns it under the R1 reply rules: `CC_HIT`, key, then a descriptor and a BATCH_LOAD transaction. Bulk install therefore costs `ceil(group bytes / 65,400)` exchanges, which is 4 for the default 256 KiB, instead of 3 exchanges per block. The group always contains the demanded root (6.5), so the triggering request is answered by the group.

**Uncached part.** Seed or within-depth offsets that the catalog does not have go to the background translator (6.4). The guest never waits for it. Results reach the store through the writer and are picked up by later on-demand or M2 hits.

**Co-load by module hash.** The writer maintains a **module catalog** per `(ns, module digest)`: a sorted array mapping `entry_offset` → bundle locator (RAM row, cdb key or journal offset). It is built at attach from the cdb and journal indexes and extended on every publication, then published as an immutable snapshot (2.1). Because file-backed text with an equal content digest has identical bytes, every process mapping that file shares one catalog, one profile and one seed group. Prior art: DynamoRIO's persistent per-module code caches, keyed and validated by module checksum and loaded when the module loads (Bruening and Kiriansky, "Process-shared and persistent code caches", VEE 2008).

### 6.3 M2: link-depth prefetch on later loads

On every IDENTIFY or LOOKUP hit outside M1, the read thread runs the walk above. It starts with level 0 = the demanded entry's direct exit targets, and stops at the first of these:
- `link_max_nodes` loaded successors;
- the per-reply cap `link_reply_bytes` = `CC_CHUNK_BYTES − CC_KEY_BYTES` = 65,272 B, so the reply always fits **one** exchange;
- the runner's reported remaining speculative budget (6.5);
- depth `N_link`.

Rules for the walk:
- Entries already sent to this process image are not loaded. They are still marked visited and expanded, so the walk reaches past code the runner already has. Already-sent entries are tracked in a per-image 8 KiB bloom filter, reset at REIMAGE.
- Keys with a `PENDING` marker are handled the same way: visited and expanded, but not loaded. Prefetch never waits on a marker; only the demanded key waits (2.3).
- Offsets missing from the catalog are visited leaves and are posted to the background translator, up to `link_max_nodes` per walk.
- The reply's members after the demanded entry are exactly the loaded nodes, in BFS order.

The read thread assembles the reply bundle from leased rows, cdb rows and journal `pread`s, all of which are read-side only. The demanded entry comes first.

Prior art:
- Pre-W0 resolve decoded each block plus up to 8 direct-edge lookahead targets (`7a0183b`, CachePerfReview Rank 1).
- Region and trace translation in DynamoRIO and Transmeta CMS.
- Hardware next-N-line and stream prefetch, which uses the same depth/accuracy feedback for tuning.

### 6.4 Where the hooks live, and background translation

- **Module-load hook (owner).** `worker_cache_module_mapped()` in `worker.c` is called by the Section 5 snapshot builder when a FILE-identity executable VMA appears whose module digest has no memoized seed record. It does three things:
  1. It extracts static seeds with `code_cache_elf_seed.c`. This is a pure parser over a few header, `.dynsym`, `.dynamic` and `.eh_frame_hdr` reads through the already-pinned file: the LKL external `pread`, or the runtime source read. It runs on the owner, once per module version, in the same LKL-bound context that already reads the file for its digest (`worker_process.c:1036-1056`).
  2. It loads the module's executable-segment bytes into the **module text cache** for background translation. This is a single bounded read per module version. The cache is supervisor-wide, LRU, capped at 8 MiB, and keyed by module digest.
  3. It posts the static seeds to the writer, which records them as profile roots.

  Step 2 runs only when the owner is otherwise idle, so it never delays Linux syscalls.
- **Trigger (read side).** The snapshot entry carries the module digest. The read thread serving a request CAS-inserts the digest into the endpoint's per-image `seeded` set. The winner serves the seed group (6.2); every later request in that module gets M2.
- **Background translator (BT).** BT is one low-priority supervisor thread in the new `code_cache_background.c`, fed by a bounded MPSC queue of `{ns, module digest, image_offset, file_offset, decode policy, emit flags}`. The queue deduplicates through a small set, and drops (and counts) entries when full.
  - For each item it takes the window from the module text cache and calls the existing headless emitter `freebsd_translation_emit_neutral` (`translation_worker.c:947`). The emit flags must be the requesting process's own; today that is the `time_fastcall` flag.
  - It computes the key with `cc_identity_key`, using the same mapping fields the read thread passes from the snapshot.
  - It publishes through the writer with `cc_manager_post_publication`, the same validate → markers → dedup → index → journal path as a runner PUBLISH, but with no endpoint and no reply.

  BT never runs on the guest's path. A runner that reaches an offset before BT finishes translates on demand as today, and the writer deduplicates whichever publication arrives second. Prior art: background JIT compiler threads (HotSpot tiered compilation, V8 concurrent compilation); FX!32's background translator; Rosetta 2's `oahd` AOT service.
- **Read-side vs. write-side split.**
  - **Read side** (spawned read threads): bulk install (leasing the seed group and BATCH_LOAD chunks of it) and M2 assembly.
  - **Writer:** the catalog, seed groups, profile roots, BT publications and executed-speculative reports (6.5).
  - **Dispatcher:** unchanged. One claim, then one spawn or one writer post, per event.

### 6.5 Runner side, budget and per-process memory

- **Install.** Every member of a seed group or M2 reply other than the demanded root is **speculative**. The runner checks each one by comparing its source bytes with its own live memory (a local `memcmp`, no exchange), as LOOKUP hits are checked today. It installs those that match and drops the rest individually (counter `speculative_mismatch`). The demanded root is never rejected because a companion mismatched. This replaces today's "group rolls back to singleton" retry (`code_cache_manager.c:1027-1029`, `singleton_only`).
- **Budget.** `speculative_budget` (default **256 KiB per process image**) caps outstanding speculative bytes: installed but not yet executed.
  - A speculative block leaves the pool on first execution, at domain dispatch lookup or link resolution. **[INFERENCE: both go through the domain; WP8b verifies.]**
  - The runner reports its remaining budget in each IDENTIFY/LOOKUP request, in the `cursor` field, which those ops currently require to be 0. That is part of the R1/M amendment.
  - The read thread never sends more speculative bytes than the remaining budget.
- **Executed-speculative reports.** Blocks that run only because they were prefetched are never demanded, so without reports profile learning would stall. The runner appends up to 64 module-relative executed-speculative offsets as a trailer to its next IDENTIFY/LOOKUP request. The read thread forwards them to the writer's observation ring, and the writer records them as profile roots.
- **Memory against the placeholder budget** (500 KB per process of wasted preallocation):
  - Blocks that execute are working set, not waste. Warm BusyBox today executes about 1,700 blocks per image (22,342 hits / 13 images). At about 2.4 KB of entry each, that is about 4.1 MB of installed code and metadata per process. **[INFERENCE: installed footprint ≈ serialized entry size; WP8b measures it.]**
  - Waste is speculative bytes that never execute. They are capped at `speculative_budget` = 256 KiB and measured at process exit as `speculative_unexecuted_bytes`. That leaves at least 244 KB of the 500 KB for the runner's other placeholders (`placeholder_peak_bytes` in ABI-31 telemetry).
  - The supervisor-side module text cache (8 MiB) and seed groups (`seed_group_bytes` × resident modules, inside `pending_bytes`) are manager memory, not per-process.

### 6.6 Defaults and tuning from metrics

| Knob (`lkl_config`) | Default | Rationale |
|---|---|---|
| `LKL_CODE_CACHE_SEED_DEPTH` (`D_init`) | 3 | At most 14 successors per seed. Profile roots come first, so depth matters mainly for first runs. |
| `LKL_CODE_CACHE_SEED_NODES` (`seed_max_nodes`) | 128 | Total loaded nodes per module seed load. 128 × 2.4 KB ≈ 300 KB, so the 256 KiB byte cap binds for average-sized blocks and the node cap binds for small ones. That is about 7.5% of the ~1,700 blocks a warm BusyBox image executes, and 2.6% of the 4,905 distinct BusyBox blocks. |
| `LKL_CODE_CACHE_SEED_BYTES` (`seed_group_bytes`) | 256 KiB | Equals `speculative_budget`; 4 exchanges. |
| `LKL_CODE_CACHE_LINK_DEPTH` (`N_link`) | 2 | At most 6 successors, about 14 KB at the 2.4 KB average, close to pre-W0's 8-target lookahead. |
| `LKL_CODE_CACHE_LINK_NODES` (`link_max_nodes`) | 8 | Matches pre-W0's 8 direct-edge lookahead targets, and about 19 KB at 2.4 KB average, well inside one 64 KB reply (whose byte cap would allow about 27). Depth 2 reaches at most 6 nodes, so this cap binds only when the sweep raises `N_link`. |
| `LKL_CODE_CACHE_LINK_BYTES` | 65,272 | One exchange per hit. |
| `LKL_CODE_CACHE_SPECULATIVE_BYTES` | 256 KiB | Per-process waste cap (6.5). |
| BT queue / text cache | 4,096 items / 8 MiB | Supervisor-wide. |

**Metrics** (manager shutdown JSON and per-process exit records):
- per process: `seed_installed`/`seed_executed` (blocks and bytes), `prefetch_installed`/`prefetch_executed`, `speculative_mismatch`, `speculative_unexecuted_bytes`, CACHE exchanges per process, on-demand misses after seeding;
- per module: catalog entries, seed-group bytes, BT queued/emitted/deduplicated/dropped.

**Tuning.**
- Sweep on matched BusyBox and Ubuntu warm runs:
  - `D_init` ∈ {0, 1, 2, 3, 4, 6};
  - `seed_max_nodes` ∈ {32, 64, 128, 256, 512};
  - `N_link` ∈ {0, 1, 2, 3, 4};
  - `link_max_nodes` ∈ {4, 8, 16, 27}.

  Run the seed and link sweeps separately, one axis at a time from the defaults, with a final joint check around the best point.
- Choose the lowest guest time subject to `speculative_unexecuted_bytes` ≤ 256 KiB per process and prefetch accuracy (`executed / installed`) ≥ 0.5.
- Raise a depth or node cap while accuracy stays ≥ 0.6 and neither the byte cap nor the budget is the binding limit. Lower it when accuracy falls below 0.3, or when waste hits the cap. Per-walk counters record which limit stopped each walk (`stop_depth`, `stop_nodes`, `stop_bytes`, `stop_budget`, `stop_visited`), so it is clear which knob is binding.
- Record the chosen values and the sweep in `SPEED_HISTORY.md`.

**Fallback.** On-demand per-block resolution stays for everything M1/M2 do not cover:
- EPHEMERAL identities: writable, JIT or unqualified code (no module and no catalog);
- STABLE ANONYMOUS regions, for M1. They have no ELF seeds, but M2 still applies within the region's digest-keyed catalog;
- catalog misses, budget exhaustion and dropped speculative members.

Order of the separate stages: R1 → R3 → M1 → M2. Each reuses the lock-free read path of Stages 1–6. M1 and M2 also need R1's reply rules, and the BT thread needs Stage 3's writer.

---

## 7. Stages

Every stage is small and independently landable, and none changes guest-visible behavior. Each must pass the following before the console run:
- `make code-cache-host-accept` with ASan/UBSan (the existing harness flags, e.g. `probes/code_cache/manager/accept.py:12-14`);
- a new **TSan lane**: same sources, `-fsanitize=thread`, built separately because ASan and TSan are exclusive.

Concurrency harnesses live in a new `probes/code_cache/concurrency/` directory with an `accept.py` added to `code-cache-host-accept`. They use the `cc_wait.h` futex shim on the Linux host.

Console check for every stage:
- run `env RUNNER_LOCAL_TRANSLATION=1 PS5_CODE_CACHE_DIR=<fresh dir> make ps5-console-stages`;
- run BusyBox cold, then restarted warm, on the same payload SHA;
- record warm guest seconds against **35.43 s now** and **3.60–3.66 s pre-W0**, plus the manager counters, in `SPEED_HISTORY.md`;
- obey the console-safety rules in REPO_RULES (no repeated crashing probes).

| Stage | Change | Host concurrency test (all under ASan/UBSan and TSan) | Expected console signal |
|---|---|---|---|
| **0. Harness** | Add `probes/code_cache/concurrency/` (pthread reader/writer drivers, a deterministic fault-injection hook for "writer paused at step N", latency histograms), the TSan lane, and the `cc_wait.h` shim. No product change. | Self-test of the drivers on the current manager, recording today's serialization as a baseline: readers of key B stall while the writer is paused publishing key A. | Baseline BusyBox warm ≈ 35 s. |
| **1. Store generations** | `s->current` becomes atomic; generation `readers` becomes an atomic count; leases are the generation pointer itself (no `malloc`, no `s->lock` on lookup/candidate/release); epoch-deferred `munmap`. | 16 readers hammer `cc_store_lookup`/`candidate` while a writer loops `cc_store_checkpoint` swaps. Assert: every row read equals a reference copy; no read after `munmap` (ASan); generation count returns to 1; existing store kill/reopen trials pass. | Little BusyBox change: warm hits are journal hits and the cdb is 0 B in WP14. Ubuntu informative. |
| **2. Journal SWMR** | Segmented append-only index, release publication after `pwrite`, lock-free query and `pread`; `journal_flush_locked` moves under a writer-side `journal_sync_lock`. | Readers query and read while the writer appends; the test hook makes `fsync` sleep 50 ms. Assert: reader p99 latency does not include the 50 ms; readers never observe an unpublished offset; no lost appends (every appended key found exactly once); randomized kill/reopen recovery unchanged. | Removes fsync stalls from cold; small warm change. |
| **3. Manager read core** | Remove `m->lock` from reads: RAM index with acquire/release chains, QSBR epoch slots, `refs`-unless-`DEAD` leases, CLOCK `referenced` bit, per-slot stats; writer thread + MPSC queue; per-slot observation rings; profile as writer-owned array with published snapshots; journal/cdb hit promotion; atomic budget; **pending-write markers**; writer-side PUBLISH chunk handling (Section 4). New synchronous `cc_manager_serve(m, endpoint, request, bytes, source_info, reply, cap, &reply_bytes)` that runs on the calling thread. | (a) 32 threads × random LOOKUP/IDENTIFY over 10k keys: no lock taken (assert via a lock-acquisition counter hook), results equal a serial oracle. (b) Writer paused mid-publication of key K: readers of K block, then hit after resume; readers of other keys complete while the writer stays paused. (c) N producers post PUBLISH items for M overlapping keys to the writer queue: every key present once; `published + deduplicated` = submissions; reply status matches a serial oracle; no lost update. (d) Eviction storm under live leases: no UAF (ASan), no data race (TSan), no eviction of `refs > 0`. (e) The existing `manager/`, `pressure/`, `group_runtime/` and `disk_runtime/` accept suites pass unchanged. | First warm improvement: no re-read or re-hash per hit after promotion, no profile re-encode, no reply/job allocations. |
| **4. Dispatcher + spawn-per-read (host)** | Dispatcher thread; ready list with a `queued` flag; done list and join; eventcount wait with no timeout (3.1a); kind-masked claim behind a transport-ops table, so the host harness can drive simulated runners; spawn per read (joinable, stack `S`, signals blocked); `C` epoch slots with a FIFO deferred list; PUBLISH posted to the writer. Measure the read path's stack high-water mark and set `S` (3.5). Driven from tests only; product dispatch is unchanged. | K simulated runners (threads parking on shm pages with real futex waits) × 10⁵ mixed requests. Assert: each request answered exactly once, with the right sequence; exactly one thread created per read request and none per PUBLISH; never more than `C` read threads alive; deferred reads spawn in FIFO order as slots free; the live thread count returns to baseline after quiesce (`/proc/self/task` on the Linux host); the painted-stack high-water mark is ≤ `S/2`; shutdown with reads in flight joins every thread; ASan leak check and TSan clean. **Wake test:** a hook holds the dispatcher inside a pass while bursts of 1–64 pushes land. Assert that every pushed event is claimed within one extra pass after release (measured push→claim latency ≪ 1 ms; the wait has no timeout, so a lost wakeup would show up as a hang). Also inject a push between step 4 and step 5 and assert the wait returns EWOULDBLOCK/EAGAIN. Records the host create→start and exit→join latency as a reference only, not as a PS5 number. | None (not wired). |
| **5. Source snapshot + VMA memo** | Owner-published per-VM `cc_source_snapshot`; per-VMA external memo with carry-forward; LKL pinned-file change word; memo-miss bounce to the owner. | Update `transport/source_authority.c`: memo hit → zero LKL entries; version race → reject and bounce; VMA move or resize → new memo; zero-version ext4 still reusable; snapshot replaced under 16 concurrent readers (no UAF/TSan). The `mm/cache_barrier.c` suite passes. | Fewer LKL entries (counter: `source_digest_attempts` → ≈ distinct VMAs). |
| **6. Transport cutover to the dispatcher (first stage that spawns on PS5)** | `freebsd_control_claim` with a kind mask: the owner excludes CACHE, the dispatcher claims only CACHE. Drivers relay CACHE parks to the dispatcher. Read threads and the writer reply under the per-worker resume lock and per-channel transaction lock. Per-worker pins replace `worker_cache_routes_lock`. Delete `worker_cache_event`'s submit path, the owner's `worker_cache_deliver` call, `ops.complete`/`kick`/`source_*`, the job queue and `cc_manager_submit`/`endpoint`. Add the CONTRACTS.txt amendment (3.6). Add spawn counters to the manager shutdown JSON: `spawn_ns` (time spent in `pthread_create` on the dispatcher), `start_ns` (create → first instruction of the read thread), `join_ns`, `writer_reply_ns`, peak in-flight reads, deferred reads, and cached-stack bytes (VM/RSS delta after quiesce). | Transport harness with K simulated runners: every request answered exactly once; the owner never claims CACHE and the dispatcher never claims anything else (assert on `claimed_sequence` ownership); the projection barrier race (the existing `mm/cache_barrier.c` scenario extended to K concurrent read threads) yields STALE, never a wake during revocation; teardown with reads in flight leaves no pins and no threads. | BusyBox warm guest seconds, plus the **measured per-read thread-creation cost on PS5** and the cached-stack bytes, both recorded in `SPEED_HISTORY.md`. Ubuntu warm throughput is informative. |
| **R1. One exchange per hit** | IDENTIFY+LOOKUP fusion with the bundle inline (Section 6). | Client and manager vector tests; concurrent same-key hit, publication and lookup still wait on markers. | BusyBox warm requests per hit 3 → 1. |
| **R3. Runner retention** | Keep the domain across fork; revalidated candidates across reimage. | `cutover/runner_accept.c` plus new fork/reimage retention cases. | Child exec resolves drop toward pre-W0. |
| **M1. Initial module load** (replaces R2) | ELF seed parser; owner module-mapped hook; module catalog and writer-built seed groups; profile-root seeds; background translator; speculative install with per-member validation and budget (6.2, 6.4, 6.5). | Parser vectors: static ELF, PIE, shared library with `.eh_frame_hdr`, stripped, truncated or corrupt input rejected. **BFS tests** on synthetic catalogs (chains, diamonds, cycles, multiple seeds sharing successors). Assert: the seed group equals an independent BFS oracle in level-by-level order; no node appears twice; the walk stops **exactly** at `seed_max_nodes` (caps 1, 2, 127, 128, 129 against graphs larger than the cap) with the loaded set equal to the oracle's BFS prefix of that length; the byte cap and depth stop with the same prefix property; the stop reason is recorded correctly. Exactly one seed per (image, module) under 32 concurrent first requests. A changed-bytes speculative member is dropped while the root installs. BT output is byte-identical to the runner's emission for the same window and flags; a BT publication racing a runner PUBLISH deduplicates. The guest path never waits on BT (BT paused → requests still complete). | Exchanges per process fall; `seed_executed / seed_installed`; `speculative_unexecuted_bytes` ≤ 256 KiB; guest seconds. |
| **M2. Link-depth prefetch** | Read-side BFS over the catalog, bounded by depth, `link_max_nodes`, `link_reply_bytes` and the runner's budget; per-image sent-filter; executed-speculative reports into profile roots (6.3, 6.5). | **BFS tests**: the reply member order equals the oracle's BFS order from the demanded entry. The walk stops exactly at `link_max_nodes` (caps 1, 7, 8, 9, with `N_link` raised so the node cap binds). Already-sent and `PENDING` nodes are expanded but not loaded or counted. Cycles terminate through the visited set. The walk stops at `4 × max_nodes` visited. One exchange per reply. Prefetch never waits on markers. Profile roots grow from executed-speculative reports. | `prefetch_executed / prefetch_installed` ≥ 0.5; on-demand misses and exchanges per block fall; then the sweep (6.6). |

**Stop rules.** Each stage lands only when its host lanes pass and its console BusyBox warm run passes (status 0, 545 calls, orderly), with no regression in warm guest seconds beyond run-to-run noise. Record the measured number whether or not it improves.

---

## 8. What not to change

- Guards, SHARED_PRE/SHARED_POST, and guard-policy ABI inputs.
- The zygote, the launcher, fork/exec mechanics, and the termination protocol.
- Memory emulation and projection semantics, beyond reading the per-VM barrier as today. Linux stays the only memory/process authority.
- The control ABI (31), control ops 12/21, the 136-byte wire header, 65,400-byte chunks, and runner-side `cache_exchange_body`/`publish_event`.
- Store on-disk formats (cdb, journal frame, commit watermark), and durability ordering ("Runtime cache sync").
- "Only the manager maps the store": readers are manager threads in the supervisor; runners never see a mapping, fd or lease.

---

## 9. Risks

1. **Claim ownership races (Stage 6).** The owner and the dispatcher both looking at one control page is the riskiest change. Mitigation:
   - a single kind-masked claim function under the per-channel `transaction_lock`;
   - `claimed_sequence` written only by the CAS winner, under that lock;
   - the drivers relay wakes and never claim;
   - harness assertions;
   - a console canary in which the `projection_barrier_active` path is forced.
2. **Projection interplay.** A read thread or the writer replying during a projection could wake a runner whose residents are being revoked. Mitigation: the reply helper keeps today's deliver logic verbatim (resume lock, barrier check, STALE conversion), and the projection's kick reaches the dispatcher, which spawns a reply-only thread.
3. **Reclamation bugs** (use-after-free of rows, generations or snapshots). Mitigation: QSBR over a fixed array of `C` epoch slots, assigned at spawn and released at join; `kref_get_unless_zero`-style leases; an ASan + TSan lane on every stage; a debug build that poisons retired memory.
4. **Thread-creation cost per read on PS5 is unmeasured.** Stage 6 is the first stage that spawns on the console, and it must measure and record these from the Stage 6 counters:
   - `spawn_ns` (time inside `pthread_create` on the dispatcher);
   - `start_ns` (create → first instruction);
   - `join_ns` (exit → join complete);
   - the share of a warm exchange those times represent.

   The dispatcher calls `pthread_create` serially, so `spawn_ns` also bounds how many reads per second the dispatcher can start. Stage 4's host numbers are a reference only and do not stand in for PS5.
5. **Memory: one stack per in-flight read.** This is `S` plus a guard page plus heap buffers, about `S + 11 KiB` typical and `S + 196 KiB` worst case, for at most `C` concurrent reads (3.5).
   - **Sizing.** `S` starts at 128 KiB and is reset by Stage 4's measured high-water mark (×2, page-rounded).
   - **Reclaim.** Stacks are reclaimed by the dispatcher's join.
   - **Library caching.** **[INFERENCE: if the PS5 thread library caches exited stacks as FreeBSD libthr does]**, the cache is slack of up to `C × (S + 4 KiB)` against the 500 KB placeholder checkpoint. That fits only when `S ≤ 58 KiB` at `C = 8`, so Stage 6 measures the actual cached-stack bytes.
   - **Permanent cost.** The dispatcher and writer stacks, the epoch slots, the marker table and the observation rings.
6. **PS5 thread and umtx behaviour.** Private wait/wake under many threads is untested in this repo beyond the control page (`edc665c` polling → umtx). The per-process thread limits on Prospero are also unknown **[INFERENCE]**. `C` bounds concurrent read threads; Stage 6 records wake latency and any `pthread_create` failure. On failure the read stays deferred rather than replying with an error.
7. **LKL change word (Stage 5)** requires an LKL patch. If it is rejected, the fallback is still correct but slower: revalidate the memo on the owner once per content-generation bump, which still removes the per-IDENTIFY LKL entries between projections. Byte-level LOOKUP validation keeps executed code correct either way. The REPO_RULES/contract wording on recheck must then be updated explicitly.
8. **Pending-marker capacity.** A full table only produces misses and duplicate publications; the writer deduplicates them. Marker waits have no timeout. Lost wakes are excluded by the store-`DONE`-then-wake order and the kernel's expected-value check (2.3).
9. **Writer reply waits.** The writer pays one runner-resume wait per PUBLISH chunk (Section 4). Markers clear before it, so readers never wait on it. Stage 6 measures it as `writer_reply_ns`.
10. **BusyBox expectations.** Stages 1–6 mainly cut per-hop latency and remove cross-runner serialization. BusyBox's large win is expected from R1, R3, M1 and M2, which is why they are separate stages measured separately.
11. **Concurrent in-flight changes.** The working tree carries uncommitted profile-ledger and telemetry edits by `CachePerf`. These add more shared counters under `m->lock` (`module_for`, `remember_key`, `explain_miss`, `cc_manager_profile`), and Stage 3 must move them to per-slot counters or writer-side ingestion.
12. **Speculation waste and accuracy (M1/M2).** Seeding and prefetch can install code that never runs.
    - Waste is capped per process by `speculative_budget` and measured as `speculative_unexecuted_bytes`.
    - Accuracy (`executed/installed`) drives the depth tuning in 6.6.
    - The first-execution signal depends on the domain seeing both dispatch lookups and link resolution. **[INFERENCE; WP8b verifies.]** Without it the budget never replenishes, so prefetch would stall rather than over-install.
13. **Background-translation fidelity.** BT must produce exactly what the runner would.
    - It uses the runner's own emitter (`freebsd_translation_emit_neutral`), the same namespace/build identity, and the requesting process's emit flags (`time_fastcall`).
    - Every BT entry is still validated against live bytes at install.
    - The M1 host test requires byte-identical output. Any per-process emission input that is missing from the BT request is a correctness bug for the shared cache, not just for BT.
14. **ELF parsing of untrusted guest files.** The seed parser reads guest-controlled files on the owner. It must be bounds-checked, read-only and iteration-capped, with fuzz vectors in its WP, and it must fail closed to "no static seeds". Seeds are only hints: every installed entry is still validated by bytes.
15. **Owner load from seeding.** Static-seed extraction and the text-cache read are LKL-bound. They run once per module version, only while the owner is idle, and warm runs skip them through persisted `CC_PROFILE_ROOT_STATIC` roots and digest memoization.

## 10. Prior art index

| Choice | Prior art |
|---|---|
| Immutable published state, pointer swap | Linux RCU; LMDB MVCC; QEMU `qht` |
| Lock-free bucket chains; resize | RCU hlist; relativistic hash tables / Linux `rhashtable` |
| Single writer, many readers | LMDB; Bitcask keydir over an append log; Caffeine's maintenance thread |
| Pending-write wait for the same key only | Linux page lock (`wait_on_page_locked`); Varnish busy objects; Squid collapsed forwarding; Go `singleflight` |
| Read-side recording without locks | Caffeine lossy read buffers; memcached LRU bump throttling and maintainer thread; CLOCK replacement |
| Reclamation | liburcu QSBR; Fraser EBR; Hart et al. 2007; DynamoRIO delayed shared-fragment deletion; `kref_get_unless_zero` |
| Seqlocks for small metadata | Linux `seqlock_t` |
| One dispatcher owning the transport's event sources | Reactor pattern (Schmidt et al., *POSA2*); single event loops owning I/O in libuv and nginx |
| A thread spawned per request | The thread-per-request concurrency strategy (*POSA2*/ACE); classic thread-per-connection servers |
| Bounded concurrency through registered reader slots | liburcu reader registration; LMDB's fixed reader table |
| Dispatcher sleep and wake on a single word | Eventcount (snapshot → drain → recheck → wait on the snapshot), as in the futex/umtx event-count idiom and Linux `wait_event`/`prepare_to_wait` ordering |
| MPSC writer queue | Vyukov intrusive MPSC queue |
| Shared code cache across threads/processes | DynamoRIO thread-shared caches; QEMU TCG lock-free TB lookup |
| Module-hash co-load at module load | DynamoRIO persistent per-module caches validated by module checksum (Bruening & Kiriansky, VEE 2008); Rosetta 2 AOT cache keyed by binary identity |
| Static entry seeding | Rosetta 2 AOT; FX!32 entry-point-driven background translation; `.eh_frame`/`.dynsym` function-start discovery (Andriesse et al., USENIX Security 2016) |
| Link-depth prefetch | Pre-W0 8-target direct-edge lookahead (`7a0183b`); DynamoRIO traces / Transmeta CMS regions; next-N-line and stream prefetchers with accuracy feedback |
| Background translation | HotSpot/V8 background compiler threads; FX!32 background translator; Rosetta `oahd` |

---

## 11. Execution graph

There are still two parallel waves, followed by one integration and console step. M1/M2 add work packages but no new wave.

- **Wave 1:** Stages 1–6, R3, and the M1 components that live in new files only: the ELF seed parser and the background translator.
- **Wave 2:** R1, M1 and M2. Their manager-side, runner-side and owner-side parts are split across three WPs with disjoint files. They can only start after Wave 1 because they take over `code_cache_manager.c` (WP3), `translation_worker.c`/`code_cache_install.c` (WP7), and `worker.c`/`worker_process.c` (WP5).

R1, R3, M1 and M2 are still **landed and measured separately** during integration: each Wave 2 WP delivers R1, M1 and M2 as separate commits. R3 is *developed* in Wave 1 because it shares no file with Stages 1–6. R2 no longer exists; M1 and M2 replace it (6.1–6.3).

### 11.1 Gate G0 (main agent, before Wave 1)

1. **Commit or park CachePerf's work.** CachePerf's uncommitted edits (`code_cache_manager.c/h`, `worker.c`, `translation_worker.c/h`, `runner_translator.c`, `include/lkl_profile_wire.h`) must be committed or parked first. Every Wave 1 WP starts from one clean base.
2. **Write the frozen interfaces (11.2) into the tree, interface text only.** Every WP can then compile against them from the start:
   - new `cc_wait.h`, `code_cache_epoch.h`, `code_cache_dispatch.h`, `code_cache_elf_seed.h` and `code_cache_background.h`;
   - the new `code_cache_manager.h` API (old `submit`/`endpoint`/`complete`/`kick`/`source_*` removed; `cc_image_state`, publication, seed and background entry points, and the M knobs added);
   - the `cc_store_config.epoch` field;
   - the `freebsd_control_claim` prototype.

   The tree does not build again until integration. That is expected: a clean cutover, no shims.

### 11.2 Frozen interfaces

```c
/* cc_wait.h — umtx on FreeBSD/PS5, futex on the Linux host. No timeouts. */
int  cc_wait_u32(_Atomic uint32_t *word, uint32_t expected); /* returns when *word != expected or woken; retries EINTR */
void cc_wake_u32(_Atomic uint32_t *word, int count);         /* count = 1 or INT_MAX; private */

/* code_cache_epoch.h — QSBR over C reader slots plus H helper slots (Main, additive).
 * WP1Prims' header in the tree is authoritative for exact spelling. */
struct cc_epoch; struct cc_epoch_slot;
int  cc_epoch_create(uint32_t reader_slots /* C */, uint32_t helper_slots /* H */, struct cc_epoch **);
void cc_epoch_destroy(struct cc_epoch *);                      /* frees everything retired */
struct cc_epoch_slot *cc_epoch_slot_acquire(struct cc_epoch *); /* reader slots only; NULL when all C in use */
void cc_epoch_slot_release(struct cc_epoch *, struct cc_epoch_slot *);
struct cc_epoch_slot *cc_epoch_helper_acquire(struct cc_epoch *, uint32_t helper_index); /* 0..H-1 */
void cc_epoch_helper_release(struct cc_epoch *, struct cc_epoch_slot *);
uint32_t cc_epoch_slot_index(const struct cc_epoch_slot *);    /* readers 0..C-1, helpers C..C+H-1 */
/* Reclamation considers all C+H slots. Long-lived threads (writer, compaction,
 * journal sync, background translator) use helper slots; spawned read threads
 * use reader slots via the dispatcher. */
void cc_epoch_enter(struct cc_epoch_slot *);                   /* acquire */
void cc_epoch_exit(struct cc_epoch_slot *);                    /* release; quiescent */
void cc_epoch_retire(struct cc_epoch *, void *object,
        void (*release)(void *context, void *object), void *context); /* MP-safe */
void cc_epoch_reclaim(struct cc_epoch *);                      /* advance + free eligible; writer calls */

/* code_cache_store.h — signatures unchanged; one config field added. */
struct cc_store_config { /* existing fields */ struct cc_epoch *epoch; };
/* Lookup/candidate/scan/journal reads become lock-free, but their contracts are
 * unchanged. A lease is the generation, counted atomically. */

/* code_cache_manager.h — read core, writer, transport ops. */
struct cc_endpoint;
struct cc_serve_request {
    const uint8_t *request; uint32_t bytes;         /* private copy, <= CC_BULK_BYTES */
    const struct cc_source_info *source;            /* IDENTIFY only; NULL = ephemeral */
    struct cc_generations generations;
};
struct cc_write_item {                              /* intrusive MPSC node, owned by the transport */
    struct cc_write_item *_Atomic next;
    struct cc_endpoint *endpoint; void *transport; uint64_t sequence;
};
struct cc_manager_ops {
    struct cc_allocator memory; void *opaque;
    int  (*read_request)(void *opaque, void *transport, uint64_t sequence,
                         uint8_t *destination, uint32_t capacity, uint32_t *bytes);
    int  (*reply)(void *opaque, void *transport, uint64_t sequence,
                  const uint8_t *reply, uint32_t bytes); /* resume_lock + transaction_lock + barrier */
    void (*write_done)(void *opaque, struct cc_write_item *);
};
struct cc_manager_config { cc_digest ns; uint32_t max_endpoints, pending_bytes, row_cap;
                           uint32_t queue_bytes, thread_stack_bytes; struct cc_epoch *epoch; };
int  cc_manager_endpoint_open(struct cc_manager *, uint64_t cookie, struct cc_endpoint **);
void cc_manager_endpoint_close(struct cc_manager *, struct cc_endpoint *); /* cancel, release, retire */
int  cc_manager_serve(struct cc_manager *, struct cc_epoch_slot *, struct cc_endpoint *,
                      const struct cc_serve_request *, uint8_t *reply, uint32_t capacity,
                      uint32_t *reply_bytes);           /* IDENTIFY/LOOKUP/BATCH_LOAD/CANCEL/RELEASE */
int  cc_manager_post_write(struct cc_manager *, struct cc_write_item *); /* PUBLISH; never blocks */
/* Kept: create/destroy/attach_store/checkpoint/stats/each_module/capacity/disk/profile. */

/* Internal to code_cache_manager.c, frozen for tests. */
enum { CC_MARKER_FREE, CC_MARKER_PENDING, CC_MARKER_DONE };
struct cc_marker { _Atomic uint32_t state; uint32_t reserved; uint64_t candidate_hash;
                   uint8_t key[CC_KEY_BYTES]; };
#define CC_MARKER_SLOTS 64U

/* code_cache_dispatch.h — transport-agnostic dispatcher. */
struct cc_ready_node { struct cc_ready_node *_Atomic next; _Atomic uint32_t queued; };
struct cc_dispatch_event { struct cc_ready_node *node; uint64_t sequence;
                           uint32_t op, request_bytes, flags; };  /* flags: CC_DISPATCH_STALE_ONLY */
struct cc_dispatch_ops {
    void *opaque;
    int  (*claim)(void *, struct cc_ready_node *, struct cc_dispatch_event *); /* kind-masked */
    int  (*serve)(void *, struct cc_epoch_slot *, const struct cc_dispatch_event *); /* snapshot ->
          cc_manager_serve -> reply; returns CC_RETRY_OWNER on memo miss */
    int  (*post_write)(void *, const struct cc_dispatch_event *);              /* -> cc_manager_post_write */
    void (*bounce)(void *, const struct cc_dispatch_event *);                  /* memo miss -> owner */
    void (*rearm)(void *, struct cc_ready_node *);                             /* doorbell_arm */
};
struct cc_dispatch_config { uint32_t read_concurrency, read_stack_bytes; struct cc_epoch *epoch; };
struct cc_dispatch_stats { uint64_t spawned, spawn_ns, start_ns, join_ns, deferred,
                           spawn_failures, peak_inflight, cached_stack_bytes; };
int  cc_dispatch_create(const struct cc_dispatch_config *, const struct cc_dispatch_ops *,
                        struct cc_dispatch **);
void cc_dispatch_push(struct cc_dispatch *, struct cc_ready_node *);               /* push -> bump -> wake */
void cc_dispatch_push_claimed(struct cc_dispatch *, const struct cc_dispatch_event *); /* owner push-back */
int  cc_dispatch_stats(struct cc_dispatch *, struct cc_dispatch_stats *);
void cc_dispatch_destroy(struct cc_dispatch *);                                     /* stop, join all */

/* control_page.h */
#define RUNNER_EVENT_MASK(kind) (1U << (kind))
int freebsd_control_claim(struct freebsd_control_channel *, uint32_t kind_mask,
                          struct runner_control_event *);   /* -GUEST_EAGAIN if not parked/masked */

/* LKL (new patch) — valid while the pinned file_id is held; bumped on i_version/attr change. */
const volatile uint64_t *lkl_ext_user_cache_change_word(uint64_t file_id);

/* code_cache_manager.h — M1/M2 additions. */
struct cc_image_state {                       /* one per process image (VM), owned by the transport */
    uint64_t image_generation;                /* reinitialised at REIMAGE */
    _Atomic uint64_t seeded[64];              /* module-digest prefixes, CAS-inserted, open addressing */
    _Atomic uint64_t sent_filter[1024];       /* 8 KiB bloom of entries already sent to this image */
};
/* cc_serve_request gains:  struct cc_image_state *image; const cc_digest *module; (NULL = no module) */
/* cc_manager_config gains: uint32_t seed_depth, seed_max_nodes, seed_bytes,
 *                          link_depth, link_max_nodes, link_bytes;   (6.6 defaults 3/128/256 KiB, 2/8/65,272) */
int  cc_manager_post_publication(struct cc_manager *, const uint8_t *bundle, uint32_t bytes,
                                 const uint64_t *roots, uint32_t count); /* copies; writer path, no reply */
int  cc_manager_post_static_seeds(struct cc_manager *, const cc_digest *ns, const cc_digest *module,
                                  const struct cc_elf_seed *, uint32_t count);
void cc_manager_set_background(struct cc_manager *, struct cc_bt *); /* catalog misses -> BT */

/* code_cache_elf_seed.h — pure, bounds-checked, fail-closed parser. */
struct cc_elf_reader { void *opaque; uint64_t size;
                       int (*read)(void *opaque, uint64_t offset, void *destination, uint32_t bytes); };
enum { CC_SEED_ENTRY = 1, CC_SEED_INIT = 2, CC_SEED_DYNSYM = 4, CC_SEED_PLT = 8, CC_SEED_FDE = 16 };
struct cc_elf_seed { uint64_t image_offset; uint32_t kind, reserved; }; /* image_offset as cc_source_info */
struct cc_elf_text { uint64_t file_offset, image_offset, bytes; };     /* executable PT_LOAD segments */
int  cc_elf_seeds(const struct cc_elf_reader *, struct cc_elf_seed *seeds, uint32_t capacity,
                  uint32_t *count, struct cc_elf_text *text, uint32_t text_capacity,
                  uint32_t *text_count);                               /* CC_OK or CC_BAD_FORMAT */

/* code_cache_background.h — one low-priority translator thread. */
struct cc_bt;
struct cc_bt_item { cc_digest ns, module; uint64_t image_offset, file_offset;
                    uint32_t policy, emit_flags; struct cc_source_info mapping; };
struct cc_bt_config { uint32_t queue_items, text_cache_bytes, thread_stack_bytes; };
struct cc_bt_stats { uint64_t queued, emitted, deduplicated, dropped, text_bytes; };
int  cc_bt_create(const struct cc_bt_config *, struct cc_manager *, struct cc_bt **);
int  cc_bt_text_insert(struct cc_bt *, const cc_digest *module, const struct cc_elf_text *,
                       const uint8_t *bytes);                         /* copies; LRU-bounded */
int  cc_bt_enqueue(struct cc_bt *, const struct cc_bt_item *);       /* never blocks; CC_BUSY when full */
int  cc_bt_stats(struct cc_bt *, struct cc_bt_stats *);
void cc_bt_destroy(struct cc_bt *);
```

**R1 wire semantics** (frozen now; landed in Wave 2):
- **IDENTIFY hit that fits in one chunk:** reply `status=CC_HIT`, payload `key[128] ‖ bundle`, `total_bytes = 128 + bundle`, `transaction = 0`, `revision` = the bundle's revision.
- **IDENTIFY hit that does not fit:** `CC_HIT`, payload `key[128] ‖ descriptor[40]`, with a transaction for BATCH_LOAD continuation.
- **IDENTIFY miss:** `CC_OK` with `key[128]`, as today.
- The wire header, chunk size, op numbers and control ops are unchanged.

**M1/M2 wire semantics** (frozen now; landed in Wave 2):
- **Request budget.** An IDENTIFY or LOOKUP request carries the runner's remaining speculative budget in bytes in `cursor`. That field was previously required to be 0.
- **Request trailer.** `revision` holds `n` ≤ 64 (previously required to be 0), and the body ends with `n` × LE64 executed-speculative guest PCs. The IDENTIFY window length becomes `chunk_bytes − 12 − 8n`.
- **Reply bundle.** A hit reply may carry a multi-member bundle. The member whose `entry_offset` is the demanded root is the root, and every other member is speculative (6.5). A seed-group reply uses the "does not fit" form above and continues with BATCH_LOAD.

### 11.3 Work packages and file ownership

Concurrent WPs never share a file. Tests live in new per-WP directories under `probes/code_cache/concurrency/`.

| WP | Wave | Owns (exclusive) | Depends on |
|---|---|---|---|
| **WP1 Primitives** | 1 | `host/freebsd/cc_wait.h`, `host/freebsd/code_cache_epoch.c`, `code_cache_epoch.h`; `probes/code_cache/concurrency/epoch/` | G0 |
| **WP2 Store** (Stages 1–2) | 1 | `host/freebsd/code_cache_store.c`, `code_cache_store.h`; `probes/code_cache/store/`; `probes/code_cache/concurrency/store/` | G0 (WP1 implementation at test link time) |
| **WP3 Manager core + writer** (Stage 3, Section 4) | 1 | `host/freebsd/code_cache_manager.c`, `code_cache_manager.h`, `code_cache_profile.c`, `code_cache_profile.h`; probes `manager/`, `pressure/`, `group_runtime/`, `disk_runtime/`, `cutover/worker_accept.c`, `cutover/co_load_accept.*`, `cutover/accept.py`, `contracts/layout.c`, `ledger/layout.c`; `probes/code_cache/concurrency/manager/`. Every `accept.py` source list it owns gains `code_cache_epoch.c`; WP2 and WP5 do the same for theirs. Also implements `cc_manager_post_publication` (the writer path without an endpoint), which WP10 needs | G0 (WP1 implementation at test link time) |
| **WP4 Dispatcher** (Stage 4) | 1 | `host/freebsd/code_cache_dispatch.c`, `code_cache_dispatch.h`; `probes/code_cache/concurrency/dispatch/` | G0 (WP1 implementation at test link time) |
| **WP5 Transport + identity** (Stages 5–6 product side) | 1 | `host/freebsd/worker.c`, `control_page.c`, `control_page.h`, `guest_worker.h`; `src/lkl/worker_process.c`; `probes/code_cache/transport/`, `probes/code_cache/mm/`; `probes/code_cache/contracts/CONTRACTS.txt`, `wire_vectors.json`, `api_vectors.json` (the 3.6 amendment only) | G0 (WP3 and WP4 implementations at test link time for the K-runner transport harness; claim, relay, reply-helper and snapshot units need neither) |
| **WP6 LKL change word** (Section 5) | 1 | `patches/lkl/0186-ext-user-cache-change-word.patch` (new, including its LKL header hunk) | G0 |
| **WP7 Runner retention** (R3) | 1 | `host/freebsd/runner_translator.c`, `translation_worker.c`, `translation_worker.h`, `code_cache_install.c`, `code_cache_install.h`; `probes/code_cache/cutover/runner_accept.*`, `runner_trampoline_accept.c` | G0 |
| **WP9 ELF seed parser** (M1) | 1 | `host/freebsd/code_cache_elf_seed.c`, `code_cache_elf_seed.h`; `probes/code_cache/elf_seed/` (vectors and fuzz corpus) | G0 |
| **WP10 Background translator** (M1) | 1 | `host/freebsd/code_cache_background.c`, `code_cache_background.h`; `probes/code_cache/concurrency/background/`. It calls the existing `freebsd_translation_emit_neutral` and `cc_identity_key` without editing their files | G0 (WP3 `cc_manager_post_publication` at test link time) |
| **WP8a Manager side of R1, M1 and M2** | 2 | `host/freebsd/code_cache_manager.c`, `code_cache_manager.h`, `code_cache_profile.c`, `code_cache_profile.h`; probes `manager/`, `group_runtime/`, `concurrency/manager/` (all from WP3) | WP3, WP10 |
| **WP8b Runner side of R1, M1 and M2, plus contracts** | 2 | `host/freebsd/code_cache_client.c`, `code_cache_client.h`, `translation_worker.c`, `translation_worker.h`, `code_cache_install.c`, `code_cache_install.h` (from WP7); probes `transport/transport.c` (from WP5), `cutover/worker_accept.c`, `cutover/co_load_accept.*` (from WP3), `cutover/runner_accept.*` (from WP7); `probes/code_cache/contracts/CONTRACTS.txt`, `wire_vectors.json`, `api_vectors.json` (from WP5; the R1 and M amendments, including reversal of the CONTRACTS.txt:160 graph-closure clause) | WP3, WP5, WP7 |
| **WP11 Owner module hook** (M1) | 2 | `host/freebsd/worker.c`, `guest_worker.h`, `src/lkl/worker_process.c` (from WP5); `probes/code_cache/module_seed/` | WP5, WP9, WP10 |
| **INT Integration + console** | after both waves | `Makefile` (sources, TSan lane, `concurrency/accept.py` wiring), `probes/code_cache/concurrency/accept.py`, `SPEED_HISTORY.md`, merge fixes | all |

```mermaid
flowchart LR
  G0[G0: commit CachePerf work + write frozen headers]
  subgraph W1[Wave 1 - parallel]
    WP1[WP1 primitives]
    WP2[WP2 store S1-S2]
    WP3[WP3 manager core + writer S3]
    WP4[WP4 dispatcher S4]
    WP5[WP5 transport + identity S5-S6]
    WP6[WP6 LKL change word]
    WP7[WP7 runner retention R3]
    WP9[WP9 ELF seed parser M1]
    WP10[WP10 background translator M1]
  end
  subgraph W2[Wave 2 - parallel]
    WP8a[WP8a manager side R1/M1/M2]
    WP8b[WP8b runner side R1/M1/M2 + contracts]
    WP11[WP11 owner module hook M1]
  end
  INT[INT: build, ASan/UBSan + TSan, console BusyBox cold/warm per landing]
  G0 --> WP1 & WP2 & WP3 & WP4 & WP5 & WP6 & WP7 & WP9 & WP10
  WP1 -. test link .-> WP2 & WP3 & WP4
  WP3 -. test link .-> WP5 & WP10
  WP4 -. test link .-> WP5
  WP3 --> WP8a & WP8b
  WP10 --> WP8a
  WP5 --> WP8b & WP11
  WP7 --> WP8b
  WP9 --> WP11
  WP10 --> WP11
  WP1 & WP2 & WP4 & WP6 --> INT
  WP8a & WP8b & WP11 --> INT
```

**Integration landing order.** Each landing is followed by a console BusyBox cold → warm run on a fresh `PS5_CODE_CACHE_DIR`, recorded against 35.43 s and 3.60–3.66 s:
1. WP1+WP2 (Stages 1–2).
2. WP3 (Stage 3).
3. WP6+WP5 identity part (Stage 5).
4. WP4+WP5 transport part with the 3.6 contract amendment (Stages 4+6; the first PS5 spawn; record `spawn_ns`/`start_ns`/`join_ns` and cached-stack bytes).
5. WP7 (R3).
6. R1: the R1 commits from WP8a and WP8b, with the R1 contract amendment.
7. M1: WP9, WP10, the WP11 commit, and the M1 commits from WP8a and WP8b, with the M contract amendment.
   - Land with `link_depth = 0` and run the console check.
   - Record `seed_*`, `speculative_unexecuted_bytes` and exchanges per process.
8. M2: the M2 commits from WP8a and WP8b.
   - Land with `link_depth` at its default and run the console check.
   - Then run the `D_init` × `N_link` sweep (6.6) on BusyBox and Ubuntu warm and record the chosen defaults.

WP5 delivers its identity and transport changes as separate commits so steps 3 and 4 measure separately. Each Wave 2 WP likewise delivers separate R1, M1 and M2 commits. Tests are written by each WP but run once, in INT, per the repo's agent verification policy.

### 11.4 WP briefs

**WP1 Primitives.**
- `cc_wait.h`: wraps `UMTX_OP_WAIT_UINT_PRIVATE`/`WAKE_PRIVATE` (FreeBSD/PS5) and `FUTEX_WAIT_PRIVATE`/`WAKE_PRIVATE` (Linux host), with no timeout parameter.
- `code_cache_epoch.c`: QSBR exactly as in 2.6. It has `C` reader slots (`cc_epoch_slot_acquire`) and `H` helper slots (`cc_epoch_helper_acquire`, index `C`..`C+H−1`), cache-line-padded slot records and a global epoch. Reclamation covers all `C+H` slots. `cc_epoch_retire` pushes onto a lock-free list tagged with the current epoch. `cc_epoch_reclaim` advances the epoch and frees entries older than the minimum online epoch.
- Tests: many threads enter/exit while retire and reclaim run; no object is freed while any slot that entered before its retirement is still online (ASan); TSan clean.

**WP2 Store (Stages 1–2).**
- cdb: `s->current` becomes an atomic pointer; leases become the generation with an atomic reader count; there is no `s->lock` and no `malloc` on lookup/candidate/scan/release; generations are retired through `cc_epoch_retire` and `munmap`ped at zero readers.
- Journal: a segmented, never-moving index with atomic bucket heads, published (release) only after `pwrite`. Queries and `cc_store_journal_read` become lock-free `pread` + SHA. `journal_flush_locked` moves under a writer-side `journal_sync_lock`. On-disk formats and recovery are unchanged.
- Tests: the Stage 1 and Stage 2 rows of section 7, plus the existing `store/` suites migrated to `cc_store_config.epoch`.

**WP3 Manager core + writer (Stage 3, Section 4).**
- `m->lock` is removed from reads. Readers use a fixed-size RAM index with acquire/release chains, `refs`/`DEAD` leases and a CLOCK `referenced` bit.
- A writer thread fed by an MPSC queue owns every mutation. It handles PUBLISH chunks: copy → markers → validate → dedup → index → `DONE` → reply → journal.
- Per-slot observation rings and stats; profiles are writer-owned arrays published as snapshots; journal/cdb hit promotion; `pending_bytes` is an atomic budget.
- Delete the job queue, `service()`, `cc_manager_submit`/`endpoint`/`cancel`, and the `complete`/`kick`/`source_*` ops. Migrate every owned probe to `cc_manager_serve`/`cc_manager_post_write`.
- Tests: Stage 3 rows (a)–(e).

**WP4 Dispatcher (Stage 4).**
- Implement `code_cache_dispatch.c`: eventcount loop (3.1a); ready list and done list; FIFO deferred list; `C` epoch slots; joinable spawn-per-read with stack `S` and signals blocked; `pthread_create` failure keeps the read deferred; stats counters.
- Measure the serve path's stack high-water mark and set `S` (3.5).
- Tests: the Stage 4 row, including the wake test, driven through `cc_dispatch_ops` with simulated runners and a stub serve.

**WP5 Transport + identity (Stages 5–6 product side).**
- Implement `freebsd_control_claim` with a kind mask. The owner's `freebsd_control_wait_event` uses `ALL_BUT_CACHE`.
- Doorbell drivers relay CACHE parks with `cc_dispatch_push`, then disarm; the replier re-arms them (3.1).
- Implement `cc_dispatch_ops` and `cc_manager_ops` in `worker.c`:
  - the claim;
  - `serve`: snapshot lookup → `cc_manager_serve` → the reply helper;
  - the reply helper: `worker_cache_deliver` logic under `resume_lock` + `transaction_lock` + barrier;
  - `read_request`;
  - `bounce` to the owner.
- Per-worker atomic pins replace `worker_cache_routes_lock`. Delete `worker_cache_event`'s submit path and the owner's deliver call.
- Identity (separate commit): the owner publishes a per-VM `cc_source_snapshot` at activation and at every `worker_cache_advance`; the per-VMA external memo uses `lkl_ext_user_cache_change_word`.
- Contracts: the 3.6 amendment only (WP8b owns the R1 and M amendments in Wave 2).
- Tests: the Stage 5 and Stage 6 rows (`transport/`, `mm/cache_barrier.c` with K concurrent read threads).

**WP6 LKL change word.**
- A new LKL patch. Pinning a file through `lkl_ext_user_cache_pin_file` attaches a per-inode change word that lives as long as the pin. An fsnotify mark (`FS_MODIFY|FS_ATTRIB`) and the `i_version` increment path both bump it with release ordering.
- Export `lkl_ext_user_cache_change_word(file_id)` returning a stable pointer the host can read.
- Tests: an LKL unit check that write/truncate/chmod on a pinned file bumps the word and an unrelated file does not; the pin-release lifetime is checked under ASan.

**WP7 Runner retention (R3).**
- `runner_translator_reimage` (`runner_translator.c:1445`) stops destroying the translation worker and domain at the fork-child boundary. The child keeps them, with worker-private RX storage re-authenticated for the child.
- At REIMAGE, FILE-module domain entries whose module digest matches a mapping in the new image are kept as non-executable candidates. On first dispatch they are revalidated by full source-byte comparison, as a LOOKUP hit is, before they become executable. Everything else is destroyed as today.
- Tests: `cutover/runner_accept` fork/reimage cases: a retained hit after fork; a revalidated candidate after reimage; a changed-bytes candidate rejected; no retained entry executes without validation.

**WP9 ELF seed parser (M1).**
- Implement `cc_elf_seeds` over a read callback. It extracts, in this order:
  - `e_entry`;
  - `DT_INIT`/`DT_INIT_ARRAY`/`DT_PREINIT_ARRAY`;
  - defined `STT_FUNC` symbols in `.dynsym`;
  - the module's own PLT stubs;
  - `.eh_frame_hdr` FDE initial locations;
  - the executable `PT_LOAD` segments.
- Offsets are in `cc_source_info.image_offset` coordinates. ELF32 and other machines are rejected, and output is capped by count.
- Every read is bounds-checked, every loop is capped, and malformed input yields `CC_BAD_FORMAT` with no seeds.
- Tests: hand-built ELF vectors (static, PIE, shared library, stripped, no `.eh_frame_hdr`) and a truncation/corruption fuzz corpus under ASan/UBSan.

**WP10 Background translator (M1).**
- One low-priority thread with a bounded, deduplicating MPSC queue (`cc_bt_enqueue` never blocks).
- An LRU module text cache keyed by module digest (`cc_bt_text_insert` copies).
- For each item:
  - take the window (≤ `CC_MAX_WINDOW`) from the text cache;
  - run `freebsd_translation_emit_neutral` with the item's emit flags, using its own decoder and scratch;
  - compute the key with `cc_identity_key` from the item's mapping;
  - call `cc_manager_post_publication`.
- Stats as frozen.
- Tests: output byte-identical to a runner-path emission of the same window and flags; a full queue drops and counts; destroy with a busy queue joins cleanly; TSan clean.

**WP8a Manager side of R1, M1 and M2.**
- R1 commit: `cc_manager_serve`'s IDENTIFY performs the lookup with the key it just computed and returns the frozen R1 reply.
- M1 commit:
  - the writer-maintained module catalog per `(ns, module digest)`, published as snapshots;
  - profile roots fed from `cc_manager_post_static_seeds` (`CC_PROFILE_ROOT_STATIC`) and from executed-speculative trailers;
  - writer-built, debounced seed groups: the multi-source BFS of 6.2, with a visited set, level-by-level order, and stopping at the first of `seed_depth`/`seed_max_nodes`/`seed_bytes`;
  - in serve: the `cc_image_state.seeded` CAS, then the seed-group reply;
  - catalog misses sent to `cc_bt_enqueue`;
  - `cursor` treated as the speculative budget.
- M2 commit: read-side BFS of 6.3 (visited set, level-by-level order, stopping at the first of `link_depth`/`link_max_nodes`/`link_bytes`/budget; `sent_filter`; `PENDING` nodes expanded but not loaded). Per-walk stop-reason counters. Delete `maybe_group`/`persisted_group` and the `code_cache_manager.c:790-791` no-graph comment.
- Tests: the R1, M1 and M2 manager rows of section 7.

**WP8b Runner side of R1, M1 and M2, plus contracts.**
- R1 commit: the fused resolve in `code_cache_client.c`; `translation_worker.c` makes a warm hit one exchange, with BATCH_LOAD only past one chunk.
- M1 commit:
  - per-member speculative install validated against live memory by `memcmp`, dropping only mismatching members (replacing the singleton rollback);
  - the per-process speculative budget with first-execution accounting in `code_cache_install.c` (domain dispatch lookup and link resolution);
  - budget reported in `cursor`;
  - executed-speculative trailer (≤ 64 PCs);
  - exit counters (`speculative_unexecuted_bytes`, installed footprint).
- M2 commit: none beyond the M1 runner mechanics, except tests.
- Contracts: R1 and M amendments to CONTRACTS.txt (including reversing the :160 "no outgoing graph closure" clause), `wire_vectors.json` and `api_vectors.json`.
- Tests: the runner rows of R1, M1 and M2, plus migrated probe callers.

**WP11 Owner module hook (M1).**
- `worker_cache_module_mapped()`, called from the snapshot builder for each new FILE executable VMA:
  - run `cc_elf_seeds` through the pinned-file read (LKL external `pread` or runtime source read), once per module version and memoized by digest;
  - call `cc_manager_post_static_seeds`;
  - while the owner is idle, read the executable segments once and call `cc_bt_text_insert`.
- Create and destroy `cc_bt` alongside the manager, and `cc_manager_set_background`.
- Allocate a `cc_image_state` per VM, reset at REIMAGE, and pass it and the module digest in every `cc_serve_request`.
- Read the `LKL_CODE_CACHE_*` knobs (6.6).
- Add the per-process M1/M2 metrics to the exit records.
- Tests: `probes/code_cache/module_seed/`: one seed per (image, module) across concurrent threads; an unexecuted library costs nothing; reimage resets `seeded`; a warm run performs no ELF parse (persisted static roots).

**INT Integration + console.**
- Wire the new sources and the TSan lane into `Makefile`/`code-cache-host-accept`, and add `probes/code_cache/concurrency/accept.py`.
- Build `env RUNNER_LOCAL_TRANSLATION=1 PS5_CODE_CACHE_DIR=<fresh> make ps5-console-stages`.
- Run ASan/UBSan and TSan host lanes once.
  - The TSan lane launches each test binary under `setarch $(uname -m) -R <binary>`. This host's high-entropy ASLR otherwise fails with "FATAL: ThreadSanitizer: unexpected memory mapping". `setarch -R` turns off ASLR for that one process only; system settings are not changed.
  - Tests that need Capstone use the repo's pinned Capstone include and library paths from the `Makefile`.
- Land in the order of 11.3, with a console BusyBox cold/warm run after each landing. Record guest seconds, manager counters, `spawn_ns`/`start_ns`/`join_ns` and cached-stack bytes in `SPEED_HISTORY.md`.
- Follow the REPO_RULES console-safety rules throughout.
