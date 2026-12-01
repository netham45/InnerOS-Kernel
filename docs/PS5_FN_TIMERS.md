# PS5 function-level timers

Always-on timers of the core's devices and host threads: where the time of the virtio devices, the host bridges, the lkl-irq thread and the control ops goes.  They complement the
existing counters: the Linux syscall transport (vec PERF phases, per-syscall table), the lease (`ps5: lease:` lines, kernel `cpu_acct`), the fault path and the kernel phases.

* Implementation: `core/host/lkl_ft.h`, `core/host/host_ft.c` (table, in `CORE_SOURCES` for every target); reader `core/target/ps5/ps5_ft_stats.c` (`ps5_ft_stats_line()`, PS5 only).
* A **timed region** runs from the moment a thread takes a work item until it is done (or is one wait on the host inside it); never an idle wait.  Cost: one `rdtsc` per stamp plus relaxed
  atomic adds into a static table (`LKL_FT_SITES` = 96 sites, the last one the shared overflow site `ft.overflow`).  No lock, no allocation, no printing; safe in any thread context
  (a DEAD unwind simply skips the end of the region it unwinds through).
* Histogram bucket `b` = number of significant bits of `cycles >> 10` (b0 < 1k cycles ≈ 0.6 us, b1 1-2k, ... b23 >= 4G cycles ≈ 2.5 s at the PS5 TSC of 1.599 GHz).
* A **value site** (name starts with `#`) records a plain number (a queue depth) through `lkl_ft_add_value` (stored `<< 10`, so bucket `b` = "value has b significant bits").

## The `ps5: ft` lines

`ps5_ft_stats_line()` (called by the sampler every 15 s) prints one summary line and the (at most) 28 time sites with the most cycles added since the previous call, followed by every value site that was hit:

    ps5: ft summary sites=<registered> active=<sites with n>0 in the interval> n=<dn> ms=<dcycles/1599000> overflow_n=<regions that did not fit the table>
    ps5: ft <name> n=<dn> ms=<dcycles/1599000> max_ms=<max/1599000> at=<max_tsc/1599000000>s avg_us=<dcycles/dn/1599> p99_us<=<upper bound of the 99th percentile bucket>
    ps5: ft #<value site> n=<dn> avg=<dvalue/dn> max=<max> at=<max_tsc/1599000000>s p99<=<bound of the 99th percentile bucket>

`n`, `ms`, `avg`, `p99` are deltas over the interval (the first call: since boot); `max` is the all-time maximum of the site and `at=` the TSC of that longest region in seconds, the same
clock as `tsc=` of the `ps5: lease:` lines divided by 1599000000, so a stall can be matched with the other lines.  The p99 bound is the upper edge of the bucket holding the 99th percentile of
the interval, capped by `max`.  Sites with `n == 0` in the interval print nothing.  Value sites are not ranked and not part of the summary totals (their "cycles" are values).  Every line is one `lkl_printf` shorter than 199 characters.

## Sites

Magnitudes are expectations to compare the live numbers against, not measurements.

### virtio-blk (`core/dev/dev_blk.c`)

