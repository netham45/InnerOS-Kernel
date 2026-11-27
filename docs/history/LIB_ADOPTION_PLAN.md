# Code cache on the `fc979ca` runtime: LMDB, Concurrency Kit, TLSF

**Base.** The runtime as of `fc979ca` ("Roll back runtime to pre-W0 7a0183b"), restored by the RevertTo3s commit. On that runtime BusyBox completes 545 calls in 3.60–3.66 guest seconds, and Ubuntu reaches journald at 73.273 s and network.target at 323.969 s with 311,860 calls (`SPEED_HISTORY.md:7-9,49,281-282`). The cache is new code written on that base. Nothing from the abandoned `code_cache_*` branch is restored; it is reference only.

All line numbers below are from `git show fc979ca:<path>`.

## 1. The user's spec and binding rules

The spec:
- A new manager manages the process code cache.
- The manager keeps relevant code in RAM and stores translations on disk, to be recalled on demand.
- Entries are rebased to be neutral and stored in a hashmap.
- When an entry loads, related entries are identified and tracked, and all of them load together.
- "They drop their local cache, they get an API to talk to the cache worker." The hashmap may be a memory-mapped file whose residency the kernel manages.
- The manager is a supervisor thread.

The rules:
- **The manager is a hashmap.** It looks in RAM first and reads disk only on a RAM miss. A disk read is promoted to RAM.
- **Zero locks on the read path.** This covers runner request → manager reply → runner wake, and the runner's dispatch and lookup. Writers may lock among themselves, but readers never wait on writers.
- **No benchmarks before the code works.** Order: correctness, then one plain PS5 functional cold-then-warm run, then benchmarks.
- **Testing:** targeted checks only, each about 2 minutes or less, run in the background. Never the full host suite.
- **Memory:** effectively unlimited. There is no eviction and no pressure reclaim.
- **Disk sync:** the store syncs to disk continuously while running (REPO_RULES "Runtime cache sync"). Only the manager maps the store (REPO_RULES "Cache manager concurrency").

## 2. What `fc979ca` has

| Topic | Fact |
|---|---|
| Translation mode | `RUNNER_LOCAL_TRANSLATION` (RLT), `Makefile:352`, `ps5/build-console-stages.sh:23`, `ps5/env/run:66`. It defaults to 0, but the 3.6 s baseline ELF was built with RLT=1 (`SPEED_HISTORY.md:281`). |
| Runner translator | One `freebsd_translation_worker` per runner LWP: `rt_slots[]`, `runner_translator.c:143-160`, created in `rt_worker` (`:1198`). Each worker owns its islands, context, dispatcher and dispatch table (`translation_worker.c:283-292`, `new_island` `:2104`). |
| Miss path | dispatcher `.Ldiscovery` (`translation_dispatch.S:1202`) → `runner_trampoline_park` → `local_enter` → `runner_translator_resolve` (`runner_translator.c:1604`) → `rt_resolve_on_stack` (`:1496`) → `freebsd_translation_worker_resume` (`translation_worker.c:6225`) → `resolve_block` (`:4267`) |
| Local caches the user wants dropped | All in `translation_worker.c`, process-global, under the named spinlocks `rt_lock` (`:182-220`): `record_cache` (`:364`), `page_image_cache` (`:325`), `source_identity_cache` (`:406`), the format-10 persistent record file (`:351`, `:1008-1211`) and `recycled_worker` (`:615`). The runner sizes them with `RT_SOURCE_CACHE_SLOTS`, `RT_RECORD_CACHE_BYTES` and `RT_PAGE_IMAGE_CACHE_BYTES` (`runner_translator.c:49-51`). |
| Neutral relocation | Already typed: `struct freebsd_translation_relocation {addend, offset, next_offset, kind, width}` with the five kinds `TRANSLATION_RELOC_{RELATIVE_GUEST, RELATIVE_EXECUTION, RELATIVE_DISPATCHER, ABSOLUTE_GUEST, ABSOLUTE_EXECUTION}` (`translation.h:222-240`). The rebase is `freebsd_translation_relocate` (`translation_emit.c:1635`). The context is reached through GS, so it is never relocated. Chaining is off: `exit_direct_link_safe` is always false (`translation_emit.c:335,1533,1601`). |
| Group install precedent | `install_page_image` (`translation_worker.c:3710`) installs every block of a source page in one batch through `publish_code_batch` (`:3383`). |
| Source window | 8 KiB from `pc & ~4095` (`RECORD_CACHE_SOURCE_BYTES`, `:66`), fetched by `rt_fetch` (`runner_translator.c:881`). Today it is SHA-256'd on every miss (`authenticate_source_page`, `translation_worker.c:4329`). |
| Runner heap | `rt_malloc` (`runner_translator.c:303`): power-of-two small classes plus a **linear first-fit `large_free` list**, all under one spinlock. `rt_heap_ensure` takes that spinlock on **every resolve** (`:466`). |
| Other runner read-path locks | `rt_apply_pending` takes the slot's `pending_lock` (`:1239`). `rt_private_ranges` takes `rt_ranges.lock` (`:1032`); `freebsd_translation_worker_sync_ranges` calls it on every resolve. |
| JIT memory | Bump cursor per island. 16 MiB islands placed through `RUNNER_EVENT_ISLAND`, within `ISLAND_REACH` 0x70000000 of the guest PC (`translation_worker.c:28`). RW/RX aliases come from `runner_trampoline_local_code_map` (`runner_trampoline.c:1718`; PS5 JIT objects). Retired pages go `PROT_READ` and are never reused (`:6905`). `flush_code_storage` drops everything on ENOMEM (`:6169`). |
| Transport | A per-LWP memfd control mapping (`freebsd_control_page_create`, `control_page.c:674`) holding `struct runner_control_page` and 16×64 KiB bulk slots. Waits use `_umtx_op` `UMTX_OP_WAIT_UINT`/`WAKE` on shared words: runner `raw_umtx` (`runner_trampoline.c:1963`), supervisor `wait_state` (`control_page.c:585`). The **event path is locked**: `guest_worker->resume_lock` (`worker.c:792`), `channel->transaction_lock` (`control_page.c:523`) and the doorbell `process->lock`/`process->work` condvar (`src/lkl/worker_process.c:3148-3198`). |
| Supervisor threads | `pthread_create` sites such as `retirement_reaper` (`src/lkl/worker_process.c:5439`, stopped at `:5874`). |
| Module identity | None on the runner (`host.source` unset). In external-user mode the supervisor's identity is the LKL physical-backing offset, `{device=source_id, inode=1}` (`worker.c:10134-10148`). There is no build-id parsing and no XXH3 anywhere. |
| Fork and exec | `fork_child_enter` and exec both call `runner_translator_reimage` (`runner_trampoline.c:3101,3499`). Every fork child starts cold. |

