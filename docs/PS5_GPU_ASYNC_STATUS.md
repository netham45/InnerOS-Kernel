# The asynchronous SUBMIT_STATUS: the gpu worker no longer sits in one context's server wait (C2)

Status: implemented and host-tested (`core/dev/dev_gpu.c`, `dev_gpu_virgl.inc`, `dev_gpu_vtest.c`); console-tested (ran in the hwgl13r-13x console sessions including g40/g43: 0 SUBMIT_3D errors, 477,440/477,440 fences completed). PS5 default ON (`LKL_TARGET_GPU_ASYNC_STATUS 1` in `core/include/lkl_target.h`; the FreeBSD tier keeps 0 = the old blocking wait; `gpu_async_status` is a variable so the host tests run both).

## The problem

The core has ONE gpu worker (`gpu_worker`): every virtio-gpu control job, every vtest transaction, the scanout flushes and the events run on it. The virgl path ends every `SUBMIT_3D` stream (`virgl_submit_next`) with the ordered `SUBMIT_STATUS` (0x109) query that gpud answers **after it executed the stream**; `vt_virgl_status` read that reply synchronously. A stream that kept the renderer busy for 3-12 s (Zink / RADV shader compiles, a heavy frame) therefore parked the worker for 3-12 s, and with it the CREATE_BLOB, the transfers, the flips / readback and the events of **every other context** (the N / Superposition ring: `gpu.queue_wait` max 34.6 s).

## What changes

The GPU worker uses one bounded fixed transaction per connection for SUBMIT_STATUS (`0x109`) and VirGL RESOURCE_ATTACH_GLOBAL (`0x101`). The command formats are unchanged. Each transaction owns its request/reply byte cursors and absolute deadline. Short writes/reads or `EAGAIN` park until a one-shot writable/readable event. Another connection's job, cursor or ready fence can run in the meantime.

- `struct gpu_vsub` retains the split-stream cursor, guest jobs and fence state across SUBMIT_STATUS; an attach retains the guest job, resource ID and creation sequence until its reply. The worker owns all continuation and resource state; the kqueue pump only reports events. Each watch registration gets a distinct cookie so a late event from a closed socket cannot resume a reused context slot.
- A synchronous operation that still uses that same socket must settle its ordered fixed transaction before sending. A loader without the additive write-watch operations returns `EINVAL` or `ENOSYS`; only that pairing may fall back to a bounded blocking write, starting at the recorded unsent byte. No change to the default for legacy synchronous status.
- The dispatcher (`handle_job`) **defers** every job that names a context whose status is pending into the context's FIFO (`dq`) and the worker goes on with the other contexts; `submit_finish` replays them to the FRONT of the inbox in arrival order. A doorbell that fires while the status is pending completes its fences at once (no socket needed) and its next SYNC_WAIT (a transaction) is remembered (`rewait_rings`) and issued by `submit_finish`.
- The socket event advances at most one write and one read, and keeps partial bytes. Only a validated full reply releases the job. EOF at either phase, invalid payload or descriptor, and absolute timeout lose that context. The reactor wakes at the earliest deadline or trace checkpoint without a guest kick. If a wake misses several trace checkpoints, it logs once and schedules the next future checkpoint; only the actual wire deadline can time out the exchange. Teardown drops held work without completing guest requests after DEAD.
- The reply's renderer status is distinct from a transport error: `GPU_VIRGL_SUBMIT_REJECTED` gives that stream ERR_INVALID_PARAMETER and leaves the connection alive.

Everything stays single-threaded on the worker: no new threads, no new locks (the inbox lock is the only shared one), so the TSAN host run is the same as before.

## What it does NOT change