One request carries four TSC stamps: `enq` (the lease holder queued it in `blk_enqueue`, i.e. the guest kick has been parsed), `take` (a worker thread took it), `done` (the backend finished
the host file read/write/fsync), `end` (used ring written and the device interrupt raised: `dev_virtio_req_complete` returned).  They are chained, so `blk.submit_to_host` + the size-class
site + `blk.complete_to_irq` add up to `blk.total`.  Size classes use the data bytes of the request (descriptor chain length minus the 16 byte header and the status byte).

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `blk.submit_to_host` | dev_blk.c:63 | `enq` -> `take`: the request waits in the host queue until a worker thread runs it (thread wake-up + earlier requests of the same device) | 10-100 us idle; ms when the workers are busy or starved |
| `blk.qw_rd_free` `blk.qw_rd_dirty` `blk.qw_wr` `blk.qw_flush` | dev_blk.c (`blk_ft_end`) | `blk.submit_to_host` split by type: a read never blocked by an overlapping write (`qw_rd_free`), a read skipped at least once because an overlapping cached or write-through write had not completed (`qw_rd_dirty`), a write that bypassed the cache (`qw_wr`), and a flush (`qw_flush`, a disk-wide write fence). `qw_rd_dirty` includes the full queue wait, not just the time an overlap existed. | see how much read wait remains after dispatch and write-size changes |
| `blk.rd<=16k` `blk.rd<=256k` `blk.rd>256k` | dev_blk.c:68, dev_blk.c:70, dev_blk.c:72 | `take` -> `done` of a read: `kern_preadv` on the image file, by data size | page-cache hit 5-50 us; a real disk read ms; a stall of seconds is a host I/O stall |
| `blk.wr<=16k` `blk.wr<=256k` `blk.wr>256k` | dev_blk.c:76, dev_blk.c:78, dev_blk.c:80 | the same for a write | 10-100 us into the page cache |
| `blk.flush` | dev_blk.c:83 | `take` -> `done` of a flush (`fsync`) | ms to 100s of ms |
| `blk.complete_to_irq` | dev_blk.c:64 | `done` -> `end`: status byte, ordering bookkeeping, used ring, interrupt raise | 2-20 us |
| `blk.total` | dev_blk.c:65 | `enq` -> `end` | sum of the above |
| `#blk.qdepth` (value) | dev_blk.c:303 | requests queued or in service at submit, the new request included | 1-4 typical, up to `DEV_BLK_QUEUE_DEPTH` |
| `blk.host_pw4k` / `blk.host_pw64k` / `blk.host_pw1m` | dev_blk_file.c (`file_io`) | exact 4 KiB / 64 KiB / 1 MiB `kern_pwritev` call latency; measures the host request, not the guest request before coalescing | compare host-file service cost across sizes at controlled guest depth |
| `#blk.host_write_kib` | dev_blk_file.c (`file_io`) | actual bytes requested per host `kern_pwritev` call, in KiB rounded down (includes the remaining portion on short-transfer retries) | compare with guest diskstats to estimate request amplification and coalescing |

### virtio transport (`core/dev/dev_virtio.c`)

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `virtio.queue` | dev_virtio.c:425 | `dev_virtio_process_queue`: one queue notification handled under the lease (every request the guest made available; synchronous devices complete inside it) | 2-50 us |
| `virtio.complete` | dev_virtio.c:298 | `dev_virtio_req_complete`: used ring update + the interrupt raise (`lkl_host_irq_raise` -> wake of the lkl-irq thread) | 1-10 us |

### the lkl-irq thread

One thread (`host_irq_main`) runs every host interrupt source in turn under an entry frame; the guest's interrupt handler runs inside `lkl_trigger_irq` / the clockevent function, so these sites are
the lease time an interrupt costs.  `irq.dispatch` covers all sources; the `irq.<src>` sites split it (a source without a site only appears in `irq.dispatch`).  The raise-to-dispatch latency of a source is
measured by the missed-wake table (`host.irq_pump`, core/host/host_mw.c), not here.

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `irq.dispatch` | host_timer.c:238 | one source's dispatch, `lkl_host_entry_run` included | 5-300 us |
| `irq.timer` | host_timer.c:313 | the guest clockevent interrupt (`t->fn()`: lease + timer interrupt, hrtimers, softirqs it runs) | 5-100 us; the tick is 1-4 ms apart |
| `irq.net` `irq.blk` `irq.gpu` `irq.input` `irq.snd` `irq.virtio` | dev_virtio.c:210..dev_virtio.c:215 | a virtio device interrupt by device id (`irq.virtio`: any other id) | 5-200 us |
| `irq.bridge` | bridge.c:222 | the bridge data / config interrupts | 5-100 us |
| `irq.sock` | net_sock.c:234 | the host-socket interrupt | 5-100 us |
| `irq.tty` | console.c:335 | the console tty interrupt | 5-50 us |

### virtio-gpu (`core/dev/dev_gpu*.c`)