## 3. Architecture

```mermaid
flowchart LR
  subgraph Runner LWP
    D[dispatcher table probe] -->|miss| R[rt_resolve_on_stack]
    R --> W[worker mirror lookup]
    W -->|miss| C[ccc_load: page window digest]
    C -->|reply| I[install_cache_group → publish_code_batch]
    C -->|empty| E[decode/emit] --> P[ccc_publish → publish ring]
  end
  C -- mailbox + bell, umtx --> RD[ccm reader threads ×4]
  RD -->|ck_ht_get_spmc| RAM[(RAM groups)]
  RD -->|RAM miss: mdb_get/cursor| L[(LMDB)]
  RD -->|promote/learn: ck_ring mpsc| WR[ccm writer thread]
  P -- publish ring --> WR
  WR --> RAM
  WR -->|batched txn, sync ≤100 ms| L
```

### 3.1 Manager: supervisor threads

- **Files:** new `host/freebsd/code_cache_manager.c/.h` (`ccm_*`) and `host/freebsd/code_cache_store.c/.h` (`ccs_*`, the LMDB wrapper).
- **Threads:** one `ccm_writer_main` and `CCM_READERS` (4) `ccm_reader_main`. `ccm_start` is called next to the `retirement_reaper` start in `lkl_worker_process_run` (`src/lkl/worker_process.c:5439`), which runs after the zygote fork, so the supervisor is never forked with threads. `ccm_stop` sits next to `retirement_reaper_stop` (`:5874`): it drains the publish rings, commits, and runs `mdb_env_sync`.
- **Store location:** `lkl_config_get("LKL_CODE_CACHE_DIR")`, with the PS5 default `/data/lkl-cache`. The environment directory is `<dir>/<namespace-hex>/`, one directory per namespace. Old namespaces are left alone.
- **Reader threads** serve LOAD. Each one:
  - claims pending mailboxes from the bell bitmap;
  - inside `ck_epoch_begin`/`ck_epoch_end` on its own record, does `ck_ht_get_spmc` on `ccm_groups` and copies the group and its followers into the mailbox reply area;
  - on a RAM miss, reads LMDB with a per-thread read transaction (`mdb_txn_renew`, cursor `MDB_SET_RANGE` over the group prefix, `mdb_txn_reset`), replies from those bytes, and enqueues a PROMOTE (the built group, or a negative group) to the writer with `ck_ring_enqueue_mpsc`. A full ring drops the promotion and counts it; the reader never waits.
  - LMDB registers the reader slot once, at thread start, with a dummy `mdb_txn_begin(MDB_RDONLY)` followed by a reset. After that, `mdb_txn_renew` takes no lock.
- **The writer** is the only thread that mutates `ccm_groups`/`ccm_entries`, through `ck_ht_put_spmc`/`ck_ht_set_spmc`. It:
  - drains the PROMOTE/LEARN/REJECT ring and every runner publish ring;
  - deduplicates entries with `ccm_entries`;
  - adds members and followers by copy-on-write of the group's member and follower arrays, publishing them with `ck_pr_store_ptr` and retiring old arrays with `ck_epoch_call`. It polls with `ck_epoch_poll`; it never calls `synchronize` in its loop;
  - does one LMDB `put` per new entry, window or follower inside a batched write transaction (`MDB_NOSYNC`), commits whenever a batch is non-empty, and calls `mdb_env_sync` at most every 100 ms;
  - **when it creates a RAM group in response to a publish, it first reads that group's disk members**, so a RAM group is always a superset of the disk group. That is what makes a RAM hit authoritative: a RAM hit never touches disk.

