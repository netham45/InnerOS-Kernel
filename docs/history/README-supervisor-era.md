# LKL-backed Linux execution on FreeBSD

The authoritative qualification verdict and its evidence are in **Current
status** below.  Introductory architecture and later chronological records do
not imply a PASS.

The runtime uses one native supervisor-owned LKL instance with
separately exec'd native FreeBSD runners. QEMU runs FreeBSD, not the Linux
applications directly. Linuxulator, a Linux VM runtime, and FreeBSD kernel
changes/modules are forbidden. Instrumentation changes private in-memory
executable mappings only; Linux binaries on disk remain unchanged.

## Current status (authoritative)

This section is the single current status page.  Later sections describe
reproduction commands, architecture, and chronological debugging evidence; a
historical milestone does not override the verdicts here.  A printed marker is
never sufficient: a PASS requires the corresponding harness JSON or status
record to contain a real zero exit and `timed_out:false`.

### Proven on stock FreeBSD

| Capability | Current evidence |
|---|---|
| Host and kernel | FreeBSD 14.4 `GENERIC`, QEMU 8.2.2 with KVM and `-cpu host`; no Linuxulator, BSD kernel patch/module, TAP, or host firewall change.  The PS5 backend is not qualified. |
| M0/M1 | VM/serial and native LKL VFS records are retained.  M1 is native LKL service execution, not Linux ELF execution. |
| Linux execution | The translated runner keeps original guest text NX and publishes only validated RX fragments. The control-page transport is the sole native worker backend. Native fixture paths are canonicalized before zygote upload, so the uploaded runner's working directory cannot affect execution; bootstrap load failures report their native errno instead of collapsing to a report-pipe `EPIPE`. |
| Process ABI | Fork/vfork/exec/wait, signals, credentials, mappings, descriptor isolation, shared mappings, revoke, and lifecycle stress have real zero-status fixture records.  Linux exec uses combined stack-byte accounting rather than the former 16-argument/64-environment limits (`artifacts/kvmhost/p8-process-argv-env-linux-limits.{json,log}`).  Once a native endpoint no longer has a process-table entry, retirement treats that `ESRCH` as terminal proof instead of waiting for an already-consumed exit event; the supervisor then commits only that Linux task's exit.  Dead native projections accept later Linux MMU revocations so one userspace failure cannot abort PID1 shutdown.  Halt preparation explicitly drops PID 1's final file table and `fs_struct` after rehoming it outside the image.  Device unmount and kernel halt then run in a separate LKL host task with private filesystem state, rather than dereferencing the halted PID1's released `fs_struct`; root unmount remains a strict shutdown check. |
| M5 multiprocess | **Qualified.** Native shared-window/shared-memory, M3, both M4 records, revoke-wait, and translated lifecycle stress pass in one persistent supervisor/LKL instance.  The PID1 runtime also manages concurrently resident daemons and hundreds of fork/exec/exit/reap lifecycles.  Fixture isolation and shared-file checks, not process count alone, are the formal M5 authority. |
| Regression matrix | The last banked pre-poweroff matrix has outer status zero and all 23 component harness records have `exit_status:0` and `timed_out:false` (`artifacts/kvmhost/p8-acceptance-sequential-matrix-{status.txt,log}`). |
| Stock Ubuntu boot and SSH | The exact Ubuntu image SHA-256 is `4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.  Stock PID1 reaches `multi-user.target`; networkd, wait-online, network-online, ssh, and multi-user are active.  Developer-origin SSH authenticates as `ubuntu`, obtains a PTY, observes a real 24x80 to 24x100 `SIGWINCH`, runs `top` and `vim`, and exits normally. |
| Full acceptance | **Qualification remains blocked after classifying and fixing the translation-fetch failure.** Fetches now use the authoritative Linux mm result: an inaccessible or non-executable PC becomes a synchronous Linux instruction page fault instead of aborting the runtime.  PID1 reproduced the former PC `0x372b4fe0` after `rt_sigreturn`; its VMA and PTE were present but read/write-only, while the registry and native projection agreed, and the runtime continued past it (`artifacts/ubuntu-pid1-acceptance/20261018T042011424133Z/run-1/guest-runtime.log`).  H parity run `20261018T040953191048Z` passes all 48 cases and 62 fixtures with stable source (`artifacts/ext-user-parity-fetch-fault-final.json`).  Later PID1 runs are blocked by an independent native-control timeout/poison while resuming an ordinary CPU fault, so `ssh.service` and the 100x `/bin/true` timing are still unrecorded.  Full acceptance still requires two consecutive combined records with all-zero statuses. |

External-user child setup clears the LKL scheduler and exit jump-buffer flags
copied by generic thread-stack setup. A native endpoint reclaimed before its
first guest entry therefore exits through its own continuation instead of a
parent entry guard whose native stack may already be gone. The reserved halt
endpoint is a kernel task, so userspace shutdown does not signal or wait for it.

The orderly-poweroff acceptance command is:

```sh
scripts/run-ubuntu-pid1-acceptance.py \
  --host kvmhost --remote-root /root/lkl-freebsd \
  --slot-lock /root/slotA.lock \
  --vm-port 2222 --runtime-port 2223 --runs 2
```
External-user execution is unconditional; no backend selector is required.
The driver connects through the runtime's forwarded SSH socket; an inactive
`ssh.service` is not failure while socket activation is waiting for a client.
Each run has a twenty-minute runtime budget and a short VM-harness cleanup
allowance for canonical-image verification and disposable-image removal. The
SSH probes are bounded and stop when their watched runtime exits; a timeout
cannot pass. A failed pre-SSH or network/package probe writes a run-unique
abort request and signals only the recorded runtime session's process group.
That group includes the runtime's private elfldr emulator, but excludes the
first-boot cleanup shell and both SSH transports. The driver leaves those
transports alive until the already-bounded VM harness emits its record, verifies
the canonical image, removes the disposable image, and releases the slot lock.
The guest job disables core dumps so a failed native supervisor cannot fill the
slot with a full-address-space core.
Use `--ssh-ready-only` for the focused authenticated-SSH and orderly-poweroff
gate: it attempts the command as soon as SSH answers and does not run the
separate DNS/HTTP/package suite or wait for multi-user readiness. Its network
package driver status remains null, not a fabricated successful result.
Process timeline tracing is disabled. `--vm-root` (or `LKL_VM_ROOT`) selects a
private guest checkout without changing the canonical default.

### Default-off application crash snapshots (in-process)

`LKL_CRASH_DUMP=1` enables the native application snapshot writer. Native
builds accept this make variable; PS5 candidates set `LKL_CRASH_DUMP=0` to
`1` in `build/mn.mk`. Native arming additionally requires
`LKL_CRASH_DIRECTORY=/absolute/native/path`; PS5 defaults to
`/data/lklfb-crash`. This is **application memory**, never an on-disk host
klog or LKL printk recorder. No ptrace, process enumeration, guest filesystem
operation, new scheduling policy, timer, retry loop, or workload delay is added.

Preparation runs before zygote fork. It validates a private directory and
owner-only, non-symlink, single-link regular slots, reserves eight 16 MiB slots
with `posix_fallocate`, checks the 128 MiB capacity plus 64 MiB free-space
reserve, and syncs preparation before arming. Descriptors 64–72 are retained
through the existing child-descriptor scrub and are close-on-exec. Conflicting
descriptor ownership, allocation, or preparation-sync failure fails arming.
An occupied `.part` or `.dmp` is protected, including corrupt/partial evidence.
Capture selects a vacant slot; after eight occupied slots it drops further
full captures rather than overwrite unacknowledged evidence. After retrieving
and validating evidence, the operator may explicitly delete its slot before
the next startup. There is no automatic deletion or unbounded per-run naming.

Existing fatal handlers capture supervisor, zygote, and runner faults before
their previous teardown/exit behavior. Legitimate projection faults and guest
fault delivery do not produce an application dump. Raw internal abort paths
capture directly after their first-abort records and before the existing
`SYS_exit`: they do not need a synthetic SIGABRT, and retain the original exit
status. The compiled-off path has no storage preparation or crash writes.
Only one fatal capture is attempted per process. Nonblocking process-owned
file-range admission locks permit at most two concurrent captures globally;
one lane is reserved for supervisor/zygote rather than cascading runner deaths.

The retained shared dump core is callable from every native role. Bootstrap
maps and prefaults a private, fork-inherited workspace outside the fixed runner
image: 4 KiB scratch, 1 MiB self-map storage, and a 16 KiB lifecycle/SDK tail; it
does not allocate, format through stdio, unwind, follow arbitrary pointers,
or acquire runtime/SDK locks in the fault path. A kernel `pwrite` copies
possibly unmapped memory; failed/short copyin becomes an explicit hole, not
zero-filled evidence. Work has a 16 MiB serialized cap and an 8192 data-I/O
attempt cap. One syscall can still block in a damaged host filesystem/kernel;
these are work bounds, not a promise to interrupt native filesystem calls.

`LKLDMP` v1 is a little-endian record container with payload CRC32 checksums,
contiguous record indexes, and a final SHA-256 over the complete preceding
container. Records include the faulting native mcontext and portable PC/SP,
the current process's bounded raw self-map, a 256 KiB native stack window,
up to 2 MiB of caller-provided runtime state (including runner control-page
records/rings), bounded PC/fault-address memory, explicit holes/native errors,
and the committed-candidate lifecycle/SDK tail. Internal raw aborts instead
label their compiler boundary GPR/flags/FXSAVE image with signal zero and the
abort site; it is not misrepresented as an earlier signal frame.
Peer threads remain running: state/rings are **best-effort**, before/after
generations and producer loss are retained, and stable-looking ring entries
are candidates, not a process-wide coherence proof. Guest virtual addresses
are never treated as supervisor pointers. This is not a full guest-RAM,
host-kernel, all-LWP, or debugger-compatible ELF core.

Metadata/registers are synced first; successful prefix/checkpoint syncs are
recorded, with at most 1 MiB between later checkpoints. The final footer is
file-synced before `.part` → `.dmp`; directory sync is attempted afterward.
Recovery reads both suffixes and validates records/footer rather than assuming
a rename proves durability. A complete checksum chain is not proof that an
in-flight sync or directory update survived power loss. The reader explicitly
reports directory durability as not established by the container.

Decode with `python3 scripts/crash_dump_read.py /native/dump-directory`
(`--json` for typed metadata, portable registers, holes, checkpoints and ring
entries; `--allow-partial` for a recoverable checksummed prefix).
`scripts/probe-freebsd-crash-dump.py` builds the same writer through its small
native adapter and exercises actual pthread/null-write, libc abort, forked
zygote faults, default-off status parity, protected eight-slot exhaustion,
nonblocking admission rejection, and malformed/partial container decoding.
`scripts/probe-freebsd-crash-runtime.py` exercises the actual production
handlers against a disposable copy of the canonical stock image. Its
`faults` and `raw-abort` modes additionally require the separate native-only
`-DLKL_CRASH_DUMP_TEST=1`; that fault-injection code is absent from normal
diagnostic and all console builds. `boot` mode never injects a fault or changes
the guest image/configuration.

Native FreeBSD 14.4 slot 2232 evidence:

* Shared-writer acceptance and reader matrix:
  `/home/builder/dumpimpl-proof/final-runtime-events/proof.log`.
  Supervisor libc abort retains SIGABRT; zygote and pthread runner null writes
  retain SIGSEGV. All three dumps validate complete CRC/SHA chains and exact
  role/PID/signal/ring identity. Compiled-off faults have the same signals and
  no files; ten sequential fatal children retain exactly eight byte-identical
  protected dumps. Held admission lanes reject capture without changing death.
* Production supervisor/zygote/runner hooks:
  `/home/builder/dumpimpl-runtime/production-pinned-faults/summary.json` and each
  role's `runtime.log`/decoded slot JSON. The real supervisor abort exits by
  signal 6; the zygote and runner snapshots carry signal 11 and their actual
  native PIDs. Faulting runtime cases terminate autonomously, without timeout.
* Actual internal raw-exit boundary:
  `/home/builder/dumpimpl-runtime/production-raw-boundary/summary.json`.
  `runner_trampoline_abort_page` produces a complete 207400-byte snapshot
  with signal 0, abort site 699, a 656-byte raw boundary register/FXSAVE image,
  and the 130880-byte control-page state; the runtime terminates autonomously.
* Armed stock boot:
  `/home/builder/dumpimpl-runtime/stock-boot-final/summary.json`,
  `boot/runtime.log`, and `boot/guest.out`: runtime exit 0, authenticated SSH
  exit 0, autonomous stock poweroff, no dump and zero recorded native death,
  abort, VM-failure, shutdown-failure, kernel BUG/panic, or deadline errors.
  Disposable image copies are removed by the harness, not retained.
  The final binaries and machine-readable results are identified in
  `artifacts/native-crash-dump/20261109-summary.json`.

**Console-only proof remains gated.** Native results do not execute the Sony
raw-entry/TLS restoration or pre-sigbase-repair birth interval
(`runner_trampoline.S`, `runner_zygote.c`, `zygote_client.c`), Sony mcontext
offsets and signal-action scrub, or the PS5-only stage fatal handlers. Sony
must separately establish that native `posix_fallocate`, `F_SETLK` admission/
slot locks, raw `pread`/`pwrite`, self-only `KERN_PROC_VMMAP`, file sync, rename
and directory sync work with the actual payload credentials/storage and remain
killable on failure. Raw map bytes are retained without guessing Sony's entry
layout; firmware-native decoding, extended-register availability and actual
storage/reset durability need authorized console evidence. Coverage begins
only after arming and only if the installed handler/raw boundary is reached:
SIGKILL, whole-host freezes, corrupted/unusable signal stacks, and faults before
sigbase repair can leave no new dump. No upload, console access or launch was
performed, and the freeze gate is unchanged.


The PS5 Ubuntu stage treats 15 seconds without a completed Linux syscall as
a diagnostic trigger, not proof of a hung guest. It records a non-blocking
per-process snapshot, then fails only if a non-parked syscall has remained in
its driver for that interval. Ordinary waits, signal waits, sleeps, file-lock
waits, IPC, and potentially blocking descriptor reads or writes are not stalls;
while no syscalls complete, snapshots repeat at most every 30 seconds. The
independent 420-second hard watchdog remains in force.

Decoder-table ACQUIRE/RELEASE island requests use the translating native
LWP's own control page. A CLONE_VM/vfork child cannot publish through the
parked parent's slot-zero channel; its page remains the request/reply owner
even while the decoder mapping is process-wide.

The decoder table mapping and reader count are shared by all LWPs in one
native process; a release burst holds the decoder lock and cannot unmap while
an LWP holds a decoder reader. Native SIGSEGV/SIGBUS runs on the faulting
LWP's guarded alternate stack. The retained signal handler authenticates
the interrupted code and control state, recovers copy-loop faults at their
committed byte count, or asks the supervisor to project a missing guest page
through its own island request before retrying the original native context.
Unresolved translated faults publish guest CPU-fault events; unhandled native
faults poison the runner and terminate it. No supervisor ptrace thread,
credential elevation, or tracee attach/detach is involved. A process-global
SDK mutex still serializes sigbase repair and JIT-validation kernel access.

A CLONE_VM child's control page maps one 16 KiB slot, not the process-wide
projection arrays. Island replies and translation claims read the projection
generation from the shared process control page; reading it through the slot
page instead dereferences unmapped memory in the supervisor. On supervisor
connection loss, the zygote stop-kills its tracked runners before reaping and
exiting, so a native supervisor fault cannot strand a console runner PID.

The native process exit of a shared-VM vfork child is contained across its
Linux mm: a vfork parent's synthetic `busy` state cannot delay reconciling
its dead child, since that Linux child exit releases the parent's vfork wait.
Runtime abort waits for a vfork child's committed Linux exit (or native
containment reconciliation), then acknowledges the parent's ext-user vfork
and clears its synthetic busy state before joining driver threads.

Containment is still native-process-wide: if a shared-VM vfork child actually
faults, stopping its native PID also stops the parent and all sibling LWPs.
Linux-side reconciliation cannot preserve PID 1 independently of a child
that shares its native process.

For a nonzero native exit after thread creation, exit 120 identifies the
assembly raw-signal abort, 121 the C signal abort, 122 a supervisor-requested
native retirement, 123 an abnormal zygote child-main return, and 127 the
control-page trampoline abort (or a requested guest exit of 127). Each
unexpected native exit snapshot includes every mapped slot of that native
PID, including its abort site, poison, and last control request; a completed
EXIT request distinguishes an intentional guest exit of 127 from an
unrequested abort. The supervisor records native retirement on the shared
VM before requesting exit. Each sibling endpoint recognizes that exit only
when its code matches, the process-owner page has no poison or failure site,
and the VM does not require containment. This holds even when native death
precedes Linux EXIT publication inside `mmput`. A completed Linux EXIT that
races containment is finished before dead-endpoint reconciliation binds its
Linux task.

Detached zygote-root retirement starts its 1000 ms native `NOTE_EXIT` window
after the cooperative EXIT/ack completes. Expiry uses the zygote's existing
table-authorized SIGKILL/SIGCONT path, then allows 10 seconds for `NOTE_EXIT`;
neither a kill reply nor a timeout is native-death proof. An exceptional
`worker_retire_exit_wait` record reports the cooperative pre-wait duration,
remaining pre-wait budget, raw first/final wait results and statuses with
validity flags, and escalation result once per occurrence. Ordinary successful
retirements do not emit this record.

On FreeBSD and PS5, each worker-capable supervisor creates a pristine zygote
through a socketpair and `fork` as the first statement of `main`, before
configuration, pthread, or LKL initialization. Worker descriptors cross that
inherited socket with `SCM_RIGHTS`; worker creation has no elfldr/TCP bootstrap
and never forks a live LKL kernel. The supervisor monitors its direct zygote
child with kqueue `NOTE_EXIT`, and service-socket EOF terminates and reaps the
zygote's remaining workers.
`gmake probe-concurrent-runtimes` runs static and dynamic Linux fixtures in
two concurrent runtimes with independently isolated rootfs images.

`LKL_IMAGE_SHA256` may override the default source-image digest only for a
separately authenticated generated image; acceptance records the effective
digest and still requires it to remain unchanged.

Each run uses a fresh exact image copy and records the command, interactive,
authenticated stop, and runtime harness statuses under
`artifacts/ubuntu-pid1-acceptance/<run-id>/`.  The source image may be
read-only; the probe grants owner-write permission only to its disposable copy
because the LKL block bridge opens that copy read/write.  The driver stops on
the first failure and appends both run and summary objects to
`artifacts/ubuntu-pid1-acceptance/ledger.jsonl`; therefore two old successes
separated by a failure cannot be presented as consecutive.
The first-boot probe uses `scripts/rootfs_isolation.py prepare/cleanup` for
its disposable image, including copy verification and cleanup-time canonical
hash enforcement. `LKL_PRESERVE_WORK_IMAGE=1` still explicitly retains the copy.
The run-unique abort marker also covers cancellation before the runtime owner
record is published; the first-boot probe then skips runtime startup and still
performs the same image-integrity and disposable-image cleanup path.

The nightly entry point runs the required matrix serially, then the same
two-run acceptance gate, and appends a source-fingerprint/status record to its
append-only ledger:

```sh
scripts/run-nightly-matrix.py \
  --host kvmhost --remote-root /root/lkl-freebsd \
  --vm-port 2222 --runtime-port 2223
