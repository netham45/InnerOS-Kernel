# PS5 backend plan

Status: plan. Nothing in this file has run on the console unless it cites a
console result from `~/ps5_wayland` (firmware 10.60). Sources:
`~/ps5_wayland/docs/PS5-DEV-GUIDE.md` (the guide), `~/ps5_wayland/probes/lkl/RESULTS.md`,
and a read-only inventory of this repository's native dependencies
(`agent://Ps5Inventory`, 2026-10-17; file:line references below come from it).

## Goal and architecture

Run the existing external-user runtime on the PS5 as plain payloads: one
supervisor owning the single LKL kernel, and Linux processes executing as
translated code in native worker processes with native memory projection.

- Keep the current design: serial LKL kernel, parallel native user threads,
  native projection of LKL RAM into workers. It is the only design with
  usable performance for games and multi-threaded applications.
- Fallbacks only, not planned work: a single-process variant and a software MMU.
- Native platform code stays under `host/freebsd`. PS5 differences are a
  build profile of that code (`PLATFORM=ps5`), not a second backend.
- The FreeBSD/QEMU target remains the primary test bed. Every PS5 change must
  build and pass on FreeBSD 14 first, then under the PS5 emulation profile on
  the VM, and only then on the console.

## Repository and console boundaries

- `~/ps5_wayland` is a separate, read-only reference repository. Never edit
  it, build in it, run its environment or tools, or write its caches and build
  products. This repository's PS5 build has no runtime or build dependency on
  that checkout.
- The PS5 console is locked by the user. No console action of any kind,
  including `ps5ctl`, Payload Manager calls, or pings, is permitted without
  explicit permission.

## Ground rules on the console (from the guide, §5)

- Run only as plain payloads (elfldr). Never `fork`/`vfork`/`rfork` in the
  foreground game app; payloads may fork before starting LKL, but never fork a
  live LKL kernel. Never use VideoOut from a payload.
- Bound every probe (alarm/watchdog under 60 s), log an explicit `EXIT <code>`
  line, pull logs from the host (`common/ps5log`, `tools/ps5ctl logs`).
- Check `ps5ctl ps` before and after each run. Run risky probes one at a time
  (`run.py --ack-window`). Stop all console actions at the first failure.
- No busy-waiting on every core; keep the keepalive running.
- Every console crash costs the user a manual power cycle, so console runs
  happen only after the same code passed on the VM profile.

## Blockers and decisions

Ranked by how early they stop the runtime. "Decision" is agreed; "Open" still
needs a probe result.

### 1. Worker creation (runner launch)

PS5 cannot `execve` an unsigned runner ELF. Each supervisor therefore creates
its resident zygote as its first operation: it creates one socketpair and forks
before parsing configuration, allocating runtime state, creating a pthread, or
calling `lkl_init`. The child never becomes a supervisor and never contains a
live LKL kernel.

Decision: one inherited zygote transport for production workers.
- The pristine child inherits the socketpair and serves authenticated,
  versioned worker requests. The supervisor sends per-worker
  control/report/code/backing/time descriptors with `SCM_RIGHTS`; no TCP
  bootstrap, runner upload, or worker `posix_spawn` remains.
- Each worker maps its RX entry page and enters an authenticated control-page
  bootstrap pause with the supplied cookie. Translated and external workers
  are never attached with `ptrace`; register, xstate, fault, memory-copy,
  resume, and exit operations stay on the control-page transport. No runner
  uses `getppid()` authentication or `PROC_PDEATHSIG_CTL`; control EOF and
  bounded deadlines are the liveness contract.
- The supervisor monitors the direct zygote child with kqueue `NOTE_EXIT` and
  reaps it with `waitpid`. The zygote reaps each direct worker; closing the
  inherited service socket terminates and reaps every remaining worker.
- FreeBSD and PS5 use the same authenticated runner/control-page transport;
  there is no alternate native-debugger backend.