### 3.2 Transport: `fc979ca`'s shm and umtx, made lock-free

The cache does **not** use the runner event protocol: `resume_lock`, `transaction_lock` and the doorbell condvar stay off this path. Two new pieces of shared memory carry it.

**1. Per-LWP mailbox.** Appended to the existing control memfd after the bulk slots. Owned by `control_page.h`; `RUNNER_CONTROL_VERSION` goes 30 → 31.

```c
struct runner_cache_mailbox {           /* in the control mapping */
    _Atomic uint32_t state;             /* IDLE, REQUEST, REPLY: the umtx word */
    uint32_t index;                     /* manager mailbox index, set by supervisor */
    struct runner_cache_request request;/* kind LOAD|CONTINUE, page_va, digest[16],
                                           decode_flags, window_len, anchor_digest[16],
                                           anchor_delta, cursor */
    struct runner_cache_reply reply;    /* status, group_count, bytes, more, cursor */
    uint8_t reply_area[RUNNER_CACHE_REPLY_BYTES];        /* 4 MiB */
    struct ck_ring publish_ring;        /* SPSC: this LWP -> writer */
    struct ck_ring_buffer publish_slots[256];            /* {offset,len} */
    uint8_t publish_area[RUNNER_CACHE_PUBLISH_BYTES];    /* 4 MiB circular */
};
```

**2. Process-wide bell object.** `memfd_create("lkl-code-cache-bell")` is created by `ccm_start` and mapped RW `MAP_SHARED` by every runner, as the new `RUNNER_CACHE_FD 9` (`runner_protocol.h`). It holds:
- `_Atomic uint32_t reader_bell, writer_bell, readers_sleeping, writer_sleeping`;
- the bitmaps `load_pending[CCM_MAX_MAILBOXES/64]` and `publish_pending[...]`.

The fd travels like `RUNNER_CODE_FD`: through the zygote fd mask (`zygote_client.c:629`), `stage_descriptors` (`runner_zygote.c:445`), `send_fork_descriptors` (`control_page.c:2124`), and the dup2 in `fork_child_enter` (`runner_trampoline.c:3178`).

**Request:**
1. The runner fills `request` and stores `state = REQUEST` (release).
2. It sets its bit with `atomic_fetch_or(&load_pending[i/64], bit)`.
3. If `readers_sleeping` is set, it increments `reader_bell` and calls `UMTX_OP_WAKE`.
4. It spins `RUNNER_CONTROL_SPIN_LIMIT` (256) times, then calls `raw_umtx(&mb->state, UMTX_OP_WAIT_UINT, REQUEST)`.

**Reply:**
1. A reader claims bits with `atomic_exchange` on whole bitmap words, so each mailbox has exactly one server.
2. It writes the reply, stores `state = REPLY` (release), and calls `UMTX_OP_WAKE`.
3. An idle reader increments `readers_sleeping`, rechecks the bitmaps, then waits on `reader_bell`.

Publish works the same way: `ck_ring_enqueue_spsc` into the LWP's own ring, then `publish_pending`, then a wake on `writer_bell` only if `writer_sleeping` is set. **Publishing never blocks and never drops.**
- If the ring or area is full, the runner appends the encoded entry to its per-LWP overflow log in the shared control memfd, past the mapping, with `pwrite`. The supervisor drains it with `pread`.
- A failed write is fatal and reported, never silent.
- The writer only ingests into RAM. A separate persister thread batches LMDB commits and syncs, so commits never stall ring draining.

(Main amendment after measuring `7c00d8e`: blocking backpressure cost 0.70 s of cold.)

**Mailbox lifetime:**
- `freebsd_control_page_create` calls `ccm_mailbox_register(page)`, which publishes the supervisor-side pointer into `ccm_mailboxes[]` with a release store.
- `freebsd_control_page_destroy` (`control_page.c:906`) first calls `ccm_mailbox_retire(index)`: store NULL, then `ck_epoch_synchronize` on a retire record guarded by a writer-side mutex. Only then does it unmap.
- Readers load the pointer inside their epoch section. The destroy path waits for readers; readers never wait for it.

### 3.3 Runner: the local caches go, the API comes in

**The API** lives in new `host/freebsd/code_cache_client.c/.h`, built freestanding like `runner_translator.c`. It provides `ccc_load`, `ccc_continue` and `ccc_publish`, and is reached through two new `freebsd_translation_host` callbacks, `cache_load` and `cache_publish`. `rt_worker` (`runner_translator.c:1198`) sets them. In RLT=0 they are NULL, which means uncached.