- Contexts still serialize at the SERVER when gpud holds a global lock around virgl execution (WineVenus): this removes the core-side head-of-line blocking (flips, scanout, other contexts' blob / transfer / ctx jobs, events), not the server's own serialization.
- The guest's own submits on the SAME context still run in order behind each other (a stream waits for the previous one in the guest's EXECBUFFER, and the server executes a connection's commands in order).
- Transfer-FROM-host (the guest reads pixels), the to-host staging push and the staging release still wait for the renderer by nature.
- Venus SUBMIT_CMD2 is one-way. Its fence setup and ring doorbell exchange, and Venus or VirGL blob creation, can still wait on the renderer. Those replies now use per-context continuations (below).

## Tests (`tests/core_gpu_host_virgl_tests.inc`)

`python3 tests/core_gpu_host.py` (default = async ON, the PS5 value; `--legacy-status` or `--freebsd` = the FreeBSD value 0):

- `test_async_status_overtake`: a 300 ms late status of context A; context B's submit completes in < 250 ms while A is pending and A completes afterwards; in the legacy mode B waits (the knob works).
- `test_async_status_deferred_order`: four submits of one context, the first with a late status: they are deferred, replayed in order (the server sees the four SUBMIT_CMD2 streams in the posted order), all OK.
- `test_async_status_failures`: an error status fails that stream only (context lives); a status that never comes loses ONLY that context after the step bound while another context is served meanwhile, the deferred job fails; the server closing the connection with a status pending fails the held and the deferred job.
- `async_fixed_reactor`: break a write after three bytes, defer it through `EAGAIN` and split the reply across header and body. Check independent display/fence progress, same-context order, TX deadline with no kick, mid-reply EOF, reused-slot stale event, and legacy-loader fallback.
- `fixed_wait_checkpoints` (`--ctx-trace`): jump the device clock past several trace checkpoints while a Venus `SYNC_WAIT` reply is pending. The fence still succeeds, an unrelated context continues, and a separate wait with no reply fails only at its actual deadline.
- `test_async_status_settle_and_teardown`: the unref of a resource attached to a pending context settles the status first (`drained`); a teardown with a pending status and a deferred job leaks nothing (`check_baseline`).
- Mutation checked: no async send (overtake fails), no deferral (deferred_order fails), no deadline scan (failures fails).

Counters (core-internal, `struct gpu_as_counters gpu_as`, not in the sealed ABI): started / completed / pend_again / drained / deferred / failed.

## Contexts that share a resource keep the control queue's order (after hwgl13z)

The deferral above only protected a context from ITS OWN pending status.  The stock Linux virtio-gpu driver has no implicit cross-context sync in execbuffer: a buffer rendered by one process, copied by Xorg (glamor Present) and sampled by KWin (texture-from-pixmap) is ordered only by arrival at the host.  The blocking status gave that order for free (the worker did not send anything of any context before the previous stream had executed); the asynchronous status let a second context's stream reach the server while a sharing context's stream was still queued there, and gpud's contexts then serialize on its global lock in whatever order the connection threads win it (lockq max ~12 ms in the g7 phase histogram): the sampler can execute BEFORE the writer.

Fix: every `struct gpu_ctx` carries `share[]`, the slots that have imported a resource this context imported too (set by `ctx_share_note` at every successful attach, symmetric, cleared with the slot in `ctx_release`).  `handle_job` defers a job of context K into the queue of a PEER whose status is pending (`gpu_as.peer_deferred`); `ctx_replay_deferred` puts it back at the front of the inbox, in arrival order, when that status is done.  Contexts that share nothing still overtake (the p39 benefit: flips, scanout and unrelated contexts are not held).  Tests: `test_async_status_share_order` (the server sees the sharing context's stream only after the peer's status; a non-sharing context still overtakes; the share goes away with the context; fails on a build without the deferral), `test_fence_completion_stress` (three contexts, late statuses, fenced flushes / non-ring commands / rebinds posted concurrently: every fenced command is answered).

`-DLKL_GPU_FENCE_TRACE=1` (default off, needs the context trace) adds a ring line per 15 s window: `ps5: gpu fences window ms= answered= last_id= (ctx,ring) held: tl0= sc_wait= sc_infl= dq= status_pending= rings_pending= oldest_ring_fence= inbox= zc_img=`.  `last_id` is the last fence id the core answered: compare it with the guest's `/sys/kernel/debug/dri/0/virtio-gpu-irq-fence` ("last_signalled emitted") to tell a fence the core never answered from one it answered and the guest did not take.  (The guest's gap between the two numbers is the normal in-flight depth, 1-25 in the g8-g12 samples; it is not a stuck window.)