### 2. 4 KiB Linux pages on a 16 KiB host
Linux remains a 4 KiB ABI. The existing external-user path reports one
`MAP`, `UNMAP`, or `PROTECT` delta per Linux PTE and applies that delta
directly in the runner. Under the PS5 profile this is now a measured failure,
not a hypothetical one: `artifact://12958:90-93` reaches
`external_user_runner_ready`, then the first 4 KiB `UNMAP` fails with `EINVAL`
(kind 2, address 1342107648, length 4096, physical offset zero). The console
raw-syscall `backing` probe is still required because the profile cannot prove
whether a libkernel bypass exists, but P3 correctness must not depend on such
a bypass.

Decision: add a 16 KiB projection layer while preserving 4 KiB PTE semantics.
Keep separate `guest_page_size=4096` and `projection_granule=16384` values in
the control ABI; do not change the LKL page size or reinterpret the existing
guest-page field. Each external mm owns a sparse projection table keyed by
aligned 16 KiB guest address. A table entry contains four authoritative
subpage slots: present, backing offset, and guest R/W/X permissions.

`guest_worker_vm_project` consumes an LKL batch transactionally:

1. Validate the ordered 4 KiB deltas and apply them to a temporary copy of
   every touched 16 KiB entry. Initial slots are absent; `PROTECT` is valid
   only for a present slot.
2. Classify each resulting entry. `EMPTY` has no guest pages. `DIRECT`
   requires all four pages present, a 16-KiB-aligned first backing offset,
   four consecutive 4 KiB offsets, and identical permissions. Every other
   combination is `MIXED`.
3. If the native block image changes, park every worker sharing the mm,
   invalidate translated blocks and direct links covering the whole touched
   16 KiB entry, and only then alter native mappings. A MAP-only batch may
   skip that barrier only when the old and new entry are byte-for-byte
   identical; adding a subpage can reclassify `MIXED` to `DIRECT` and is not
   intrinsically safe.
4. Send full aligned block records to the runner, never the original 4 KiB
   deltas. `EMPTY` becomes a 16 KiB `PROT_NONE` reservation, `DIRECT` becomes
   one 16 KiB shared fixed mapping, and `MIXED` remains a 16 KiB `PROT_NONE`
   reservation. Runner validation requires aligned address, length, and
   direct backing offset. A control-ABI version bump makes old runners reject
   the new record rather than misread it.
5. Publish the new table entry and generation only after every runner
   acknowledges the batch. Any partial native failure fails the mm closed;
   it must not commit a registry state that disagrees with native mappings.

The supervisor table is authoritative. A compact, read-only per-worker mirror
is part of the versioned control mapping; entries are published behind a
generation/seqlock only after the native batch commits. Runner code may read
the mirror to dispatch an access but may never mutate it.

`MIXED` is a correctness path, not a union-permission mapping. Translated
memory operands consult that mirror before native access. A slow operand
validates every byte against the four guest slots and then addresses the
canonical backing through a private 16 KiB alias of the aligned physical
block. Cross-subpage operands whose pages are not physically adjacent are
lowered to an explicit helper with the decoder's precise load/store and fault
semantics. A locked operation that fits one physical block executes against
the canonical shared backing. A locked operation spanning nonadjacent
physical blocks uses a stop-the-mm transaction: park sibling workers, perform
the decoded operation on canonical backing, then resume them. A process-local
mutex is insufficient because direct aliases in other workers would not
participate.

Instruction fetches use the existing translation publication/copy path and
separately check guest execute permission; source pages are never made
natively executable. Supervisor copy-in/copy-out also uses canonical backing
offsets, not the inaccessible guest reservation. Consequently an absent or
read-only 4 KiB slot cannot be reached merely because a neighbor is writable,
and there is no stale alias to a freed PFN.

The fast path may strip native `PROT_EXEC` because translated workers execute
only sealed island code, but it must preserve guest execute permission in
the projection table. LKL order-2/group allocation is an optimization after
the mixed path is correct: use it, plus 16 KiB-compatible unmapped-area
selection, to make anonymous and page-cache quartets `DIRECT`; never pin or
expose an unmapped subpage solely to force the fast path.

P3 gates are:

- a deterministic projection state-machine test covering every present-mask
  shape, noncontiguous PFNs, permission mixtures, repeated deltas, partial
  unmap/protect, generation rollback, and failure injection;
- translated loads, stores, instruction fetch, cross-page operands, atomics,
  fork/COW, `MAP_FIXED`, and shared-file coherence through both `DIRECT` and
  `MIXED`;
