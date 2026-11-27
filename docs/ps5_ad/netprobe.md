# PS5 adapters, module `netprobe` (the console probe of shmkq / shmmap / fdnet / bridgenet)

Files: `core/target/ps5/ps5_netprobe.{h,c}`, `tests/ps5_netprobe_host.{c,py}`, `ps5/expected/netprobe.ring`, this note. Test: `python3 tests/ps5_netprobe_host.py` (also run by `tests/ps5_ad_host.py`).
Nothing here has run on the console. The probe is host-tested against a fake kernel; the fake is only as good as the FreeBSD semantics it copies from the docs of the four packages.

One probe, `ps5_u32 ps5_netprobe(void *td)`, run as **rung 100 of stage 6** (`PS5_STAGE_LADDER`, loader config `core:6:rung=100`, error code `PS5_E_NETPROBE` = 30) on the stage's own thread (`td` = curthread, after INIT +
PREPARE). It calls **only** the installed `struct lkl_kimports` table (the adapters exactly as `core/bridge`, `core/dev` and `core/net` call them; no raw Sony entry) and answers the five questions those paths stand on.
The descriptors it creates live in the table of the calling thread's process (the loader's runtime process), so nothing of the kproc "lkl" is touched; `kq_op` sleeps on `td` as its contract requires.

## Result word

`result = code | (check << 8) | (detail << 16)`: `code` = `PS5_NETPROBE_*` (0 = every step passed, one code per step: 1 imports, 2 shm, 3 pair, 4 rights, 5 kq, 6 upcall), `check` = the ordinal (1 based, ring line order of the table
below, the `.release` line last) of the failing check within its step, `detail` (16 bits) = the errno / observed value of the failing call. The first failure ends the probe; the step's own release still runs.
Stage hunk: the stage reports `PS5_E_DETAIL(PS5_E_NETPROBE, r & 0xffff)` (code and check; the ring line carries the detail).

## Ring lines and checks