`-DLKL_GPU_RES_TRACE=1` (default off) keeps a 512-event ring of every virgl resource create / attach / detach / unref / context release and dumps it once (at most four per boot) when a context's first stream is refused by the renderer (`ps5: gpu res-trace dump why=first-refusal ctx=<id> events= total=` followed by `ps5: gpu rt` lines of eight `op:ctx:res:status` events, oldest first; `-` pads the first line).  Ops: `C` create (status 0), `c` create refused, `M` mirror create of a dumb resource, `A` attach sent, `a` attach skipped because the context already holds the resource, `f` attach refused, `D` detach sent, `d` detach skipped because it holds nothing, `U` unref (ctx 0, status = the number of context connections told), `u` mirror free, `X` context released.  It answers a vrend `Illegal resource N`: look N up in the lines and read whether the core ever attached it to that context, detached it, or unref'd it, and in which order.  Host model of the guest's resource protocol (`resource_order_model`): posted create / backing / attach / detach / stream / unref programs over three sharing contexts with immediate id reuse and late statuses; the mock server refuses a stream on a resource its connection holds no reference to and refuses a CREATE of an id a stale holder keeps alive (EEXIST), so a lost UNREF or an overtaken attach fails the test.

## A flush waits for the writer's stream that is still in flight (stale frames)

