# The core GPU worker: lanes (S4 of the performance review) -- design, evidence, what is safe

Owner: Ps5Core.  Evidence: `artifacts/ps5-loader-review/r4s4r20f-evidence/9530-continuous.log` (and R19 as quoted in `local://fable-perf-review.md` S4, section 4).  Default OFF on every target but the PS5 (`LKL_TARGET_GPU_SETTLE_TARGETED`, `LKL_TARGET_GPU_CURSOR_LANE` in `core/include/lkl_target.h`; the FreeBSD tier keeps today's behaviour byte for byte).

## 1. What actually blocks the single worker (measured)

One worker thread (`gpu_worker`) takes, per turn, one wl/doorbell event or one inbox job, and runs it to completion.  Blocking spans inside a job: the synchronous anchor round trips (CREATE_GLOBAL, ATTACH_*, LAYOUT, blob create, scanout export) and `vs_settle_all`.  R20f has a direct case:

```
ps5: gpu vtest stall conn=ctx id=7 fd=30 waited_ms=1010 op=0x109 ...
gpud vtest worker stalled fd=77 ctx=9 cmd=24 (SUBMIT_CMD2) age_ms=2530 ... wall_ns=2735555598
ps5: gpu slow job type=0x203 ctx=7 age=2737ms blocked_by type=0x203 ctx=7 for=2736ms
ps5: gpu slow job type=0x204 ctx=0 age=2735ms ...  (16 more jobs, ages 2733-2737 ms, all the desktop's)
```

`type=0x203` is `CTX_DETACH_RESOURCE` of ctx 7 (the desktop's).  `handle_job` runs `vs_settle_all()` before every DETACH_BACKING / ATTACH_BACKING / UNREF / CTX_DETACH_RESOURCE / UNMAP_BLOB: it blocks the worker until the pending SUBMIT_STATUS of EVERY context is read -- here ctx 9's heavy Zink submit (2.7 s in gpud).  Every job behind it (the desktop's flushes, transfers, the cursor queue) waited 2.7 s.  This is the "a control op behind a heavy client's stream stalls everybody" lane problem, and it is a purely core-side wait that the desktop did not need: ctx 7 detaching its own import of a resource has nothing to do with ctx 9's stream.

## 2. What cannot be done (and why a general per-context lane is wrong)

* The stock guest orders work ACROSS contexts by arrival only: "a buffer rendered by one process, copied by Xorg and sampled by KWin is ordered only by arrival" (`dev_gpu.c`, `res_share`).  Any reordering of jobs of two contexts that share a resource breaks that.  The existing machinery already keeps it (a sharing context's stream is parked in the dq of the context that owes a status, without blocking the worker); every compositor client shares a resource with the compositor, so "desktop vs heavy client" lanes are NOT independent by construction, and a flush overtaking a heavy client's earlier streams is exactly the flicker bug that `flush_hold_ctx` fixed.
* Reordering streams between unrelated contexts (Fable's round robin) is sound only for contexts with no share relation and only for unfenced / ring-fenced jobs (tl0 fence order), and in practice almost every GL client shares with the compositor: expected gain ~0, so it is NOT implemented (documented here so nobody re-derives it).
* Fable's "no synchronous anchor round trip on the worker" (CREATE_GLOBAL/ATTACH as pending transactions) needs ordering barriers against every context connection (the unref-barrier class of bugs); it is the gpud-side fix (hash the per-connection references, fair `virgl_lock`: WineVenusS) that removes the 34 s case, not a core lane.

## 3. What is safe and implemented

* **L2 targeted settle (`gpu_settle_targeted`).**  The lifetime-ending jobs settle only the statuses that can be reading what they end:
  * `CTX_DETACH_RESOURCE(ctx X, R)`: only X (R stays alive for every other context, and X's own stream may still use R);
  * `UNREF(R)`, `DETACH_BACKING(R)`, `ATTACH_BACKING(R)`, `UNMAP_BLOB(R)`: the contexts that import R, the owner of R, and every context whose deferred queue holds a job that is not a plain SUBMIT_3D (an attach/detach/transfer naming R may be parked there and must run before this job: the arrival order the old blanket settle gave);
  * an unknown resource or context falls back to the old settle-everything.
  Contexts left pending keep running; their parked jobs stay parked.  Everything the old code guaranteed for the contexts that matter is kept: the replayed-first rule (`j->deferred`, older deferred jobs of settled contexts run before this job), the unref barrier (`virgl_unref_barrier`, `vt_close_wait`), in-place pages (the server's mapping is ended before the guest hears of the UNREF).
* **L1 cursor lane (`gpu_cursor_lane`).**  The cursorq is its own virtio queue; its requests (UPDATE_CURSOR, MOVE_CURSOR) name a cursor image whose create / attach / fenced transfer the guest already waited for before it posted the request (`virtgpu_plane.c`: the cursor update `dma_fence_wait`s the transfer), so they depend on no queued control job.  `inbox_pop` serves the first cursor job within the first 64 queued jobs before the head (at most 16 times in a row, then the head goes: no starvation), cursor jobs keep their order among themselves.  The wait of a pointer/cursor request becomes the job in progress, not the whole queue (R19: queue wait avg 83 ms under a GL workload).
* Counters (`gpu_as`: `settle_skipped`, `cursor_first`) and one ring line per window under the context trace: `ps5: gpu lanes drained= settle_skipped= cursor_first=`.

## 4. Tests (host, mock gpud with delayed status replies)

`tests/core_gpu_host.py --only settle_targeted` and `--only cursor_lane`:
* a heavy context's stream with its status delayed 300 ms; the desktop context's `CTX_DETACH_RESOURCE` of an unrelated resource is answered in a few ms with the lane on (before: after the delayed status), and not before it with `gpu_settle_targeted = 0`; the heavy context's status is still pending afterwards (not settled);
* ordering kept: UNREF of a resource the heavy context imports waits for its status (both modes); a parked ATTACH naming the resource runs before the UNREF; an UNREF of an unrelated resource does not wait; an unknown resource falls back to settle-all; mutants for each guard;
* cursor lane: ten slow control jobs queued, then a cursor job: handled before the queue drains (and exactly after the job in progress), the skip bound serves the head after 16 cursor jobs, cursor jobs stay in order, a non-cursor job is never moved; lane off = FIFO.