- profile syscall evidence that projection `mmap`, `mprotect`, and `munmap`
  addresses, lengths, and file offsets are always 16 KiB aligned, with no
  union-permission widening or native execute mapping of source pages;
- the 48-case/62-fixture FreeBSD parity suite, focused external lifecycle and
  thread gates, and the PS5 cross-build census remain green; and
- the profile advances beyond the exact `artifact://12958` projection
  failure. The bounded console `backing` result is recorded before P3 is
  declared complete.

### 3. LKL's own 4 KiB kernel aliases

Not in the earlier list; found by the inventory. For non-external mms (init_mm,
vmalloc) LKL maps each 4 KiB page at its kernel VA with `shmem_mmap` and
`BUG_ON(res != va)` (`vendor/lkl/arch/lkl/mm/mmu_mem.c:58-74`, called from
`pgtable-mmu-3level.h:405-416`). On PS5 this fails during LKL boot, before any
worker exists.

Decision: keep this separate from external-user projection because native LKL
kernel code cannot use the translated `MIXED` helper. Where the requested
kernel VA is not semantically observable, use the existing direct-map address
and create no alias. For real vmalloc/vmap aliases, make the LKL allocation
unit a 16 KiB host container: align and round the vmap area to 16 KiB, populate
each container from one aligned order-2 physical group, call `shmem_mmap` and
`munmap` only for the complete container, and retain the group until all four
4 KiB PTE slots are gone. Padding slots stay kernel-private and are never
returned as guest pages. A noncontiguous or partially populated quartet must
fail allocation before page-table publication; it must not fall back to a
4 KiB host call or map unrelated PFNs. Trace-based boot tests must show that
every LKL host map/unmap is 16 KiB aligned under the profile. The console raw
probe may permit a separately qualified fast path, but is not the default
correctness mechanism.

The contiguous-PFN publisher (`mm/vmalloc.c:vmap_pte_range`) must also use
`set_ptes()` for a whole host container. Raising `page_shift` in
`__vmap_pages_range_noflush()` alone is insufficient: without
`CONFIG_HUGETLB_PAGE`, the generic contiguous-range path otherwise calls
`set_pte_at()` once per 4 KiB page. Container allocation order remains a hard
minimum after huge-vmalloc selection and allocation retry; no order-0 retry is
allowed on a 16 KiB host. Page-array validation covers all four PFNs even when
the caller already supplied the host shift. Kernel alias teardown clears each
authoritative slot and removes the native container only at its last slot.