`RESOURCE_FLUSH` (the scanout) waits for the fences of the writer contexts that had work pending when it arrived (`sc_wait_writers`, a snapshot of each writer ring's tail).  A fenced virgl submit joins its ring only when its SUBMIT_STATUS is answered (`submit_finish`), so a flush that arrives while the writer's last stream is still in flight (status pending; the window is tens of microseconds on an idle GPU and milliseconds under load) saw an empty ring, did not wait, and read / presented the buffer BEFORE the frame was drawn: the previous content of that buffer (zero-copy: the compositor shows the stale image; readback route: the stale pixels).  On a double-buffered desktop that alternates old and new frames; a window whose draw is always in flight at flush time never shows its content.  The snapshot and the wait now include the writer's in-flight fenced submit (`vs.job`, `vs.sync_value`), and `submit_finish` looks at the pending flush again when the fence has joined the ring (or the stream failed).  Test: `test_scanout_waits_for_inflight_writer` (status 300 ms late: nothing reads the renderer, nothing is answered until the fence signals; fails without the fix); it is also the deterministic form of the 1-in-300 failure of `test_virgl_mirrored_dumb` (staging tier) that CommitterS saw.

## Ordering and lifetime fixes of blob hwgl14h (host-tested; each has a test that fails without it)

* **A flush waits for writer streams that are still parked** (`flush_hold_ctx`, `test_flush_waits_for_parked_writers`): a contextless `RESOURCE_FLUSH` must account for both a pending submit on a scanout importer and earlier queued jobs that might write the scanout before its fence snapshot. It waits in the FIFO that contains such a writer, not on a peer that only shares some other resource. Replaying the flush rechecks other queues and the normal ring-fence snapshot still gates presentation.
* **VirGL CLOSE and UNREF use typed terminal retirement results** (`test_unref_destroy_create_overtake`, `test_unref_inplace_waits_for_server`), not a half-close, EOF, or ordering ping. The device reserves the ID and holds its virtio descriptor until the old renderer references and native aliases actually retire.
* **No stream split at in-place transfers; transfer layout cache** (`test_inplace_stream_single_submit`): the transfers read / write the guest pages when vrend runs them, so a stream with N in-place transfers is one SUBMIT_CMD2 + one status instead of N; the TRANSFER_LAYOUT answer is cached per (resource creation serial, level, box, strides) (64 entries, direct mapped, failures never cached), so the blocking round trip is asked once per shape.
* **The flip fence has its own timeline** (docs/PS5_FENCE_TIMELINES.md, `test_flush_fence_own_timeline`).
* Guest kernel: the dumb-BO page-count leak / `drm_WARN_ON(pages_use_count)` of `virtio_gpu_contig_backing` (the creator's reference is dropped after the BO's sg table took its own).

### Fence latency histogram (default off, `-DLKL_GPU_FENCE_TRACE=1`)

Every fenced request is stamped when the core receives it (`gpu_job.rx_ns`) and its latency (receive -> answered, `gpu_trace_response`) goes into a power-of-two microsecond histogram; the window line of the fence trace is followed by `ps5: gpu fence latency n= p50_us<= p99_us<= max_us= max_type=0x max_ctx=` (percentiles = inclusive upper bound of the bucket that holds them; exact max with the type and context of the request that had it; one line per 15 s window, nothing when no fence was answered; the histogram starts over with the line).  One clock read per request and one per answered fence; no allocation, no print on the request path.  Test: `test_fence_latency_histogram` (`tests/core_gpu_host.py --fence-trace`; two mutants: no receive stamp, wrong percentile rounding).

## Per-context FIFO parking (R26 "Illegal resource 424", hwgl14t)

A job that arrives while a status is pending is parked in its own context's queue, or, when the context has no status pending but a PEER (a context that shares a resource) has, in the first pending peer's queue; `ctx_replay_deferred` puts a queue back at the front of the inbox when its status completes, and each job is handled again (it may park again behind whichever peer is pending then).  Parking was per queue-arrival-order only: the jobs of ONE context could sit in DIFFERENT queues (the peer search takes the first pending peer; a replayed job parks behind whoever is pending at that moment) and then replay in the order the statuses completed, not the order the jobs arrived.  R26 (glmark2, 14s): ctx 2's attach of resource 424 was parked in peer 5's queue (`q:2:2:5`) while its next stream arrived and was parked in peer 3's queue (`q:2:7:3`); peer 3's status completed first, the stream reached the renderer before the attach (no `A:2:424` in the dump at all): `vrend_decode_create_sampler_view: Illegal resource 424`, then the context was quarantined (1000 x `response 0x1205`).  The same class as R21 (resource 85).

Rule now (`ctx_parked_queue` in handle_job): a job of a context that already has jobs parked anywhere is parked in THAT queue, behind them (ring event `F:ctx:type:queue`, counter `fifo_followed` in the `ps5: gpu lanes` line).  The queue owner's status is what replays it, so only a queue whose owner still has a status pending counts.  Test: `core_gpu_host --only async_status_ctx_fifo` (three contexts, the attach parks in one peer's queue, the next stream is offered another pending peer; before the fix the stream reaches the server before the attach, mutant = fix disabled fails on the server log order).

Diagnostic added with it (`LKL_TARGET_GPU_CTX_TRACE`): `ps5: gpu blobs live=N` + up to 8 `ps5: gpu blob id= size= owner= state=` lines whenever the set of blob resources changed (R26: a 640 KiB blob slice stayed live in the renderer after its context was destroyed; the ring could not say which resource it was).

## Matching VirGL retirement protocol (slice 2b)

Ship the core and gpud together. For both PS5 and native test tiers, if BOOT finds VirGL capsets but `GET_PARAM(0x10a5)` does not return `[1,3]`, it fails closed with a BOOT error naming the missing retirement proof. There is no old-peer fallback, and this does not restore PS5 staging. Venus-only BOOT and guest virtio/Mesa wire formats are unchanged.

`RESOURCE_RETIRE(0x110)` carries `[kind, id, nonce_lo, nonce_hi]` and receives `[result, kind, id, nonce_lo, nonce_hi]`. A context drops its importer reference on the same ordered stream; the owner only certifies last-reference release when all importers actually detached and the relevant native fence, iov and scanout/readback aliases are retired. `DETACH_BACKING` releases storage without discarding the renderer ID. A dumb export additionally carries the Linux resource ID so its independent compositor and reaper references can be accounted for even after cache eviction. A `CLOSE` certificate proves the context and its references were retired.