**`resolve_block` (`translation_worker.c:4267`)**, for a miss at `pc` with `page = pc & ~4095`:
1. **Skip the manager if this page has already been asked.** A per-LWP memo (open-addressed, owned by the LWP, holding `{page, digest}`) records the pages already asked. If `page` is in it, go straight to step 5. `freebsd_translation_worker_invalidate` drops the memo entries for the pages it retires, so changed code is asked for again. The memo is not a translation cache; it only records "already asked".
2. **Hash the window.** Fetch the 8 KiB window exactly as `authenticate_source_page` does today, and compute `XXH3_128bits` over `(LE32 len ‖ bytes)`. This replaces the SHA-256.
3. **Ask the manager.** Call `ccc_load(page, digest, decode_flags, anchor)`; anchors are defined in §5.4. On `reply.more`, call `ccc_continue` after installing each chunk.
4. **Install the reply with `install_cache_group`**, a new function modelled on `install_page_image` (`:3710`). For each group in the reply:
   - Compute `page' = page + delta`.
   - When `delta ≠ 0`, fetch `page'`'s window and `memcmp` its length and bytes against the group's stored window. On a mismatch, skip the group, count it, and queue a REJECT.
   - Record `page'` in the memo.
   - For every member not already in this worker's table:
     - allocate with TLSF in an island within reach of `page'`;
     - copy the code;
     - apply the fixups with `cce_install` (§5.3);
     - build the `cached_block`, exits and PC map from the per-worker metadata arenas;
     - stage the block in the publication batch.
   - **Then make the whole reply visible with one `publish_code_batch`.** That one call is the single step in which the group installs. Any member whose install fails is freed back to TLSF before publication.
5. **Translate on a miss.** If `pc` is still unresolved, run the existing decode/emit. On success, call `ccc_publish(cce_neutralize(block))`, adding the window bytes the first time this LWP publishes for that page.

**Deleted (clean cutover, nothing left behind):**
- `record_cache_*` (`translation_worker.c:138-1470`), together with the persistent format-10 file and its `LKL_TRANSLATION_RECORD_CACHE` use (including the `Makefile:297` probe);
- `page_image_*` and `install_page_image` (`:2761-2850`, `:3587-3800`);
- `source_identity_cache` and `source_content_fingerprint` (`:4019-4116`);
- `recycled_worker`, `freebsd_translation_worker_publish_cached` and `freebsd_translation_worker_cached_count`;
- the static SHA-256 (`:714-797`);
- `RT_SOURCE_CACHE_SLOTS`, `RT_RECORD_CACHE_BYTES`, `RT_PAGE_IMAGE_CACHE_BYTES`, and the runtime fields `source_cache_slots`/`record_cache_bytes`/`page_image_cache_bytes`;
- the record-cache counters in `struct freebsd_translation_counts` (`translation_worker.h:87`). They are replaced by `cache_loads`, `cache_load_ns`, `groups_installed`, `entries_installed`, `group_rejects`, `publishes` and `publish_dropped`.

**What stays per-LWP and unchanged:** the islands, context, dispatcher, dispatch table, stop recovery, page-granular `PROT_READ` retirement on invalidation, and fork/exec reimage. A fork child now starts warm from the manager instead of cold.

**Mode:** RLT=1 becomes the default in `Makefile:352`, `ps5/build-console-stages.sh:23` and `ps5/env/run:66`, matching the baseline ELF. The supervisor-translator path (RLT=0) is not removed (that is TRANSLATOR_IN_WORKER step 4, out of scope). It loses the deleted caches and runs uncached.

### 3.4 Read-path lock audit (the acceptance list)

| Step | `fc979ca` | Planned |
|---|---|---|
| Dispatcher probe | lock-free | unchanged |
| `rt_heap_ensure` per resolve | `rt_heap.lock` | atomic loads of `wanted`/free bytes; growth stays writer-side |
| `rt_apply_pending` | `pending_lock` | `ck_ring_dequeue_spsc` per slot (the projection LWP is the only producer); overflow sets an atomic `pending_all` |
| `rt_private_ranges` per sync | `rt_ranges.lock` | immutable range snapshot published by pointer; readers run inside the LWP's `ck_epoch` section; writers (`rt_range_add`/`remove`) keep the spinlock and retire old snapshots with `ck_epoch_call` |
| Mirror lookup and memo | lock-free | lock-free |
| Request, reply, wake | (no cache) | atomics plus umtx only (§3.2) |
| Manager lookup | (no cache) | `ck_epoch` section, `ck_ht_get_spmc`, renewed LMDB read txn |

Writer-side locks that stay: island reservation (an event round trip), the TLSF heap lock, `runner_jit_lock`, the LMDB write txn and the mailbox retire mutex. None is reachable from a reader.

## 4. Libraries