```

Its ledger is `artifacts/nightly/ledger.jsonl`; raw output and the per-run JSON
are under `artifacts/nightly/<run-id>/`.  `--matrix-only` deliberately omits
boot acceptance and records that omission rather than treating it as success.

### Explicit exclusions

- No PS5 execution is qualified, including syscall interception,
  memory-protection, TLS, networking, and graphics capabilities.
- No graphical desktop, Wayland compositor, audio session, GPU acceleration,
  suspend/resume, package-upgrade durability, or multi-user security boundary
  is qualified by the PID1/SSH result.
- OpenSSH pre-auth seccomp-filter enforcement remains excluded unless a later
  record replaces the retained `EOPNOTSUPP` result.
- The old stock-kernel syscall-entry substitution method failed and remains
  invalid.  Native syscall-entry stops cannot cancel an already executed BSD
  syscall; no fake Linux result is accepted.
- The deprecated syscall-substitution backend and its native capability probes
  have been removed; only translated execution is built or qualified.

### Host socket networking

Guest AF_INET/AF_INET6 TCP and UDP sockets use supervisor-owned host socket
passthrough on FreeBSD and PS5. The backend translates Linux addresses,
errors, options, and nonblocking readiness to native sockets; generation-
checked handles prevent stale descriptor reuse. Explicit host listeners map
configured SSH and VNC ports to guest listeners. The build has no packet NAT
library, GLib network dependency, TAP device, firewall rule, or helper process.

The discard-only LKL netdev remains for `eth0` sysfs/udev identity. Direct-exec
workloads configure `10.0.2.15/24` and resolver state, while application TCP
and UDP data uses host sockets. ICMP is not passed through and is not accepted
as evidence for TCP/UDP connectivity.

Guest endpoint lookup distinguishes TCP from UDP, including services sharing
the same address and port. Wildcard client binds retain native route selection
instead of pinning outbound traffic to host loopback. Receive packet-info
addresses are translated back to the guest binding, and LKL supplies Linux
interface indices in the ancillary messages; FreeBSD interface numbers are not
Linux interface identities. LKL validates and retains `IP_UNICAST_IF` and
`IPV6_UNICAST_IF` against its own interfaces. Unmatched guest `127/8`
destinations route to native loopback even when that exact alias does not exist
on the host, so absent services return connection refusal instead of an
external-source address error. FreeBSD receives UDP `MSG_TRUNC` requests into
a full-size scratch buffer: zero-length peeks and truncated consuming reads
return the full datagram length while copying only what fits in the guest
receive buffer.

Guest `SIOCINQ`/`FIONREAD` is decoded with its Linux command number. The
native ioctl writes a kernel-owned integer, which LKL copies to the guest
with `put_user`; other commands retain the socket layer's network-device
ioctl fallback. LKL faults in the destination iterator before consuming
native receive bytes and reports an already-copied prefix on a late fault.

The PS5 Ubuntu stage records scoped host socket flow diagnostics for guest
SSH port 22 and DNS port 53 in its captured runtime log by default. Records
include native endpoint addresses, I/O lengths and hashes, readiness events,
and IRQ errors; set `LKL_HOST_SOCKET_TRACE=0` to disable them.
`host_socket_bytes` logs the first eight DNS and 64 SSH operations per flow,
direction and boundary: LKL iterator copy-in/out versus native send/receive.
It includes total and copied lengths, the first 64 SSH bytes and DNS bytes
in offset-labeled 64-byte hex chunks (the full datagram when present at that
boundary). Zero-length guest peeks have no copied bytes. These logs can
include DNS names and SSH handshake material.

The quartet probe's former T10 SysRq OOM claim is withdrawn. It forced a
native mirror to remain PARKed and held native release through test-only
sleep loops; that injected ordering is not acceptable proof. Those hooks,
debugfs controls, and the timed scenario are removed. The real OOM reaper's
native-attachment release gate and non-timed counters remain unchanged.
The specific held-PARK-versus-reaper ordering is now unproven: demonstrate
it with a natural OOM workload or reason from the code, never a rendezvous
delay. A source regression establishes only the retained guards and absence
of artificial holds, not native ordering or PS5 safety.

`LKL_PROCESS_TIMELINE=1`
also records guest syscall arguments and returns. The full PID1 package gate
requires `dig` as well as `getent` and `resolvectl`; its DNS and apt commands
have individual deadlines, and apt update treats any acquisition error as a
failure rather than accepting an empty or stale package index.

Run `make probe-ubuntu-network-exec LKL_HOST_SOCKET_SSH_PORT=<port>` for the
PID1-independent gate. It requires direct UDP DNS, `getent`, HTTPS curl,
`apt-get update`, and a host request through a forwarded guest HTTP listener;
the rootfs isolation wrapper also proves the canonical image hash is unchanged.

## Reproduce the VM

Required host commands: Python 3, QEMU system x86-64, qemu-img, Git, SSH/SCP,
ssh-keygen, and Expect (for the interactive two-hop gate). Nothing installs a
host kernel module, changes the host firewall, or touches physical disks.

```sh
make fetch       # official image; verify pinned compressed-image SHA256
make sources     # exact locked LKL commit; refuse a different existing HEAD
make vm          # keep running in its own terminal
```

`make freebsd-sources` is optional and checks out the pinned FreeBSD revision
for read-only source review. The lock contains no FreeBSD patches, and that
checkout is not a kernel build or runtime modification path.

`vm/freebsd-base.qcow2` is read-only. `vm/freebsd-work.qcow2` is the disposable
60 GiB overlay. Existing images/overlays are reused, never destructively
recreated. Remove an overlay only intentionally, with the VM shut down.
Credentials and known-host records live under `vm/`, not the user's SSH
configuration. All generated VM data and evidence stay in this directory.

The official non-cloud image initially uses VGA. For the **first boot only**,
observe the login screen with `scripts/vm-control.py screenshot` (PPM image in
`artifacts/screen.ppm`), then log in and configure serial via the virtual
keyboard. The image has an initially passwordless root account:

```sh
python3 scripts/vm-control.py type 'root
'
python3 scripts/vm-control.py type 'sysrc -f /boot/loader.conf console=comconsole; sysrc -f /boot/loader.conf comconsole_speed=115200; sysrc -f /boot/loader.conf boot_serial=YES; reboot
'
make bootstrap
```

Wait for the observed VGA login screen before sending `root`. All later boots
use serial directly. Bootstrap accepts either a serial login or an already
logged-in root shell. It generates a VM-specific SSH key, host keys, an
unprivileged `builder`, and key-only SSH access. Root SSH is for VM provisioning;
builds and capability probes run as `builder`.

```sh
make sync-lkl
make dependencies
make environment
python3 scripts/test-in-vm.py --name serial-proof --user root \
  'printf "FREEBSD_SERIAL_OK\n"; freebsd-version -kru; df -h /; kldstat'
```

The command harness enforces a guest timeout and saves full raw output and
the real SSH exit status. It writes a bounded result/status/log-path marker
to the guest serial console, not a second copy of large runtime logs.
A printed PASS without a zero recorded exit status is not acceptance.

Shut down cleanly with `python3 scripts/vm-control.py powerdown`. The QMP and
serial sockets are private project paths under `artifacts/`.

### Dedicated KVM host

The `kvmhost` SSH alias is the supported fast qualification path. From the
workstation, synchronize the current tree before provisioning and again before
**each** gate:

```sh
make kvmhost-sync
```

This uses `rsync --delete` for source paths while protecting `build/`, all VM
runtime state, and remote artifacts. It transfers the immutable base and pinned
`.xz` image but never `vm/freebsd-work.qcow2`; only `*.md` and `*.json` seed
artifacts are sent.

Install the remote host tools once (Ubuntu package names):

```sh
ssh -t kvmhost \
  'apt-get update && apt-get install -y qemu-system-x86 qemu-utils gnupg \
   make git build-essential e2fsprogs openssh-client xz-utils rsync curl \
   libarchive13t64'
```

#### Disposable-rootfs disk guard

`scripts/rootfs_isolation.py` uses FreeBSD/GNU `dd conv=sparse` rather than
plain `cp`: zero blocks remain holes, including the trailing hole, and the
copy's logical size and SHA-256 are still verified. Before creating/copying
an image it requires the source's allocated bytes (`st_blocks * 512`) plus
**2 GiB free in the destination guest filesystem** and **10 GiB free on the
host filesystem holding the overlays**. The host check is repeated after
hashing, immediately before copying. All existing `prepare`, `run`, and
`DisposableRootfs` callers inherit this guard; cleanup does not require space.

The host pushes a root-owned, world-readable `/var/run/host-free` atomically
over management SSH. Its two decimal fields are `unix_timestamp free_bytes`;
free bytes use `statvfs.f_bavail * f_frsize`, equivalent to `df -B1 /root`'s
available column. Missing/malformed samples, samples older than 90 seconds,
and clocks more than 30 seconds ahead fail closed with an actionable error.
The guest never needs a host SSH key, network request, or new daemon.

Install the publisher from the workstation (Python 3 and systemd on kvmhost):

```sh
scp scripts/kvmhost-host-free.py kvmhost:/usr/local/sbin/lkl-host-free.py
scp scripts/lkl-host-free.json kvmhost:/etc/lkl-host-free.json
scp scripts/lkl-host-free.service scripts/lkl-host-free.timer kvmhost:/etc/systemd/system/
ssh kvmhost 'chmod 755 /usr/local/sbin/lkl-host-free.py &&
  chmod 644 /etc/lkl-host-free.json /etc/systemd/system/lkl-host-free.* &&
  systemctl daemon-reload &&
  systemctl enable --now lkl-host-free.timer &&
  systemctl start lkl-host-free.service'
ssh kvmhost 'systemctl show lkl-host-free.service -p Result -p ExecMainStatus;
  journalctl -u lkl-host-free.service -n 12 --no-pager'
```

The checked-in configuration covers A–H's management ports 2222–2292.
G is currently the native Ubuntu reference VM (`ubuntu` with passwordless
sudo); its separate publisher known-hosts file avoids the obsolete FreeBSD
G identity. Other slots use root with their existing VM key/known-hosts file.
Review each SSH fingerprint on initial enrollment or VM replacement.
Edit each entry's `key`, `port`, `known_hosts`, optional `user`, and optional
`filesystem` (default `/root`) when relocating slots or overlays.
The timer refreshes every 30 seconds; slots publish independently, so an
unreachable slot fails stale without preventing updates to the other slots.

For a bounded refusal test set `LKL_ROOTFS_HOST_RESERVE_BYTES=1099511627776`
for one invocation, then rerun without it. The analogous
`LKL_ROOTFS_GUEST_RESERVE_BYTES` can raise the guest reserve; neither setting
can lower the built-in reserves. `LKL_ROOTFS_HOST_FREE_FILE` selects a sample
path for controlled tests. Run `python3 scripts/test-rootfs-isolation.py -v`
on Linux and FreeBSD for sparse-copy and fail-closed regressions.
This is admission control, not a cross-slot reservation or a bound on writes
during an already-running test. Keep runs bounded: concurrent admissions,
non-image builds, or guests without working TRIM can still consume host space.

On the remote host, verify the official compressed-image checksum and create a
fresh disposable overlay:

```sh
ssh -t kvmhost 'cd /root/lkl-freebsd && make fetch sources'
ssh -t kvmhost \
  'cd /root/lkl-freebsd && make vm VM_ACCELERATOR=kvm VM_CPUS=8 VM_MEMORY=8192'
```

The 8 GiB qualification size covers PID1's concurrent native runners. Historical
stock boots reached about 4.1 GiB supervisor RSS with 38 resident native workers;
the former 3 GiB slot exhausted swap and killed live control peers. Do not
classify that resource failure as a control-channel timeout. Keep the 8 GiB
qualification size until consecutive
full PID1 runs establish a lower bound.

Keep the second command running in its own terminal. It selects `-accel kvm
-cpu host`; do not override `VM_CPU` unless deliberately qualifying another
model. For a new base image, run the first-boot VGA/serial commands above from
another remote shell, then provision and build entirely on `kvmhost`:

```sh
ssh -t kvmhost 'cd /root/lkl-freebsd && python3 scripts/vm-control.py screenshot'
# Use scripts/vm-control.py type as shown above, wait for the serial reboot,
# then:
ssh -t kvmhost 'cd /root/lkl-freebsd && make bootstrap sync-lkl dependencies environment'
ssh -t kvmhost 'cd /root/lkl-freebsd && make lkl-systemd ubuntu-image'
ssh -t kvmhost 'cd /root/lkl-freebsd && python3 scripts/vm-sync.py --decoder && \
  python3 scripts/test-in-vm.py --name kvm-probes-build --timeout 300 \
    "cd /home/builder/lkl-freebsd && gmake probes" && make workers-build && \
  rsync --archive --sparse \
    -e "ssh -i vm/id_ed25519 -p 2222 -o BatchMode=yes \
        -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile=vm/known_hosts" \
    artifacts/images/ubuntu-24.04-20260926-amd64/*-rootfs.ext4 \
    builder@127.0.0.1:/home/builder/lkl-freebsd/build/ubuntu-rootfs.ext4'