The core keeps one fixed exchange per connection, an absolute deadline, full echo validation and fresh readiness generations. `PENDING` yields the wire until a bounded retry; unrelated CREATE can then use the anchor. An in-flight frame parks only work that needs that wire or a real resource/ordering dependency. Deferral does not bypass writer fences. The same numeric ID may not be reused while unresolved. `REFUSED`, malformed echo, unexpected EOF or timeout alone cannot return a descriptor (even an error lets the guest free pages). Outstanding unsafe descriptors are discarded only on guest teardown, not completed. A lost anchor's RAMMAP can separately be cleared by a known-zero native export count, but that count cannot certify the GPU/compositor's scanout aliases. The server checks ordered native completion before dropping a disconnected producer's references; unresolved work cannot satisfy a later resource proof.

## Keep unrelated work running during Venus shader replay

`RESOURCE_CREATE_BLOB`, render-submit `SYNC_CREATE`, and ring `SYNC_WAIT`
use nonblocking socket continuations. Wire formats, the long renderer
deadline, and submission/fence order are unchanged. The GPU worker
continues servicing other contexts and scanout; it never waits for the
first byte, the remaining header/body bytes, or the descriptor. A
timed-out or malformed reply invalidates only its owning socket.

Blob creation holds a resource-table slot but publishes no ID or backing
until validation finishes. Commands naming that ID, and UNREFs that must
write to the busy owner/importer socket, stay in guest FIFO order. Fence
retirement requires the actual doorbell event, not merely a successful
`SYNC_WAIT` response. A doorbell already armed can fire even while that
socket has another outstanding request. The existing scanout writer
dependencies still apply.

The default core admission limit is 40 live contexts rather than 32.
The observed Steam replay burst began with 21 live contexts and hit the
old cap with 11 workers. Forty leaves 24 of gpud's 64 client slots for
its anchor, probes and sockets retiring. A quota refusal doesn't open a
socket or wait on another context. Smaller explicit limits still work.

Focused host checks: `quota`, `blob_isolation`, and
`scanout_overtakes_renderer`. The last renders two distinct headless
frames while renderer sync replies are delayed, and checks the pixels
and fence ordering.

## Where a retirement's time goes (`ps5: gpu retire` / `retire-park`, every 15 s)