| Library | Where | Use |
|---|---|---|
| **LMDB** 0.9.x (`vendor/lmdb/{mdb.c,midl.c,lmdb.h,midl.h}`) | supervisor only | `code_cache_store.c`. Built with `-DMDB_USE_ROBUST=0` because the PS5 has no `pthread_mutexattr_setrobust`. One process opens the environment. |
| **Concurrency Kit** 0.7.x (`vendor/ck/`, pregenerated `ck_md.h` for x86_64) | supervisor and runner | **`ck_ht`** (`CK_HT_MODE_BYTESTRING`, MurmurHash64A seed) for the manager's exact lookups: `ccm_groups` (key: digest‖flags) and `ccm_entries` (key: digest‖flags‖offset, the exact neutral guest root). **`ck_epoch`** for manager reader sections and COW retirement, and for the runner's range snapshots. **`ck_ring`** where a queue exists: the runner's per-slot invalidation (SPSC), the per-LWP publish ring (SPSC, cross-process, single producer, so a dying producer cannot stall anyone), and readers → writer (MPSC, in-process). |
| **TLSF** (`mattconte/tlsf`, pinned commit) | runner | **JIT:** one `tlsf_create_with_pool` per code island over its RW alias; RX = RW − `ISLAND_BYTES`. It replaces the island bump cursor (`translation_worker.c:4504-4600`). `tlsf_memalign(16)`, with a retry at 16 KiB alignment so a small block never crosses a 16 KiB page. On ENOMEM a new island is added; `flush_code_storage` is deleted. Retired `PROT_READ` pages are never freed back, as on `fc979ca`. `tlsf_free` is used only for install rollback. **Heap:** `rt_malloc`/`rt_free`/`rt_realloc` become one TLSF instance, with `tlsf_add_pool` per `rt_heap_grow` chunk. This removes the linear `large_free` scan. Define `tlsf_assert` as `__builtin_trap`. |
| **xxHash** v0.8.3 (`vendor/xxhash/xxhash.h`, `XXH_INLINE_ALL`) | both | XXH3-128 window digests, XXH3-64 value checksums. |

**Runner build constraints:** the vendored C in the runner (`ck_epoch.c`, `ck_ht.c`, `tlsf.c`) is compiled with `TRANSLATOR_CORE_CFLAGS` (`-fno-stack-protector`) and must pass `scripts/check-translator-symbols.sh`, the same as `runner-translator.o` (`Makefile:526-528,620-624`). PS5 compile lines are added to `ps5/build-console-stages.sh` at `:127-142`.

**Pinning:** each library is pinned in `sources.lock.json` using the `qrcodegen` entry schema (`name, version, tag, git_commit, license, source_urls, vendored{path: sha256}`), and `scripts/verify-xterm-assets.py` checks the new entries.

## 5. Data model

### 5.1 Namespace

`CODE_CACHE_NAMESPACE` is a 16-byte XXH3-128, generated at build time over:
- `translation_emit.c`, `translation_worker.c`, `translation.h`, `translation_dispatch.{c,S}`, `x86_decoder.{c,h}` and `code_cache_entry.{c,h}`;
- the compiler identity and flags.

It is passed as `-D` to the supervisor and runner builds, in both `Makefile` and `build-console-stages.sh`. It names the environment directory, so a change of translator gives a fresh store, with no in-store versioning.

### 5.2 Keys: module identity, offset, source bytes

**There is no stable module identity on `fc979ca`.** The runner has none. In external-user mode the supervisor only has the physical-backing offset (`worker.c:10134-10148`). So **the module identity is the content of the source window:**

```
group key  G = XXH3_128(LE32 window_len ‖ window bytes) ‖ LE64 decode_flags   (24 B)
entry key  E = G ‖ LE16 root offset in the 4 KiB page                          (26 B)
```

- **Correctness rests on the exact bytes,** as REPO_RULES "Module identity" requires. Each group stores its window bytes once, and the runner `memcmp`s them against the current bytes before installing.
- **No whole-module hashing:** only the 8 KiB window that missed is hashed, once per LWP per page.
- **Same content, same group:** identical code at any address, in any process or run, maps to the same group.
- **ELF build-id** cannot be read without new LKL plumbing. It would only add a prefetch hint, so it is out of scope.

### 5.3 Neutral entry and typed fixups

The codec is new `host/freebsd/code_cache_entry.c/.h` (`cce_*`), freestanding, shared by runner and supervisor.

```c
struct cce_header {                  /* little-endian, 48 B */
    uint32_t magic, total_bytes;     /* "CCE1" */
    uint16_t root_offset, guest_len; /* guest_start - page, guest_end - guest_start */
    uint32_t code_size;
    uint16_t pc_count, reloc_count, exit_count, flags;
    uint32_t exit_offsets[2], exit_stub_offsets[2];
    uint64_t checksum;               /* XXH3_64 of everything after the header */
};
/* followed by: code[code_size] with every relocated field zeroed,
   struct freebsd_translation_pc[pc_count] (guest_pc stored as guest_start-relative),
   struct freebsd_translation_relocation[reloc_count] (kind/width/offset/next_offset/addend) */
```

**Fixup bases.** The fixups are exactly the five `TRANSLATION_RELOC_*` kinds, with these bases:

| Kind | Base |
|---|---|
| `*_GUEST` | the installed guest root |
| `*_EXECUTION` | the installed execution PC |
| `RELATIVE_DISPATCHER` | the island dispatcher; `addend` selects enter, `memory_enter_offset` or `memory_post_offset` |