The gpu worker thread takes a command (or an event) off its queues and answers it; commands that need the host renderer talk to it over the vtest unix socket.  `gpu.queue_wait` is the time a command
waited in the inbox; a per-command site times the worker's handling (taken -> answered, or handed to the fence / flush pipeline); `gpu.reply_wait` and `gpu.vt_send` are the blocking parts inside.

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `gpu.queue_wait` | dev_gpu.c:1381 | queued by the lease holder -> taken by the gpu worker | 10-100 us idle; ms when the worker is busy (a long command ahead of it) |
| `gpu.info` | dev_gpu.c:1354 | GET_DISPLAY_INFO / GET_CAPSET_INFO / GET_CAPSET (the capset is fetched from the renderer once) | 10-50 us; the first capset ms |
| `gpu.ctx_create` | dev_gpu.c:1355 | CTX_CREATE: connect + vtest handshake with the renderer | 1-20 ms |
| `gpu.submit3d` | dev_gpu.c:1365 | SUBMIT_3D handling: sync object creation, the command stream sent to the renderer, the fence queued (the fence completes later: `gpu.submit3d_total`) | 20-500 us |
| `gpu.submit3d_total` | dev_gpu.c:316 | SUBMIT_3D queued -> answered (the renderer signalled the fence and the doorbell was handled): the guest-visible latency of one 3D submit | 0.2-20 ms |
| `gpu.blob_create` | dev_gpu.c:1366 | RESOURCE_CREATE_BLOB: renderer allocation + descriptor import + window mapping | 0.2-5 ms |
| `gpu.res` | dev_gpu.c:1364 | context / resource bookkeeping: CTX_DESTROY, CTX_ATTACH/DETACH_RESOURCE, MAP/UNMAP_BLOB, RESOURCE_UNREF, CREATE_2D, ATTACH/DETACH_BACKING | 5-500 us |
| `gpu.set_scanout` | dev_gpu.c:1368 | SET_SCANOUT / SET_SCANOUT_BLOB | 10-100 us |
| `gpu.transfer` | dev_gpu.c:1370 | TRANSFER_TO_HOST_2D | 5-50 us |
| `gpu.flush` | dev_gpu.c:1369 | RESOURCE_FLUSH handling: queued into the frame pipeline, the frame copy and present run when `gpu.fbcopy` / `gpu.present` | 10-300 us |
| `gpu.flush_total` | dev_gpu.c:318 | RESOURCE_FLUSH queued -> answered (the compositor released / showed the frame): the guest-visible frame latency | 8-40 ms (60 Hz pacing) |
| `gpu.cursor` | dev_gpu.c:1401 | a cursorq command (UPDATE_CURSOR / MOVE_CURSOR) | 5-100 us |
| `gpu.other` | dev_gpu.c:1371 | any other command (EDID, UUID ...) | 5-50 us |
| `gpu.event` | dev_gpu.c:1727 | one kqueue event: a renderer doorbell (fence completion), the Wayland socket's data (input events, buffer releases, frame callbacks) | 10-500 us |
| `gpu.tick` | dev_gpu_scanout.c:1126 | the presenter's timer work (Wayland frame-callback timeout, headless pacing) | 5-100 us |
| `gpu.fbcopy` | dev_gpu_scanout.c:382 | copying the guest frame's damage into the presenter's buffer (`sc_pump`) | 0.1-4 ms (a full 1080p frame is ~8 MB) |
| `gpu.present` | dev_gpu_scanout.c:384 | the presenter's `present` call (the Wayland attach/damage/commit send) | 20-200 us |
| `gpu.vt_send` | dev_gpu_vtest.c:175 | one send to the renderer's vtest socket; blocks when the socket buffer is full (renderer behind) | 5-50 us |
| `gpu.reply_wait` | dev_gpu_vtest.c:255 | the wait for the renderer's reply bytes (blocking receive slices): time a command is blocked on the host renderer | 0.1-5 ms; seconds = renderer stalled |
| `gpu.wl_send` | dev_gpu_wl.c:391 | one send to the Wayland compositor's socket; blocks when the compositor is behind | 5-100 us |

### virtio-snd (`core/dev/dev_snd.c`, `dev_snd_pa.c`)