A guest RESOURCE_UNREF (`owner`), CTX_DETACH_RESOURCE (`ref`), CTX_DESTROY (`close`), backing and dumb-alias retirements are answered only when the renderer has proved the resource released, so their wall time is the proof's. Before the snapshot proofs (next section) the jobs of the same context parked behind it (`retire_depends`: a later job of the context, a SUBMIT_3D of a context that imported the resource, anything naming the resource); now only blob and close retirements still do. The core writes, per window and per retirement kind, `n`, then `avg/max` in ms of `total` (queued to answered), `lane` (queued to the first proof frame: waiting for the connection's one proof lane) and `proof` (first frame to complete: round trips and the 1/2/4/8 ms PENDING polls), the proof frames sent (`sends`) and PENDING replies (`pending`). `retire-park victim=submit3d|attach/detach|other behind=<kind>` is how long jobs waited parked (`anchor-wire`: the anchor's busy wire, not a retirement). The fields are `gpu_job.ret_lane_ms/ret_sends/ret_pends/park_ms/park_kind` (`dev_gpu_virgl.inc retire_stat_done`, `retire_unpark`); `test_retire_stage_timers` delays the importer proof 300 ms and checks the OWNER row (total and proof, not lane) and the parked SUBMIT_3D.

Why it matters (HL2 load, 1925-1945 s of a live log): RESOURCE_UNREF averaged 121 ms exec (148 s over 1224 calls, up to 3.0 s) and CTX_DETACH_RESOURCE 160 ms queue (191 s over 1195, up to 8.9 s) while gpud's own RESOURCE_UNREF takes 25 us and its retire-poll round trip 16 us at p50. `gpu ctrlq` gauges in the same window show `retire_pending=1 retire_parked=10..11` (and 46 / 44 once). One lane per connection plus parking of the context's later jobs makes each detach/unref a drain of that context's renderer queue followed by a replay.

## Snapshot retirement proofs: a context keeps submitting while its detach / unref proof is pending (gpud capability `GET_PARAM(0x10A5)` = 2)

The measured cost above came from the proof chasing the stream: gpud's `virgl_native_ready` wanted the context's stream idle and fenced (every later span set `native_dirty` again), so the core held every later command of the context (`retire_depends`: lane busy, an earlier retirement of the context, a SUBMIT_3D of a context that imported the resource) until the proof was DONE, and each detach / unref was one drain of the context's renderer queue followed by a replay of the parked jobs.  `gpu-server/tests/vtest-snapshot-proof.py` shows the old proof never finishing against a stream that submits 270,000 times meanwhile.

Now a proof is DONE when every native span (submit, transfer) the stream had **started when the request arrived** has retired on the GPU, and not before; spans started after the request are not waited for (gpud `virgl_native_ready_snap`, `virgl_work_seq`; one marker fence covers every proof whose snapshot it postdates).  The request arrives in stream order, so every earlier span has already run.  GET_PARAM(0x10A5) returns `[1, 2]`; the core refuses `[1, 1]` at BOOT.

Core (`retire_depends`, `retire_snapshot_job`): for a plain VirGL 3D resource (REF / OWNER / BACKING proofs of a `GRK_3D`, non-blob resource) the context's later commands no longer wait.  What still waits: a command that names the resource (`r->retiring`), a later command of the same context queued behind a parked job of it (guest order), and the context's own CTX_DESTROY.  Blob resources and context closes keep the old order.  The guest's pages are still returned only when the proof is DONE, which for the owner's release also needs every importer's reference dropped (`retire_advance` asks each importer first).

Wire: a proof frame in flight on a context's wire is counted as a pending exchange (`vs_pending_set` in `retire_send`, cleared in `retire_io`), so the context's other jobs wait in its queue behind the frame like behind a submit status; `vt_fixed_retire` tells the retire frame from a status in the event router, the deadline scan and `ctx_settle_status`; the ordering scans (`lifetime_dependency`, the flush writer, the peer status) count a proof frame like any wire exchange, so a job deferred behind it is still seen by a later UNREF (a seeded stress run found an ATTACH overtaken by the UNREF of the same resource when they skipped it).  The lane being busy between two polls no longer means the wire is.  A context's wire that turns idle gives a due poll to the pending proof before its deferred jobs (`retire_poke` in `ctx_reply_resumed`).

Capability 3 (`[1, 3]`; the core refuses anything else at BOOT): OWNER of a resource on guest pages is DONE when its last reference is gone, and its pages have a proof of their own, PAGES (docs/PS5_GPU_GUEST_MEMORY.md).  With one proof for both, one texture that a renderer context kept in use held the creator connection's proof lane, every later UNREF waited behind it, and the UNREFs filled the guest's control queue: the desktop stopped (pf296).

What a waiting release may hold: CTX_DETACH_RESOURCE of a 3D resource is answered at once and its REF proof runs on a job of its own (`retire_detach`; several contexts may be detaching one resource); the UNREF of a resource on guest pages is answered at once, also behind such a detach; any other UNREF keeps its control-queue slot until its proof, and the guest driver has at most 64 of the ring's 128 commands in such UNREFs, the rest wait unsent (`virtio_gpu_unref_work`).

Tests: `test_retire_snapshot_later_submits` (the later submit is answered, the proof waits for the earlier span only), `test_retire_snapshot_unref_in_place` (an UNREF of an in-place alias is neither answered nor released at the server while the importer's renderer still has work), `test_retire_snapshot_many_while_submitting` (eight detaches while the stream keeps submitting; the mock server models the snapshot with `srv_gpu_hold` / `srv_gpu_retire_upto`); `tests/core_gpu_retire_mutants.py` must fail for parked submits, PENDING taken for DONE, and a skipped importer.  gpud: `tests/vtest-snapshot-proof.py` (real vrend) and `tests/snapshot-proof-mutants.py`.