For relative fields, the value is `base + addend − (execution + next_offset)`, using checked width arithmetic.

**Functions:**
- `cce_neutralize(block, guest_start, execution, dispatch)` serializes a block.
- `cce_install(entry, guest_root, execution, island dispatch, out block, code_rw)` copies the code and patches every field. It replaces `relocate_block` for cache hits.
- `cce_validate` checks bounds, counts against `translation.h` maxima, the checksum, and that fixups do not overlap.

**Entries that are not cacheable:** an entry whose source is not inside its 8 KiB window, or one that cannot be represented, is not published.

### 5.4 Groups: what loads together

1. **Page group.** Every entry rooted in the same 4 KiB page, with the same window bytes and decode flags. One LOAD returns the whole group.

2. **Followers.** These are learned co-demand, per anchor.
   - **Choosing the anchor:** each LWP keeps up to 8 anchors `{page, digest}`. The first LOAD of an LWP after exec, fork or thread start becomes an anchor. A later LOAD whose page lies within ±256 MiB of an anchor carries `(anchor_digest, delta)`; otherwise the page becomes a new anchor. This separates the PIE executable from the mmap region.
   - **Recording:** the reader turns `(anchor, delta, G)` into a LEARN for the writer.
   - **Serving:** the reply to an anchor's LOAD includes every follower group with its `delta`, chunked through `more`/`cursor`.
   - **Validation:** the runner validates every follower by exact window bytes at `page + delta`. Under ASLR a cross-module delta fails, and the REJECT deletes that follower. A follower page that can't be fetched yet, or a short window, is **skipped, not rejected**; only a verified byte mismatch rejects (`daebef1`).
   - **Expected warm cost:** about one LOAD per process for static BusyBox, and about one per module region for dynamic programs. There is no control-flow graph walk.

3. **Install:**
   - **Anchor group:** its valid members are staged, then made visible together by one `publish_code_batch` (§3.3, step 4).
   - **Followers: load eagerly, install lazily.** Follower groups received in the same reply are validated and kept as neutral entries in a per-process RAM table keyed by guest root. A follower root is JIT-installed only on its first demand, from that table, with no further LOAD.
   - **Island selection:** TLSF tries every reachable existing island before a new one is reserved; the island cursor is a high-water mark only, never an eligibility gate.

   (Main amendment after the `daebef1` warm island exhaustion; implemented in `231c959`.)

### 5.5 RAM and LMDB layout

- **RAM:**
  - `struct ccm_group {key G; window bytes; on_disk_checked; members → immutable array of struct ccm_entry *; followers → immutable array of {delta, struct ccm_group *}}`.
  - Entries and groups are never freed; there is no eviction. Only the COW arrays are retired through `ck_epoch`.
  - A negative group (no members, `on_disk_checked`) makes a repeat miss a RAM hit.
- **LMDB DBs** (one environment; `mdb_env_set_mapsize` starts at 4 GiB, the size P0.2 proved on the PS5, and grows on `MDB_MAP_FULL` at the writer's quiescent point, so there is no disk cap. Main changed this from the planner's 64 GiB after the P4 cold failure, `1cfab4b`):

  | DB | Key → value |
  |---|---|
  | `window` | G → window bytes plus XXH3-64 |
  | `entry` | E → neutral entry (§5.3). A group read is one `MDB_SET_RANGE` cursor over prefix G. |
  | `follow` | anchor G ‖ LE64 delta ‖ follower G → empty |
  | `meta` | namespace, format version |

  Every publish, learn or reject is one `put` or `del`. Nothing is rewritten, so seed-group rebuilds do not occur.
- **Corruption:**
  - If `mdb_env_open` returns `MDB_INVALID`/`MDB_CORRUPTED`/`MDB_VERSION_MISMATCH`, rename the directory to `<ns>.quarantine.<ts>` and create a new one.
  - A value checksum mismatch counts `integrity_failures`, enqueues a delete, and is treated as absent.
- **Durability:** losing up to 100 ms of unsynced publishes in a crash is acceptable. LMDB commits are atomic.

## 6. Phases

Each phase lands as its own commits with an explicit pathspec. Each check is targeted, ≤2 min, and run in the background. **No VMs** (a standing user rule). Every check is either a host binary in the `probes/*.c` + `build/<name>` + `probe-*-host` pattern (`Makefile:513-515`), built once with `-fsanitize=address,undefined` and, where threads are involved, once with `-fsanitize=thread`, or the PS5 functional gate (P4). Host builds use Linux `futex` behind the manager's `ccm_bell_wait`/`ccm_bell_wake` (umtx on FreeBSD and PS5). The protocol above the bell is identical.