The audio goes to a PulseAudio-protocol server over a unix socket (the host side plays it: the PS5 `sceAudioOut` submit call lives in that server process, not in the core, so it cannot be timed
here; the core's blocking point towards it is `snd.pa_block`).  The worker thread runs events, jobs and the two pumps.

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `snd.job` | dev_snd.c:1492 | a control request or a tx buffer taken from the inbox | 5-100 us |
| `snd.event` | dev_snd.c:1484 | one event of the server socket (credit / playback evidence / reply data) | 10-200 us |
| `snd.tx_pump` | dev_snd.c:1497 | a block written to the server (a pump call that wrote or completed something) | 20-300 us |
| `snd.wb_pump` | dev_snd.c:1502 | played buffers completed to the guest: used ring + interrupt | 5-50 us |
| `snd.pa_block` | dev_snd_pa.c:941 | the blocking write of one audio block to the server socket | 10-100 us; ms = the server's socket is full (the host is not consuming audio) |
| `snd.pa_wait` | dev_snd_pa.c:777 | the wait for the server's reply to a control transaction (create stream, delete ...) | 0.1-5 ms |

### virtio-input, virtio-net, console

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `inp.event` | dev_input.c:323 | one input event copied into a held guest buffer + used ring + interrupt | 3-30 us |
| `net.tx` | dev_net.c:58 | a transmitted frame: the virtual router's handling + completion (NAT and discard devices) | 5-50 us |
| `net.rx` | dev_net.c:138 | a reply frame copied into a held guest RX buffer + used ring + interrupt | 5-50 us |
| `con.write` | console.c:240 | the guest's console output (tty and task stdio) into the ring + the reader's wake | 1-10 us |

### host-socket bridge (`core/net/net_sock.c`) and the FreeBSD socket bridge (`core/bridge/bridge.c`)

Both run requests on a dedicated host thread (`lkl-net`, `lkl-bridge`); the caller waits.  `sock.<op>` / `bridge.<op>` time the execution on that thread (the native kern_* call, i.e. the host wait);
`sock.call` / `bridge.call` time the whole call as the guest's kernel sees it (queue wait + execution + wake), so call minus execution is the thread hand-off cost.  `bridge.call` also covers the inline
window / object operations.
Socket payload copies are local to the Linux iterator path. They do not enqueue a diagnostic request: each successful uncorked send or receive previously queued a second `sock.other` job that did not trace or copy anything on either production host.
A host-socket IRQ now drains the published ready-slot bitmap instead of scanning every open host socket. It retains the keyed poll wake and lifetime lock; slot bits coalesce before the shared pump runs and are not a substitute for the host readiness probe.

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `sock.connect` `sock.send` `sock.recv` `sock.poll` `sock.other` | net_sock.c:1497..net_sock.c:1501 | one request on the lkl-net thread (`other`: create, close, accept, bind, listen, names, options, shutdown, ioctl) | 5-100 us; connect to a remote host ms |
| `sock.call` | net_sock.c:1580 | a host-socket request from the guest: enqueue -> thread wake -> execution -> semaphore | 20-300 us |
| `bridge.open` `bridge.send` `bridge.recv` `bridge.other` | bridge.c:230..bridge.c:233 | one request on the lkl-bridge thread (`other`: shutdown, close, relay open/read/write/close, endpoint table changes) | 5-100 us |
| `bridge.call` | bridge.c:1363 | a bridge call from the guest (Wayland / pulse / gpud sockets, hostshm window and object operations) | 20-300 us; window map ms |

### control ops, processes, host ops

| site | file:line | what | expected |
| --- | --- | --- | --- |
| `ctl.boot` `ctl.spawn` `ctl.read` `ctl.bridge` `ctl.attach` `ctl.halt` `ctl.other` | ctl.c:486..ctl.c:498 | one control op from dispatch to return (`read`: SNAPSHOT, LOG_READ, FRAME_READ; `other`: INIT, STATE, PREPARE, RAM, RAMMAP, LIFECYCLE).  WAIT and CONSOLE are controller waits (idle by design) and are not timed | boot seconds; spawn 1-50 ms; the rest 10-500 us |
| `proc.thread` `proc.fork` `proc.exec` | proc_exit.c:98, proc_exit.c:105, proc_exit.c:112 | a Linux clone(CLONE_THREAD) / fork / execve given its native thread / endpoint process / new vmspace + projection (the lifecycle action on the parent's BSD thread; exit is noreturn and is covered by the lease `exit` phase) | thread 50-500 us; fork 0.3-3 ms; exec 0.5-10 ms |
| `host.mem_alloc` | host_ops.c:67 | the `mem_alloc` host op (malloc(9), M_WAITOK: may sleep) | 1-20 us |
| `host.thread_create` | host_ops.c:77 | the `thread_create` host op (`kproc_kthread_add`) | 20-500 us |
| `host.shmem` | host_ops.c:87 | `shmem_init`, `shmem_mmap`, `munmap` host ops (guest RAM mapping, alias windows: page-table work) | 10 us - 100 ms (boot) |

Not timed on purpose: the host layer's wait ops (`sem_down`, `mutex_lock`, `lkl_host_wait_ms*`) are the guest scheduler's idle / lease waits (the lease is accounted by `ps5: lease:`) and the blocked-wake
counters of core/host/host_mw.c cover the lost-wake case; timer ops (`timer_set_oneshot`) run at every guest tick and are too hot for a region each.

## Tests

`tests/core_ft_host.py` (table, histogram, max/max_tsc, concurrent registration and adds, overflow; the `ps5: ft` lines with 15-digit values, the 20-line cap, delta semantics, p99 maths).  Every host harness
that links an instrumented source also links `core/host/host_ft.c`.
