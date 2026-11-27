# P3 root-disk boot: kernel-entry readiness of the file-backed virtio-blk path (retail 10.60)

Author: AdFdNet (offline audit, no console contact). Scope: `core/dev/dev_blk_file.c` (fget / finstall / kern_preadv / kern_pwritev / kern_fsync / kern_close), the worker plumbing of `core/dev/dev_blk.c`, and what
`dev_virtio.c`, `dev_vpci.c`, `dev_iomem.c`, `dev_env.c` need from the kernel. Test: `python3 tests/ps5_ad_fdnet_host.py` (the real `dev_blk_file.c` runs over a Sony-faithful model; 67 mutants, all killed).
Notation: `dis A-B` = `build/ps5core-work/kdis.py A B` over `~/ps5_kernel/kernel_1060.bin` (raw image offsets, TEXT-relative); **CP** = console-proven (ledger `ps5/iface/results-ledger.json` 10.60 `good`, fixture source in
`ps5/iface/families/*.h`); **DP** = disassembly-proven only; **UN** = unaudited/unproven; **REF** = refused. "first-use" = what happens the first time the console executes it.

## 1. The chain (who runs on which thread)

| step | thread | code | kernel calls |
|---|---|---|---|
| BOOT, step 5 (`core/entry/boot.c:855-860`) | the BOOT caller = the foreground app's syscall thread (`td` = curthread, process = the app) | `lkl_dev_blk_add_file(td, &disk, &id)` `dev_blk_file.c:190-234` | `cap_rights_init_(0, rights, 0)` (`:218`), `fget(boot_td, disk->fd, rights, &fp)` (`:219`) |
| `dev_blk_add` (`dev_blk.c:318-390`) | BOOT thread | creates 4 worker kthreads (`thread_create`, `DEV_BLK_WORKERS`), registers the device, posts `open_req`, **waits without bound** for the worker (`blk_wait_req(.., 0)`, `:379`) | host: `kproc_kthread_add`, `_sleep`, `wakeup` |
| worker, open (`dev_blk.c:139-149`) | a kthread of the kproc `lkl` (forked from thread0, `p_flag |= 0x204`: `dis 0x92aef4`; fd table = copy of proc0's, `RFFDG` in `dis 0x92ae8b: or eax,0x20034`) | `file_open` `dev_blk_file.c:149-163` | `finstall(curthread, fp, &kfd, 0, NULL)` (`:156`), `fdrop(fp, curthread)` (`:160`) |
| worker, request (`dev_blk.c:173`) | same kthreads | `file_request` -> `file_io` `:47-89` | `kern_preadv/pwritev(td, kfd, uio, off)` (`:69-70`), `kern_fsync(td, kfd, 1)` (`:105`) |
| worker, close (`dev_blk.c:151-161`, at HALT/teardown) | a kproc kthread | `file_close` `:166-177` | `kern_close(curthread, kfd)` (`:174`) |
| `release` (any thread) | BOOT thread on BOOT failure, else whoever drops the last irq-source reference | `file_release` `:180-187` | `fdrop(fp)` only if `fp != NULL` (never installed) |

`dev_curthread()` is `%gs:(kabi pcpu_pc_curthread = 0)` (`dev_env.c:24-31`, `ps5_bound_table.h`): the same `gs:0` the console-proven stage code reads (CP).

## 2. Audit table

| item | used at | Sony entry / value | status | evidence | first-use risk and what the console shows |
|---|---|---|---|---|---|
| `cap_rights_init_` | `dev_blk_file.c:218` | `0x3089c0`, raw | **CP** (ledger `kimports.cap_rights_init_` good, batch8) | writes `{0x0200000000000000, 0x0400000000000000}` (`dis 0x3089fe-0x308a05`) | none. The empty set is what `ps5_ki_fget` accepts. |
| `fget` | `:219` (BOOT thread) | adapter `ps5_ki_fget` -> `0x749750(td, fd, &fp, 0)` | **CP** (ledger `kimports.fget` good, batch4; fixture `ps5_io_get` calls exactly `(td, fd, &fp, 0)`) | `dis 0x749750-0x749850`; adapter test + `docs/ps5_ad/fdnet.md` | bad fd: EBADF 9, `*fp` zeroed, boot fails cleanly with 9. It reads `[[td+8]+0x48]`, i.e. the APP's table: correct because `boot_td` is the app thread. |
| `fdrop` | `:160, :185` | raw `0x749240(fp, td)` | **CP** (batch3, 8 checks: 2->1 and 1->0 drop) | `dis 0x749240-0x74942f` | A wrong extra drop of the last reference runs the destructor `0x746b00` on a live vnode: panic or silent use-after-free. The model counts drops (section 5, scenarios 8-9). |
| `finstall` | `:156` (worker) | raw `0x748140(td, fp, &fd, flags, fcaps)` | **CP only for the app's own table** (batch8, 13 checks: duplicate of a `/dev/null` descriptor installed with `td = curthread` of the loader process); the **kproc table is UN** | `dis 0x748140-0x748282`: table = `[[td+8]+0x48]` (`0x748179-0x74817d`), sx `fdp+0x40` locked at entry (`0xc45a40`) and unlocked at exit (`0xc46390`), `0x746d00` = fdalloc(td, minfd 0, &fd), **`lock add [fp+0x28],1`** (`0x7481e6`): it ADDS a reference and consumes nothing; on fdalloc failure no reference is taken | first-use: needs `[proc_lkl+0x48]` non-NULL (else a page fault inside the sx lock call at `0x748189`: kernel panic) - the kproc copied proc0's table (`RFFDG`), same code path as any fork; probe L0-a prints it. Success: fd 0 on an empty table (see R2). |
| `kern_preadv` | `:70` | raw `0x513830(td, fd, uio, off)` | **CP** on `/dev/null` only (batch10, 7 checks: pread = EOF/resid unchanged, bad fd EBADF); **regular vnode UN** | `dis 0x513830-0x513916`, `dofileread 0x513a10-0x513b1b` | see R1 |
| `kern_pwritev` | `:69` | raw `0x513e50(td, fd, uio, off)` | **CP** on `/dev/null` only (batch10, 7 checks) | `dis 0x513e50-0x513f2f`, `dofilewrite 0x514030-0x5142a7` | see R1 |
| `kern_fsync` | `:105` | adapter `ps5_ki_kern_fsync` -> `0x9009c0(td, fd, full)` | **DP only; no console record at all** (not in the ledger) | `dis 0x9009c0-0x900bcc` (vn_start_write `0x6ca090`, vn_lock `0x6ca6c0`, VOP_FSYNC `0x5b10b0`, VOP_UNLOCK `0x5b27f0`, vn_finished_write `0x6ca170`, drop) | R3 |
| `kern_close` | `:174` | raw `0x7476a0(td, fd)` | **CP for fd >= 3 in the loader process** (batch4, 5 checks) ; **fd <= 2 of the kproc UN** | `dis 0x7476a0-0x7477c6` | R2 |
| uio layout | `:28-35, :58-65` | `{iov 0, iovcnt i32 @8 + pad, offset @0x10, resid @0x18, segflg i32 @0x20, rw i32 @0x24, td @0x28}`, 48 bytes; iovec 16 bytes | **CP** (kabi `uio_*` of `ps5_bound_table.h`; the fixtures build `{iov, 1, 0, 0, length, 1, rw, td}` and pread/pwrite/sosend/soreceive consume it) | `ps5/iface/families/function_socket.h:18-37, 235-239`; `dis 0x557e3e-0x557e69` (Sony's own uio) | none. The core's `memset` zero fills the pad after the 32-bit count: same as the fixture. |
| `UIO_SYSSPACE` | `:64` | 1 (kabi const) | **CP**: the fixtures run pread/pwrite/sosend/soreceive with segflg 1 and the sosend/soreceive payloads compare equal | `ps5_io_send` / `ps5_io_receive` `function_socket.h:241-289`; `0x6c8a21-0x6c8aa3` (`cmp [uio+0x20],0; jne` = the user-segment test of `vn_io_fault`) | none |
| `uio_td` | `:65` | overwritten by the kernel | **DP** | `0x513a47`, `0x514066`: `[uio+0x28] = td` of the call | nothing requires `curthread == uio_td`; the core passes `dev_curthread()` anyway |
| `uio_rw` | not set by the core (memset 0) | set by the kernel | **DP** | `0x513a2f` (`[uio+0x24] = 0`), `0x51405f` (`= 1`) | none |
| `td_retval` (`td+0x408`) | not read by the core | written by every call | **CP** (kabi, fixtures read it) | | none |
| virtio rings / `iomem` / `vpci` | `dev_virtio.c`, `dev_iomem.c`, `dev_vpci.c` | none: no `DK()`/`ki->` use; guest memory is checked against `lkl_host_ram_base/size` (`dev_virtio.c:183-193`) and only host primitives are used (`lkl_host_hlock_*`, `lkl_host_wait_ms_teardown`, `lkl_host_wake`, `lkl_host_irq_*`, `dev_ops->thread_create/join/mutex_*/panic`) | host layer: **CP** for kthreads, mutexes, wakeup, callout (stage 3 BOOT+HALT ran on the console; ledger `mtx_lock_flags_` / `mtx_unlock_flags_` / `wakeup` / `wakeup_one` / `callout_*` good) | | R6 (`_sleep` fixture failed check 6) |
| worker kernel stack | `kproc_kthread_add(.., pages = LKL_HOST_KTHREAD_PAGES)` | 8 x 16 KiB = 128 KiB (`lkl_host.h:31`, `lkl_target.h:46`) | **DP** | | a vnode read through the Sony FS stack (VOP_READ, buffer cache) fits easily in 128 KiB |

Everything else the path touches (kmem/page imports for RAM, `mtx`, `wakeup`, `kproc_kthread_add`, `kthread_exit`, the irq source) was already exercised by the console BOOT+HALT of a disk-less guest (`docs/PS5_FIRST_CORE_RUN.md`, stage 3/4 results); this document adds only the descriptor and file I/O entries.

## 3. The special-care questions

**(a) uio / iovec / segflg / td on 10.60.** Layout and `UIO_SYSSPACE == 1` are console-proven by the fixtures above. `kern_preadv(td, fd, auio, off)`: `fget_read` (`0x7498b0` = `fget(td, fd, &fp, mode 1)`; the write twin `0x7498d0` mode 2), `fo_flags & 2`
(DFLAG_SEEKABLE: `test byte [ops+0x78],2`) else ESPIPE 29 (`0x513894-0x51389c`), negative offset EINVAL unless the vnode is a character device (`cmp [vp+0x1d4],4`, `0x5138f6-0x51390b`), then `dofileread(td, fd, fp, uio, off, FOF_OFFSET=1)`.
`dofileread` (`dis 0x513a10-0x513b1b`) **sets `uio_rw`, `uio_offset`, `uio_td = td`** itself (`0x513a2f-0x513a47`), returns 0 at once for `resid == 0` (`0x513a21`), calls `fo_read(fp, uio, td_ucred, flags|FOF_OFFSET, td)`
through a CFI-checked fileops slot (the vnode table's slot is the thunk `0x2acba8` -> `vn_io_fault 0x6c89a0`; range check `0x513a8a-0x513aa2` passes for it, same thunk family `0x2acb90+`), and maps an error with partial progress to success when it is
EINTR (4), ERESTART (-1) or EWOULDBLOCK (35) (`0x513abc-0x513ad9`); `td_retval[0] = before - resid` (`0x513b06`). `vn_io_fault` takes the plain `vn_read/vn_write` path whenever `uio_segflg != 0` (`0x6c8a21-0x6c8aa3`), i.e. for `UIO_SYSSPACE` there is no chunking and no user-page wiring.
The offset argument is used through `uio_offset` with FOF_OFFSET: the descriptor's `f_offset` (the app's own fd position) is never touched. Nothing requires `curthread == uio_td`; the core passes the worker's own thread everywhere.
The core loop (`dev_blk_file.c:66-87`) relies on the kernel advancing `uio_iov/uio_iovcnt/uio_resid` in place on a short transfer (stock `uiomove`); that is **UN on 10.60** (no fixture moves data in two steps) and only matters for mid-file short transfers, which the console never produces for a regular file (only EOF).

**(b) fget / finstall semantics.** `fget(td, fd, &fp, 0)`: +1 reference on the file found in `td->td_proc`'s table, `*fp = 0` first, mode 0 = no `f_flag` test, no rights are read (`0x746c50` ignores its rights argument: `rdx` is dead in `dis 0x746c50-0x746cf9`), so no capsicum field is consulted;
side effect: `0x7ca2f0(td, fp)` stores a value derived from the file into `td+0x4f8` (`0x749849`), Sony bookkeeping of every fget, harmless. `finstall` **adds** its own reference (`0x7481e6`) and consumes none: the core's order fget (+1) -> finstall (+1) -> fdrop of the fget hold (-1) leaves exactly one reference in the kproc table
plus the app's descriptor; the sx lock `fdp+0x40` is taken and released inside `finstall` (`0xc45a40` ... `0xc46390`, also on the error path). Which table: **`[[td+8]+0x48]` of the `td` argument**, i.e. the process of the thread that is passed; there is no `td == curthread` assertion in the retail code
(stock INVARIANTS has one, the model keeps it). The core runs `finstall` on a worker (`dev_blk.c:139-149`), whose `dev_curthread()` is a thread of the kproc, so the descriptor lands in the kproc table and the controller's descriptor is untouched. The core gets the kproc's thread by being on it: no `td` of another process is ever fabricated.
Errors: fdalloc failure (EMFILE 24, limit `lim_cur(RLIMIT_NOFILE = 8)` at `0x746d26-0x746d2a`) returns with no reference taken, so `file_open` correctly keeps `c->fp` for `release`. **Who drops**: the fget hold is dropped by `file_open` after a successful install (`:160`), or by `file_release` when the install never happened or failed (`:184-185`): exactly once on every path
(host test scenarios 7-9 with a double-drop and a leak mutant for each edit of these two functions). The installed reference is dropped by `kern_close` on the worker at teardown.
File type: `fget` mode 0 accepts any type; the preadv/pwritev lookups require `FREAD` (`f_flag & 1`) / `FWRITE` (`& 2`) and a seekable `fo_flags`: **the app must open the image O_RDWR for a read-write disk** (EBADF 9 -> IOERR otherwise) and a regular file (a pipe/socket gives ESPIPE 29).

**(c) sleeps and locks in the worker context.** `kern_preadv/pwritev/fsync` sleep (vnode lock, buffer cache I/O, `vn_start_write` with PCATCH `0x1001`): fine in a kthread. The worker holds no host mutex around them (`dev_blk.c:171-173`: `hlock` released before `be.request`), never takes the LKL CPU lease, is not in a critical section,
and has a 128 KiB stack. `finstall`/`kern_close` take the kproc's own `fdp` sx lock (`xlock`, sleepable). Completion (`dev_virtio_req_complete`) runs after the kernel call returns. An interruptible sleep can return EINTR/ERESTART: the core retries only when no byte moved (`:75-79`); a signal that stays pending on a kthread would turn this into a spin (a kproc's kthreads should receive no signals [INFERENCE]: low risk, noted).

**(d) sector reads near EOF, short reads, EINTR.** The core checks `offset + length <= capacity` before any kernel call (`:131`), `capacity = disk->size` supplied by the caller (the core has no fstat). Failure modes: image file **shorter** than `size` -> `vn_read` returns what exists; the zero-progress call returns 0 with `resid == before` -> `EIO` (5) -> virtio `IOERR` (`:84-85`):
no garbage is ever returned (model scenario 7). Image longer than `size`: the tail is simply unreachable. `size` must be a multiple of 512 (`:201`, EINVAL otherwise): pass `st_size & ~511`. Writes beyond the current end extend the file (ENOSPC/EFBIG are returned as errno -> IOERR). 10.60 returns EINTR/ERESTART(-1)/EWOULDBLOCK
with no progress unconverted (`0x513abc`: the conversion needs partial progress); the core handles 4 and -1 but NOT 35 without progress (it becomes IOERR); EWOULDBLOCK does not occur for regular files.

**(e) entries that consume a lock or reference the caller releases again** (the `eventhandler_deregister` lesson). Walked through every kernel entry on the path:

| entry | takes | consumes / releases itself | core must not |
|---|---|---|---|
| `fget` `0x749750` | +1 on `f_count` | nothing | forget one `fdrop` |
| `fdrop` `0x749240` | - | one reference; at 0 runs the destructor (`0x746b00`, which asserts `f_count == 0` at `0x746b0a`) | drop twice |
| `finstall` `0x748140` | +1 `f_count`, `fdp` sx (`+0x40`) | releases the sx itself (`0xc46390`) | unlock `fdp` or drop for it |
| `kern_close` `0x7476a0` | `fdp` sx (`0xc45a40`) | releases it itself: the tail `jmp 0x747070` (fdclose) unlocks, the error path unlocks at `0x7477a1-0x7477a8`; drops the table's reference | `fdrop` the same file again (the core does not: `file_close` only closes) |
| `kern_preadv/pwritev` `0x513830/0x513e50` | +1 via fget_read/write | drop it before returning (`0x5138be-0x5138d6`) | hold or drop the file around the call |
| `kern_fsync` `0x9009c0` | +1, vnode lock, write-suspension | releases all three (`0x900b36-0x900b83`) | any vnode locking |
| `sosend`/`soreceive` | n/a | n/a (not on this path) | |

No entry on the block path consumes a caller's lock; the only references are fget (+1), finstall (+1) and their matching drops.

## 4. Ranked first-run risks

**R1 (highest) - the first real data movement through a regular-file vnode with a kernel uio.** CP so far: pread/pwrite on `/dev/null` (the null device never copies bytes) and kernel-space uio copying in the socket layer (`sosend`/`soreceive` payloads compared byte-equal). UN: `vn_read/vn_write` -> VOP_READ/VOP_WRITE of the app's file system
(PFS/UFS/whatever hosts the image) with `UIO_SYSSPACE` into LKL RAM. Failure shape: a kernel page fault in `uiomove`/VOP_READ (panic, console reset) if the Sony FS read path assumes a user uio, or EFAULT/EINVAL from `kern_preadv` (clean: the guest sees I/O errors, `lkl_dev_stats.blk_errors` rises, ring line `blk` last errno).
Mitigation by probe: L0-c does it with one 512-byte read of a known file before any guest exists.

**R2 - the close/descriptor-number gate for descriptors 0..2.** The kproc table is a copy of proc0's (`RFFDG`); if empty, the disk file is installed as **kproc fd 0**, and `kern_close(fd <= 2)` runs a Sony gate (`dis 0x7476b4-0x747711`): it calls the authid predicates `0x2aba38` (`cred+0x58 == 0x480000000000000f`) and `0x2aba58` (`== 0x4800000000000010`);
either true -> reports through `0xc9a150` (proc lock `+0x148`, `0xc99ee0`, then an indirect call) and returns EINVAL with the descriptor left open; otherwise a kernel process (`proc+0xb0 & 4`, which `kproc_create` sets: `or [proc+0xb0],0x204` at `0x92aef4`) skips the rest; a non-kernel process needs authid `0x4800000000000007` or gets EPERM 1.
So the likely case passes, but the kproc's `cr_authid` is not known (the recorded stage-4 creds line shows pids and ucred identity, not the authid). Failure shape: `kern_close` returns 22 (the core ignores it, `dev_blk_file.c:174`) -> the descriptor and one file reference leak in the kproc until the kproc exits; at the next BOOT of the same image the file is still open in the kproc; if the 0xc9a150
report path also signals the thread, a hang/kill of the worker (then `blk_wait_req(close_req, 10000)` times out after 10 s and HALT continues). The same gate applies to every socket the core's bridge closes in that table.
Mitigation: probe L0-a/b reads `cr_authid`, `p_flag`, the table occupancy and closes fd 0 once.

**R3 - `kern_fsync` was never run on the console** (flush requests come from ext4 at mount/umount and every journal commit with `sync`). DP only. A flush failing with EINVAL would show as guest I/O errors `blk_update_request: I/O error ... op 0x1:(WRITE) flags 0x...` and ext4 aborting the journal; a hang inside `vn_start_write` (suspended file system) would stall the worker (the other 3 workers
keep reads running but flush ordering blocks writes). Probe L0-c calls it on a scratch file first.

**R4 - the open wait is unbounded** (`dev_blk.c:379`, `blk_wait_req(b, &b->open_req, 0)`): if the worker never completes `be.open` (finstall blocked on the fd sx lock, worker thread died, `kproc_kthread_add` succeeded but the thread is not scheduled), BOOT hangs in the app's syscall and, because the wait is DEAD-agnostic and re-sleeps on EINTR, a kill
of the app does not return it. Failure shape: the app's BOOT call never returns, `ps` shows the app stuck, ring shows `step 5` and no `BOOT returned`. Needs a core-side bound (core/dev, Ps5Core's file) - not changed here. Mitigation: L1a is run with a console-side watchdog (loader FINI/`core:2` from another process drives `process_exit` DEAD only if the app dies; so run L0 first).