**P0: Vendor, probe, baseline.** P1 and P2 start in parallel with it. Only P2's LMDB integration waits for 0.2.
- **0.1** Vendor LMDB, ck, TLSF and xxHash, with lock entries, the verify-script update and Makefile/PS5 compile rules. Set RLT=1 as the default.
- **0.2 The PS5 probe `ps5/probes/lmdb.c`** (`lklfb-cap-lmdb.elf`, the existing probe pattern, run with `ps5/run-probe.py`). Under `/data/lkl-cache-probe-<ts>` it:
  - opens a 4 GiB map;
  - writes 20,000 records of 2–64 KiB in `MDB_NOSYNC` batches with a sync every 100 ms;
  - runs 4 reader threads with `mdb_txn_renew`;
  - reopens and verifies everything;
  - kills itself after an unsynced batch, reopens, and checks that the synced prefix is intact.

  It also checks `ck_ht`/`ck_epoch` under 4 threads and a TLSF alloc/free loop. It prints PASS/FAIL per step and an `EXIT` line. If it fails on the pshared mutex, apply the 2-line `PTHREAD_PROCESS_PRIVATE` patch (only one process opens the environment), pin it, and rerun once. Any other failure: write `artifacts/BLOCKER.md` and stop P2's LMDB integration until it is diagnosed. One instrumented diagnostic run (a per-syscall errno trace plus a parameter ladder) is allowed as a diagnosed adjustment, per the user's rule "no repeated failing console runs without a diagnosed adjustment". (Amended by Main after the EINVAL failure at the 4 GiB open.)
- **0.3 Baseline receipt: done.** Revert HEAD `2c0e780` with RLT=1 on this console today: reboot guest 5.381 s, BEGIN→EXIT 5.474 s, 545 calls (`f40ba60`). The 10-22 3.6 s isn't reproducible on today's console, given identical `.text` and build inputs. The user said to ignore it and proceed.

**P1: Neutral codec** (`code_cache_entry.c`, `probes/code_cache_entry_test.c`, host-only target `probe-code-cache-entry-host`).
- **Round trip:** emit each fixture block at base A, `cce_neutralize`, then `cce_install` at A. The bytes must equal the emitted bytes exactly.
- **Rebase:** `cce_install` at an unrelated B must equal a fresh emit at B. The corpus is the existing `probes/freebsd_translation_rebase.c` and `freebsd_translation_far.c` cases, plus decoded BusyBox text pages.
- **Rejection:** corrupt counts, checksums, overlaps and widths are rejected.

**P2: Manager and transport** (`code_cache_manager.c`, `code_cache_store.c`, the mailbox and bell in `control_page.{h,c}`, the fd plumbing; `probes/code_cache_manager_test.c` → `probe-code-cache-manager-host`, ASan/UBSan and TSan).
- **Harness:** memfd-backed mailboxes with the production `struct runner_cache_mailbox` layout and a bell object. Forked fake runners issue LOAD and PUBLISH across processes, the same way real runners would.
- **RAM:** a RAM hit makes **zero** `ccs_*` calls.
- **Disk:** a RAM miss reads disk exactly once and is promoted; the next request is a RAM hit.
- **Publish:** publish → visible to LOAD at once → on disk within 100 ms, and it survives a supervisor restart.
- **Followers:** learned, served, deleted on reject.
- **Chunking:** with more than 4 MiB of groups, replies continue through `more`/`cursor`.
- **Locks:** a TSan run with 8 runners against 4 readers plus the writer. Lock audit: the reader serve path lives in its own translation unit (`code_cache_manager_read.c`), and `nm` on its object must show no `pthread_mutex_*`, `pthread_cond_*` or `pthread_rwlock_*`.
- **Lifetime:** mailbox retire during a reply.

**P3: Runner integration.** This depends on the P1 API and the P2 wire structs (§3.2). It can start against those headers.
- **3a, lock-free runner** (`runner_translator.c`):
  - `ck_ring` pending queue; the range snapshot under `ck_epoch` (one `ck_epoch_record` per `rt_slot`, unregistered in `runner_translator_slot_retire`, all of them reset in `runner_translator_reimage`);
  - atomic `rt_heap_ensure`; the TLSF heap.
  - Check: the existing `probe-translation-repeat-recovery-host`, plus a new `probes/runner_heap_test.c` (TLSF heap/JIT alloc, free and reuse, alignment, page-crossing rule, growth).
- **3b, cache client** (`code_cache_client.c`, the cache/TLSF-JIT parts of `translation_worker.c`/`.h`, `rt_worker` callbacks, the runner mailbox and bell mapping in `runner_trampoline.c`):
  - all deletions in §3.3; `install_cache_group`; TLSF JIT.
  - Check: `probes/code_cache_install_test.c` → `probe-code-cache-install-host` (ASan/UBSan). It emits a fixture's blocks, publishes them through `ccc_publish` to an in-process manager over a memfd mailbox, then has a second fresh worker load them through `ccc_load` and `install_cache_group`. That second load must have 0 decode/emits, `groups_installed > 0`, installed bytes equal to a fresh emit at the same bases, and a REJECT for a follower whose window bytes differ. End-to-end execution is checked only by the P4 PS5 gate.