```

`vm-run.py` records the physical hostname and CPU, QEMU and qemu-img versions,
accelerator, selected CPU model, full VM command, compressed-image checksum,
immutable-base checksum, and base writability in
`artifacts/vm-provenance.json`. Every subsequent command-harness JSON embeds
that record along with its real exit status and wall time.

Run targets over SSH because the harness connects to the VM-local forwarded
port `127.0.0.1:2222`. The repeatable qualification pattern is:

```sh
make kvmhost-sync
ssh -t kvmhost 'cd /root/lkl-freebsd && make sync && make probe-instrumentation-guard'
make kvmhost-artifacts
```

Repeat for `probe-shared-window`, `probe-shared-memory`,
`probe-ubuntu-translated-runtime`,
`probe-ubuntu-translated-generator-critical-path`,
`probe-ubuntu-translated-journald`, and
`probe-ubuntu-translated-init`. `make kvmhost-qualify` runs that list,
resynchronizes before every gate, continues after failures, and records each
outer exit and wall time in `artifacts/kvm-gates.json`. The artifact pull keeps
each command-harness status/log pair under `artifacts/kvmhost/`, without
deleting or overwriting local TCG evidence.

For a one-run, pre-§M FreeBSD VM memory baseline on a given checked-out
commit, use `python3 scripts/run-ubuntu-pid1-acceptance.py --host kvmhost
--remote-root /root/lkl-freebsd --slot-lock /root/slotA.lock --vm-port 2222
--runtime-port 2223 --runs 1 --ssh-ready-only --vm-memory-baseline`.
The driver syncs sources and forces a rebuild with
`RUNNER_LOCAL_TRANSLATION=1`, then runs the same isolated stock Ubuntu
rootfs and NoCloud seed as the acceptance probe. Every five seconds the
guest-side wrapper emits `vm_native_memory_snapshot` JSON records in the
runtime log, with each native descendant's mapped bytes, PROT_NONE bytes,
resident pages, and mapping-type totals (from FreeBSD `procstat -v`).
This external sampler is not the PS5 watchdog's `native_memory_census`;
the FreeBSD runtime itself emits that event only on native allocation
failure. FreeBSD uses 4 KiB native pages and cannot cover `__PROSPERO__`-only
code paths. A baseline run is evidence, not a passing acceptance gate.
Use `python3 scripts/vm-control.py powerdown` on `kvmhost` for a clean shutdown.


### CPU-model qualification

Do not use `-cpu max` with this tested QEMU 8.2.2/TCG combination. Native
`/usr/sbin/sshd -t` segfaulted in OpenSSL SHA512 at an AVX2 `vinserti128` buffer
boundary. The stopped LLDB backtrace is in `artifacts/sshd-backtrace.log`; the
failing command and serial transcript are preserved as `artifacts/max-cpu-*`.
The same guest and sshd configuration work with `qemu64`. The exact emulator
cause is not established; this is not an LKL or syscall-transport failure.
`vm-run.py --cpu MODEL` permits deliberate capability retesting. The original
acceptance host lacked KVM access and therefore produced the retained TCG
baseline; current KVM qualification is recorded separately.

## Milestone entrypoints

After syncing sources and installing guest dependencies, build native M1:

Source sync requires `rsync` on the host and in the disposable guest (installed
by serial provisioning before the first upload and also included in
`scripts/vm-dependencies.sh`). It compares contents, preserves timestamps of
unchanged files, and gives changed files VM-local timestamps; it never deletes
remote files. This avoids host/VM clock skew invalidating incremental builds.
`make sync-lkl` additionally synchronizes the pinned vendor tree. Rebuild LKL
only after kernel source/configuration changes; loader/dispatcher iterations
use the existing library and the affected userspace probe target.

```sh
make lkl
```

The separate systemd facility profile enables upstream LKL's internal
`CONFIG_MMU`, `CONFIG_SHMEM`, and real `CONFIG_TMPFS` implementation:

```sh
make lkl-systemd
make probe-lkl-systemd
```

This MMU is private to the supervisor-owned LKL instance. It supplies LKL page
tables and tmpfs backing through the upstream FreeBSD host operations
(`shm_open` plus fixed shared mappings); it does not create or manage a Linux
address space for any native worker. FreeBSD continues to own every worker
address space. The build retains the requested fragment, effective kernel
configuration, host autoconfiguration, logs, and real stage exit statuses under
`artifacts/lkl-systemd/`. The native facility probe mounts tmpfs, verifies its
filesystem identity and file mode, performs a byte-exact write/read/unlink
round trip, and unmounts it.

The pinned host source originally retained `/lkl_phys_mem_<pid>` after exit.
`0003-unlink-physical-memory-backing.patch` creates an exclusive object and
unlinks its name immediately; the open descriptor remains the live backing.
No host-wide kernel, sysctl, or filesystem change is required.

### Authenticated Ubuntu root filesystem

`make ubuntu-image` authenticates the pinned Canonical Ubuntu 24.04 archive
and manifest using its pinned signing key and SHA256SUMS. Pinned e2fsprogs
imports the archive directly into an unmounted ext4 image, preserving numeric
ownership, device nodes and capabilities. Authenticated POSIX ACLs are restored
in ext4 format and read back. Provisioning needs no root account or host mount.
The immutable base, writable work image and provenance remain under
`artifacts/images/ubuntu-24.04-20260926-amd64/`.

Install the authenticated image at the VM's
`build/ubuntu-rootfs.ext4`, owned by the builder with mode 0600. Treat that
path as canonical and immutable during tests: `scripts/test-in-vm.py`, the
performance harnesses, and direct script entry points run image-backed tools
against a disposable sibling copy and fail if the canonical SHA-256 changes.
New direct runtime commands must use `scripts/rootfs_isolation.py run` with an
`@ROOTFS@` argument instead of passing the canonical path to an LKL binary.
Then run `make sync probe-ubuntu-filesystem`.
`ubuntu-lkl-filesystem.{log,json}` records actual status 0: LKL mounts/chroots
the image, verifies Ubuntu 24.04 and systemd 255.4-1ubuntu8.17, checks init's
symlink/ELF, numeric owners, ACLs and `/usr/bin/ping` capabilities, performs
real ext4 read/write/unlink, and unmounts/halts. This is filesystem proof,
**not Linux systemd execution**.

`make probe-worker-cpu-state` exercises an asynchronous pause of a syscall-free
direct-branch loop, restores GPR/FPU/FS/GS state, consumes the native control
stop, and observes logical exit 23. Stock FreeBSD's SIGSTOP queue fast path
reports SI_NOINFO and drops sender identity; the adapter correlates the
outstanding control request and actual stop rather than expecting SI_USER.

Pauses that interrupt an incoherent fastcall or dispatcher phase are deferred
until the next translator boundary has committed the transfer and restored a
coherent guest image. The dispatcher publishes the requested target PC; it
never exports the source PC with post-transfer registers. The dynamic
`pthread_start_stress-linux` fixture combines concurrent glibc thread creation
with mapping revocation churn to cover this boundary.

If a pause races a supervisor-owned discovery or syscall event, the control
page records it as pending and the event owner's RESUME publishes the pause
before any further guest instruction.

Pause requests and event claims are serialized by the worker resume mutex.
Process-requested pauses remain visible to the process driver even when a
revocation also needs the same native stop. Native translator arena collection
only unmaps native memory and queues Linux reservation ranges. A live,
non-vfork VM member releases them through its own Linux task binding after
dropping all resume mutexes. Failed ownership handoffs leave ranges queued
for a later drain; they do not discard an already claimed native event.
Resume-mutex ownership participates in the thread-local native-control depth
assertion, so `LKL_LOCK_ORDER_ASSERT=1` aborts on an LKL CPU wait under that lock.
VM-wide resume barriers record their acquired mutex set rather than rescanning
the live membership list on unlock; concurrent clones cannot introduce an
unowned mutex into barrier teardown.

`make probe-native-fork-transport` passes on stock FreeBSD 14.4 GENERIC:
actual parent FORKED/SCX and child CHILD/SCX stops, exact native fork returns,
inherited callee-saved/RSP/FS/GS/TLS/x87/XMM state, and CPU-written private COW
bytes at identical virtual addresses. Native exits are 41/42; the probe verifies
no remaining descendants. This is a **native transport prerequisite**, not Linux
fork/task/exec or full XSAVE qualification.

Linux process forks claim fresh runners from the pre-LKL zygote pool. A runner
with shared shm or JIT mappings must never fork itself: native fork with such
mappings has crashed the PS5. `guest_worker_clone` accepts only
`GUEST_CLONE_VM | GUEST_CLONE_THREAD`; native threads share their runner's VM,
while exec reimages the runner and discards the old CODE islands. Removing the
runner-native fork request renumbers the control operations (ABI version 40).

`PS5_JIT_1M_PREFIX=1 ps5/build-console-stages.sh ...` optionally maps an
island's first MiB as one 1 MiB JIT object rather than four 256 KiB objects.
The default is off. This reduces per-chunk creation/validation round trips
without changing validation, publication ordering, fork/reimage lifetime, the
3 MiB alias cache, or the 16 MiB local mapped-code cap. It adds no zygote JIT
mapping. The class-F tradeoff is rounding: a partly used prefix can reserve
up to 0.75 MiB more object extent, or 1.5 MiB more native VA for its RX/RW
pair, per island. The existing capacity/reclamation check still runs before
each map; the knob does not raise a memory limit or probe ENOMEM.

The variable is not forwarded into Podman by `ps5/env/run`. Container stage
builds therefore need a stage-knob patch that unconditionally adds
`-DPS5_JIT_1M_PREFIX=1` to the stage compiler flags; exporting the variable
outside that wrapper alone does not enable the feature.

Host startup-root replays with the production local decoder reduced chunk
creations from 8 to 5 for bash and 11 to 5 for the captured Python corpus.
Populated JIT pages and support/table/link bytes compared byte-for-byte equal.
Bash used 0.75 MiB more final object extent; the Python corpus used the same
extent. Host RSS and demand minor-fault counts before the output hash were
unchanged. These results do not establish PS5 RSS or native JIT allocation
behaviour, and the Python corpus is not a complete startup capture.

The former `PS5_JIT_PROFILE` rows 170–173 measured the supervisor
JIT_VALIDATE/kernel-memory protection path. Native runner-local JIT mappings
now request executable maximum with `mmap` and verify it with native `mprotect`;
the supervisor no longer validates these mappings, so those rows and the
profiling knob were removed. Historical measurements using them do not
qualify the native protection path.

`PS5_CLAIM_WAKE_ELIDE=1` (default off) omits only the event claimant's
`PARKED` → `SUPERVISOR_BUSY` notification. The runner waits for `REPLY_READY`;
the supervisor stopped/acquire waits accept both `PARKED` and `BUSY`, and
the preceding runner `PARKED` publication still increments/wakes the
WAKEFIX1 generation key. No waiter needs the claim to wake it. Actual reply,
poison, interruption, pending-exit and acknowledgement notifications are
unchanged, as are maintenance acquisition and post-request reacquisition.
The projection-idle wait also accepts either stopped state; claiming changes
neither its queue-completion nor its error predicate.
This adds no spinning, scheduling change or new native operation. Container
builds need explicit `-DPS5_CLAIM_WAKE_ELIDE=1`, since `ps5/env/run` does not
forward it. `python3 probes/control_claim_wake_model.py` explores the
compare-and-enqueue races, native interruption and terminal publication
interleavings; it is an SC protocol model, not native UMTX qualification.

The maintained `ext_user_native_mixed` external-process fixture exercises
`CLONE_VM` sibling mutation and direct/indirect JIT call sites before and
after a fixed executable mapping is replaced at the same virtual address.
It also tests native 16 KiB MIXED projection, fault precision and fork COW.
The old native-only clone/cache probe used pre-external guest mapping APIs
and does not qualify Linux mm or the current fixed native map contract.

`make probe-linux-signal-frame` exercises Linux x86-64 handlers in a native
worker: syscall-entry delivery, an actual UD2 fault, alternate-stack/autodisarm,
mutable ucontext registers/masks, FPU restoration and two trapped rt_sigreturn
calls, followed by exit 23. The passing `linux-fault-frame-fixed` record is
explicitly **frame-only**, not proof of authoritative LKL signal integration.

The CPU-fault adapter maps native exceptions to Linux signal/code/vector
values. The retained in-process SA_ONSTACK handler reads the interrupted
FreeBSD `ucontext` for hardware trap/error/address metadata, then either
retries the native access after projection or publishes the translated guest
CPU fault through the worker's control page. This is internal transport, not
BSD application-signal delivery.


RTM instructions in Ubuntu libc are accepted with sealed XBEGIN abort and
fallthrough targets; XABORT has no fallthrough. The native boundary probe
rejects an XBEGIN fallback into an immediate before execution. On the current
qemu64 CPU its positive fixture exits 77 because RTM is unavailable: loading
and target validation passed, but transactional execution is **not** proved.

The translated path also admits native XBEGIN/XEND/XABORT/XTEST encodings.
XBEGIN keeps both abort and fallthrough targets in translated code, including
the rel16 form; XABORT terminates discovery rather than scanning unreachable
bytes. HLE and RTM remain hidden by the existing CPUID policy, so libc does
not select elision based on guest-advertised support. These instructions are
not emulated: native transaction outcomes and architectural faults remain
authoritative. `isa_cpuid` exercises TSX in a child (accepting native SIGILL
where unavailable), and `freebsd_translation_rebase` checks five TSX
encodings at three placements.

Guest CPUID also hides AES-NI, PCLMULQDQ, SHA-NI, VAES and VPCLMULQDQ while
the PS5 encrypted SSH path is under test. AVX2, BMI2 and ADX remain available
when the native CPU advertises them.
The translated CPUID path applies masks to leaf 1 and the extended feature
leaves for any input ECX; only structured leaf 7 selects a subleaf.

VSIB-addressed gather, scatter and gather/scatter-prefetch instructions run
natively, with their original VEX/EVEX bytes and architectural lane masks.
The decoder does not misclassify vector indexes as scalar address registers
or manufacture a contiguous memory footprint; native mapping faults supply
the accessed lane address. `make probe-translation-vsib` checks all eight
AVX2 gather families and sixteen AVX-512 gather/scatter families at each
vector width, with base, disp8, no-base disp32 and address-size-32 forms at
three guest/cache placements, including relocation reuse. CPUID and XCR0
gate native AVX2 gather and AVX-512 gather/scatter result/mask checks.
VSIB requires SIB addressing: its no-base disp32 form is **not** RIP-relative.
Ordinary RIP-relative operands retain the near-displacement relocation and
far native-address lowering covered by `make probe-translation-far`.

The reference-host decoder consumed every executable section in the
authenticated systemd, ld-linux and libc binaries
(`artifacts/ubuntu-decoder-compatibility-rtm.log`); decoding is not execution.

The ELF sealer treats typed preinit/init/fini arrays as declared code roots,
including helpers without unwind records; it does not scan skipped literals.
The native initializer fixture executes all three helpers and exits 0. An array
entry into an instruction operand is rejected before execution. All 25 current
boundary cases pass in `initializer-boundary-suite.{log,json}`; RTM execution
remains unqualified as noted above.

`make probe-dynamic-bootstrap` passed the initial ET_DYN/PT_INTERP transport:
a tiny Linux interpreter checked auxv/credentials, trapped a syscall and
transferred through a guarded cross-image jump to the executable, which exited
42. Invalid interpreter edges and recursive interpreters were rejected. This
probe uses explicit trusted fixture byte sources, not Ubuntu filesystem access.
Protocol v5 retains executable/interpreter source handles and file-offset/
zero-fill metadata for later mapping coherence.

`make probe-ubuntu-bootstrap` now passes against the real Ubuntu image:
supervisor LKL open/fstat/pread supplies the actual systemd and interpreter
bytes; the native worker enters ld-linux and traps its first Linux `brk` (12)
inside the interpreter mapping. The probe then kills/reaps that worker and
shuts LKL down; it neither responds to brk nor boots systemd. The real loader's
conditional LOCK-prefix elision initially failed sealing at offset 0x1e0da.
The decoder now verifies the prefix-elided instruction has the same end,
instruction ID, non-control flow and no patch site before declaring that
additional boundary. Its positive native fixture and hidden-syscall rejection
both pass. Arbitrary overlapping instruction streams still fail closed.

The qualified systemd kernel profile #5 passes all 37 upstream boot cases and
VFS smoke. Its capability suite passes tmpfs, signalfd with actual sender PID 28,
timerfd, inotify and AF_UNIX. External-task cases report actual raw waits
10752 (exit 42), 10 (default USR1), and 11 (forced SEGV); no core bit is claimed.
These results use `build/lkl-systemd`, not the unrebuilt default `build/lkl`.
They do not establish full fork/exec, asynchronous signal interruption or
systemd boot.

`make probe-private-file-refs` qualifies kernel profile #8 opaque VFS leases:
positional reads preserve file position; references survive descriptor close,
unlink and actual task/files clone, exit and reap. Private opens/pins do not
allocate hidden descriptors in worker files tables. O_PATH directory leases
restore cwd after their descriptors close; released IDs are rejected.
Retain/release ownership is balanced, and live leases prevent kernel halt.
ELF and mmap byte producers use these leases, not descriptor-plus-one IDs.
Directory leases cannot supply copied mappings, including PROT_NONE.


### Linux x86-64 external-user entry

Linux syscall, memory, signal, lifecycle, and filesystem semantics are owned by
the authoritative LKL task and page tables. The supervisor transports translated
syscall/fault/pause events over the authenticated control page; it does not
maintain a parallel syscall dispatcher. `include/linux_x86_syscalls.h` supplies
the architectural syscall numbers used by translated entry classification.

The maintained ABI probes invoke real translated Linux fixtures through
`build/lkl-translated-runner`. Their individual zero statuses, timeouts, and
runtime trace evidence are recorded by `scripts/run-ext-user-parity.py`.
### LKL-mediated Linux lifecycle

Linux application fork/clone and execve are mediated by the real LKL task
adapter. BSD supplies native runner COW and control-page address-space
operations; guest fork/execve/wait are never passed through as BSD syscalls.
`src/lkl/worker_process.c` owns native control in one event loop, parks actual
Linux waits, and uses per-process task-bound kernel drivers so a sleeping
LKL call does not freeze every worker. Signal notifiers only post nonblocking
native control wakes. LKL owns child selection, PID/parent/session state,
files/fs, exec credentials, caught dispositions, CLOEXEC and exit/reap state.

`make probe-process-abi` qualifies two native Linux ELF fixtures. The first
actual run exits 0/no timeout in 88.8s: two forks, one same-PID exec, two real
kernel exits/reaps, 92 calls and root exit 0. It checks shared open-file
positions with private FD tables, TID writes, failed exec preservation,
argv/env/AT_EXECFN, CLOEXEC, signal reset/mask inheritance, repeated WNOWAIT,
actual waitid reap and untouched siginfo padding. The expanded session/group
fixture also exits 0/no timeout in 115.2s, 100 calls and the same transitions.
Parent native exit 0 has 45 stops, zero PT_STEP. Kernel profile #10 was built
only for actual kernel lifecycle/executable-reference changes; its build and
VFS smoke exit 0/no timeout in 593.7s. Subsequent front-end targets reuse it
and cache common objects.

`make probe-ext-user-nested-clone3` qualifies nested same-address-space thread
creation through the external-user runner. Thread A creates B and C, then B
creates D and E with 88-byte `clone3` arguments, explicit stacks and
`CLONE_VM|CLONE_THREAD|CLONE_SIGHAND|CLONE_SETTLS|CLONE_PARENT_SETTID|
CLONE_CHILD_CLEARTID`; every child-clear-TID futex is joined before root exit.
The runner's private range covers the complete per-thread runtime array, so a
non-leader thread can allocate later runtime slots instead of failing control
page validation at the first slot beyond the formerly rounded root object.

For a deferred external-user child, `CLONE_CHILD_SETTID` is committed once
through the child's authoritative Linux `mm` before its native worker starts.
The commit then disarms `task_struct::set_child_tid`. This is required because
LKL uses `schedule_tail()` to finish every host-task switch, whereas a native
Linux architecture reaches its `set_child_tid` store only on the child's first
switch. Leaving the pointer armed would replay the pre-exec store after exec
into any new mapping that reused the address. The fork/exec reuse fixture maps
that address in the new image and checks its sentinel across repeated yields.

`make probe-ext-user-reclaim-refault` runs an external worker with 96 MiB of
LKL RAM and a disposable swap file.  A same-`mm` sibling thread first warms a
guest code page, then continuously executes a different translated loop while
`MADV_PAGEOUT` deterministically reclaims the warmed page; the fixture requires
the thread to keep running after its stale translation is invalidated.
It then keeps that thread active while a 64 MiB anonymous allocation drives
kswapd, and requires nonresident victim pages, increased
`pgscan_kswapd`/`pswpout`, and exact per-page sentinels after refault.
Four-KiB revocations park every running native endpoint projecting the
affected Linux `mm` before translator invalidation and native unmap.  A worker
parked for an MMU-notifier revocation remains internal to that barrier until
the matching range-end callback, after Linux has finished changing the PTE.
Resume-time LKL callbacks follow one lock order. A stopped worker records an
instruction-fetch or translation-reservation request and its resume generation,
drops its native resume lock, performs the normal blocking LKL operation, then
reacquires the lock. A revocation that acquired the lock in between advances
the generation, so the fetched bytes or reservation result are discarded and
resolution restarts from the still-stopped architectural state. There is no
try-bind, `EBUSY` polling, same-`mm` mmap-lock reuse, or reentrant page-table
copy. The runtime-stop record reports page-fetch callback and `EBUSY` deferral
counts.

`scripts/probe-munmap-blocked-sibling.sh` exercises a cold sibling translation
while another task owns the LKL CPU in `munmap`. The executing-page companion
maps the sibling's live loop in the range being unmapped and requires the child
to die with `SIGSEGV`; returning from stale translated code is a hard failure.

At a runtime deadline, the process trace records each live task and its native
worker state, control-queue counters, shared-`mm` invalidation depth,
invalidate-end publication state, and revoke-barrier owner before teardown.

`scripts/probe-ext-user-compaction-writer.sh` keeps an 8 MiB patterned
anonymous mapping live in a translated child while the parent maintains
256 MiB of anonymous pressure and writes `/proc/sys/vm/compact_memory` for
32 rounds. Each round checks the child's bytes and samples 64 guest pagemap
quartets before and after compaction: all four PFNs must stay present, aligned,
contiguous, and unchanged. The parent also allocates and faults a fresh aligned
order-2 quartet each round under load. `make probe-ext-user-compaction` runs
the same fixture in the native 16 KiB host profile via the FreeBSD VM;
`make probe-ext-user-compaction-native` runs it on an existing FreeBSD host.
The fixture needs guest procfs and permission to read guest PFNs.

MMU notifier range-start callbacks also run for file-backed rmap migration and
truncate without `mmap_lock`. Executable-content invalidation must not look
up a VMA there. The ext_user notifier instead synchronously revokes the Linux
`mm`'s native projection for the supplied address range, expanded to full
owned native 16 KiB quartets at its edges, and conservatively retires their
translations before Linux changes its PTEs. Range-end publication reopens
translation after the mutation; a still-accessible VMA with a transiently
absent PTE keeps its owner pins but revokes the full native quartet, which the
next native fault repopulates after the notifier completes. Migration is
different: its first range-end still contains non-present migration PTEs.
Only workers projecting that `mm` stay parked until `remove_migration_ptes`
restores the old or new frame and native MAP reconciliation completes, then
the deferred invalidate-end permits resume. Quartet mapped bits follow live
PTE presence even when a migrated slot's new PFN differs from its retained
owner pin; reconciliation projects that replacement instead of a ghost.
Before discarding an old quartet whose mapped mask became empty, reconciliation
also checks for restored PTEs. A native runner cannot recover from a stale
projection with an ordinary Linux page fault; ext_user must first revoke the
quartet through the native projection barrier.

Linux 4 KiB PTEs remain authoritative. A fully resident, aligned quartet in
an active native `DIRECT` projection already occupies an order-2 run, so LKL
skips its folios during compaction isolation and rejects migration from other
sources before unmapping them. The check walks the folio's reverse mappings
and tests live PTEs, not pageblock migratetype: free slots and unprojected
quartets remain MOVABLE for order-2 allocations and fork. Reprojection still
handles partial mappings and migrations of unprojected pages under the
per-`mm` native worker barrier.

For a 512 MiB migration diagnosis, build with
`PS5_UBUNTU_DIAGNOSTIC=1 RUNNER_LOCAL_TRANSLATION=1 ./ps5/build-console-stages.sh --ubuntu-diagnostic`.
The diagnostic LKL kernel logs `lkl_ext_migration_pte` old/new PFNs and
`lkl_ext_migration_restore` mm identity and barrier result. On an abnormal
native NOTE_EXIT, `native_exit_control` records the runner's last guest PC,
native dispatch target, projection generations, and per-mm revoke/restore
epochs; `native_exit_projected_pages` and `native_exit_projection_op` expose
the relevant mixed quartets and recent projected PFNs. Plain builds compile
out the diagnostic dispatcher stores.

The zygote reaps a known child only after `wait4` supplies a real status. A
`WNOHANG` zero result is retried without consulting stale `errno`; a positive
result is accepted only if the returned PID matches the requested child and
its wait status was written. The child remains tracked while no status is
available.
Stop-confirm-kill always sends SIGKILL even if the stopped-state query fails.
It waits for native death and sends SIGCONT if a killed process remains stopped
with SIGKILL pending; a confirmation timeout does not strand a stopped child.

Qualification is not general Linux process compatibility. Shared native VM,
shared descriptor metadata, threads, vfork, job-control stops, privilege-
elevating/set-ID exec and several execveat modes remain unsupported. Initial
loader bounds are 16 arguments, 64 environment entries and 131072 bytes per
string. ELF/PT_INTERP and script preparation use LKL execute-open references;
no native filesystem fallback exists. The lifecycle fixtures alone do not
prove systemd service boot. The init integration probe now installs a trusted
service/unit through LKL and requires its real Linux child exec, exit/reap and
exact file record rather than a greeting or fabricated PASS.

The first actual init run with this adapter completes outer exit 1/no outer
timeout in 932.4s, 1923 guest calls, two forks and one exec. The sd-exec-strv
helper really executes and exits; PID1 advances to generator sandbox creation.
That raw clone requests a new mount namespace and fails EOPNOTSUPP because
the external clone mask and effective kernel configuration do not enable it.
Systemd logs “Failed to fork off sandboxing environment for executing
generators” and freezes. The coordinator's 900-second observer returns
ETIMEDOUT, `service_boot_proven:false`. This is progress, not service boot
proof; the next gate is actual LKL mount namespace isolation.

Mount namespaces are now implemented by Linux `kernel_clone`/`copy_namespaces`,
not native BSD namespaces. Profile #11 enables CONFIG_NAMESPACES while keeping
the other available namespace types disabled. The native lifecycle fixture
passes again: outer exit 0/no timeout in 59.4s, three forks, one exec, three
kernel exits/reaps, 161 calls and root native exit 0 (89 stops, zero PT_STEP).
It holds the child's tmpfs mount live while the parent proves its own
underlying file remains visible and the child's file is absent; namespace
exit teardown preserves the parent filesystem. NEWNS|CLONE_FS returns actual
Linux EINVAL. `artifacts/lkl-process-abi.*` now records this expanded run.

The namespace-enabled actual systemd run advances into the generator process
tree: 21 Linux forks, 18 exec commits and 5346 calls. It exits outer 1/no
timeout in 780.7s. A Linux SIGCHLD handler is delivered, but its return to
libc's restorer is rejected by declared-boundary control sealing; runtime
returns ENOEXEC before the service proof. This is an instrumentation
qualification failure, not permission to bypass the return guard.
`artifacts/ubuntu-systemd-mountns-init.*` retains the complete trace/status.

Signal-restorer sealing is now qualified with a failing-before/passing-after
native regression. Glibc's signal FDE describes a lookup range starting one
byte before `__restore_rt`, inside preceding NOP padding; it is not an
instruction entry. The loader preserves CIE S metadata and adjusts that entry
only when a complete predecessor decode and same-section, padding-only decode
prove the straddled bound. Ordinary signal entries remain unchanged; arbitrary
targets and nonpadding gaps remain rejected.

`make probe-process-signal-frames` passes both biased/unbiased restorers with
real SIGCHLD delivery and rt_sigreturn, checking siginfo, masks, resumed
registers/flags/stack, then the existing lifecycle and namespace cases. Both
negative variants still stop ENOEXEC after one delivery and before return.
The four native runs exit outer 0/no timeout in 95.5s; the unwind parser
qualification exits 0/no timeout in 9.1s. No LKL rebuild is needed.

The rebuilt frontend also passes all 15 malformed/out-of-scope ELF rejection
cases and the hidden executable-gap rejection. The syscall-in-immediate guard
stops before dispatch with zero native write bytes, two stops and no PT_STEP.
The combined native guard qualification exits 0/no timeout in 9.5s:
`artifacts/signal-restorer-guard-regressions.*`.

The subsequent real init run reaches 21 forks/18 execs and 5126 calls without
a rejected control target, but the 900-second observer expires while generator
workers are still loading libraries. No signal delivery/return or service
completion is observed; outer exit is 1/no timeout in 926.7s.
`artifacts/ubuntu-systemd-restorer-init.*` records this incomplete boot.
The integration observer is 360 seconds (outer VM limit 420). The previous
1800/2100-second limits left a frozen five-minute startup idle for another
25 minutes. These are test deadlines, not changes to guest timers or
permission to infer success.

`make probe-process-timers` qualifies real task-owned alarm/getitimer/setitimer
against kernel #12: state/interval/disarm, old-value copyout faults after commit,
invalid inputs/selectors, scalar-width/UINT32_MAX and bounded rounding checks,
and non-inheritance across actual Linux clone. One real SIGALRM interrupts a
blocked LKL pipe read with EINTR; its handler validates siginfo/masks and
rt_sigreturn restores registers, flags, stack and mask. Native root exits 0
with one child
exit/reap and one delivery/return; outer exit 0/no timeout in 59.6s including
frontend rebuild. The reference Linux fixture also exits 0 in 2.25s.

Alarm uses the bound-task kernel entry `lkl_external_task_alarm`, reusing
Linux's atomic `alarm_setitimer` and nanosecond old-state rounding rather than
approximating it through a microsecond timeval. The actual kernel source change
requires one incremental build, which passes config checks/upstream boot/VFS
smoke in 468.7s. VIRTUAL/PROF return EOPNOTSUPP: external application CPU is not
yet charged to Linux task utime/stime. Evidence:
`artifacts/lkl-process-timers.*`, `lkl-process-timer-kernel-build.*`,
`process-timers-before.*` and `process-timer-native-reference.json`.
The four lifecycle/signal variants also pass with cached #12 in 5.8s;
negative variants still reject ENOEXEC before signal return.

`make probe-process-default-signals` qualifies two asynchronous default-action
paths with cached #12: CPU-running workers and grandchildren blocked in genuine
LKL pipe reads. Root observes SIGALRM14 for its child, then adoption and
SIGKILL9 for four grandchildren through Linux wait4; no userspace handler is
entered. Both roots exit0 with five Linux forks/exits/reaps; outer0/no timeout
in22.2s including the frontend rebuild. Reference Linux passes both variants
in4.30s including builds. Evidence: `artifacts/lkl-process-default-signals.*`
and `process-default-signals-native-reference.json`.
The indirect-spin variant additionally verifies the same actual alarm,
parent-death, adoption and wait statuses while five workers execute repeated
call/return loops with authenticated control traps. It passes with the
unchanged scheduler: outer0/no timeout in10.496s including build, root0/
five forks-exits-reaps/65calls/zero handlers. Reference Linux exits0 in2.20s
including build. Evidence: `artifacts/process-default-indirect-before.*`
and `process-default-indirect-signals-native-reference.json`.

The blocked variant first reproduced the actual Ubuntu coordinator failure:
a fatal LKL wakeup left a notification pending after native termination began,
and a second native pause returned EINVAL. The coordinator now collects that
terminal event instead of requesting another pause; Linux still owns signal
selection and exit/wait semantics. Trace `requested_wait_status` records the
coordinator's exit request, not Linux's authoritative group-exit wait status.
The timer and four signal-frame regressions also pass in4.10s and6.07s.
These are capability proofs, not evidence that Ubuntu/systemd has booted.

Control-boundary traces retain every record in one stdio call, including on
unbuffered caller-owned streams; rejected targets still flush immediately.
ELF sealing uses monotonic function cursors and binary executable-section
lookups. Each decoder request decodes the supplied bytes at the supplied PC;
there is no decoder memoization. Unwind, mapping, direct-edge and
source-authentication decisions remain fresh. Actual Ubuntu generator Protocol error/
freezing failures remain recorded in `artifacts/ubuntu-systemd-fatal-wakeup-init.*`
and `ubuntu-systemd-buffered-control-init.*`. Boot remains unproven.

`make probe-host-timer` qualifies FreeBSD's persistent monotonic LKL host timer:
zero disarm, deadline replacement, 1,024 callback rearms, self-free and external
free while a callback is held. This is a native backend probe, not Linux ELF
execution. Patch0005 replaces per-expiration SIGEV_THREAD workers on FreeBSD
only; real Linux alarm/getitimer/setitimer semantics remain in LKL. In-flight
callback storage is reclaimed after completion to avoid a shutdown join
deadlock. Integrated timer/default-signal/signal-frame and hidden-code guard
regressions pass; evidence: `artifacts/freebsd-lkl-host-timer.*`,
`lkl-persistent-host-timer-build.*`, `elf-lookup-control-guard-regressions.*`.
No boot-performance improvement is claimed from these capability probes.
Actual profiled systemd `--version` retains539 Linux calls/57,839stops and
native/Linux exit0/reap. Supervisor writes fall174,432→60,267, timer-related
thread creation5,559→33, and native kernel-timer arms6,620→0.
The one observed profiled runtime falls111.35s→97.70s; this is not a randomized
benchmark or a PID1 boot result. Evidence:
`artifacts/ubuntu-systemd-native-transport-attribution-after.json`.

Actual PID1 stage profiling identifies35 executable mapping seals consuming
133.85s (129.24s user CPU), versus65.40s in guarded worker waits (42.23s BSD
system CPU). This run reaches the actual generator Protocol error/freeze.
Separate statistical sampling attributes63.5% of symbolized supervisor
user-PC samples to Capstone; it excludes shared libraries/kernel/runner CPU
and materially perturbs execution. Evidence:
`artifacts/ubuntu-generator-stage-attribution.json`,
`ubuntu-generator-cpu-attribution.json` and `ubuntu-generator-cpu-method.json`.
These historical measurements do not demonstrate an aggregate sealing speedup
or a successful PID1 boot. The replacement code cache does not retain the old
per-image decoded-result tables.

The translator now uses the pinned Zydis 4.1.1 decoder with its encoder and
formatter disabled. Decoding writes into stack/local translator state and does
not allocate per instruction. Differential corpus validation covered 2,632,108
sequential instructions from Ubuntu executables and shared libraries with
exact status and public-instruction parity against the previous decoder. The
Zydis and nested Zycore commits are recorded in `sources.lock.json`.

`make probe-decoder-correctness` checks changed bytes/PC, truncated or forbidden
instructions, memory operands, CPUID policy, retained LOCK-prefix entries,
concurrent independent decoders and a large range. Its repeated identical-PC/
identical-byte case requires a real decoder call on every request.

Diagnostic runner-local builds emit cumulative `translator_metrics` JSON
records at image exit/reimage and at 30-second control-event checkpoints.
Each record identifies the Linux `comm` and image sequence, and includes
dispatch-level hit/miss counts, probe chains, translations/retranslations,
routed execution bins, direct-link lifecycle, code/island/alias utilization,
decoder cache and instruction classes, stops, and time-weighted runner stages.
The routed execution histogram is explicitly labelled: direct-linked entries
bypass that profiler, so zero means “never observed through the main dispatch
table”, not proof that a block never executed.

`scripts/analyze-translator-metrics.py PAYLOAD_LOG` keeps the latest cumulative
snapshot for each native PID/image, avoids double-counting periodic records,
and prints per-`comm` and global hit, reuse, unused-code and utilization rates.
`--json` emits the same raw additive counters and derived rates for automation.

The runner-local decoder classifies plain-copy and prefix-free direct
control-flow instructions without Zydis operand decoding (a length scan, then
a minimal-mode Zydis decode against an allow list derived from a full-decoder
differential), and the emitter copies runs of such instructions with one
`memcpy`. `scripts/translator-decoder-differential.c` decodes every byte
offset of a corpus with both decoders and must report `diff=0`. On the host
harness this reduces translation from roughly 460-620 to 134-166 cycles per
translated instruction with byte-identical emitted code. The runner's Zydis is
built without EVEX/MVEX decoding (the guest CPUID hides AVX-512).

After a demanded block, `translate_ahead` in `translation_worker.c`
speculatively translates up to `TRANSLATE_AHEAD_BLOCKS` (default 2) direct
targets of the staged blocks that lie in the same source page, and publishes
the whole batch once. Speculative failures are silent. Build with
`-DTRANSLATE_AHEAD_BLOCKS=0` to disable; compare `resolve_calls` against
translated blocks in the stage profile to judge the yield.

Lean builds also account translator work: the always-on counters in
`translation_worker.c` (decode+emit, source, publication and code-patch TSC
cycles; blocks, speculative blocks, patch batches, alias/chunk map operations)
are folded under the translator lock into the root process page and harvested
into `lkl_acct` at reimage and VM teardown. `scripts/analyze-boot-budget.py`
prints them as section (1b), per installed block. Direct-stub patches are a
pure optimization of the authoritative data-slot links, so they are batched
(flushed at 128 pending patches or after 2048 runner stops; invalidation
restores stay synchronous): flushing at every stop cost two native alias
map/unmap syscalls per one-patch batch (about 0.7 pairs per translated block).

The writable-alias cache holds 3 MiB (eight views): a large island's hot region
and cold suffix live in different 1 MiB views and publication alternates
between them, so the former 1 MiB cap remapped both on every resolve (0.70
native map operations per block in F171). Section (1b) also splits an event
into trampoline entry/exit, stop recovery, the resolve wrapper and the worker
body (decode, source, install, publication). `LKL_TRANSLATE_AHEAD=0..6` in the
supervisor environment selects the translate-ahead block count per runner (unset =
compiled default 2), so speculation can be A/B tested without a rebuild;
compare blocks per event and total `run.xl` cycles between runs.

Translator simplifications (audit S0/S2/S3/S5): the dispatch table starts at
16384 slots (512 KiB, 12288 blocks before growth) and the first island
reservation is 8 MiB (VA only), so almost no process pays the table-growth
CODE/MAINTAIN/RELEASE round trips (about +0.9 MiB resident per runner: table
plus its host mirror). A runner that has never created another LWP skips the
MAINTAIN/DONE barrier (nothing to stop; projection installs are queued for
that LWP and applied only at its island replies). Direct-stub rel32 patches
and their batching, alias remaps and synchronous restores are gone: the link
slot is the only link mechanism of runner-local code. Lean builds compile out
the island ledger, the translator stack canary and
`runner_translator_publish_counts`. `PS5_TRANSLATE_AHEAD=N`
(build-console-stages.sh) writes `LKL_TRANSLATE_AHEAD=N` into the Ubuntu stage
config for A/B builds.

Across the current 13-file Ubuntu host corpus, 1,721,701 of 2,489,886
sequential instructions (69.148%) are byte-for-byte safe copies under the
emitter's current rules. They comprise 91.67% of all COPY-class instructions;
the remainder need control-flow lowering, RIP-relative fixup, GS handling,
ENDBR replacement, or a helper.

The C4 runtime uses one process installation domain and a supervisor-owned
manager with a manager-only immutable cdb store. Cold misses retain the actual
decoder and native instruction emitter; an intact matching on-disk bundle
enters the same source-validated process installer without decode or emission.
Legacy record files, source/record/page-image caches and decoder memoization
are removed.
There is no old-format loader, cache-setting alias or legacy disk fallback. The
supervisor captures retained LKL provenance while an endpoint is stopped;
the original-file SHA-256 is streamed from the LKL-owned file handle, never
read by an unbound manager thread or through a guessed native path. External
projection source IDs name physical-memory backing, not retained files: the
bound external-task CACHE identity operation resolves each executable private
VMA to its original Linux file and file offset. It pins the original file with
VFS write denial throughout SHA-256 streaming and checks its size, inode,
VMA and native generation again before releasing that pin. If the filesystem
reports zero native generation, the write-denied full-file digest supplies a
content-addressed generation; identities are retained per unchanged mapping.

The owner retains two sorted per-VM memo indexes: runtime source keys and
stable pinned-file identities (excluding the transient file handle).
Repeated identities and runtime seed membership are found in O(log n) even
when 100,000 pins share one VMA. Source digests and retained source IDs use
sorted indexes as well. A range-max projection resolves overlapping pins
against sorted VM mappings in O(log n) per mapped source; owner-bounce mapping
and immutable snapshot entry lookups are binary searches. Fork owns separate
memo indexes and lazily rebuilds its projection after mapping changes or
invalidation. The production-source host transport/authority regression is
`python3 probes/code_cache/transport/accept.py`; it checks 1,000 versus
100,000 sources/mappings/pins with operation counters and source correctness.

An ABI31 CACHE IDENTIFY
request returns stable module/file coordinates or an exact-window ephemeral
key when file authority is unavailable. Actual mapped source bytes remain
authoritative on every install, including private COW differences. Leaf-1
CPUID's scheduling-core APIC ID is excluded from the namespace; translated
CPUID reads that ID from the executing CPU at runtime while retaining the
sanitized feature policy. Cross-run keys do not depend on the CPU that first
initialized the cache.
On owner idle, executable FILE VMA text is staged into the background
translator's bounded text cache using the pinned file's module digest and
file-offset coordinates. Before a pinned LKL read, the owner checks whether
the complete next text chunk is resident for that module; another VMA can
reuse it without rereading the file. This is a current-residency check, not a
permanent file-version cache: an evicted or partially covered chunk is read
again. A successful reuse advances only that VMA's text cursor; text-read
counters count actual LKL reads. Host regressions for identical VMA text,
overlapping offsets, different modules, incomplete coverage and eviction run
with `python3 probes/code_cache/module_seed/accept.py` and
`python3 probes/code_cache/concurrency/background/accept.py`.

The background thread uses an AVL interval index for module text residency
while retaining LRU eviction order, and a separate AVL index to retry only
waiting offsets covered by newly staged text. The background host probe checks
lookup visits at 1,000 and 100,000 entries, overlapping segments, multiple
waiters, replacement and eviction under both sanitizer lanes. The same fixture
holds the tried-set capacity at 8,192 slots while comparing actual enqueue
hash-chain probes and retirement steps after 1,000 versus 100,000 distinct
enqueue/retire cycles.

Module records grow in per-lane AVL indexes without a fixed lifetime cap;
both enqueue and per-module retry-revision lookups are bounded by tree height,
not the number of past modules. A completed tried retirement increments that
module's revision so a subsequent seed walk can retry if the async writer
did not catalog its queued publication; other modules are unaffected. The
same host probe checks lookup steps with 1,000 and 100,000 distinct modules,
and background stats account for allocated module-record bytes.

Qualified private anonymous write-to-execute regions use immutable region
digests; other anonymous regions remain ephemeral. Learned demanded roots form
bounded immutable co-load bundles. Bundling rebases each standalone entry's
self-member fixups to its assigned bundle member and recomputes the entry
digest; otherwise native self-references could target a companion entry.
Every selected member is source-checked and installed atomically. When a
companion was already installed, the worker retries the demanded root's
retained singleton instead of repeatedly staging the occupied group;
preinstallation does not count as demand and no unreachable control-flow
targets are decoded. Profiles can be pruned when their live bundles expire;
the persistent store remains authoritative for independently journaled file
and qualified anonymous publications even after live-memory eviction. On the
PS5 the manager uses `/data/lkl-code-cache/<codegen-namespace>/code-cache.cdb`;
the supervisor-only `LKL_CODE_CACHE_DIR` setting replaces the parent directory.
Other native builds enable persistence by setting that directory. The manager
alone appends validated non-ephemeral bundles to a named checksummed journal
without a fixed admission cap. A runtime sync thread commits short batches
with fsync and an atomic commit watermark; runtime compaction publishes
immutable, size-segmented cdb generations with fsync, rename and directory
fsync. Journal members reside in direct-indexed segment directories; mapped
cdb exact lookups select a segment by sorted key range and candidate lookups
use a global sorted candidate index. These directories are immutable to
readers and remain allocated across replacement until epoch readers retire;
the store's index-byte statistic accounts for live and retired directories.
Neither journal sync nor checkpoint waits until shutdown: close only joins
the threads and closes files. The most recent uncommitted tail may be lost
on an abrupt stop. Disk demand reads validated bundles directly from indexed
journal offsets or mapped cdb rows under store leases, without eager RAM
import or worker mappings. After compaction, committed journal frames already
represented in the new cdb can be rotated away without discarding the staged
tail. Damaged or mismatched generations are treated as misses, without an
old-format reader or regeneration of intact matching entries.

Entries authenticate and retain only the bytes actually consumed by the
emitted block, not the remainder of an 8 KiB discovery fetch. Before LOOKUP,
the manager selects an exact consumed-length candidate for the current
namespace/module/root/policy from live or mapped-disk indexes, comparing all
current consumed bytes. The worker independently checks the returned digest;
a cold miss still decodes from its full original fetch. The codegen namespace
was advanced for this key-semantic cutover.

The manager indexes its mutable catalogs and posted static-seed lists by
`(namespace,module)`, deduplicates writer publications by bundle digest and
size, and indexes published markers without scanning retained rows. Immutable
catalog snapshots and verified `(digest,journal,location)` memo buckets are
replaced under the reader epoch, so a request traverses the currently published
index while old readers finish. Seed posts use bounded module buckets and are
pruned after writer publication; image-local exact-module seed delivery and
`(module,policy,emit flags)` traversal indexes grow beyond their inline slots.
The traversal records catalog serial and per-module background retry revision
separately to revisit failed translations after retirement without rewalking
unrelated modules. Verified-memo accounting includes live and epoch-retained
bucket tables, links, and digest records; the compactor pins its memo reads
and pruning retains in-progress verification without waiting under its lock.
`python3 probes/code_cache/manager/accept.py` runs manager host acceptance and
1,000-to-100,000 index scaling under ASan/UBSan and TSan (`setarch -R` on Linux).

The cache manager starts after successful zygote endpoint bootstrap. Its
writer, journal-sync and compaction threads are separate from the dispatcher,
which owns CACHE claims and keeps `C = clamp(cores, 2, 8)` reader threads
alive, each waiting on its own umtx word between assigned reads. Their measured
stack size `S` is page-rounded from twice the painted serve-path high-water;
the retained `C × S` allocation is reported as
`code_cache_dispatch.cached_stack_bytes`. Manager and background thread
stacks are separately configured at 128 KiB. The manager has a 4 MiB live
pending-data cap, 8,192 RAM rows and a 1 MiB queue cap; the durable store
does not impose the old 512 MiB/262,144-row checkpoint cap. Endpoint cookies
are unique and monotonic. Unbinding removes the completion route and
synchronizes callback pins; runtime shutdown drains the dispatcher and
manager before their routing allocator's lifetime ends, cancelling
unpublished compaction output rather than waiting for a close-time checkpoint.
These are live resource/lifetime bounds, not an aggregate per-process budget.
Shutdown reports bundle hits, distinct and total disk recalls, journal
admissions, evictions, checkpoint attempts and confirmed durability separately
from live cache hit/miss counts.

Installation ownership follows the native process ID: threads and a shared-VM
vfork child reuse its process domain while separate native processes own fresh
domains. Endpoint cookies remain unique to each control page even when the
parent and child use the same native worker/domain and VM range registry.
The domain demand-allocates one emission scratch and one full-capacity
encoded-bundle workspace on its first cold miss. Both are reused under the
existing serialized local-operation owner and released at destruction, not
freed and reallocated between misses. The emitted bytes are copied into a
precisely sized request allocation before releasing local ownership or entering
a CACHE wait. This retains no decoded-source lookup cache: every miss still
decodes/emits and resets all published workspace extents. Reimage reuses both
workspaces without retaining old executable installations. The heap policy and
private-range cap are unchanged.
Only bounded process mutations enter the worker's nonrecursive writer owner:
execution selection, first-use installation/publication, range replay, runner
actions/stops, invalidation, and JIT metadata linking. A published source-PC
lookup and native-PC authentication read immutable indexed snapshots without
entering that owner, including when another LWP is installing code. On a miss,
the local callback owns one operation at a time; it releases ownership before
heap growth, ISLAND mapping or CACHE transport and retries under a fresh owner.
Growth takes its own reservation lock before the brief writer-owned JIT-list
check or commit. A domain installation may take its domain lock *inside* the
worker owner, never the reverse. First support/dispatcher creation finishes
before the runner publishes the worker to other LWPs; subsequent execution
islands are prepared privately and attached under the writer owner. Reimage
requires all LWPs stopped, and invalidation uses the existing projection
barrier and published generation checks before a native target can resume.

PS5 runner translator heap footprint is charged by *mapped* bytes, not by the
256 MiB Linux-only heap window claim. The 2026-10-28 Ubuntu census measured
about 35.8 MiB per runner before just-in-time heap commits. The worker now
allocates its 8 KiB source-content and source-key snapshots only when the
corresponding slot is first used (32 slots of each kind per runner, rather than
two up-front 128-slot tables). A block slab grows in 512-entry units instead
of 4096; translation metadata arenas grow in 64 KiB units instead of 1 MiB.
The initial local table metadata covers 1024 live slots and grows on demand,
while its physical first-island prefix remains 256 KiB. Per-runner record and
page-image caches each stop at 512 KiB; authenticated pages retain at most
32 snapshots. The process-wide translator stack remains 256 KiB and each
active native thread still needs one 16 KiB context and one 16 KiB native
translator stack; neither has a measured high-water supporting a smaller
stack. `python3 tests/translation_heap_footprint_host.py` exercises production
source-authentication, block-slab and metadata-arena allocation on the
fixed-map heap, with one process stack, one active thread, initial dispatch
metadata, emission scratch and 16 cached authenticated pages. The host workload
maps 5,439,488 bytes before versus 1,540,096 bytes after; resident record and
page-image cache contents are workload-dependent and excluded. This is an
off-console allocation test, not a PS5 runtime census.

The allocation inventory below uses 16 KiB native mapping granules; actual
mapped totals include allocator rounding and freed small slabs retained until
process exit. `heap_region` census entries of 5,184 KiB and 2,592 KiB are
contiguous committed heap spans, **not** single allocations, and therefore
cannot by themselves identify their objects.

| Translator heap owner | Size and multiplicity |
|---|---|
| Source digest key/content caches | Before: eager 128 × 8,288 B key entries plus 128 × 8,248 B content entries per runner (2,116,608 B payload). Now: two pointer tables of 32 pointers, and only observed slots allocated; max 32 of each (529,152 B payload). Supervisor may use its own larger configured bound. |
| Live block metadata | Before: first 4,096 × 232 B block segment (~928 KiB) on the first block. Now: 512 × 232 B (~116 KiB) per segment as block count grows. Historical recovery indices separately grow per island in 4,096 × 4 B segments for hot and cold order. |
| Per-block instruction/relocation maps | `translation_metadata_allocate` packs variable-sized arrays per published block into 64 KiB arenas, except individual larger objects use their exact need. Before: first arena 1 MiB. Metadata arenas are released at worker reset. |
| Dispatch metadata | Initial local table 1,024 × (32 B dispatch entry + 4 B block index + 4 B incoming token + 8 B profile count when enabled), instead of 8,192 slots. Grows by table relocation on occupancy. The 256 KiB physical island table prefix is JIT mapping, not heap. |
| Authentication retention | Up to 32 × ~8 KiB authenticated source pages per worker, reduced from 256; source-page index and per-block links allocate only for actual pages/blocks. |
| Record and page-image caches | Variable-sized records/images are allocated per insertion and evicted by budget; 512 KiB each per runner instead of 4 MiB each. Record structures contain emitted code and relocation metadata; page images contain a page's translated blocks and code. |
| Publication and transient work | Publication buffer starts at 64 KiB and grows as needed to 1 MiB; eager source batch allocates 256 KiB plus one 4 KiB page only for the duration of that operation (previously 2 MiB plus 4 KiB). One decoder, one emission scratch block, temporary record/file/image arrays and retire/revoke index arrays allocate at first use or when their work grows. |
| Runner native translator state | One process-wide 256 KiB stack and 24 KiB fastcall range table; each activated slot uses one 16 KiB context, one 16 KiB native translator stack, and one 16,896 B indirect-branch/return cache (rounded to 32 KiB by the heap). Neither inactive slots nor inactive islands allocate these native stacks. |

ISLAND_REPLY waits for any active maintenance or projection barrier without
holding the endpoint resume lock. Reply admission and barrier acquisition share
the VM scratch lock; a barrier waits until every admitted reply is acknowledged
before stopping siblings. An uncertain reply transport keeps its admission
counted and marks the VM failed, so a late reply cannot authorize a barrier.
Only the matching MAINTAIN lease owner may reply to its own island RELEASE
while that barrier remains active.

The four supervisor projection-gate waits use a per-VM monotonic condition
under that same scratch lock, rather than 1 ms retries. Final reply
acknowledgement, maintenance/projection barrier release, and VM failure notify
all registered gate waiters. Waiters recheck their own predicates after every
wake and retain the original 10-second bound; only the matching maintenance
owner's RELEASE may bypass its barrier. Fault-origin projection deferral still
returns `EAGAIN` without sleeping, and no caller newly holds a resume lock or
releases the LKL lease while waiting. This changes notification, not the
underlying producer/lease dependencies or their runtime qualification.
Projection-error notification uses the dedicated slot's retained shared
mapping even after its service LWP exits. Its fixed reservation address is
materialized with the runner's explicit-LEA convention before accessing the
mapped page, so optimized atomics cannot become RIP-relative data references
into reservation NOBITS outside the post-trim image. No extra reservation
pages are retained and the runner closure rules are unchanged.

Fastcall-writable ranges are refreshed per endpoint at normal or syscall-fast
resume, rather than eagerly republished for every projection-barrier tail.
The tail still verifies that every live projection member remains stopped
after native apply, under each member's bounded resume lock, without scanning
projection blocks or publishing ranges.
Revocation still marks the affected endpoints non-current and queues empty
ranges before changing backing or protection. Queuing those ranges is not
runner-side consumption: native time/getcpu fastcalls reject the cached table
while a resident action is pending, including after island replies. The next
normal translator resume applies the action before re-entering guest code.

On native island RELEASE, `runner_island_release_occupants` reports the
requested range and its mapped occupants; `map_result` describes the preceding
native map attempt, not whether RELEASE failed. A nonempty preflight failure
ring is forwarded once as `runner_island_map_failure` before that RELEASE,
then cleared while the endpoint is parked.

A completed native `guard_fallback` trace is forwarded once as
`runner_island_guard_decision` before the next ISLAND reservation, or at
normal terminal/retirement and native death when no further request occurs;
the supervisor drains only pages with `guard_decision_pending`.

CODE and table reservations belong to the native process, not the LWP that
requested them. Retiring a native thread transfers its reservations to a live
endpoint of the same native PID; slot reuse does not retire those reservations.
The last endpoint may queue their Linux VMA release only after native exit.

`python3 tests/worker_island_thread_retire_host.py` extracts the production
supervisor owner transfer and LKL translation-area selector. It exercises a
CODE reservation across thread exit and slot reuse, verifies a second CODE
request cannot overlap it, and queues release only after the last endpoint.

Each ISLAND event also emits `runner_island_linux_result` with its sequence,
Linux-selected address for a reservation (requested address for RELEASE), and
callback result. `linux_called` distinguishes a callback from preflight
rejection; MAINTAIN has no Linux address or callback.
`runner_island_range_overlap` lists pre-existing per-worker native intervals
and VM private intervals intersecting that address before the private range
is inserted or retired. This uses recorded ranges, not a native vmmap walk.

New native threads align their dedicated 64 KiB writable service stack to
16 bytes at the trampoline assembly-to-C boundary; 16 KiB guards bound both
ends. This is required for aligned SIMD stores during per-LWP client creation.

Shared-VM native threads use control-page slots 2–63. The supervisor keeps a
slot occupied until its retiring worker is finalized, and an exhausted
slot-reuse deadline returns `EAGAIN`. Production `native_thread_slot_create`
records the selected slot, previous LWP, reuse flag, new LWP, and result;
`native_thread_slot_identity` records the child's bound Linux PID/TID.
`native_thread_slot_exit` records the caller, result, native exit stage, and
`exit_ack` (`thr_exit`'s actual word); a successful control call alone can
also mean the native process died. On the first signaled native exit for a
VM/native PID, `native_endpoint_abort_snapshot` records every still-linked
endpoint of that native PID, including each page identity, event and pending
ISLAND payload, reply sequence, native failure fields, and supervisor kill
origin. `native_projection_abort_snapshot` separately records the dedicated
projection page's last operation, result, barrier generation and overlapping
CODE claim, if any; `native_owner_island_preflight_snapshot` records the native
owner's active and most recently completed placement stages, addresses,
lengths, and syscall results. A dedicated projection operation rejected for
colliding with an active CODE claim emits
`native_projection_code_claim_collision` with the operation and overlapping
claim before failing the VM closed. The NOTE_EXIT fanout snapshots before
endpoint retirement in plain builds; detailed native-exit tracing remains
conditional on `PS5_UBUNTU_DIAGNOSTIC`.

`python3 probes/code_cache/cutover/accept.py` builds the production core on the
Linux host with native register-layout and GS-service adapters. It exercises
cold worker emission/publication, direct manager recall into an unrelated
installation domain, native guest-GS instructions, sibling TLS/context state,
invalidation/recovery, source changes and reimage, including 300 further cold
installs without another large workspace allocation and a bundle over 4 KiB
without re-emission. Captured lifetimes of 64 real host-worker cold installs
are replayed through extracted production allocator/grow/trim functions in a
labelled model of the console's 305 misses and 106 installs; the missing
per-block console sizes are not claimed to be measured by this fixture. It also runs
emitter metadata, decoder correctness and native/rebase/VSIB probes. Target-runtime acceptance
remains separate; host execution does not establish PS5 memory residency or
console success. The gate also enters the production native-thread trampoline
from an intentionally misaligned host-thread stack and requires an aligned AVX
store inside its C target to complete.

Linux mm/PTE notifications now retire native installations by their exact
guest source-page dependencies, including cross-page decode windows. A
projection content-generation advance cancels an in-flight load but does not
flush already installed blocks whose source pages were unchanged. Co-loaded
members retire separately; a native fixup into a retired member also retires
its actual referencing members. Image/mm changes still revoke the domain,
and conservative alias failure still fails closed. This covers mprotect,
mmap/MAP_FIXED, munmap and notified PTE replacement/COW before resume, not
arbitrary in-place writes to executable code (deferred). Run
`python3 probes/code_cache/mm/accept.py` for production-linked source-page,
alias, grouped-member, load-race and pending-reply barrier assertions; the
transport host gate also exercises incoming CACHE requests during projection
and same-resolve generation refresh. Pending replies and newly claimed requests
stay parked while a projection revokes residents, then receive a wake once its
barrier closes. A retried CACHE acquire reads the newest projection mirror
epoch rather than reissuing the old generation. The dedicated PS5
`lklfb-code-cache-mm.elf` stage exercises the guest syscall path.

Native-PC recovery uses an AVL interval index over installed and pinned
retired blocks; wide source-range invalidation queries an AVL interval index
instead of walking the page hash table. Pending loads have a keyed root index,
and completed groups unlink from the live list in constant time. The exact
quiescence scan of retired groups remains necessary before releasing their
native code. `python3 probes/code_cache/install/accept.py` covers native-PC
collisions, source-range overlap, pending cancellation, concurrent recovery
and 1,000-to-100,000 indexed operation counts under ASan/UBSan and TSan.

`make probe-filesystem-abi` passes a native Linux fixture against the real
Ubuntu LKL filesystem: x86-64 stat/lstat/fstat/newfstatat/statx layouts,
access/readlink variants, directory records, chdir/getcwd, pread64 position/EOF/
partial-copy/error-precedence cases, and regular-file writev ordering, shared
file position, zero-vector, partial payload/header, invalid-length and
MAX_RW_COUNT cases. It verifies the exact 4,125-byte file contents and native
exit 0. Console fstat now reports the real Linux anon-inode bridge file,
not metadata copied from a BSD endpoint. Closing the bridge releases its
Linux descriptor without closing the supervisor's borrowed native output.
This is filesystem-only proof, not process or systemd acceptance.

The same fixture now qualifies scalar fcntl (descriptor/status flags,
F_DUPFD and F_DUPFD_CLOEXEC), dup/dup2/dup3 and close_range against the actual
Linux file table. It asserts lowest-hole reuse, shared file position,
independent close, replacement and CLOEXEC behavior, close-range UNSHARE,
overflow cleanup and error boundaries, including duplicated console bridges.
Pointer-bearing lock commands remain explicitly unsupported; guest pointers
are never forwarded to Linux. Actual exit is 0 without timeout in 52.9s.
The fixture also exercises named LKL sysinfo, with explicit 112-byte x86-64
serialization, usable physical-memory/free-memory bounds and bad-output-pointer
EFAULT. The extended fixture exits 0 without timeout in 50.7s, 125 native
stops and zero PT_STEP, using the cached profile #9 library.
It now also qualifies real eventfd2/epoll_create1/epoll_ctl/epoll_wait and
epoll_pwait: readiness transitions after write/drain, full 64-bit packed
event data, CLOEXEC, nonblocking EAGAIN, mask-size errors, output EFAULT
and DEL's ignored pointer. Epoll reads reach the kernel's EINVAL rather than
being rejected as an invalid descriptor; ctl copies its event before FD
resolution. Current native/outer exits are 0 without timeout in 48.8s,
147 stops and zero PT_STEP. Wait output is bounded by the existing dispatcher
buffer; asynchronous multiworker wait interruption remains unqualified.
Signalfd4 likewise uses the actual Linux pending-signal queue. The native
fixture blocks USR1 with rt_sigprocmask, sends kill to its real Linux PID,
changes the descriptor's filter away from and back to USR1, verifies EAGAIN
versus the consumed 128-byte SI_USER record and Linux sender PID, then
restores its mask. Bad mask sizes and pointers remain EINVAL/EFAULT.
The combined fixture exits 0 without timeout in 51.8s, 164 stops and zero
PT_STEP; no BSD application signal is substituted for Linux delivery.
Inotify init/add-watch/remove-watch are also named LKL operations. The native
fixture watches the real `/usr/lib/systemd` directory, opens its `systemd`
file through LKL, validates the matching IN_OPEN record and filename, then
removes the watch and consumes IN_IGNORED followed by EAGAIN. No image content
is changed for this test. Native/outer exits are 0 without timeout in 52.7s,
175 stops and zero PT_STEP.

The separate external-task adapter qualification exits 0 without timeout in
32.0s: actual Linux PID1, child PID29 and thread TID33; signal selection,
signalfd, authoritative altstack, fatal-signal and zombie wait statuses,
descriptor sharing/independent close and real cgroup2 lifecycle. That report
is explicitly kernel-adapter-only, not native ELF or systemd boot proof.


`make probe-mount-abi` qualifies named LKL mkdirat/mount/statfs/fstatfs/sync:
actual tmpfs and bind-mounted file bytes, read-only remount/write rejection,
absolute versus relative dirfd handling, independent bad-pointer faults and
bounded mount-option strings. Unknown binary formats remain unsupported.
The procfd-target regression now passes: openat returns actual LKL FD 3,
and mounting through `/proc/self/fd/3` affects the correct directory.
FD 0 EOF, close and reuse also operate on that same Linux file table.
The fixture exits 0 in 36.2 seconds including userspace compilation;
the supervisor independently checks tmpfs identity/read-only state and bytes,
then unmounts the mount pair and procfs and removes its test directories.
There is no proc-path rewriting or hidden bootstrap root descriptor.
Legacy x86-64 mkdir (83) shares the same named LKL mkdirat path after explicit
pathname/mode decoding with AT_FDCWD. The mount fixture now creates one actual
directory through mkdir and the other through mkdirat before exercising its
tmpfs/bind/remount effects. Updated native/outer exits are 0 without timeout
in 51.8s, 41 stops and zero PT_STEP, with cached profile #9.

`make probe-fs-edges-abi` is the filesystem-edge qualification target. It runs
the translated external-user path against POSIX ACL xattrs, file-copy and
splice families, `O_TMPFILE`, `O_PATH`, `renameat2`, fallocate/advice,
filesystem ioctls and handles, 2,048 simultaneous inotify watches, explicit
fanotify/ustat absence, and quota dispatch. Its mount fixture additionally
requires a real FUSE mount, a loop-backed squashfs marker, sized `/dev/shm` and
`/run` tmpfs mounts, and overlay copy-up. `make probe-fs-lock-abi` separately
requires a forked LKL child to contend with the parent's flock, POSIX and OFD
locks through that same path. Neither target is a PASS until its VM harness
exits zero with checked fixture markers.

`make probe-external-futex` qualifies profile #9's real private Linux futex
queues: WAIT(word 2) and WAKE(INT_MAX) wake exactly one waiter; bitsets filter
wakes; non-CLONE_VM domains remain isolated while CLONE_VM peers share keys.
It also proves mismatch EAGAIN, alignment/timespec errors, real timeout and
Linux pending-signal EINTR. The default USR1's authoritative wait status 10
survives a later controller exit(0). Actual outer exit is 0 without timeout,
31.6 seconds including userspace compilation. This is kernel-adapter proof,
not native ELF execution.

`make probe-futex-abi` executes a translated Linux ELF through the authoritative
LKL task. It covers private waits, timed waits, wake counts, pointer faults,
alignment and bitset errors, interruption/restart, robust lists, and shared
operations without a second syscall dispatcher.


`make probe-ubuntu-runtime` executes authenticated Ubuntu systemd through the
translated runner. Version-mode evidence is distinct from PID1 boot and service
proof; the signal matrix separately qualifies handler and fault return paths.
The updated native signal fixture uses actual Linux tkill, checks SI_TKILL
and the Linux sender identity, then exercises a native CPU fault and both
rt_sigreturn paths. Linux PID 27 exits/reaps 0 with two deliveries and two
returns; actual outer exit is 0 without timeout in 35.9s. Ubuntu PID1 also
delivers a real SIGABRT handler frame during its startup assertion; this is
signal-path evidence, not successful boot.
The earlier cached #6 capability binary also qualified real
proc/sysfs/cgroup2/devtmpfs/tmpfs and event/signal/socket operations in 3.1 seconds.

PID1 is a separate startup path. Inside the disposable VM, invoke it through
the rootfs guard:

```sh
python3 scripts/rootfs_isolation.py run \
    --canonical build/ubuntu-rootfs.ext4 --prefix ubuntu-pid1 -- \
    ./build/lkl-ubuntu-runtime ./build/lkl-translated-runner @ROOTFS@ init