On hosts whose native granule exceeds `PAGE_SIZE`, the pre-worker bootstrap
argument stack is not a supervisor alias. With `CONFIG_LKL_EXT_USER`, every
allocated user mm (including the temporary `kernel_execve()` argument mm for
LKL's placeholder `/init`) then owns independent page tables and is
page-table-only before worker activation. GUP and argument copying use its
physical pages through the direct map. On 4 KiB hosts the legacy flat
pre-activation mmap ABI remains unchanged; active external mms are always
independent. The normal FreeBSD parity matrix and a real PID1 boot are required
regression checks for this capability-dependent classification.

### 4. VA ceiling and native address-space occupancy
Mappings at or above `0xff00000000` fail ENOMEM on PS5. Today's ceilings are
2^47 (`mm.c:22`, `uaccess.h:15`, `worker.c:88`, `control_page.h:36`), the time
page sits at `0x5fffff000000` (`linux_time.h:18`, fatal at `runner.c:113`), and
LKL `TASK_SIZE` is `ULONG_MAX`.

Decision: lower the guest layout below `0xff00000000`: TASK_SIZE, mmap base,
the time page, and the island/native reservations. Also found by the
inventory: a PS5 payload already has libkernel, libc, emutls and elfldr
mappings (roughly `0x200000000`-`0x9xxxxxxxx`). The runner must enumerate its
native mappings at bootstrap and reserve all of them as `[lkl-native]` VMAs,
otherwise Linux can hand those addresses to the guest and a projection would
overwrite libkernel. Needs a console probe of `KERN_PROC_VMMAP` (untested).

### 5. Signal frame layout
The fault and pause handlers use FreeBSD 14 `ucontext`/`mcontext` fields
(`runner_trampoline.c:948-966`, `:2377-2432`). On PS5 the mcontext starts at
`uc+64`, RIP is at `uc+224`, and the native mc_len is 1152.

Decision: one adapter under `host/freebsd/fault_context.c`. Open,
console-only: the offsets of
`mc_fsbase`/`mc_gsbase` and whether sigreturn applies them; the xfpustate
pointer/length and XSAVE restore (the trampoline currently aborts unless
xfpustate length is 320).

### 6. FreeBSD 11 base, libc quirks, toolchain
The runtime is built with FreeBSD 14 base cc/gcc, a static runner, and
FreeBSD 13/14-only APIs (`kqueue1` `worker.c:1003`,
`posix_spawn_file_actions_addclosefrom_np` `worker.c:2127`, `memfd_create`
`control_page.c`/`src/lkl/time_page.c`, named `shm_open`
`posix-host.c:748`) and FreeBSD 14 struct layouts (kevent, stat,
kinfo_vmentry). `F_DUPFD_CLOEXEC` is used in a dozen places (worker.c,
posix-host.c:771) and is silently wrong on PS5. The trampoline relies on gcc
`-ffixed-r15`.

Decision: `libps5compat` and the PS5 cross toolchain are owned by this
repository. The shim sources and overlay headers live in `ps5/compat/`;
`ps5/cross/` contains the `prospero-clang` compiler proxies, compat bootstrap,
pkg-config confinement, Meson/CMake files, and `public-loader.dyn`. The shim
provides:
- correct CLOEXEC/NONBLOCK behaviour for every fd-creating call;
- `accept4`, `ppoll`, `pipe2`, `dup3`, `kqueue1`;
- raw syscalls with carry→errno and fork's second return;
- eventfd/timerfd over kqueue where the runtime needs them;
- `memfd_create` and named shm mapped to `SHM_ANON`;
- a header overlay that makes syscall numbers ≥ 532 a compile error.

The build environment is `ps5/env/run`: a rootless Podman image locked by base
digest and Arch Archive snapshot in `ps5/env/env.lock.json`. It mounts only
this repository. `make ps5-sdk` checksum-verifies SDK v0.44 from
`ps5/sdk.lock.json` into `.sdk/`; `make ps5-compat` builds
`build/ps5/libps5compat.a` and runs its native regression tests.
`PLATFORM=ps5` selects `ps5/cross/bin/prospero-clang`. The cross-compile census
builds `host/freebsd` and `src/lkl` against this in-repository toolchain. The
normal default remains `PLATFORM=freebsd`.

Replace the `-ffixed-r15` dependency with an explicit register-reservation
scheme that clang supports (assembly stubs or clang's `-ffixed-*` if available
for x86 in the pinned LLVM; verify).

### 7. Memory budget
About 6 GiB of flexible memory per payload [EXTERNAL]; 1/2/4 GiB `SHM_ANON`
maps pass; 8 GiB only through windows. LKL RAM is one large `SHM_ANON` object.
Each worker has one 256 MiB logical code-storage `SHM_ANON` object. Its file
and supervisor mapping initially cover 16 MiB and grow together on demand;
failed remapping never shrinks an already enlarged file. The dedicated
projection LWP receives the same object by `SCM_RIGHTS`; it does not allocate
or map a second, unused code object. Control ABI 26 publishes the committed
extent atomically after successful growth, before live/fork/thread code maps,
while retaining the separate logical capacity for admission. This avoids
requiring raw FreeBSD-14 `fstat(551)`, which the PS5 profile correctly rejects;
the initial native bootstrap still checks the backing through libc `fstat`.

The 2026-10-21 Ubuntu run
`artifacts/ps5/20261021T201957Z-ubuntu-init/04-payload-log.stdout`
reached 15 live 256 MiB code objects (3.75 GiB) after workers 1794 and 1795
were reclaimed.  The redundant projection object for worker 1799 would have
been object 16 (4 GiB) and returned `ENOMEM`; every successfully retired
projection object reported zero resident bytes.  The old failure record did
not distinguish `memfd_create`, `ftruncate`, and `mmap`, so the exact failing
native call is not claimed.

The later normal run `20261021T204631Z-ubuntu-init` reached eight forks and
three execs, then failed its first-island reservation with `ENOMEM`; the
reservation substage was not recorded. Demand-sized backing is qualified by
the focused backing-file regression and K4/K16 fork-generation, lifecycle,
thread, and dedicated-projection U1 cases in
`20261021T203052Z-ubuntu5-repair/host-abi26-regressions.json` (all ten pass).
It has not yet been exercised on the PS5, and a quota explanation for that
later reservation failure remains unproven.

Open: a bounded console probe to find whether the budget is per process or
system-wide. If per process, a helper payload owns extra memory and hands it to
the supervisor by fd.

### 8. Thread cap
Thread creation hits EAGAIN after 510 new threads per process. The supervisor
has LKL host threads, a timer thread and one kernel-driver thread per Linux
process (`worker_process.c:2297`); workers have one native thread per Linux
thread.

Decision: count threads against a budget in both supervisor and workers and
fail with Linux EAGAIN, not a crash. Move per-process kernel drivers to a
bounded pool before the desktop. M:N threading in workers only if desktops hit
the cap.

### 9. GPU
Vulkan already runs on the console through `ps5wl-gpud` (virglrenderer vkr on
RADV, inside the foreground compositor).

Decision: an LKL virtio-gpu device implementing capset discovery, host-visible
blobs as SHM fds over SCM_RIGHTS at 16 KiB alignment, shmem seqno fences, the
virtio-mmio shm-region gap in `tools/lkl/lib/virtio.c`, and a device-PFN
mapping class, talking to `/system_tmp/ps5wl-gpu-lkl`.

### 10. Display
Decision: first a Wayland passthrough. A supervisor bridge connects LKL's
AF_UNIX Wayland socket to the compositor's `/system_tmp/wayland-0` and
translates fds, so guest `wl_shm` memfds become host `SHM_ANON` fds with zero
copies. Venus/virtio-gpu (blocker 9) follows. The RFB presenter binds
127.0.0.1 only (`display_rfb.c:810`) and the console can't be reached on
loopback from the PC, so it needs a LAN bind policy if kept on PS5.

### 11. Console and testing access
Decision: an xterm.js server inside the supervisor (HTTP plus a WebSocket
bridged to a Linux pty in LKL), used from a PC browser. It avoids VideoOut and
the foreground-app constraints.

### 12. Smaller items
- Worker creation and execution use only the authenticated control-page
  transport on both FreeBSD and PS5.
- Payloads get no argv and no environment; the supervisor reads about 30
  `getenv` knobs. Replace them with one config file under `/data`.
- `wait4`/`waitpid`/SIGCHLD assumptions for workers that may not be children
  (`worker.c:1006`, `:1112`, `:1270`): use NOTE_EXIT everywhere.
- Networking uses supervisor-owned host socket passthrough for both FreeBSD
  and PS5; the packet NAT backend and its GLib dependency are removed. Guest
  AF_INET/AF_INET6 TCP and UDP descriptors retain ordinary Linux
  connect/bind/listen/accept, nonblocking readiness, poll/epoll, shutdown,
  naming, error, and required socket-option semantics. Configured guest
  listeners map to explicit host ports. The normal FreeBSD focused network ABI
  probe passed bidirectional TCP, listener forwarding, and poll/epoll wakeups
  (`created=3`, `accepted=1`, `passed=true`). The console capability probe
  proved native outbound TCP, a LAN-address listener, and UDP DNS on firmware
  10.60 (`20261019T210210Z-socket`).
- Runner-internal 4 KiB layout (control/service reservations, 4 KiB guard
  pages, code ranges encoded `>>12`, 4 KiB island pages, the time page):
  mechanical, but a control ABI version bump.

## Testing strategy

Three levels, in order. A change does not reach the console until it passed
the level before.

1. **FreeBSD 14 VM, normal build.** All existing gates stay green.
2. **FreeBSD 14 VM, PS5 profile.** A shim (LD_PRELOAD/`--wrap` plus a build
   flag that routes the trampoline's raw syscalls through the same checks) that
   reproduces PS5 constraints:
   - execve/posix_spawn of a runner fails EACCES; worker creation must continue
     through the inherited pre-init zygote without an elfldr emulator daemon;
   - every mmap/mprotect/munmap address, length and file offset must be 16 KiB
     aligned, and `getpagesize`/`sysconf` return 16384;
   - mappings at or above `0xff00000000` fail ENOMEM; PROT_NONE decoys occupy
     `0x200000000`-`0x9ffffffff` to simulate libkernel;
   - `PROC_PDEATHSIG_CTL` fails ESRCH; ptrace fails EPERM;
   - `F_DUPFD_CLOEXEC` misbehaves as on PS5; CLOEXEC flags are ignored;
   - 510 threads per process (`kern.threads.max_threads_per_proc`);
   - QEMU CPU model with AVX-512 masked (XCR0 = 7, 832-byte XSAVE, as on PS5).
3. **Console.** Only what the profile can't reproduce: signal-frame details,
   the raw 4 KiB mmap bypass, real native VMA occupancy, foreground elfldr
   payload startup, libkernel exports, the memory budget, the thread ceiling,
   unprivileged networking, and stability under many workers.

Cross-compile checks (`make PLATFORM=ps5 ps5-cross-census`) run entirely in
`ps5/env/run` on the PC with no console access.

## Order of work

1. **libps5compat and the cross-compile census.** Extend the shim, add the
   ≥532 header overlay, cross-compile `host/freebsd` + `src/lkl` and fix every
   error; same sources build and pass on the FreeBSD VM. Build the PS5
   emulation profile.
2. **Pre-init zygote.** Fork the pristine zygote before LKL or pthread startup,
   pass worker descriptors with SCM_RIGHTS, enter the RX worker bootstrap, and
   monitor/reap with NOTE_EXIT. Pass the external-user gates under the profile.
3. **16 KiB projection, with a bounded page-size probe.** Implement the
   external-mm block table and `MIXED` correctness path first, add `DIRECT`
   classification and order-2 allocation as optimizations, then convert LKL
   kernel aliases to host containers (blocker 3). Run `backing` on the console
   one at a time with the acknowledgement window; a raw-syscall success is an
   optional separately qualified fast path, not a prerequisite for correctness.
4. **Memory probe.** Per-process vs system-wide budget; helper process if
   needed. Lower VA layout and native-VMA reservation land here too.
5. **Console bring-up.** Supervisor + zygote + runtime on the console, a
   static Linux fixture, then busybox/bash, reached through the xterm.js console.
6. **Wayland bridge** to the compositor.
7. **virtio-gpu / Venus.**

## Acceptance per milestone

- P1: `prospero-clang` builds `host/freebsd` + `src/lkl` with zero errors;
  VM gates green in both normal and PS5-profile builds.
- P2: under the PS5 profile, the external-user lifecycle, fork/exec, thread and
  signal gates pass with no posix_spawn/execve of the runner.
- P3: console `backing` probe result recorded; all projection host operations
  satisfy 16 KiB alignment under the profile, mixed-subpage semantics pass,
  and the lifecycle advances beyond the exact `artifact://12958` failure.

- P4: memory budget result recorded; the runtime boots LKL on the console
  within it.
- P5: on the console, a Linux shell in a browser via xterm.js runs `ls`, `cat`
  of an LKL-only file, fork/exec, and exits cleanly, with real exit statuses
  and pulled logs.
- P6: a Linux Wayland client from LKL shows on the TV through the compositor.
- P7: a Vulkan client in LKL renders through Venus on the PS5 GPU.

### P3 implementation status

The protected implementation is on branch `ps5-p3` at commits `6f53de5`,
`925f712`, and `0ca13db`.
The ignored pinned-LKL delta is
`patches/lkl/pending/0101-ps5-16k-projection.patch` (SHA-256
`f32b56fba2122d191a2989c4a48c7590316b3cc897617f1b2f0d64ab7ee76262`);
it applies after top-level `0001`--`0015`, `0017`, and current `0100`.
`artifacts/BLOCKER.md` records the design and actual check results. P3 remains
unaccepted: slot A was down, no console probe was authorized, and the focused
fixture still needs process-probe wiring plus deterministic failure injection.