**P4: PS5 functional gate.** No benchmark until this passes. It runs on a committed HEAD with P0–P3 in, under the console procedure:
1. BusyBox cold on an empty store, then warm on the same store in a fresh payload, so warm comes from disk: boot PASS, 545 calls, orderly exit, zero `integrity_failures`, warm decode/emit ≤ 5% of cold.
2. One Ubuntu cold run: no new failure mode compared with the `fc979ca` row.

Record both in `SPEED_HISTORY.md`.

**P5: Benchmarks.** BusyBox cold ×3 and warm ×3. Ubuntu cold and warm, one each, with the same timeout as the `fc979ca` row.

## 7. Acceptance

- **Read path:** every row of §3.4 holds, shown by P2's lock audit and a source review of the runner path.
- **BusyBox warm:**
  - decode/emit count and `translation_wall_ns` total at most a few percent (≤ 5%) of cold;
  - warm guest seconds below cold.

  This plan reads "a few percent of cold" as the translation work. Boot also contains LKL time that the cache cannot remove. Main confirms that reading with the user.
- **BusyBox cold:** no regression against the P0.3 receipt (5.381 s reboot guest, RLT=1, same console state), within run-to-run noise (≤ +3%).
- **Ubuntu (cold and warm):** journald ≤ 73.3 s, network.target ≤ 324 s, and ≥ 311,860 calls in the same window.
- **Cleanup:** the deletions in §3.3 are complete; nothing greps for `record_cache`, `page_image`, `LKL_TRANSLATION_RECORD_CACHE` or `RT_RECORD_CACHE_BYTES`.

## 8. Agents and ownership

Each agent runs on `openai-codex/gpt-6-sol`, works in the shared tree, makes new commits only, and uses an explicit pathspec. Each one runs only its own targeted check, once at the end.

| Agent | Phase | Owns |
|---|---|---|
| `CacheVendor` | P0.1–0.2 | `vendor/{lmdb,ck,tlsf,xxhash}`, `sources.lock.json`, `scripts/verify-xterm-assets.py`, Makefile vendor/namespace rules, `ps5/build-console-stages.sh` vendor lines, RLT defaults (`Makefile:352`, `build-console-stages.sh:23`, `ps5/env/run:66`), `ps5/probes/lmdb.c` |
| `CacheEntry` | P1 | `host/freebsd/code_cache_entry.{c,h}`, `probes/code_cache_entry_test.c`, its Makefile target |
| `CacheManager` | P2 | `host/freebsd/code_cache_manager.{c,h}`, `code_cache_manager_read.c`, `code_cache_store.{c,h}`, `control_page.{h,c}` (mailbox, bell, register/retire), `runner_protocol.h` (`RUNNER_CACHE_FD`), `zygote_client.c`/`runner_zygote.c` fd plumbing, `src/lkl/worker_process.c` (start/stop only), `probes/code_cache_manager_test.c` |
| `RunnerLockFree` | P3a | `runner_translator.c`: heap, ranges, pending queue, slot/reimage epoch records; `probes/runner_heap_test.c` |
| `RunnerCache` | P3b | `host/freebsd/code_cache_client.{c,h}`; `translation_worker.{c,h}` (all of it: cache deletion, `install_cache_group`, island TLSF); `runner_translator.c`: `rt_worker` host callbacks and `rt_runtime` field removal only; `runner_trampoline.c`: bell/mailbox mapping and `fork_child_enter` dup2 |
| `INTCache` | P0.2, P0.3, P4, P5 | console runs, `SPEED_HISTORY.md` rows |

`RunnerLockFree` and `RunnerCache` share `runner_translator.c`. The split is by function as listed, and they coordinate through `agent://` messages before touching a shared hunk. Main integrates, runs the batched build once after P1–P3 land, and gates P4.

## 9. Out of scope

- Translator internals: decoder, emitter lowering, dispatcher assembly, guard and memory policy. (Memory guards are explicitly excluded.)
- Block chaining.
- Removing the RLT=0 supervisor-translator path.
- ELF build-id identity and any LKL plumbing for it.
- Eviction, caps and pressure reclaim.
- Sharing translated code between LWPs. Installed code stays per-LWP, as on `fc979ca`; the sharing happens through the manager.

## 10. Lessons from the abandoned implementation, and how this plan avoids each

| Lesson | Design point |
|---|---|
| Per-block IPC (~22,000 × ~850 µs) | One LOAD per page, at most once per LWP. Anchors return whole learned working sets, and chunks carry many groups. Block misses after that translate locally with no IPC. |
| RAM hits that searched disk anyway | RAM is a superset of disk (§3.1), so a RAM hit makes zero store calls. P2 checks this. |
| Linear-scan allocator | TLSF for both heap and JIT. |
| Locks on the read path | §3.4. The event protocol is not used. |
| Pressure reclaim under tiny caps | None. Memory is unlimited. |
| Seed-group rebuilds | One LMDB row per entry, window or follower. Groups are cursor ranges, never rewritten. |
| RCU AVL tree that mutated shared nodes | No shared runner tree. Manager structures are COW arrays and `ck_ht`, retired through `ck_epoch`. |