```

That mode runs `/sbin/init` without `--version`,
as actual PID1. Successful version execution is **not systemd boot or service
proof**; general process/lifecycle, signals, worker proc address-space data and
shared mappings remain unqualified.

The VM test harness retains full logs in `/tmp/lkl-<name>.log` and local
`artifacts/<name>.log`, but serial receives a bounded result marker rather than
the entire execution trace. This avoids an emulated-serial copy continuing long
after the command deadline; real guest exit statuses remain preserved.

### Stock-kernel qualification

Runtime acceptance requires the unmodified image kernel:

```text
kern.ident=GENERIC
kern.bootfile=/boot/kernel/kernel
SHA256=886cd09f6bbaae4582f02b4330cc4aa970193721be67e54e624065a8f20ed21c
```

The loader must not select an alternate kernel. Linuxulator startup must be
disabled and no Linuxulator module may be loaded. Translated qualification
uses the unmodified FreeBSD kernel and the sole control-page backend:

```sh
make sync
gmake build/lkl-ubuntu-runtime build/lkl-translated-runner
python3 scripts/run-ext-user-parity.py
```

The parity harness records each translated case and fixture status. Historical
native syscall-substitution targets are not built or run.

Native guest stdout is captured separately in case-specific `*.stdout` files.
Supervisor diagnostics, actual worker terminal events, immutable-fixture
hashes, native event flags, and Linux dispatch records remain separate. The
command harness records a bounded result marker on QEMU's serial console;
full command output remains in the guest and local artifact logs.
Current stock evidence belongs under
`artifacts/guest/{m3-stock,m4-stock,elf-loader-stock}/`. The collector ignores
historical modified-kernel passes when deciding stock milestones and retains
them under `historical_invalid_acceptance`.

To reproduce the preserved decisive failure of the old substitution method on
the stock kernel independently:

```sh
python3 scripts/test-in-vm.py --name m2-minimal --timeout 120 \
  'cd /home/builder/lkl-freebsd && cc -std=gnu11 -O2 -g -Wall -Wextra probes/freebsd_syscall_replace_minimal.c -o build/freebsd_syscall_replace_minimal && ./build/freebsd_syscall_replace_minimal'