**R5 - the image is not what the core assumes**: `disk->size` from `fstat` of a file that shrinks, is not 512-aligned, or is opened read-only while the disk is rw. Clean failures (EIO/EBADF -> IOERR, EINVAL at add), but they look like guest filesystem errors. P3 must pass `size = st_size & ~511`, open the file `O_RDWR` for rw disks, never truncate it while BOOTed.

**R6 - host sleeps**: the worker idle wait and `blk_wait_req` use `_sleep(.., PCATCH, ...)` and `wakeup` (`host_wait.c`, `wait_ne_timed`): `wakeup` CP, `_sleep` CP in the loader process but its fixture failed check 6 (unisolated, "no observation channel", `widening-results-2026-11-19.md`); stage 3 BOOT+HALT already depend on it and ran, so low.

**R7 - Sony's `dofilewrite` prologue**: for vnode files it calls `0xa9e350(vp)` and, when two predicates `0xaca8b0/0xaca8f0` hold, compares the vnode's name (`vp+0x1e0`, 13 bytes) with `"/user/devlog"` and `"/user/devbin"` (`dis 0x51409c-0x51414e`); a diagnostic path. The image must not have such a name; otherwise inert [INFERENCE: predicates are false on retail].

**R8 - short-transfer iov advance on 10.60** (section 3a): only matters if a kernel call moves part of a request and returns EINTR/short without EOF. Low.