One ring line per check, `ps5: netprobe <n> <name> ok|FAIL <detail>` (n = step, 0 = imports), at most 118 bytes (one ring entry, so no other thread's line can interleave), no pointer printed. The last line is
`ps5: netprobe done ok` or `ps5: netprobe done FAIL result=<hex>`. The expected clean-run lines are `ps5/expected/netprobe.ring` (format of `ps5/ring_expect.py`; its forbidden pattern is `!netprobe .* FAIL`); the host test
requires the clean run to produce exactly those lines and every faulty run to be rejected by them.

| n | name | passes when | what a FAIL means / what the run teaches |
|---|---|---|---|
| 0 | `imports` | every import and kabi field the probe uses is non-NULL / present (`n=20`) | `missing=<name>`: nothing was called; the adapter is not installed (or the kabi lacks `td_proc`, `td_retval`, `f_data`, the mbuf or uio offsets) |
| 1 | `shm.create` | `shm_create` -> 0, fd >= 0 | shmkq `shm_create` body shape (`0x818ea0`) |
| 1 | `shm.fget` | `fget(td, fd, NULL)` -> 0, non-NULL file | fdnet `fget` |
| 1 | `shm.info0` | `shm_file_info`: 0, size 0, writable bit set | the `f_type == 8` / `shm_size` / `f_flag & FWRITE` offsets of shmkq |
| 1 | `shm.truncate` | `kern_ftruncate(fd, 256 KiB)` -> 0 | `0x514330` shape |
| 1 | `shm.info` | `shm_file_info` size == 262144 | `shm_dotruncate` stored the exact byte length |
| 1 | `shm.map` | `shm_map(fp, 256 KiB, 0)` -> 0, non-NULL window | shmmap object-page route |
| 1 | `shm.map2` | a second `shm_map` of the same object -> 0, a DIFFERENT window | two live entries; `shm_kmappings` == 2 |
| 1 | `shm.pattern` | 16 pages x 2048 words of a per-page, per-word pattern written through the first window read back through it | the window is real, writable, the 16 pages are distinct |
| 1 | `shm.coherent` | the same 16 pages read through the SECOND window equal the pattern | both windows alias the same wired pages (`pmap_qenter` of the object's pages) |
| 1 | `shm.shrink_busy` | `kern_ftruncate(fd, 128 KiB)` while mapped -> 16 (EBUSY) | `shm_kmappings` is honoured by `shm_dotruncate` (`0x818563`) |
| 1 | `shm.unmap_part` | `shm_unmap` with size 240 KiB -> 22 (EINVAL) | exact-entry rule |
| 1 | `shm.unmap` | `shm_unmap(mem, 256 KiB)` -> 0 | |
| 1 | `shm.unmap_twice` | the same exact unmap again -> 22 | a second unmap of a gone entry is refused, not a double free |
| 1 | `shm.shrink_busy2` | the shrink is STILL 16 (the second window is live) | the count is a counter, not a flag |
| 1 | `shm.unmap2` | `shm_unmap(mem2, 256 KiB)` -> 0 | |
| 1 | `shm.shrink` | the shrink now succeeds, size == 131072 | the last unmap lowered `shm_kmappings` to 0 |
| 1 | `shm.release` | (always) any window still mapped is unmapped (retried once), the file reference dropped, the descriptor closed | `unmap=<rc> close=<rc>`: a leak is reported, never hidden |
| 2 | `pair.socketpair` | `kern_socketpair(AF_UNIX, SOCK_STREAM \| SOCK_NONBLOCK \| SOCK_CLOEXEC)` -> 0, two distinct descriptors | bridgenet `kern_socketpair` |
| 2 | `pair.cloexec` | the descriptor-table flag byte of BOTH ends is 1 (`cloexec=1,1`) | `cloexec=0,0` / `1,0`: the adapter's `O_CLOEXEC` forwarding (`falloc` flags `0x100000`) does not reach `finstall`; `-1`: the table could not be read (nothing certified) |
| 2 | `pair.nosigpipe` | `kern_setsockopt(SOL_SOCKET, SO_NOSIGPIPE, 1)` -> 0 on both ends | fdnet `kern_setsockopt` kernel-segment record |
| 2 | `pair.write` | `kern_writev` of 4 bytes -> 0, resid 0 | bridgenet `kern_writev` |
| 2 | `pair.read` | `kern_readv` of the peer returns those 4 bytes, resid 0 | bridgenet `kern_readv` (data was queued first: no read can block) |
| 2 | `pair.eof` | `kern_close` of the writer -> 0, then `kern_readv` of the other end -> 0 with resid unchanged (EOF) | |
| 2 | `pair.epipe` | `kern_writev` to the closed peer -> 32 (EPIPE) and SIGPIPE is not pending in `td_siglist` afterwards (`sigpipe=0`) | `soo_write`'s SO_NOSIGPIPE rule (`dis 0x431672`); `sigpipe=not-checkable` when the kabi has no `td_siglist` or SIGPIPE was already pending before the write |
| 2 | `pair.release` | (always) both ends closed | |
| 3 | `rights.socketpair` | a second pair | |
| 3 | `rights.object` | `shm_create` + `fget` + `shm_file_info` -> 0 (a DTYPE_SHM file to send) | |
| 3 | `rights.control` | `m_get2(24, M_WAITOK, MT_CONTROL, 0)` non-NULL with a data pointer; `{cmsg_len 20, SOL_SOCKET, SCM_RIGHTS, fd}` stored (data at +16, `m_len` 24) | bridgenet `m_get2` + the kabi `mbuf_m_data` / `mbuf_m_len` offsets |
| 3 | `rights.send` | `kern_sendit(td, fd, one 1-byte iovec, MSG_DONTWAIT \| MSG_NOSIGNAL, control, UIO_SYSSPACE)` -> 0 and `td_retval[0] == 1`; the control mbuf is consumed whatever happens | fdnet `kern_sendit` (`sosend` with a kernel uio and a control mbuf) |
| 3 | `rights.recv` | `fget` of the peer, `soreceive(so, NULL, uio(1 byte, UIO_SYSSPACE), NULL, &control, MSG_DONTWAIT)` -> 0, the byte, a non-NULL control | the way `bridge.c op_recv` receives |
| 3 | `rights.chain` | the chain holds exactly one control message: SCM_RIGHTS with exactly one descriptor | `fds=<n> cmsgs=<n> rights=<n>` |
| 3 | `rights.file` | `fget` of the received descriptor -> the SAME `struct file *` as the sent one, and `shm_file_info` says DTYPE_SHM | the right survived the trip as the shm object |
| 3 | `rights.release` | (always) the chain freed (`m_freem`), every file reference dropped, the received descriptor, the object descriptor and both socket ends closed | |
| 4 | `kq.socketpair` | a third pair | |
| 4 | `kq.create` | `kq_op(CREATE)` >= 0 (the kqueue descriptor) | shmkq `kq_op` CREATE (`0x3612b0` + the EVFILT_USER registration) |
| 4 | `kq.add` | `kq_op(ADD_READ_ONESHOT, kq, fd, cookie 0x5a17)` -> 0 | `kqueue_register` `0x3608f0` |
| 4 | `kq.poll0` | `kq_op(WAIT, timeout 0)` with no data -> 0 events | |
| 4 | `kq.write` | a byte written from the other end | |
| 4 | `kq.event` | `kq_op(WAIT, timeout 1000)` -> exactly 1 event: `udata == cookie`, no EV_ERROR, `data >= 1` (logged `data=1 flags=0`) | the staging-array harvest of `kqueue_scan` (shmkq.md "WAIT") |
| 4 | `kq.wake` | `kq_op(WAKE)` -> 0, then `kq_op(WAIT, 1000)` -> 0 events AND returns in under 500 ms (`ms=<n>`, measured with `nanouptime`) | the EVFILT_USER wake-up is consumed silently and ends the wait long before the timeout |
| 4 | `kq.del` | `kq_op(DEL)` -> 0 (the oneshot was delivered: ENOENT is success) | |
| 4 | `kq.release` | (always) the kqueue and both socket ends closed (a closed kqueue drops every registration) | |
| 5 | `upcall.socketpair` | a fourth pair | |
| 5 | `upcall.arm` | `fget` of one end; `soupcall_set(so, SO_RCV, handler, cookie)`; the handler has not run (`calls=0`) | fdnet `soupcall_set` |
| 5 | `upcall.fire` | one byte from the peer: the handler ran exactly once, `waitflag == 1` (M_NOWAIT, `edx = 1` of the Sony wake path), `arg == cookie`, `so == the armed socket` | `calls=0`: the upcall was refused or never delivered (the fdnet ring line says which) |
| 5 | `upcall.clear` | `soupcall_clear`, a second byte: the handler did not run again (`calls=1`) | |
| 5 | `upcall.release` | (always) `soupcall_clear` if still armed (BEFORE any descriptor goes: a close wakes the handler with EOF), the file reference dropped, both ends closed | |

The probe handler only records (kernel wake path, sockbuf lock held, nothing printed in it) and returns 0 (SU_OK). Step 5 is last: an upcall is the one step whose failure could leave a kernel-side registration.

## Evidence for the few places the probe reads memory itself

Everything else goes through imports. Two reads exist, both from instructions of the survey image (`dis A-B` = `build/ps5core-work/kdis.py A B` over `~/ps5_kernel/kernel_1060.bin`, raw offsets, KNOWN_FACTS 55):

* **The close-on-exec flag byte** (`pair.cloexec`): `td -> proc -> p_fd -> file table`, read exactly as `fget` `0x749750` does (`dis 0x749768-0x74979c`): `proc = [td + 8]` (kabi `thread_td_proc`), `filedesc = [proc + 0x48]`, `table = [filedesc]`, `nfiles = (u32)[table]` and the fd is rejected
  when `nfiles <= fd` (`cmp [rdx], esi; jbe`), the entry is `table + fd * 0x30` (`lea r12,[rcx+rcx*2]; shl r12,4`) and its file pointer is at `table + fd * 0x30 + 8`. `finstall` `0x748140` stores the flag in the same entry:
  `shr r15d,0x14; and r15b,1` = `(flags >> 20) & 1` (O_CLOEXEC) and `mov byte [rdx + rax + 0x30], r15b` (`dis 0x7481eb-0x748210`), i.e. the byte at `table + fd * 0x30 + 0x30` (`bridgenet.md` "CLOEXEC" quotes `0x7481eb-0x748210` and the `FIOCLEX` sites
  `0x5147df-0x5147f0`). Only these four loads are made, every pointer is tested for NULL first and `fd < nfiles` is required, so nothing outside what `fget` itself touches is read. The table pointer is re-read for every flag; the probe's descriptors are the only ones this thread creates, and a concurrent growth of the table by another
  thread of the process would at worst make the read refuse (`-1`), never read freed memory beyond what `fget` would.
* **SIGPIPE pending** (`pair.epipe`): the kabi `thread_td_siglist` (Sony `td + 0xa0`, bridgenet.md "kabi `thread_td_siglist` = 160"; signal.md section 2: `tdsignal` queues the thread-directed signal on `td + 0xa0`, `dis 0x586bc6-0x586bd2`). The signal set is four u32 words, signal n = bit n-1: SIGPIPE (13) is bit 12 of word 0, read atomically.
  The state is sampled before and after the write; a SIGPIPE that was already pending proves nothing and is reported as `not-checkable` instead of being blamed.

## Release policy (every exit path of every step)

Each step is `body; release` and the release runs whatever the body did (the first failure wins; the release adds its own `FAIL` line only when it cannot release). A step records every resource it created in `bss` the moment it exists:
* a **descriptor** is closed once and never retried (a second `kern_close` could hit a descriptor another thread of the process re-used); the slot is cleared before the call;
* a **file reference** (`fget`) is dropped once, never retried and its result is not judged (the core ignores it too: `_fdrop` may return the destructor's error for the LAST reference, the file is gone either way);
* a **mapping** is unmapped with the exact size; once more if the first call fails (the adapter answers EINVAL for an entry that is already gone, so the retry is safe); a mapping that cannot be removed keeps the file reference, so the object stays pinned instead of being freed under a live window;
* the **control mbuf** is freed with `m_freem` only if `kern_sendit` never consumed it (it consumes it on every path, including its refusals); every control chain `soreceive` returned is freed, **after** its descriptors were collected and closed;
* the **upcall** is cleared before any descriptor of its pair goes;
* the **kqueue** descriptor is closed (which drops its registrations).
Release failures are reported, never retried into a double free: `shm.release` / `pair.release` / ... `FAIL unmap=<rc> close=<rc>`. No wait is longer than 1 s (`kq_op(WAIT)` is only ever called with timeouts 0 and 1000; every read is on a non-blocking descriptor with data queued or EOF).

## Differences from the assignment text, and what the probe assumes (read before the console run)

* **SCM_RIGHTS delivers a descriptor, not a `struct file *`.** FreeBSD's `soreceive` calls the domain's `externalize` (`unp_externalize`), which installs each right as a NEW descriptor of the receiving thread's table and rewrites the control message to hold the descriptor numbers; `core/bridge/bridge.c rights_collect`
  and `dev_gpu_vtest.c` rely on exactly that (they `kern_close` every collected descriptor). The probe does the same and proves the right by identity: `fget` of the received descriptor must return **the same `struct file *`** as the sent descriptor, and `shm_file_info` must say DTYPE_SHM. If a console run shows a
  control message holding a raw pointer, `rights.chain` / `rights.file` will fail and the ring says why.
* `shm.info0` requires a FRESH object to have size 0 and be writable: shmkq.md derives `shm_size` from `shm_alloc` (zeroed) and `f_flag = 3`; that is a claim about the Sony kernel the console has not shown.
* `shm.shrink_busy2` (a shrink after the first of two unmaps is still EBUSY) assumes `shm_kmappings` is a counter incremented once per `shm_map` (shmmap.md: "`shm_kmappings++` under the object lock" per call; `shm_dotruncate` tests `> 0`).
* `upcall.fire` passes a blob function. The fdnet adapter hands the kernel the routed thunk `PS5_ROUTE_UPCALL` (0x2b7b18) and a record; the dispatcher (docs/ps5_ad/upcall.md) calls the handler, so the expected console result is a PASS. Needs the route installed: run the ROUTE step (`core:2:route`) on the blob first; without the route fdnet refuses the arm and the result is `upcall.fire FAIL calls=0`, preceded by fdnet's own `ps5: fdnet soupcall_set refused` line (the run still ends cleanly: nothing armed, nothing wedged). The probe itself changes nothing for either route: it hands `soupcall_set` its function and cookie and only observes.
* `kq.wake` uses `nanouptime` (a required import, survey one-to-one) for its elapsed-time judgement: the wake must end a 1000 ms wait in under 500 ms.

## Stage hunk (APPLIED: ps5_abi.h PS5_E_NETPROBE, ps5_stage.c rung-100 branch in the stage-6 block; kept here as the record)

`core/target/ps5/ps5_abi.h`, next to `PS5_E_EPLADDER` (29):
```c
#define PS5_E_NETPROBE          30          /* stage 6, rung 100: the bridge/device adapter probe failed: detail = its result word & 0xffff (PS5_NETPROBE_* | check << 8); the ring has the line */
```
`core/target/ps5/ps5_stage.c`: add `#include "ps5_netprobe.h"` after `#include "ps5_epladder.h"`, and in the stage-6 block (`if (req == PS5_STAGE_LADDER) {`) insert the rung-100 branch AFTER the implicit PREPARE
(`if (!lkl_ld32(&lkl_keep.prepared)) { const int pe = ps5_prepare_run(td, &bases, 0); ... }`) and BEFORE `ps5_epladder_bases(&bases);` (the ladder rungs are 1-5, 7, 41; 100 is not one of them). The rung number is the stage's `ram_arg`; if the EpLadder hook has been reshaped
since, the insertion point is "the stage-6 path after PREPARE, before the ladder's rung dispatch", and the condition is `rung == 100` in whatever name the rung number has there:
```c
        if (ram_arg == PS5_NETPROBE_RUNG) {      /* rung 100 (ps5_netprobe.c, docs/ps5_ad/netprobe.md): the shm / socketpair / SCM_RIGHTS / kq_op / upcall probe, on this thread, through the installed import table only */
            r = ps5_netprobe(td);
            lkl_printf("ps5: netprobe result %08x\n", r);
            if ((r & 0xff) != PS5_NETPROBE_OK)
                return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_NETPROBE, r & 0xffff));
            return finish(td, req, req, PS5_E_OK);
        }
```
With the hunk applied, `ps5_netprobe.c` is linked into the staged shim test (it is in `STAGED_SOURCES`), which calls the REAL probe with the shim's fake `td` and refusing import table: stage 6 rung 100 then ends at `PS5_NETPROBE_IMPORTS` before any kernel call, so `tests/ps5_shim_host.c` should
expect `PS5_E_NETPROBE` there (or define a stub `ps5_u32 ps5_netprobe(void *td)` like its other probes and drop the module from `STAGED_SOURCES`). Loader config: `core:6:rung=100` (the stage argument carries the rung in bits 8..19, as for the ladder).
Expected ring of a clean run: `ps5/expected/netprobe.ring` (`python3 ps5/ring_expect.py <ack-markers.log> ps5/expected/netprobe.ring`).

Build integration (done): `core/build/core.mk` `CORE_SOURCES += core/target/ps5/ps5_netprobe.c`, `tests/ps5_shim_host.py` `STAGED_SOURCES`, `tests/ps5_ad_host.py` (package `netprobe`, script `tests/ps5_netprobe_host.py`).

## What the host test models and enforces

`tests/ps5_netprobe_host.c` wires a **fake kernel** into a `struct lkl_kimports`: shm objects (`size`, `kmappings`, EBUSY below a live mapping, exact-entry `shm_unmap`, two windows of one object aliasing the same memory through a memfd), the Sony descriptor table in its real layout (`[td+8]+0x48` -> filedesc -> table, `nfiles`, 0x30-byte entries at +8,
the flag byte at `table + fd * 0x30 + 0x30`, decoy bytes on both sides of it), file objects with reference counts, AF_UNIX stream socketpairs (byte queues, SOCK_NONBLOCK, EOF, EPIPE + SIGPIPE in `td_siglist` unless SO_NOSIGPIPE / MSG_NOSIGNAL, a receive upcall run with waitflag 1 by every enqueue and by the peer's close),
control mbufs (`kern_sendit` consumes them and holds a file reference in the message; `soreceive` externalizes the right into a new descriptor and returns a fresh control chain), a kqueue (oneshot read registrations, an EVFILT_USER wake-up consumed silently, timed waits on a fake clock). It counts VIOLATIONS (an import called with another td, a
user-segment or multi-iovec uio, a blocking read on an empty blocking socket, a wait with no timeout or over 2 s, a file dropped below zero, a shm object freed while mapped, an upcall left armed on a closed socket, a ring line over 118 bytes or with a pointer) and LEAKS (descriptors, files, shm objects, sockets, kqueues, mbufs, mappings, armed upcalls).

| test | what it checks |
|---|---|
| clean run | result 0, 49 ring lines (48 checks + `done ok`), steps in order, every step ends in its `.release` line, no leak, no violation, no pending SIGPIPE, no sleep, a rerun on the same state gives the identical ring |
| fault injection at every kernel call (57 calls) | each call failing in turn: the result code is that step's, the check ordinal is that of the clean-run line the call belongs to, the FIRST failing ring line is exactly that line with `FAIL`, it is the only failing line, nothing of a later step ran, the last line is `done FAIL result=<the returned word>`, and nothing is leaked unless the failing call was a `kern_close` the kernel refused |
| fault injection + a second fault in the release path | after the first fault, the k-th close / unmap fails too (k = 1..): same result code and check, no violation, a leak only when a close or both unmap attempts of one mapping were refused |
| behavioural faults of the fake (46) | one per check: no CLOEXEC on one or both ends, a short write, wrong bytes, no EOF, no EPIPE, SIGPIPE queued despite SO_NOSIGPIPE, a coherence break, a shrink under a mapping, an unmap of a part, a second exact unmap accepted, the count as a flag, rights dropped / wrong level / two descriptors / not a shm file / another shm object, control without data, a wrong send count or byte, kq events (stale, missing, wrong cookie, duplicated, error, a wake that times out or is reported as an event, DEL of a delivered oneshot failing), upcall (never, twice, waitflag 2, wrong arg, not cleared, run at arm time) and a `shm_unmap` that never works (the release must report the leak): each gives exactly the expected failing line and code |
| missing imports / kabi | each of the 20 imports NULL, each kabi offset ABSENT, `sizeof_uio` over the probe's buffer: result 1, `missing=<name>`, not one kernel call, nothing leaked |
| table / signal | no `td_siglist`: `not-checkable`; SIGPIPE pending before: `not-checkable`, no blame; `nfiles` 4, no file table, no `p_fd`, no `td_proc`: `pair.cloexec FAIL` and nothing certified |

`tests/ps5_netprobe_host.py` additionally compares the dumped rings with `ps5/expected/netprobe.ring` (the clean run line by line; every faulty run must be rejected by the forbidden pattern), builds the probe with the blob's freestanding flags (undefined symbols only `lkl_printf`, the import table and the kabi; no initialised data, no data
relocations) and runs the mutation set (every deliberate break of the probe, applied one at a time, must make the host test fail; a mutant that does not apply is itself a failure).
Not host-testable: that the Sony kernel behaves like the fake (that is what the console run is for), the interleaving of other threads' ring lines (bounded by the 118-byte rule above), and the real kernel stack depth (the probe's frames are small: the largest are two 160-byte uio buffers and eight 24-byte kq events).

## Console questions this probe answers (one run)

1. shm: can the object be mapped twice, is the 256 KiB pattern coherent through both windows, does the shrink answer EBUSY exactly while a window lives, is the unmap exact (shmmap.md console questions 1 and 2).
2. pair: is the close-on-exec byte set on both ends of `kern_socketpair(.. | SOCK_CLOEXEC)` (bridgenet.md console question 1), do `kern_writev` / `kern_readv` / EOF / EPIPE behave, is SIGPIPE really not queued with SO_NOSIGPIPE (the `td_siglist` word).
3. rights: does `m_get2` + `kern_sendit` + `soreceive` carry an shm descriptor to the same `struct file` (bridgenet.md console question 3, fdnet.md console question 1 with a control mbuf).
4. kq: does `kq_op` deliver a oneshot read event with its cookie, time out on 0, and end a wait on the EVFILT_USER wake (shmkq.md console question 2).
5. upcall: does a routed handler run exactly once with waitflag 1 and the cookie, and never after `soupcall_clear` (fdnet.md console question 4; the batch-95 convention: last).