```

Observed outcome on the tested stock baseline: entry RAX=0, readback after
`PT_SETREGS` RAX=20, exit RAX=78/carry=1, native decoded code=0, and process
exit status 1. Returning fake Linux results after executing an uncontrolled
host syscall would not repair this failure.

M1 alone does not prove Linux ELF execution. A stock M2 capability gate must
pass before integration. Partial `PT_IO` failures do not reliably report
shortened `piod_len` on this FreeBSD version. The worker transport validates
its own known mapping permissions and splits copies at page/mapping boundaries;
debugger writes cannot authorize writes to read-only guest segments.

The four-vCPU VM build uses `LKL_JOBS=4`. The script defaults to one job for
serial diagnosis. Upstream's generated GNU `sed`/`stat` links remain on `PATH`
through header installation. Before preparing or building LKL sources,
`scripts/build-lkl.sh` verifies the pinned revision and the complete patch
manifest in `sources.lock.json`: every `patches/lkl/*.patch` must appear exactly
once in filename/application order with its current SHA256. Missing, unlisted,
reordered, or modified patches fail the build before the source tree is changed.
Patch SHA256 values are also recorded in the build environment log.

`artifacts/environment.json` records versions, package output, official image
identity, source pins, stock kernel identity/hash, and the exact VM command.
Each harness run writes `artifacts/NAME.log` and `artifacts/NAME.json`. M1 also
keeps detailed build/configuration/exit-status records inside the guest's
`artifacts/m1/` directory.

## Runtime architecture and stock transport contract

The verified fixture runtime has these narrow contracts:

- Trusted native fixture loader: ELF64 little-endian x86-64 static ET_EXEC;
  checked offsets/overflows, bounded headers, no overlapping load pages or
  writable-executable segments. This entrypoint rejects PIE/PT_INTERP, TLS,
  runtime relocations, executable stacks and nonempty GNU RELRO. The byte-source
  entrypoint additionally supports sealed initial ET_DYN/PT_INTERP images.
  Disk Linux code is unchanged.
- Segments use checked `MAP_FIXED|MAP_EXCL`, private file mappings, zeroed BSS,
  and final per-segment permissions. A separate 8 MiB stack has a guard page,
  16-byte alignment, deliberate argc/argv, empty envp, and Linux auxv
  PHDR when mapped, PHENT, PHNUM, PAGESZ, BASE=0, ENTRY, RANDOM, EXECFN, NULL.
- The native runner never links or starts LKL. `posix_spawn`/exec reaches a
  validated native handoff before entering `_start`.
- The loader decodes executable sections and instruments private mappings.
  Syscall replies supply Linux RAX/RCX/R11 and resume without stepping.
  Indirect calls, jumps and returns validate targets before transfer; calls
  push the original return PC and returns honor their imm16 stack adjustment.
  Real R10/arg4, carry and unrelated registers are preserved. Native SCE events
  diagnose misses but cannot safely cancel them. SYSENTER, INT80 and locked
  syscall forms are rejected. Exit uses an explicit native runner trampoline.
- The M3/M4 core fixtures exercise read 0, write 1, close 3, lseek 8, exit 60,
  exit_group 231 and openat 257. The broader qualified ABI paths are listed
  above. Unsupported calls return Linux ENOSYS; exit does not halt LKL.
- Guest FDs equal actual descriptor numbers in the bound LKL task's files table.
  Tagged metadata records policy/ownership, not a separate number allocator.
  FD0 is a real EOF-input file; FD1/2 are real Linux console bridge files.
  Their native output descriptors are borrowed and never closed by guest close.
  Bootstrap root and ELF/mmap sources use private leases, not hidden guest FDs.
- The legacy M3/M4 frontend still uses a shared trusted LKL credential/fs
  context. Dedicated PID1/external-task probes bind real kernel contexts and
  support relative filesystem calls; production multiworker context inheritance
  remains unqualified. Fork/exec changes are dropped. No native filesystem substitution.
- Path limit 4096 bytes including NUL; guest transfers use validated prefixes
  of at most 4096 bytes. Partial I/O is deliberate, not general Linux atomic-I/O
  support. Actual file calls are `backend=lkl`; consoles are `host_console`.
- No general libc compatibility, full fork/exec/threading, systemd boot, desktop
  or validated PS5 backend. Linux frames, kernel-backed signals and dynamic
  interpreter execution have narrower executable proofs above; they do not
  establish the remaining process/procfs/cgroup compatibility.

### Translated memory execution and profiling

The stop-free translated backend executes COPY-class guest memory instructions
directly in the worker address space. Private guest mappings use their real
native protections. Shared mappings start `PROT_NONE`; a precise synchronous
fault publishes Linux fault state, installs a persistent page alias when the
fault belongs to a registered shared source, and retries the same translated
instruction. Dispatcher-emulated indirect control operations retain their
bounded memory validation.

Linux `UNMAP` and `PROTECT` projections are synchronous VM-wide revocation
transactions. The supervisor holds the VM resume lock and stops every native
member before changing native projections, invalidating translated records, or
committing the projection registry. Completion resumes only members paused by
that revocation. A translated load or store therefore cannot race a Linux PTE
replacement and continue against a retired physical page.

Translator contexts carry a fixed canary and per-worker generation checked at
every trampoline event. Context ranges are tagged separately from other
private service mappings, native translation stacks have guard pages on both
sides, translated code is RX through the code object, and the supervisor alias
is RW/NX. This is integrity hardening for trusted fixtures, not an established
security sandbox.

Linux `MAP_FIXED` remains authoritative when its destination overlaps a
translator island. The supervisor pauses every worker sharing the address
space, saves its canonical guest CPU state, retires the old translator and
reserves a replacement island, then restores that state before resuming the
worker. Native teardown of the retired island is deferred until execution has
entered the replacement so the callback never unmaps its own live code. The
overwritten interval remains mapped as guest memory while the non-overlapping
parts of the retired island are removed at the next control boundary.

The translated runner is statically linked at a fixed high address. Its complete
private trampoline, service-stack, signal-stack, TLS, and code-storage span is
also installed in the Linux mm as the `[lkl-native]` special VMA before the
first projection. Exact-address reservation fails instead of replacing an
existing Linux mapping. Translation islands remain separately visible as
`[lkl-xlate]`.

Island code allocation and revocation align addresses with a 64-bit page mask.
This preserves the upper address bits for guest mappings above 4 GiB.

Island proximity to the guest PC does not guarantee that a guest RIP-relative
data target is reachable from the copied instruction: the two signed-32-bit
displacements can add to almost 4 GiB. Reachable operands keep their original
encoding. Far operands use a native `movabs` into an unused scratch GPR followed
by the original opcode with a register-addressed operand; GS context saves
preserve the scratch register without touching flags or the guest stack.
Recovery records restore canonical guest state before or after that native
instruction on faults and asynchronous stops. Neutral entry fixups preserve
distinct memory-guard and shared-post dispatcher symbols during installation. Direct
and conditional rel32 branches retain their existing nearby exit-stub and
absolute guest-target representation.
All `CMPXCHG` comparison outcomes require a read/write lease before the native
opcode. REP guard metadata records the architectural count width. Empty
repeated string operations bypass operand authentication and still execute the original native
opcode, so they cannot fault or pin absent pages and retain registers/flags.

Fixed-width SSE/AVX moves derive read/write permissions from architectural
operand direction rather than relying solely on decoder store metadata. This
includes the `VMOVDQU` stores used by glibc's AVX2 `memset`; a vector store
must acquire a write lease before executing its original native opcode.

`make probe-translation-far` builds a deterministic guest code-page fixture
with RIP-relative loads, stores, LEA, and rel32 branches. Its guest PC and island
are 1.5 GiB apart, but the data target is 3 GiB from the island. It executes the
emitted native memory instructions, checks the result, scratch GPR and carry
flag, validates recovery and rebasing metadata, and covers both signs of
displacement overflow.

Direct links are limited to zero-length terminal mappings, where the
architectural conditional instruction has already executed. Nonzero terminal
mappings must commit through the dispatcher; bypassing that commit can leak
intermediate state and corrupt address-sensitive integer decoding.

Set `LKL_NATIVE_MAP_INVARIANT=1` to compare every native mapping below the
runner's fixed private span with the Linux projection and special-VMA
registries after every projection batch. A missing Linux reservation emits
`native_map_invariant_mismatch` and fails closed. The low-address xz regression
fixture requires liblzma's executable mapping at `0x154000` and checks real xz
status:

```sh
make probe-ubuntu-low-va-xz
```

Set `LKL_WORKER_CPU_PROFILE=1` to emit one `worker_cpu_profile` JSON record per
worker with wall, user, system, inferred wait time, and sampled dispatcher,
lookup, guest, and trampoline-service buckets. `translation_counts` also emits
exact guarded-instruction and range-iteration counters. Reproduce the bounded
systemd-version measurement with:

```sh
make probe-ubuntu-translated-worker-cpu
```

Set `LKL_SWITCH_PROFILE=1` with `LKL_WORKER_CPU_PROFILE=1` and
`LKL_TRANSPORT_PHASES=1` to attribute native context switches. The resulting
`worker_switch_profile`, `worker_cpu_profile`,
`lkl_host_thread_switch_profile`, `lkl_sched_profile`, and
`transport_phase_attribution` records separate runner control waits/wakes,
supervisor waits/wakes, LKL non-jump and remote-jump switches, CPU-semaphore
waits/posts, fairness passes, exit reschedules, idle entries, timer
reprograms/wakes/callbacks, jump-buffer calls, and bind/unbind context
switches. With `LKL_CALL_ATTRIBUTION=1`, the same monotonic scheduler deltas
are included in each per-number `call_attribution_syscall` record. Concurrent
call windows can overlap, so those deltas are like-for-like attribution
windows rather than exclusive ownership of every counted event. All scheduler
counter hooks and jump-buffer wrappers remain disabled when
`LKL_SWITCH_PROFILE` is absent.

The syscall and desktop performance probes retain machine-readable latency
records rather than inferring success from a console marker:

```sh
make probe-syscall-class-benchmark
make probe-desktop-performance
make probe-exec-performance
```

The direct-exec probe runs without PID1. A freestanding static fixture performs
exactly 100 blocking `fork`+`execve`+`wait4` iterations for itself and for the
Ubuntu dynamic `/bin/true`. The machine-readable summary includes first-iteration
and subsequent-iteration wall timing, child CPU distributions, translation and
discovery timings, and the supervisor sampling profile. The dynamic mean gate
is below 50 ms. Iterations in one runtime can reuse live-manager data; a new
runtime is not described as disk-warm, and no persistent-cache gate is applied.

The syscall probe measures guest-observed per-call latency for task identity,
credentials, `sched_yield`, mismatched private futex waits, 16-byte
`getrandom`, and monotonic clock calls. It emits a baseline translated run
(`LKL_FUTEX_PRECHECK=0`, `LKL_GETRANDOM_DIRECT_COPY=0`) and the default
fast-path run, followed by a machine-readable verdict and before/after table.
The desktop probe records the FreeBSD logical CPU count, fork/exec/wait and
exec-stage tables, and the translated/native `ls -R /usr` ratio. It returns
nonzero if the mean fork/exec/wait latency is not below 20 ms or recursive `ls`
exceeds 5x the separately recorded native wall time. It does not create, load
or validate a legacy cache file.
The environment record also makes the affinity decision explicit. Supervisor
threads remain scheduler-managed: the measured LKL CPU-semaphore wait was
1.19% of the attributed syscall interval, so fixed pinning was not selected.

### Stock PID1 boot profiling

Run `scripts/probe-ubuntu-boot-time.sh` from the developer workstation while
the stock PID1 guest is reachable through the KVM-host SSH jump.  The harness
records the real exit status of each capture and writes
`systemd-analyze time`, `blame`, `critical-chain multi-user.target`, and the
raw plot SVG under `artifacts/kvmhost/ubuntu-boot-time.*`.  Its unit table
compares the top ten activation-wall entries with systemd's
`CPUUsageNSec`, and its summary reports the monotonic activation time of
`multi-user.target`.  It separately reads the matching FreeBSD runtime log,
retains validated process lifecycle/timeline JSON records, preserves available
supervisor/worker CPU, transport, and disk-attribution records, and derives a
TSV of each process's fork/exec/exit/reap times and execution wall interval.

The guest and runtime sources are independently configurable:

```sh
LKL_SSH_JUMP_HOST=kvmhost \
LKL_HOST_SOCKET_SSH_PORT=2223 \
LKL_SSH_PROBE_KEY=build/lkl-ssh-pid1 \
LKL_BOOT_RUNTIME_SSH_PORT=2222 \
LKL_BOOT_RUNTIME_LOG=/home/builder/lkl-freebsd/artifacts/ubuntu-pid1-first-boot-runtime.log \
scripts/probe-ubuntu-boot-time.sh
```

Set `LKL_BOOT_RUNTIME_SOURCE=local` when the matching runtime log has already
been copied into the local checkout.
`LKL_BOOT_PROFILE_COMMAND_TIMEOUT_SECONDS` bounds every SSH capture (default
60 seconds). A successful command requires every systemd capture, a nonzero
`multi-user.target` timestamp, a valid SVG marker, and at least one runtime
process record; missing evidence is a nonzero result, not an inferred pass.

`LKL_MEMORY_MIB` selects the LKL physical-memory command-line value for the
Ubuntu runtime (64 through 2048 MiB, default 256 MiB).  The PID1 launcher
records it and the configurable `LKL_PROCESS_TIMELINE_MS` in its status file,
and the runtime emits the effective kernel command line before boot.
Set `LKL_PROCESS_TIMELINE=0` for untraced PID1 workload timing. The launcher
preserves an explicit setting; its default remains `1` for acceptance diagnostics.
Timeline-enabled boot timings must be labeled separately from untraced timings.

### Supervisor thread priority (`PS5_SUPERVISOR_PRIO`)

The stage's supervisor threads (the owner thread, one driver per Linux process,
the LKL host and timer threads) run `SCHED_FIFO` at the priority the console
accepts through `pthread_setschedparam`; `rtprio_thread` rejects every realtime
priority with `EINVAL`.  By default that is `sched_get_priority_max(SCHED_FIFO)`,
767.  Sony's scale runs from 256 (best) to 767 (worst) and the console's own
services and titles run at 700, so 767 is the lowest realtime band and anything
at 700 or better preempts a supervisor thread, including the LKL CPU-lease holder.
Runner processes stay at normal priority (`LKL_RUNNER_NICE`, default 0).

`PS5_SUPERVISOR_PRIO=N` (build knob of `ps5/build-console-stages.sh`, 600..767,
unset = FIFO 767 exactly as before) moves every supervisor thread to FIFO `N`
after the 767 setup.  It also (a) logs `supervisor_priority_readback` events
before and after the change (pthread policy/priority, `rtprio_thread` lookup and
the kernel's `ki_pri` class/level of the process's first thread), and (b) turns
every unbounded supervisor spin (`code_range_lock`, `code_range_map_lock`, which
runner LWPs also take, and the per-vm `private_release_locked`) into a 50 us
`nanosleep` after 2048 pauses.  A supervisor thread that spins at a priority
better than 700 keeps a core from the console, and `sched_yield` only yields to
equal or better priority, so a spin must sleep to let the lower-priority lock
holder (a runner) run.  Do not go below 600 without measuring: 256..599 is
the console's service band.

`PS5_PAGE_POISON=1` (default 0) appends `page_poison=1` to the lean Ubuntu
kernel command line; it only has an effect on a kernel built with
`CONFIG_PAGE_POISONING` (diagnostic builds).

### Immediate-exit/reap regression

`fixtures/reap_exit_race.c` forks and immediately reaps 200 children without
intervening I/O or delays, then exits. On the native FreeBSD builder, run:

```sh
gmake build/lkl-ubuntu-runtime build/lkl-ubuntu-runtime-reap-test \
    build/lkl-translated-runner \
    build/boundary-fixtures/reap_exit_race-linux
python3 scripts/probe-reap-exit-race.py --rounds 100
python3 scripts/probe-reap-exit-race.py --rounds 100 \
    --runtime build/lkl-ubuntu-runtime-reap-test \
    --output artifacts/reap-exit-race-deterministic
```

The probe uses `scripts/rootfs_isolation.py`'s disposable-image guard and records
each real process status, shutdown result, and leftover-handle count under
`artifacts/reap-exit-race/`. Both Linux reap and host EXIT publication trigger
eligibility checks under `task_bind`; only Linux `EXIT_DEAD` permits handle
release, so stopped/continued events and unreaped zombies remain intact.
External handles remain per-task, but native images that share a CLONE_THREAD
vmspace are retained until the last thread-group member exits; an autoreaped
thread therefore cannot tear down shared runner state while a sibling is live.
Shutdown also consumes completed EXIT actions after joining task drivers,
before attempting to bind or force-exit any remaining live Linux tasks.
The test-only twin compiles `worker_process.c` with
`LKL_TEST_REAP_BEFORE_EXIT`: the first child's completed EXIT action is withheld
until the root exits. Linux exit and wait run unchanged; the gate therefore
forces reap-before-host-publication and shutdown's pending-action drain without
sleeps or retry delays. Production objects contain no scheduling hook.


### Supervisor lifecycle memory regression

On the native FreeBSD builder, build `build/lkl-ubuntu-runtime`,
`build/lkl-translated-runner`, and
`build/boundary-fixtures/exec_memory_churn-linux`, then run
`python3 scripts/probe-exec-memory-churn.py`. The probe uses a disposable rootfs,
executes and reaps 10,000 children, and records Linux free memory, supervisor RSS,
real exit/shutdown statuses, and refreshed jemalloc statistics in its artifacts.
After the first 1,000 cycles, the entire RSS sample range must remain within
5 MiB; `--observe-only` records an unfixed baseline without applying this gate.

`LKL_PROCESS_MEMORY=1` emits `linux_process_memory` at startup, at intervals
selected by `LKL_PROCESS_MEMORY_INTERVAL` (default 1,000 forks), and runtime stop.
Counts distinguish live process structs from exited
tombstones and include owned workers (including the warm worker pool),
owned translators, the bounded translator recycler count, distinct native
vmspaces, and backing-table entries (mapping,
mapping-source, shared-source, shared-alias, and projection-block entries).
Workers currently owned by active drivers or asynchronous retirement are not
dereferenced by the observer; `busy_processes_unsampled` and
`retiring_workers_unsampled` report these omissions explicitly. Process and
tombstone counts still include every list member.
`process_struct_bytes` is the exact structure size. FreeBSD snapshots refresh
jemalloc's epoch before reading allocated, active, resident, and retained bytes;
`allocator_status` must be zero for an allocator-observed no-growth verdict.

The event owner unlinks and frees a reaped process only after its host EXIT has
been published, its task driver joined, its external handle released, and all
worker/retired-image callback owners destroyed. List mutation shares `task_bind`
with post-wait handle sweeps. Group leaders, pending de-thread replacements,
and active vfork parents remain until their last host reference disappears;
ordinary parent pointers are cleared without inventing Linux reparenting.
The initial stack root and current logical root remain runtime-owned.
Optional per-process timeline, attribution, and transport-phase diagnostics
are streamed at resource reclamation instead of retaining large tombstones
until final shutdown. Service-proof acceptance is evaluated before reclamation.

`scripts/run-process-leak-gates.py` runs one bounded stage under
`flock /root/slotA.lock` on the KVM host and preserves real SSH statuses and logs.
Use `--remote-root` and `--vm-root` to select separate baseline and candidate
source/build directories. `LKL_VM_ROOT` selects that same isolated VM checkout
for both `vm-sync.py` and `test-in-vm.py`, including parity's nested commands;
the default remains `/home/builder/lkl-freebsd`.
Run `build` for each source, `baseline` on the instrumented unfixed source,
then `memory`, `parity`, and `repeats` on the candidate. Parity explicitly uses
`LKL_EXT_USER=1` and `gmake`; repeats requires lifecycle ×10 and
vfork/pause/exec ×50. For PID1 qualification, use
`scripts/run-ubuntu-pid1-acceptance.py --runs 2` with the same private
`--remote-root` and `--vm-root`: success requires the actual two-hop SSH command
and orderly shutdown, not only an `ssh.socket`/`ssh.service` log line.
The stage driver's `pid1` command remains a ten-minute first-boot diagnostic,
not the interactive two-hop acceptance verdict. Both drivers disable process
timeline tracing; every image-backed stage uses `scripts/rootfs_isolation.py`.

Translation fetch/reserve/release callbacks run outside `resume_lock` and are
single-flight per worker. The handoff records the worker phase, stopped LWP,
control sequences, and resume generation; after the callback it discards a
result if any identity changed. A concurrent revocation remains deferred until
invalidation completion, and expected `EINPROGRESS` reservation deferrals do
not poison translation state. Superseded callbacks are discarded instead of
becoming adapter `EIO`/`EINVAL`. Fatal VM poisoning and rejected handoffs emit
structured records with the assignment cause,
worker/event identity, and generation values.

For a bounded allocation-regression diagnostic, both the churn probe and stage
driver accept `--cycles 300 --sample-every 50 --warmup-cycles 100
--require-flat-process-counts`. This records every observation, requires small
constant process/tombstone counts after warm-up, and reports the refreshed
allocator's allocated-byte range. It does not claim the separate default
10,000-cycle long-duration qualification. `--max-growth-per-1000-kib` optionally
adds a strict endpoint RSS-slope limit; the default 5 MiB RSS-range gate remains.

## Diagnostic kernel observability

`PS5_UBUNTU_DIAGNOSTIC=1` enables this facility by default; an explicit
`PS5_LKL_OBSERVABILITY=0` disables it. The diagnostic kernel configuration
builds the observer and the stage command line adds `lkl_observe=on`.
Production builds do not compile or enable the observer.

The kernel exports bounded binary records through a preallocated 1 MiB SPSC
ring. Its producer never allocates, blocks, formats text, calls the console, or
performs filesystem I/O. A host drain thread outside the LKL CPU lease emits
one direct `KOBS1 <json>` call per record, bypassing the mixed `RUNTIME` pipe.
Every 30 seconds, each `health` snapshot also carries a bounded cumulative
syscall snapshot. At `runtime_stop`, before guest-worker teardown, the
diagnostic runtime retries the nonblocking kernel final snapshot for at most
250 ms, then stops and joins the drain only after the snapshot is accepted.
An unavailable CPU lease leaves the drain alive for the later normal halt path
rather than blocking teardown. All retry sleeping occurs outside the LKL CPU
lease; a later normal kernel halt is idempotent. The fatal-stage cleanup thread
does not request the CPU lease: after zygote shutdown it allocation-free drains
already committed records and emits the transport trailer before `_exit`.

Schema `lkl-kobs/1` revision 3 uses a little-endian binary header
`{magic,schema,kind,length,run_nonce[16],sequence,snapshot_id,part,parts,kernel_time_ns,payload_crc32c,schema_revision}`.
Kinds are `observer-ready`, `health`, `host-final`, `syscalls`, and the
host-only `transport-final` trailer. Syscall records contain cumulative
attempted, entered, completed, succeeded, failed, and interrupted counts;
the number of calls still active at the snapshot; kernel-service sum/maximum;
20 log2 latency bins; bounded top `(comm,nr)` rows; and explicit row-overflow,
unmatched, and aggregation-cost counters.
Raw records are prefixed exactly `KOBS1 ` and use clock name
`lkl_host_monotonic_ns`. Every record reports ring drops and high-water; the
trailer reports checksum, encoding, sequence, multipart loss, and exact
producer callback total and maximum time. Any nonzero transport loss
invalidates comparison.

Run `scripts/extract-lkl-kobs.py RUN_DIRECTORY` after collection. It preserves
`04-payload-log.stdout` and writes canonical `kernel-observability.ndjson`,
`kernel-observability-manifest.json`, `kernel-observability-summary.json`, and
`kernel-observability-loss.json` beside it. The extractor rejects KOBS data
nested in a `RUNTIME` record, conflicting duplicate sequences, mixed run
nonces, incomplete multipart snapshots, unexplained gaps, nonzero transport
loss, inconsistent histograms, and unmatched syscall pairs. An abnormal run
without `host-final` remains loss-invalid, but a complete periodic syscall
snapshot is retained with `syscall_metrics_valid=true` and `final=false`.
Compare two compatible run directories with
`scripts/compare-lkl-kobs.py RUN_A RUN_B`.

`PS5_LKL_KERNEL_DEBUG=1` (diagnostic builds only, default off; rebuild the LKL
archive with it set) appends `config/lkl-kernel-debug.config`: `DEBUG_LIST`,
`DEBUG_VM` and `DEBUG_VM_PGFLAGS`. The first corrupt `list_head` or stale page
flag is then logged with the offending folio, instead of surfacing later as an
unrelated `list_del` fault such as the live-session
`folio_activate`/`lruvec_del_folio` NULL dereference. `BUG_ON_DATA_CORRUPTION`
stays off so a failed check is reported and skipped.

Guest `ptrace` (strace, gdb breakpoints/registers) is implemented by LKL patch
0295 (`arch/lkl/kernel/ext_user/ptrace.c`, `HAVE_ARCH_TRACEHOOK`). Linux keeps
all ptrace semantics: a tracee stopped at syscall entry/exit, signal delivery
or a `PTRACE_EVENT_*` sleeps in `TASK_TRACED` inside the ext_user call that is
running it (an ordinary blocking kernel sleep; its native runner stays parked),
and its registers are `thread.regs` plus `thread.fs_base/gs_base` and the
XSAVE image in `thread.xstate`, so every tracer edit reaches the runner
through the usual copy-out points. Supported: `PTRACE_TRACEME/ATTACH/SEIZE/
INTERRUPT/CONT/SYSCALL/KILL/DETACH`, `SETOPTIONS` (`TRACESYSGOOD`, fork/exec/
exit events), `GETSIGINFO`, `PEEK/POKE{TEXT,DATA,USR}`, `GETREGS/SETREGS/
GETFPREGS/SETFPREGS`, `GETREGSET/SETREGSET` (`NT_PRSTATUS`, `NT_PRFPREG`,
`NT_X86_XSTATE`), `GET_SYSCALL_INFO`, `ARCH_PRCTL`. Not supported:
`SINGLESTEP/SINGLEBLOCK/SYSEMU` (-EIO), debug registers (read as 0), segment
selectors other than cs/ss, and translation-cache invalidation after a
`POKETEXT` into an already-writable code page.

`PS5_LKL_OBSERVABILITY_TRACEFS=1` is qualification-only and adds
`lkl_observe_tracefs=on`; it enables the standard
`raw_syscalls:sys_enter/sys_exit` events without streaming them. In the guest,
mount tracefs, stop tracing, clear `trace`, start tracing around only the
uniquely named fixture, stop it, and save the `trace` file. Before extraction,
write the qualification record into the run directory:

```sh
scripts/qualify-lkl-syscall-tracefs.py TRACE --comm COMM --nr 110 \
  --expected 10000 --output RUN/lkl-syscall-tracefs-qualification.json
```

## Native LKL host semaphores

The supervisor installs `host/freebsd/lkl_host_sem.h` for all four LKL
`sem_*` host operations before copying the host-operation table. Its low
32-bit token word and high 32-bit waiter count share one atomic state;
waiters block with `UMTX_OP_WAIT_UINT` and posts wake one with `UMTX_OP_WAKE`.
An uncontended operation makes no syscall. The header documents the
registration/post ordering, ABA, release/acquire handoff and lifetime rules.
Existing service trace and profile-ledger wrappers still call the installed
operations. The old POSIX backend's private `LKL_SWITCH_PROFILE`
`sem_up_calls`/`sem_down_calls` counters no longer count these operations.

The offline stress fixture uses the production algorithm, with a Linux
futex shim or real FreeBSD umtx calls:

```sh
cc -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread \
  scripts/lkl-host-sem-host.c -o /tmp/lkl-host-sem-host
/tmp/lkl-host-sem-host
clang -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=thread \
  scripts/lkl-host-sem-host.c -o /tmp/lkl-host-sem-tsan
/tmp/lkl-host-sem-tsan 10 1000000
```

The default run includes 10 million ping-pong rounds, exact-count
producer/consumer workloads, 64-thread handoff chains, signal-interrupted
waits and immediate-free handoffs. Optional arguments scale non-ping-pong
workloads by a percentage and set the ping-pong round count. This is
algorithm-level offline evidence, not PS5 runtime qualification.

## Supervisor native thread safety

The supervisor has one native `kernel_driver` per guest task, one host thread
per LKL kthread, and fixed service threads. Patch 0362 atomically reserves a
Linux task slot before `copy_thread`; user clones return `EAGAIN` if their
reservation would exceed the configured cap. Kernel threads consume slots
but are never refused, so workqueue managers cannot exhaust a finite reserve.
There is no host pthread wrapper or host-side refusal. Linux reservations
are refunded at final task free, before the supervisor joins its native driver.
When the archive exports 0362's accounting snapshot, the existing periodic
`lkl_acct` row includes `task_cap.live`, `max`, `cap`, `user_refused`, and
`kthread_refused`. These are Linux task counts, not native thread counts.
The host only snapshots them at dump time; clone paths update memory only.

For lean Ubuntu console builds, `PS5_LKL_THREAD_CAP=150` appends
`lkl_thread_cap=150`; production cap builds use an explicit value of 360.
Linux reservations include user tasks, unreleased tasks and kthreads. With a
conservative 24 fixed natives and the historical 62 lingering drivers,
360+24+62=446, below a 450 planning ceiling and 64 below the PS5's approximate
510 limit. Additional kthread growth and native driver-join lag can consume
that margin: this budget is not a hard native bound. The low-cap stage
qualifies user-clone refusal before production use.

CAPT qualification compares `task_cap.cap=150` and an increase in
`user_refused` with the burst's actual `pthread_create` return `EAGAIN`.
Record `task_cap.max` rather than requiring it to stay below 150: kernel
threads are intentionally admitted above the user ceiling, and reservations
include in-flight and not-yet-freed tasks that `live` does not count.
`kthread_refused` stays zero by policy, not because a finite reserve sufficed.
It records the highest supervisor native-thread count only if an existing
safe observation exposes it; guest `/proc` and `task_cap` are not native
censuses. If no native count is visible, record that limitation rather than
claiming the native peak stayed below a threshold. No extra console polling
or cross-process native census is added for this comparison.

To measure driver-join lag, keep the burst's process alive for one periodic
accounting interval after joining its guest threads. Compare the existing
`lkl_acct_fe` `FK_START_DRIVER` and `RC_JOIN` counts and reclamation rows
before the burst, after guest-thread joins, and after group exit. In a run
without native creation failures, starts minus joins plus the root driver
estimates outstanding drivers; it is not a count of kthreads or fixed
natives. CAPT without the driver fix may retain drivers until group exit.
The combined cap-plus-driver run must show retirement joins advancing while
the group remains alive, and the outstanding-driver excess draining after
the burst. Preserve timing and any visible Linux/native divergence: the
446-thread budget is not established by a Linux max count alone, and exit
tail/retirement lag remains a qualification limitation.

Dead, reaped thread-group members now stop and join their idle drivers after
native retirement completes, rather than retaining native threads until
group exit. Their synchronization objects, worker and process allocation
remain until group exit because shared-native-PID notifications and barrier
readers can still reference them. This change is independently staged from
the cap for console qualification; source or portable host checks
do not establish PS5 runtime qualification.

## Lease-keyed kthread courtesy

For lean Ubuntu console builds, `PS5_LKL_COURTESY_LEASE=1` appends
`lkl_courtesy_lease=1` to the kernel command line. This requires an LKL archive
with patch 0366; unset preserves the kernel's default-off behavior, and an
explicit value of 0 disables it. No host setter or new host operation is added.
The enabled path waits for another outermost LKL lease acquisition rather than
the normal short courtesy sleep. Its 2 ms safety timeout is not a hard
wall-clock bound when IRQ delivery or scheduling awaits the lease. This is a
separately reviewed scheduling change (hazard C), not a proven PS5 performance
or killability result; qualify the existing courtesy phase 40 mean and hangs
on the held stage before drawing that conclusion.