Not risks (checked): reference counting (no entry consumes the caller's reference or lock, 3e), `uio_td`/curthread (3a), rights/capsicum (3b), kernel stack depth (128 KiB), guest-RAM bounds (`guest_range_ok`), 512-byte alignment at EOF (3d).

## 5. Host test additions (`tests/ps5_ad_fdnet_host.c`, `test_blk_path`)

The real `core/dev/dev_blk_file.c` is compiled into the test (`tests/ps5_ad_fdnet_host.py` links it) and runs over `bp_*`, a model of what the disassembly proved: two processes (app and kproc) with fd tables, vnode-like files with a backing image, `fget` (my adapter -> model), `finstall` (+1, table of
`td->td_proc`, lowest free fd, EMFILE), `fdrop` (underflow = violation), `kern_close` (with the fd <= 2 gate switchable), `kern_preadv/pwritev` (fget_read/write flag checks, ESPIPE, EINVAL, `uio_rw/uio_td/uio_offset` set by the kernel, segflg must be nonzero, resid must equal the iov sum, in-place uiomove advance,
dofileread's EINTR/ERESTART/EWOULDBLOCK conversion, short transfers, scripted errors), `kern_fsync` (my adapter -> model, EINTR retries), `cap_rights_init_`. Scenarios: BOOT fget -> worker open -> sector/scatter/last-sector/past-end/zero-length reads, short transfers (5 calls for 4 KiB at 1000 B), EINTR with and without progress, ERESTART, EIO,
writes + readback, flush with EINTR/ERESTART retries, image shorter than `size` (EIO, never garbage), shutdown close, release, the controller closing last (destroyed exactly once), the R2 gate-deny shape, fd 3 install when the kproc stdio slots are taken, fget failure, `dev_blk_add` failure after fget, EMFILE at install, read-only disk, non-seekable file.
Mutants (67 in the whole test, killed): fget adapter drops/doubles its reference, `file_open` keeps/forgets the drop, `file_close` never/twice closes, release drops although installed, uio segment 0, resid unset, no-progress EINTR not retried, EOF not an error, capacity check gone, `finstall` on the wrong thread's table, kern_openat 7th argument.
Not host-testable: the instruction-level behavior of the Sony entries themselves (that is what the probes below are for).

## 6. Minimal console probe ladder

Each rung needs a stage flag or payload step in Ps5Core's stage code (not written here) and runs only with the user's go. Order: cheapest and most informative first; stop at the first unexpected value.

**L0 - no guest, no BOOT, read-only introspection and one `/dev/null` descriptor from a kproc kthread** (the stage-4 proctest already runs on a kproc kthread with `td` known):
* L0-a (reads only): print `td_proc = [td+8]`, `fdp = [proc+0x48]` (must be a kernel pointer), `fd_nfiles` (`[fdp+0x28]`, an int), the number of non-NULL entries of `[[fdp]+8+0x30*i]` for i < nfiles (the stdio question: **expect 0** if proc0's table is empty), `cr_authid = [[td+0x140]+0x58]` (**expect != 0x480000000000000f and != 0x4800000000000010**; `== 0x4800000000000007` would also be fine), `p_flag = [proc+0xb0]` (**expect bit 0x4 and 0x200 set**).
* L0-b (one descriptor): `kern_openat(td, -100, "/dev/null", UIO_SYSSPACE, O_RDWR, 0, 0)` (the console-proven fixture call) from the kproc kthread -> **expect rc 0, fd 0** (empty table) or the lowest free; read `td+0x408`; then `kern_close(td, fd)`: **expect rc 0**. rc 22 = R2 confirmed (gate denies kproc fd <= 2): then open a second and third `/dev/null` and close only fds >= 3, and the core needs stdio filler descriptors (open `/dev/null` three times in the kproc once, never close them: `fdescfree` at kproc exit closes them).
  Also read `f_count` (`[fp+0x28]`) before/after a `fget` + `finstall(td, fp, &fd2, 0, NULL)` + `fdrop` + `kern_close(fd2)`: **expect n, n+2, n+1, n** -> finstall into the kproc table with the kproc td is proven.
* L0-c (real file, the R1/R3 rung): the app (or the payload) opens a 1 MiB scratch file it created (`O_RDWR`, sector 2 prefilled with `0x53 0xef` at byte 0x438 = an ext4 magic, other bytes a known pattern) and passes the fd; on the kproc kthread: `fget(app_td, fd)` from the BOOT thread, `finstall(kthread td, fp)`, `kern_preadv` of 512 bytes at offset 1024 into a kernel buffer (a wired page from `page_block_alloc`, so a kernel VA) with a `UIO_SYSSPACE` uio built exactly as `file_io` does: **expect rc 0, `td+0x408 == 512`, `resid == 0`, buffer equals the pattern**; read at offset `size-512` (**expect 512 bytes**) and at `size` (**expect rc 0, 0 bytes, `resid == 512`** = the core's EIO case); `kern_pwritev` 512 bytes at sector 100 then read back (**equal**); `kern_fsync(td, kfd, 1)` (**expect 0**); `kern_close`, `fdrop` (**counts as in L0-b**). A panic here is R1; an errno names the entry that rejects a kernel uio.
  If L0-c is awkward to wire, `lkl_dev_blk_add_file` itself can be called by the payload with a fake `boot_td` = the payload's own td and a 1 MiB file, then `be.request` driven by a stage hook; but that needs `core/dev` internals.

**L1a - BOOT with one read-only 1 MiB disk, no root mount, no init** (flags: no `LKL_BOOT_F_MOUNT_ROOT`; `disk = {fd, size = 1 MiB, flags = LKL_BOOT_F_DISK_RO}`; the file opened `O_RDONLY`, size from `fstat`). Observe in the guest printk ring: `virtio_blk virtio0: [vda] 2048 512-byte logical blocks (1.05 MB/1.00 MiB)`, `vda: detected capacity change` / `vda: unknown partition table` or the table, **no `I/O error`**;
in `lkl_dev_stats`: `blk_read_ops >= 1`, `blk_errors == 0`, `blk_write_ops == 0`, `nworkers == 4`; the file's sha256 **unchanged**; then HALT: `HALT errno 0`, ring `blk` close, `nworkers == 0`, and a second BOOT of the same file works (no leaked reference: R2). Failure shapes: BOOT never returns (R4: ring stops after step 5), console reset (R1/R2 panic), `I/O error` lines (names the errno via `blk_last_errno`).
  Variation L1a-rw: same with `O_RDWR` and no `DISK_RO` on a scratch copy: guest only probes, so reads only; write path is first exercised by L1b/c.

**L1b - read-only root mount** (`LKL_BOOT_F_MOUNT_ROOT`, `DISK_RO`, `root_fstype "ext4"`, `root_opts "ro,noload"` if the loader allows it, no init): printk `EXT4-fs (vda): mounted filesystem ... ro` / `VFS: Mounted root (ext4 filesystem) readonly`, `blk_read_ops` in the hundreds, no `blk_errors`; the image still bit-identical (sha256). This is the first sustained read workload (the directory/inode/extent reads and, at `noload=off`, a journal read): covers short and large (up to 64 KiB scatter) transfers.

**L1c - read-write root, no init, then PID 1.** (i) `MOUNT_ROOT` rw with the **scratch copy**: ext4 replays/updates the journal on mount: first `kern_pwritev` and **first `kern_fsync`** (R3) - expect `EXT4-fs (vda): mounted filesystem ... r/w with ordered data mode`, `blk_write_ops > 0`, `blk_flush_ops > 0`, `blk_errors == 0`; HALT (umount-less: the guest dies at HALT, so use a fresh `e2fsck -fn` of the scratch image afterwards on a PC: must be clean or journal-recoverable). (ii) `init_path "/sbin/init"` (PID 1): the first real workload; compare the image's fsck afterwards. Always a scratch copy of the image for rw rungs; the master image is only ever opened `DISK_RO`.

What to bring back from each rung: the ring lines of BOOT steps 5, `lkl_dev_stats`, the status word, `ps` before/after (kproc `lkl` present only while booted, 4 + N worker kthreads), the image sha256, and for L0 the printed values above.
