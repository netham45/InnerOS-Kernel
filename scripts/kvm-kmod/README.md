# Disposable FreeBSD kernel-test VMs

This harness runs only on `kvmhost`, via SSH from the workstation. It never
contacts the PS5. Each slot has two vCPUs, 4 GiB RAM, a private qcow2 overlay,
a private dump disk, serial/QMP sockets and logs. Slots 1–6 use
`/root/klkl/slotN` and loopback SSH port `2300 + N * 10`. Do not use another
agent's slot. Images under `/root/klkl/images` are shared and read-only.

## Workstation commands

Run from any directory; sync paths are relative to this repository:

```sh
python3 scripts/kvm-kmod.py up --slot 3 --tier 14
python3 scripts/kvm-kmod.py sync --slot 3 core/include kmod/lkl_loader
python3 scripts/kvm-kmod.py kmod-build --slot 3 kmod/lkl_loader
python3 scripts/kvm-kmod.py run --slot 3 --timeout 120 -- 'uname -a; kldstat'
python3 scripts/kvm-kmod.py savecore --slot 3
python3 scripts/kvm-kmod.py down --slot 3
python3 scripts/kvm-kmod.py reset --slot 3
python3 scripts/kvm-kmod.py up --slot 3 --tier 11
```

`run` executes a shell command as guest root. `kmod-build` executes `make`
as the unprivileged `builder`; guest source root is
`/home/builder/lkl-kernel`. `sync` uses rsync through `ssh kvmhost -W` and
an external workstation key. Discovery order is `KVM_KMOD_KEY`, the path
stored in `~/.config/kvm-kmod/key-path` (`XDG_CONFIG_HOME` is honored),
checkout ancestors' `vm/id_ed25519`, then the main
`~/lkl-kernel/vm/id_ed25519` or `~/lkl-freebsd/vm/id_ed25519`.
Archived run trees therefore need no key copy or manual override.
Explicitly configured missing paths fail instead of silently falling back.
Never commit the key. Guests contain `/usr/src/sys`
from their exact release, plus the base compiler and rsync. Python is not
required inside the guest.

For a direct ext4 root, pass `lklctl boot --root-disk 0 --root-fstype ext4
--disk-rw root.img --disk-rw swap.img --disk-swap` (plus the usual init and
RAM options). `--disk-swap` flags the preceding disk for initialization as
swap before PID 1; preallocate it and expect its existing contents to be
overwritten. No fstab entry is needed. After extending the root image file,
put `--disk-grow` immediately after `--disk-rw root.img` to grow the mounted
filesystem at BOOT.

`up` creates a fresh overlay, boots and waits for SSH. An already running
matching tier, CPU model and forward set is left running. A stopped overlay
must be explicitly `reset` before another `up`; `down` preserves it for
inspection. `reset` stops QEMU and discards only the slot's work overlay,
retaining logs and dumps. It does not boot again; use `up` to select the
next tier.

The slot's `2300 + N*10` management port forwards to FreeBSD sshd on TCP
2200. The external management port is unchanged; FreeBSD TCP 22 is free for
the Linux guest. Use prepared images recorded with `management_port: 2200`
in `/root/klkl/images/SHA256.json`.

Every operation emits JSON; `run` includes `command`, the actual SSH/guest
`exit_status` (null if the transport itself times out), `timed_out`, stdout,
stderr, `serial_log_tail`, `panic_detected`, `recovery`, and `dumps`.
Nonzero guest exits, panics and infrastructure failures give harness exit 1.
The JSON preserves the original guest status. Guest-side `timeout` also
terminates the command when the deadline expires.
Commands are decoded inside `/bin/sh`, so quoted newlines and other argv
bytes survive FreeBSD 11's root login shell (`csh`) unchanged.
Non-UTF-8 command output never discards the command's exit status. The display
text uses replacement characters, while `non_utf8_output.stdout_base64` and/or
`stderr_base64` preserve the corresponding complete byte stream losslessly.
This also applies to partial output captured when the transport times out.

Setup SSH/rsync operations retry only OpenSSH banner-exchange or connect
timeouts, for at most **three attempts total** per transport operation.
Staging inputs, sync transfers, post-sync ownership setup, kmod builds and
the setup commands explicitly marked `run --setup-transport` use this policy.
Every attempt records its number, start time, duration, status and output:
`transport_attempts` is included in staging steps and setup-run records;
workstation hops emit `kind: setup_transport` ledger records.
Exhausting the third attempt still fails the operation and its matrix row.
Authentication failures, refused/reset connections, data-transfer errors,
guest command failures and command deadlines are not retried.
Ordinary `run`, product probes, load/INIT/BOOT operations, gate assertions,
their timeouts, and boot-readiness polling are unchanged. Do not mark product
commands with `--setup-transport`.

Host-only transport failure injection (no real SSH or guest):
`python3 scripts/kvm-kmod/test_setup_transport.py -v`.


`down` and `reset` never wait indefinitely behind an abandoned `run`:
their lifecycle-lock wait is bounded to one second. Shutdown first requests
QMP `quit` (preferring the independent debug socket), waits five seconds,
then escalates through SIGTERM and SIGKILL with five-second waits. One
absolute ten-second QMP budget covers handshake and response, even when
events or partial lines keep arriving. Signals target only the recorded PID
with matching disk command line and process start time, never a replaced
pidfile's new process.

The `shutdown` object records phases and whether QEMU stopped. Escalation or
lock override returns nonzero even if termination succeeds. `reset` removes
the overlay only with its lifecycle lock held and no matching QEMU left;
otherwise it reports `overlay_reset:false` and retains it. The outer SSH
deadline is `STOP_BUDGET_SECONDS` (currently 41 seconds), derived from the
same shared phase budgets. Transport timeout returns one JSON record with
unknown `exit_status`, `timed_out:true`, `stop_budget_seconds` and lossless
partial output, rather than claiming the VM stopped.

Host-only failure injection (fake owned processes/QMP, no real guest):
`python3 scripts/kvm-kmod/test_shutdown.py -v` and
`python3 scripts/kvm-kmod/test_shutdown_transport.py -v`.

Extra runtime TCP ports are opt-in and bind only to `127.0.0.1` on kvmhost:

```sh
python3 scripts/kvm-kmod.py up --slot 1 --tier 14 --forward 2312:22 --forward 2313:5900
```

`--forward HOST_PORT:GUEST_PORT` is repeatable. Both ports must be numeric;
the six management SSH ports (2310–2360, step 10) are reserved. A running
slot must be reset before changing its forward set. Recommended runtime
ports are `2300 + N*10 + 2` for guest SSH (TCP 22) and `+3` for guest VNC
(TCP 5900, if the guest is running a VNC server).
The actual forward pairs are recorded in the `up` JSON and slot state.

CPU selection is per slot and defaults unchanged to `-cpu host`:

```sh
python3 scripts/kvm-kmod.py up --slot 6 --tier 14 --cpu-model EPYC-Rome
python3 scripts/kvm-kmod.py up --slot 3 --tier 14 --cpu-model host,pku=off
```

`--cpu-model MODEL[,PROPERTY=VALUE]` passes one QEMU argv element, without
shell interpolation. Use a nonempty token containing only ASCII letters,
digits, `_`, `.`, `=`, `,`, `+` and `-`, starting with a letter or digit.
The configured `cpu_model` is recorded in slot state and `up` JSON; changing
it on a running slot requires `reset` first. Legacy state derives its model
from the recorded `-cpu` command argument, or `host` if none was recorded.
CPU overrides describe a profiling/test environment; their results are not
inherited native qualification evidence.

Guest RAM is a per-run parameter, default 4096 MiB (unchanged):

```sh
python3 scripts/kvm-kmod.py up --slot 5 --tier 14 --mem-mib 8192     # graphics runs; a multiple of 256 in 1024..16384
```

Above the default, `up` first checks kvmhost: the smaller of `MemAvailable` and the container's memory-cgroup headroom (`memory.max` - (`memory.current` - inactive file cache); v2 with a v1 fallback, own cgroup and ancestors, tightest wins),
minus the RAM the other `klkl-slot*` VMs have promised but not yet touched (`-m` minus resident), minus a 2048 MiB headroom must cover the request, otherwise it refuses with a JSON `error` ("insufficient free memory for a N MiB VM: ...") and exit 1, before any
overlay or qemu exists. The default size never consults free memory. `mem_mib` is recorded in slot state and the `up` JSON; changing it on a running slot requires `reset`
(legacy state derives it from the recorded `-m`). Live check (slot 5): 8192 starts (guest `hw.physmem` 8.55 GB); 16384 was refused with 16219 MiB computed free.

Total VM RAM budget (every `up`, default size included; kvmhost is an LXC container with 28 GiB, visible only in `/proc/meminfo` MemTotal): the `-m` of all OTHER running qemu
processes (klkl slots and strays) plus this VM must be <= MemTotal - 4 GiB (24 GiB of guests on 28 GiB: qemu overhead, page cache and the host itself), and only ONE VM above 6 GiB
may run at a time (the "big VM" token; 6144 is allowed next to an 8192). Otherwise `up` is refused with a JSON `error` listing the committed VMs, before anything is created.

Host-only CPU/RAM request, argv, state and reuse tests (no SSH or VM):
`python3 scripts/kvm-kmod/test_cpu_model.py -v`.

The FreeBSD 11.4 clang10 `cpuid.h` subleaf macros have an RBX scratch-register
constraint bug: the scratch may overlap ECX and overwrite the requested subleaf
before `cpuid`. Native profile tests and subleaf fixture probes use explicit
EAX/ECX inputs and fixed EAX/EBX/ECX/EDX outputs instead. The corrected diagnostic
source is `artifacts/ps5-profile-zen2-cpu-state-fixed.c`; its 11.4 execution,
generated assembly and final slot reset are preserved in
`artifacts/ps5-profile-zen2-cpuid-fixed-freebsd11.json`.

Each newly booted slot has two independent QMP sockets. The harness owns
`/root/klkl/slotN/qmp.sock` while `run` observes reset events; external
register capture, NMI injection and dumps use
`/root/klkl/slotN/qmp-debug.sock` concurrently, without the slot-operation
lock. Connect on kvmhost, consume the greeting and issue `qmp_capabilities`
before commands. `up` JSON and `state.json` expose `qmp_sockets`.
An already-running old QEMU is not modified: its external socket is null.
Only its owner may reset/up it at a safe boundary to enable the second socket.

Every `run` records `boottime_before` and `boottime_after` plus the vmcore
inventory. A changed boot identity, new/changed `vmcore.*`, a QMP RESET
event, or a serial panic sets `panic_detected`; `panic_sources` identifies
the evidence. QMP events remain queued while SSH is disconnected. The last
observation is retained in slot state, so a reboot between runs is detected
too. UART matching starts at the command's offset, avoiding stale matches.

After reconnecting, the harness automatically runs savecore and retrieves
an unmodified tar archive under the slot's `dumps/`; paths, bytes and copy
status are in JSON. If automatic recovery takes 300 seconds, it requests
a QMP reset and waits again. `records.jsonl` retains operation records.
Outer callers must add `RUN_RECOVERY_BUDGET_SECONDS` from
`scripts/kvm-kmod/recovery_budget.py` to the guest command deadline; that
constant is derived from the same observation, reboot, reset and savecore
timeouts sent to the remote harness, not a separate guessed grace period.
Intentional host reboots also set `panic_detected` under this policy; the
debug-image preparer explicitly recognizes its planned reboot-only events
while still rejecting new dumps, serial panics, and forced-reset recovery.

Crash dumps are enabled on a dedicated 6 GiB virtio disk; savecore compresses
the saved minidump. Logs and archives remain on kvmhost (copy them with scp
when needed).

## Published blob versions are write-once

Every official release uses a new `CORE_VERSION`; mutable default and
`PRIVATE=` paths are not publication destinations:

```sh
make core-blobs CORE_VERSION=v11 CORE_JOBS=10
python3 tests/core_blob_closure_host.py build/core-v11/lkl-core.bin
python3 tests/core_blob_closure_host.py build/core-v11-test/lkl-core.bin
```

The kernel cache is `build/core-kernel-v11/`. Each successful versioned pack
records `published_version` in its sealed manifest and creates
`.published.json` beside the blob. The build wrapper, native make rules,
packer and private exporter refuse sealed destinations before replacing any
artifact. One release version has one writer; a changed snapshot needs a new
version. `CORE_VERSION` and `PRIVATE` cannot be combined. A failed partial
version must not overwrite a completed member of that release.

Reserve the remote snapshot with an **exclusive** `mkdir`, never `mkdir -p`
for the snapshot itself, before copying its versioned directories:

```sh
ssh kvmhost mkdir /root/klkl/slot2/published/snapshot-v11
ssh kvmhost mkdir /root/klkl/slot2/published/snapshot-v11/build
rsync -a build/core-v11 build/core-v11-test \
  kvmhost:/root/klkl/slot2/published/snapshot-v11/build/
```

If that snapshot already exists, stop: never rsync over a published version.
Keep the blob, ELF and whole bundle together, and tell consumers the exact
versioned paths and hashes. Existing historical releases may be protected in
place without changing their bytes with
`python3 core/build/publication.py --seal build/core --version v10`
(and the corresponding test directory).

## Private blob builds without a source hold

Private experiments build from a working-tree **copy**, never the live files:

```sh
# Production + test pair, one shared frozen kernel build.
make core-blobs PRIVATE=my-slot-name CORE_JOBS=10
# Or just a test image:
make core-blob PRIVATE=my-slot-name LKL_CORE_TEST=1 CORE_JOBS=10
python3 tests/core_blob_closure_host.py build/my-slot-name/lkl-core.bin
```

The builder rsyncs `core/`, `kernel/`, `tools/`, `include/`, `config/`,
`Makefile` and `sources.lock.json` into `build/<name>/src`, dereferencing
symlinks. It selects or builds `lkl.o` by that copy's exact kernel inputs,
never by another worktree's path/HEAD or a previously published kernel.
The upstream git checkout is still read-only and is not copied.

A single-image build exports `build/<name>/lkl-core.bin`, `lkl-core.elf`
and `bundle/`. A pair exports the same files under `build/<name>/core/`
and `build/<name>/core-test/`. Each bundle contains the full configuration,
toolchain identity and source provenance. `manifest.json`'s `source` records
the copy's `snapshot_sha256`, its exact `snapshot_scopes`, the pinned original
`git_head`, and `changes_from_head` (added/modified/deleted paths, old git
blob/mode and copied content SHA-256/mode). That list describes the copied
bytes, not a later state of the live worktree. The source digest excludes
generated build output and Python bytecode; changing the source copy during
compilation still fails provenance validation.

Use a distinct name per owner. The name is locked through snapshot/build/export
so two writers cannot mutate one copy. Reusing a name refreshes its source copy
and preserves its private core-object cache; it also replaces its previous
artifacts. Bank a blob and whole bundle by SHA before reusing a name for another
VM run. Use the exported blob and its sealed bundle together, not live headers.
`core` and `core-test` are reserved names. Private builds neither publish an
official snapshot nor require other agents to stop editing. Formal held builds
use `make core-blobs CORE_VERSION=vN` without `PRIVATE`.

Before deleting or replacing **any private blob cited by a VM receipt or
ledger**, archive its `lkl-core.bin`, matching `lkl-core.elf`, and sealed
`bundle/` to `kvmhost:/root/klkl/evidence-blobs/<full blob SHA-256>/`.
Verify the remote blob, ELF, and `bundle/manifest.json` hashes, then record
their full hashes and the archive path in the receipt or evidence commit.
This applies to exploratory and failed runs too; do not delete the private
build first. If an artifact is already lost, record that limitation and do
not present its receipt as reproducible release qualification.

`KCFLAGS` is forwarded unchanged through private snapshots and the container
wrapper to Kbuild. For example, `make core-blob PRIVATE=irq-audit
LKL_CORE_TEST=1 KCFLAGS=-DLKL_IRQ_AUDIT=1` enables the native diagnostic only
in that private build. The manifest's `lkl_kcflags` records the successful
kernel build's exact value; an ordinary production build records an empty
string. Changing it makes Kbuild reconsider its compiler commands.

Live held builds record `source.build_inputs_sha256` plus the exact
`build_inputs_files` map. Stability checks cover `core/`, `kernel/`, `kmod/`,
`tools/lklctl/`, `include/`, `config/`, `Makefile` and `core/build/core.mk`.
Generated ignored files, Python bytecode and uncompiled `.orig`/`.rej`
backups are excluded explicitly. HEAD and the scoped dirty diff remain
provenance, but moving HEAD or editing documentation, evidence, tests or
unrelated tools does not invalidate unchanged build inputs. Both members
of a release pair must have the same input digest. Older sealed releases
keep their original manifests; an approved detached pair attestation is
separate and never rewrites a published blob or bundle.

### Shared kernel cache

Normal, versioned and `PRIVATE=` builds share
`CORE_KERNEL_CACHE=$HOME/.cache/lkl-core/kernel-v1`, capped by
`CORE_KERNEL_CACHE_GB=12` (GiB). For example:

```sh
make core-blobs PRIVATE=my-experiment CORE_JOBS=10 CORE_KERNEL_CACHE_GB=8
python3 tests/core_kernel_cache_host.py
```

The content key covers the full copied overlay including `.delete`, immutable
upstream archive commit, baseline/config fragment, host-mode flag, `KCFLAGS`,
builder code, compiler/binutils/generator identities, container image ID and
explicit Kbuild environment overrides. Root paths, jobs and LKL_CORE_TEST are
not kernel inputs. Production/test therefore reuse the same kernel when
those inputs agree, including across private snapshots. The first artifact's
ordinary build banner/timestamp is retained; explicit KBUILD metadata
overrides change the key.

Each key has one process lock and canonical source/O= paths. Contenders wait,
then reuse a complete hash-checked entry; partial/corrupt entries rebuild.
Exported `lkl.o`, effective `.config` and flags are independent copies, so
LRU eviction cannot remove a blob build's inputs. Each new blob manifest
records `lkl_kernel_cache_key`; `.lkl-cache-inputs.json` beside the selected
kernel config records its exact key inputs. The build prints hit/miss and
lock-wait evidence separately from deterministic provenance.

Successful uses prune least-recently-used entries above the configured
allocated-space budget. Active builders are never evicted and may
temporarily exceed the cap; their completion runs pruning again. Published
blob/bundle paths are never cache entries or eviction candidates.

The per-key flock (`locks/<key>.lock`, held for a user's whole build and
export) is the only in-use signal. Eviction takes it non-blockingly, renames
the entry into `trash/` while holding it (a user can never see a half-deleted
entry) and deletes after releasing it. Outside tools (disk cleaners) MUST NOT
delete entries themselves or infer idleness from file mtimes (a hit only
touches the entry directory); run `python3 core/build/kernel_cache.py prune
--max-gb N` (`0` evicts every idle entry), which prints the evicted keys as
JSON.

## Image creation (infrastructure owner only)

Copy this directory's `fetch.py`, `prepare.py`, and `provision.sh` into
`/root/klkl`, and install the repository VM key pair as
`/root/klkl/id_ed25519{,.pub}` (private key mode 0600). Then on kvmhost:

```sh
python3 /root/klkl/fetch.py
python3 /root/klkl/prepare.py 14
python3 /root/klkl/prepare.py 11
```

Preparation owns slot1 and its temporary HTTP port 2311. Never prepare while
slot1 is in use. `fetch.py` verifies official VM archives against the HTTPS
`CHECKSUM.SHA256` and `src.txz` against the release `MANIFEST`, recording
both in `images/SHA256.json`. FreeBSD 11.4 uses the official
`archive.freebsd.org/old-releases` endpoint: the legacy
`ftp-archive.freebsd.org` HTTPS hostname presents a mismatching certificate.
No TLS verification is disabled. Official raw qcow2 files remain immutable;
prepared bases are overlays with sshd, key-only root/builder access,
release-matched kernel sources, compiler, crash-dump settings and rsync.
Rsync 3.1.3 is compiled from Samba's official source when absent. FreeBSD
14 also installs e2fsprogs for K1 scratch images; 11 attempts installation
but reports unavailable EOL packages without failing provisioning.
Initial passwordless root login uses VGA/QMP, enables serial, and reboots;
remaining provisioning fetches the script over the private HTTP endpoint
and runs it on the serial console (11 has no base-system `base64` utility).
Logs/status are `slot1/provision-{tier}.{log,json}`. After a provisioning
failure, `prepare.py TIER --resume` reuses the serial-enabled staging
image. Bases are published atomically only after a clean shutdown.

FreeBSD 11.0-RELEASE is a separate stock `GENERIC` tier named `11.0`,
matching the PS5 kernel's `__FreeBSD_version` 1100122 more closely than 11.4.
Its official image is
`https://archive.freebsd.org/old-releases/VM-IMAGES/11.0-RELEASE/amd64/Latest/FreeBSD-11.0-RELEASE-amd64.qcow2.xz`
(published and verified SHA-256
`ecfda452ef0b9387c6934a9e9d7d6a2014ae42464a47cd028f24b4b8377f3cd0`);
the release's `src.txz` SHA-256 is
`0725a7f1d3e8985f4b2e31a2ad714334463a5016b203073a8fc196649f3d5a27`,
verified against its published `MANIFEST`. On the explicitly assigned and
down/reset slot3, the same scripts select only this release and isolate
provisioning on its own management/HTTP ports:

```sh
python3 /root/klkl/fetch-11.0.py --tier 11.0
python3 /root/klkl/prepare-11.0.py 11.0 --slot 3
python3 scripts/kvm-kmod.py up --slot 3 --tier 11.0
```

The immutable official image backs a sealed provisioned image at
`/root/klkl/images/freebsd-11.0.qcow2`. Routine boots create only a
disposable overlay in `/root/klkl/slot3/disk.qcow2`. Provisioning reuses the
11.4 guest setup (key-only root/builder SSH, release-matched `/usr/src`,
compiler, rsync and crash dumps). The 11.0 archive image differs: `vtnet0`
comes up without DHCP, so its provision branch persists
`ifconfig_vtnet0=DHCP` and runs `dhclient` before the first HTTP fetch.
The EOL `pkg` bootstrap on the tested archive answered HTTP 404, so
e2fsprogs was not installed; the existing host-formatted scratch-image path
applies. The 11.0 `freebsd-version` accepts `-ku` rather than 11.4's
`-kru`; provisioning records `uname -a` and `kern.osreldate` separately.
The prepared base SHA-256 is
`3f2aa9b67c515139cd5b8601f9c8d17b45cb457a2246f441497584365ab85602`.
The provisioned `GENERIC` guest reported `FreeBSD 11.0-RELEASE-p1`
and `kern.osreldate: 1100122`; its full `uname -a` is retained in
`/root/klkl/slot3/provision-11.0-20261113T213338Z.log`.
The successful staging log and exit-0 receipt are
`slot3/provision-11.0-20261113T213338Z.{log,json}`; earlier failed attempts
retain separate logs/receipts, and the failed staging overlay was banked at
`images/failed-building-11.0-20261113T213158Z.qcow2`.
The image and source hashes are in `/root/klkl/images/SHA256.json`.

## Explicit destructive acceptance (VM only)

For each tier, use slot1 and record each JSON output:

```sh
python3 scripts/kvm-kmod.py up --slot 1 --tier 14
python3 scripts/kvm-kmod.py sync --slot 1 scripts/kvm-kmod/fixtures
python3 scripts/kvm-kmod.py kmod-build --slot 1 scripts/kvm-kmod/fixtures/hello
python3 scripts/kvm-kmod.py run --slot 1 -- 'kldload /home/builder/lkl-kernel/scripts/kvm-kmod/fixtures/hello/klkl_hello.ko && kldunload klkl_hello'
python3 scripts/kvm-kmod.py run --slot 1 -- 'su -m builder -c "make -C /home/builder/lkl-kernel/scripts/kvm-kmod/fixtures/panic LKL_CORE_TEST=1"'
python3 scripts/kvm-kmod.py run --slot 1 -- 'kldload /home/builder/lkl-kernel/scripts/kvm-kmod/fixtures/panic/klkl_panic.ko'
python3 scripts/kvm-kmod.py run --slot 1 -- 'uptime; dumpon -l'
python3 scripts/kvm-kmod.py reset --slot 1
```

Repeat with `--tier 11`. The deliberately panicking `run` must return a
nonzero transport status, `panic_detected: true`, a recovery result, and
`dumps.exit_status: 0` with an archive containing `vmcore` and `info`.
The subsequent uptime command must succeed. The panic fixture is disabled
unless explicitly built with `LKL_CORE_TEST=1`; production builds never
include it.

The automated runner probes malloc(9) heap execution with `M_EXEC` on 14
and plain malloc on 11 (which lacks `M_EXEC`), using a copied amd64 `ret`.
A successful load means that allocation executes; a page-fault panic means NX.
The probe also requires `LKL_CORE_TEST=1`, and any panic must recover and save
a dump:

```sh
python3 scripts/kvm-kmod/acceptance.py --tier 14 --output build/kvm-kmod-14.json
python3 scripts/kvm-kmod/acceptance.py --tier 11 --output build/kvm-kmod-11.json
```

Recorded native acceptance is in `results-11.json` and `results-14.json`.
On 11.4, plain malloc heap execution returned normally. Its deliberate
panic required the harness's QMP-reset fallback after dump writing; SSH,
savecore retrieval, and subsequent commands recovered successfully.
The 11.4 e2fsprogs attempt received HTTP 404 for the EOL package bootstrap.
On 14.4, the `M_EXEC` allocation did not execute: the indirect call faulted
with an instruction-fetch protection violation (trap 12). Both the deliberate
panic and heap fault automatically rebooted, saved dumps, and recovered SSH.
`serial-14.log` preserves the fault details omitted by the bounded JSON tail.

## Executable allocation size matrix

Small `malloc(..., M_EXEC)` allocations on 14 may use UMA rather than the
large executable mapping path; the small-allocation result must not be
generalized to a blob-sized allocation. `malloc_exec` is probed separately.
Reproduce the qualified K0 allocation extent (22,216,704-byte blob total
plus 16,383 alignment bytes) and small allocations in slot1:

```sh
python3 scripts/kvm-kmod/heap-matrix.py --tier 14 --blob-allocation 22233087 --output scripts/kvm-kmod/heap-matrix-14.json
python3 scripts/kvm-kmod/heap-matrix.py --tier 11 --blob-allocation 22233087 --output scripts/kvm-kmod/heap-matrix-11.json
```

The matrix records exact bytes and allocator API for every load; sizes are
16, 4096, 65536 and 22233087 bytes, plus `malloc_exec` at 16/4096 on 14.

Both recorded matrix runners exited 0:

| Tier/API | 16 B | 4096 B | 65536 B | 22233087 B |
| --- | --- | --- | --- | --- |
| 11.4 plain `malloc` | returns | returns | returns | returns |
| 14.4 `malloc` with `M_EXEC` | NX panic | NX panic | NX panic | returns |
| 14.4 `malloc_exec` | returns | returns | not probed | not probed |

Each 14.4 fault recovered and produced a dump. Code requesting executable
memory on 14 must use `malloc_exec`, not rely on plain malloc's `M_EXEC`
flag at small sizes.

## Authenticated K1/K2 inputs

After `up`, the slot owner stages the shared inputs (never stage into a
peer's live guest):

```sh
python3 scripts/kvm-kmod.py stage-inputs --slot 1 --timeout 600
```

This copies `/root/klkl/images/` inputs over the slot's loopback SSH forward
and verifies every SHA-256 in the guest. Shared provenance is recorded in
`/root/klkl/images/inputs.json`, including fixture source/binary hashes and
the compiler/linker versions. Staging does not boot or reset the guest.
It refreshes the scratch image, so never run it while a test is using it.

Guest paths, identical on 11.4 and 14.4:

| Path under `/home/builder/lkl-inputs/` | Use |
| --- | --- |
| `rootfs.base.ext4` | Authenticated Ubuntu root, root-owned mode 0444 |
| `scratch.ext4` | Private clean 64 MiB ext4 overlay, builder-owned mode 0600 |
| `cidata.img` | Verified 2 MiB NoCloud seed, root-owned mode 0444; copy privately before use |
| `hello-linux` | Static raw-syscall hello fixture, mode 0555 |
| `ext_user_mm-linux` | Static external-user memory fixture, mode 0555 |
| `systemd_service_proof-linux` | Static service proof fixture, mode 0555 |

The root image SHA-256 is
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.
Pass the root path and this hash to `core-k1.py --root-image/--root-sha256`.
Keep the root immutable: tests write only to a disposable copy or scratch.
The scratch template was formatted on the Linux host; no guest `mke2fs`
is required on the EOL 11.4 tier. The three fixtures were rebuilt with
`make build/boundary-fixtures/{hello,ext_user_mm,systemd_service_proof}-linux`;
`fixtures/hello.S` uses Linux `write` and `exit_group` directly.

K1 test-blob fault cases (BUG, NULL, GP) run independently after the normal
and live cases. A failed fault assertion is recorded, then the driver attempts
HALT/RESET (or reload/attach after unload) before the next variant; the summary
retains the first failure, exits nonzero and never qualifies the run.

On any K1 case failure, the driver records the live core/tasks/census
snapshots, `procstat -kka`, and the complete `lklctl logs` ring in the ledger
*before* attempting HALT/RESET recovery. For a test-blob ENOENT SPAWN-only
diagnosis, `core-k1.py --debug --only-case spawn-missing --cycles 1` omits
the normal cycles and other cases; it never qualifies a formal run.

`stage-inputs-results.json` records successful slot1 staging on both tiers,
with every source/guest SHA verified. `inputs-manifest.json` is a local
copy of the shared preparation provenance. No peer slot was modified.

The shared CIDATA SHA-256 is
`918ad69d4213c22e267bb44e43da7ca960ed9911ec312ff3456bb66209612f3b`.
It was freshly generated from seed-script commit `d968dd20` in an owner-run
14m VM (the same 14.4 userland),
using the repository SSH public key and the pinned `/usr/sbin/makefs`
SHA-256 `95aa1a30c62221f61492152e3e124630609a8bfe8ccb57039465be6f72ef00ca`.
The real syscall-sweep and lmbench archives were built from their fixture
builders first. Generator/key/archive/image provenance is retained in
`build/kvm-kmod/seed-d968dd20/{provenance.json,output/cidata.img.json}` and
the shared `/root/klkl/images/inputs.json`. The five files are byte-identical
to CoreSkeleton's derived seed `8be39db9…`; different FAT packing/metadata
explains the different image hashes. `artifacts/kvm-cidata-d968dd20.json`
records full equivalence. The network-config has no `optional: true` and
sets nameserver `1.1.1.1`, enabling the real wait-online gate.
A FreeBSD generator invocation from the frozen seed bank is:

```sh
python3.11 scripts/ubuntu-image-seed.py --output output/cidata.img --record output/cidata.img.json --public-key vm/id_ed25519.pub
```

## K2–K4 native qualification drivers

Run one driver at a time in your own slot. The default is slot1 and the real
test blob `build/core-test/lkl-core.bin`; `--blob`, `--tier`, `--slot`, and
`--output` select another exact build and evidence ledger:

```sh
python3 scripts/core-k2.py --tier 14 --slot 1 --output artifacts/core-k2-14.jsonl
python3 scripts/core-k3.py --tier 14 --slot 1 --output artifacts/core-k3-14.jsonl
python3 scripts/core-k4.py --tier 14 --slot 1 --output artifacts/core-k4-14.jsonl
```

The drivers compile static Linux fixtures and record source/binary SHA-256,
compiler/linker versions, and every build command. A private ext4 fixture
disk is created with host `mke2fs`; neither tier needs guest e2fsprogs.

Published blobs and their ABI bundles are banked by blob SHA before VM
operations. Header hashes from `manifest.json` and optional `addendum.json`
are verified in both the published input and the bank. An authenticated
addendum may supply missing supplemental headers to an existing bank;
original frozen headers are never replaced.

The authenticated root is opened read-only. BOOT must mount it as Linux `/`
and mount the fixture disk at the authenticated root's existing `/mnt`
directory before starting PID 1. `--init` defaults to
`/mnt/fixtures/kmod_init-linux`, a real Linux
PID-1 reaping service. It sets up volatile `/tmp`, `/run`, `/proc`, `/dev`
and Linux console descriptors, then reaps adopted children. The driver waits
for its real readiness marker; a bare K1 BOOT is not a valid K2 setup.
The BOOT arguments are `--mount-root --root-disk 0 --root-fstype ext4
--mount 1:ext4:/mnt`, with the read-only root disk first and the private
fixture disk second. Published bundles without this BOOT contract are
explicitly blocked before any VM operation. The default kernel command
line is `loglevel=7`; the core adds `console=ttyLKL0` when no console was
selected so kernel messages remain on its log ring and systemd recognizes
the corresponding serial device.

K2 checks SPAWN/WAIT, console/PIDs, Linux syscall-zero dispatch, placeholder
maps, endpoint parent/descriptors/BOOT credentials, ENOENT without process
creation, and the absence of runner/supervisor processes. K3 covers threads,
signals, xstate, and FreeBSD-origin TERM/KILL. K4 covers fork/exec provenance,
revocation, shared mappings, truncate SIGBUS, 200 reaps, and independent
SPAWNed processes sharing one filesystem.

The unchanged `systemd_service_proof` is a child **of** PID 1, not PID 1
itself. K2 boots `kmod_init --service /mnt/fixtures/systemd_service_proof-linux`;
that real Linux init forks/execs the service, reaps it, and records the actual
child PID, PPID and raw wait status. K2 requires exit 0, PPID 1, and the
fixture's exact 16-byte proof record. Other K2 programs use SPAWN/WAIT.

`scripts/core-vdso.py --blob build/core-vN-test/lkl-core.bin --tier 14 --slot N`
uses the same authenticated setup with a real static-libc child. Run from the
matching archived source tree, recording any new driver/fixture addendum.
It checks AT_SYSINFO_EHDR, Linux `[vdso]`/`[vvar]` mappings and raw-syscall
brackets for libc time/gettimeofday/clock_gettime/getcpu. A million-call libc
clock_gettime loop is bounded by two sleeping stdin reads. CORE counters
must increase by exactly the final sentinel read, proving zero entries from
the loop; that known sentinel is reported rather than hidden. Serialized
TSC samples give libc p50 and the separate empty-bracket floor. This is
runtime qualification, not a substitute for a green blob closure test.

User stdio is not the kernel log. The shared drivers drain the real
`LKL_CTL_CONSOLE` rings (`console read-out/read-err/write-in`) from BOOT
onward: PID 1 and plain SPAWN inherit `/dev/console` too. K2 records the
PID-1 service proof and plain-SPAWN memory-test exit before exercising
explicit `spawn --console`. K2 queues a 15-byte token and requires Linux
syscall 0 to read and verify it, plus an increased `vec_syscall_read0`
counter. WAIT uses `--nohang` while draining stdout/stderr so the 200-reap
fixture cannot block on a full ring.

Every operation and assertion records `exit_status` and `timed_out`.
Unsupported control operations or absent typed SNAPSHOT observability are
explicit blockers; a summary lists checks not executed. They never turn an
ENOSYS response into a passing qualification. Cleanup attempts HALT/unload
and removes the private fixture disk only when the module is unloaded.

`linux_signal_frame.S` is now a standalone raw Linux fixture: it installs
its own sigactions/alternate stack, self-sends SIGUSR1 with `tgkill`, faults
with `ud2`, and checks frame fields plus GPR/mask/FPU restoration through
real `rt_sigreturn`. The obsolete syscall-777 injection protocol is removed.
Its reference-Linux exit-0 evidence is
`artifacts/core-k3-signal-frame-reference.json`.

## K5 RFB and network-package gates

Build a private pair with `make core-blobs PRIVATE=k5 CORE_JOBS=10`.
Use only an assigned, otherwise idle slot. RFB uses the fixture PID 1 and a
management-SSH tunnel; prepare that VM without extra `up --forward` entries:

```sh
python3 scripts/kvm-kmod.py down --slot 6
python3 scripts/kvm-kmod.py reset --slot 6
python3 scripts/kvm-kmod.py up --slot 6 --tier 14
python3 scripts/core-k5.py rfb --slot 6 --tier 14 \
  --blob build/k5/core-test/lkl-core.bin --output artifacts/core-k5-rfb-14.jsonl
```

The presenter stays inside one harness `run` for its real exit/panic record.
That command holds the slot lock, so the concurrent listener-readiness check
uses read-only direct guest SSH, **not a second harness `run`**. Otherwise the
check waits behind the presenter until its input deadline expires, and the
RFB client sees EOF instead of the protocol greeting.

Network-package boots stock Ubuntu PID 1 on a private writable image. Change
the VM forward set before this gate; for slot N, use port `2300 + N*10 + 2`
to FreeBSD TCP 22, which is also the Linux guest's SSH port:

```sh
python3 scripts/kvm-kmod.py down --slot 6
python3 scripts/kvm-kmod.py reset --slot 6
python3 scripts/kvm-kmod.py up --slot 6 --tier 14 --forward 2362:22
python3 scripts/core-k5.py network-package --slot 6 --tier 14 \
  --blob build/k5/core/lkl-core.bin --output artifacts/core-k5-network-14.jsonl
```

With `--netdev`, FreeBSD-target builds expose the same DHCP/ARP virtual
router as PS5: the default lease is `10.0.2.15`, the gateway is `10.0.2.2`,
and the DHCP DNS servers are `1.1.1.1` and `8.8.8.8`. Stock installer guests
can bring their link online without a cloud-init network seed; TCP and UDP
still use the FreeBSD host-socket bridge.

`python3 scripts/core-port-bind.py --slot N --tier 14 --blob BLOB` verifies
guest bind/listen on free ports (including TCP 22), rejection of a native
conflict, and delivery of host traffic to the exact fixed and ephemeral
ports reported by the guest for TCP and UDP over IPv4 and IPv6.

Each `NETWORK_PACKAGE_STATUS` record starts on its own line, including after
partial command output; wget uses non-verbose output rather than a progress
bar. The evidence parser still requires a leading marker and every required
operation to succeed. `tests/pid1_acceptance_host.py` replays the captured
v16.1 r14 progress collision through the real emitter without network access.

K5 fixture rows (tty, socket and RFB) keep the sealed root read-only.
`kmod_init` opts into unlimited core dumps and sets
`/proc/sys/kernel/core_pattern` to `/mnt/crash/core.%e.%p.%t` on the
existing writable fixture disk. On a failed row, the driver banks Linux
segfault lines and streams that private ext4 fixture image from management SSH
before unloading the core or deleting the disk. Workstation `debugfs` extracts
any `/crash/core.*` into the row's `linux-crash-capture/`; `capture.json`
records copy/extraction statuses, byte counts and hashes. No writable root
copy is made for fixture rows.

K5 network-package and every K6 row instead use their private writable Ubuntu
root. After Ubuntu SSH is ready, `guest_crash.py configure` checks the exact
`/var/crash/core.%e.%p.%t` pattern and enables unlimited cores in the
network/package probe shell. Before teardown the probe copies any
`/var/crash/core.*` files byte-for-byte plus kernel segfault lines into
`crash-capture/network/`, with command statuses and hashes in `capture.json`;
K6 repeats the capture in `crash-capture/before-poweroff/` after all fixture
gates and before two-hop poweroff. A failed setup or capture fails the affected
probe. A guest that never reaches SSH yields a real readiness failure rather
than an invented capture.

K5 rows using the authenticated TEST blob (including network-package) boot
with `--lease-watchdog-ms 1500`; production rows retain their normal boot.
The K5 driver drains the ring after HALT, before unload, and records
`core_lease_trip` events in `lease-watchdog-trips` diagnostics (owner, held
time, lease-acquire PC and Linux comm); a trip fails the row. Earlier gate
and failed-HALT captures retain trips if they drained the ring first.
Exploratory K6 TEST-blob runs also arm this watchdog and retain trips in the
ring log and summary's `evidence.lease_trips`, failing the native evidence
gate. Formal K7 K6 rows remain production-blob rows and are unchanged.

The slot VMs' QEMU user-network backend is IPv4-only (`ipv6=off`). This
suppresses IPv6 router advertisements that otherwise make the FreeBSD VM
appear to have a usable global IPv6 route even though this backend cannot
reach IPv6 destinations. Unroutable global AF_INET6 connects then fail
promptly instead of delaying IPv4 fallback. This does not disable the VM's
IPv6 loopback stack, and no harness check requires an IPv6 default route.
An already-running VM keeps its old netdev; use `down` and `up` to apply
the change.

`KVM_KMOD_KEY` selects the staged VM/Ubuntu key when necessary. Preserve the
JSONL ledger and copy its presenter PNG/WAV/runtime artifacts or network
transcript/status files into a run-specific bank before another run in the
same slot. A listener or BOOTING/RUNNING state is not a gate pass: require the
full client/presenter or all DNS/HTTPS/package-manager assertions, plus cleanup.

## K6 external-user probes without a PID-1 boot

`k6_probes.py` exposes `run_probes` for the K6 driver's concurrent native
`run-pid1` process. The probes use workstation SSH with `-J kvmhost` to the
slot's loopback hostfwd (`2300 + N*10 + 2` to FreeBSD TCP 22), where the
core's TCP socket for Ubuntu sshd listens. The staged seed's Ubuntu key is
selected by the same archive-safe discovery as the VM harness.

The helper runs the existing network/package probe, the static
`fixtures/ps5-syscall-bench/getppid_pct.c` benchmark, then independently
gates four static Linux fixtures before the existing two-hop probe requests
orderly poweroff. The fixtures are rebuilt from committed source on the
workstation, SHA-checked after SSH upload, and preserve their exact command,
output, status and cleanup in each probe record.
`wake_stress 60 2 0xff 1000` fails on any reply later than 1000 ms or lost
wakeup; `lease_fairness 16 30 500` fails when any thread waits more than
500 ms for its next turn. Both require exit zero and the exact final `: ok`
marker. `lease_wait_latency 10 4 100000` fails if the measured maximum
syscall-entry wait exceeds 100000 microseconds (100 ms); its one-line JSON
must also report active probes and hog reads, matching arguments and a zero
exit. `threads_many 3500 1 0` must finish with exit 1 and a single JSON
record reporting `first_errno=EAGAIN`, round 1, 3500 requested threads and
fewer created than requested. No minimum created count is imposed because
guest memory changes the limit. After the fixture, direct management SSH
(bypassing the active harness lock) runs that archive's `lklctl state`; the
gate requires a successful typed reply with `state=2` (RUNNING) and
`dead_reason=0`. The last probe checks `multi-user.target`, `ssh.service`,
interactive job control/resize and the original service/exec timings. The
native driver must still judge HALT, RESET, unload and zero `M_LKL`;
probe success alone is not K6. Use distinct evidence directories for
consecutive runs.

The driver signals its owner-token-authenticated stop file through independent
management SSH, never through the harness lock held by the active run. It
explicitly passes the quoted stop script to `/bin/sh -c`: FreeBSD 11.4 root
uses csh, which cannot interpret the script's POSIX `$(...)` substitution.
Successful probes do not qualify a run if that stop command fails.

Build and dry-run only, without booting a VM:

```sh
python3 -c 'import sys; sys.path.insert(0,"scripts/kvm-kmod"); from k6_benchmark import build_benchmark; r=build_benchmark("build/core-k6-tools"); sys.exit(0 if r["passed"] else 1)'
python3 scripts/kvm-kmod/test_k6_probes.py \
  --provenance build/core-k6-tools/getppid-linux.provenance.json \
  --output artifacts/kvm-k6-probe-simulation.json
```

The getppid build always replaces its binary and records compiler
command/version, source SHA-256 and binary SHA-256. Deployment verifies the
guest digest; the wake/fairness/latency/thread-limit builds and deployments
have the same digest checks. The host simulation executes the static getppid
benchmark on reference Linux, simulates four fixture results, native core
state and network/SSH services, verifies a simulated failed package probe
banks the binary core file before poweroff, and proves wrong resource errno,
an unexpectedly complete thread run, a DEAD core or a nonzero dead reason
fail K6 even if other probes pass.
`python3 scripts/kvm-kmod/test_guest_crash.py` exercises exact
pattern setup, binary core copying, dmesg extraction and invalid path
rejection without a guest. Neither host test is native K6 qualification.

## Physical fragmentation before a RAM-allocation measurement

On an assigned 11.4 slot, the opt-in test fixture wires pages, sorts their
physical addresses, frees every fourth page, and pins one available page
in each otherwise-uncovered 16 KiB physical block. The default request is
3584 MiB in a 4 GiB VM, normally leaving about 1 GiB free; kernel reserve
policy bounds allocations. It never changes LKL's `M_LKL` accounting.

```sh
python3 scripts/kvm-kmod.py fragment-memory prepare --slot 1 \
  --output artifacts/fragment-prepare.json
python3 scripts/kvm-kmod.py fragment-memory status --slot 1 \
  --output artifacts/fragment-status.json
python3 scripts/kvm-kmod.py fragment-memory release --slot 1 \
  --output artifacts/fragment-release.json
```

The wrapper retains setup-transport attempt records from `sync` alongside
the single terminal harness status. Malformed or duplicate terminal records
fail closed; a setup record alone is never a successful preparation.
Host-only parser regression: `python3 scripts/kvm-kmod/test_fragment_memory.py`.

`prepare` syncs and builds the guarded fixture with `LKL_CORE_TEST=1`,
loads it, and performs one explicit post-load coverage pass. `--mib`,
`--free-every` and `--coverage 0|1` select the geometry. Raw
`vm.phys_free`, free-page count, every pool/domain/list, and run counts at
orders 0, 1, 2 and 3+ are retained. A preparation passes only when all
orders 2+ are zero; unknown/truncated reports fail. Pins remain even on a
failed gate until explicit `release` or slot reset.

The live OS can later free new high-order runs: `status` is read-only and
may correctly fail its gate without any old pin changing. The guest
`fragment-compare.sh` therefore makes one explicit coverage pass after
each INIT, records every newly added physical pin, and gates the fresh
buddy report immediately before timing BOOT. No sweeps run during BOOT.
It runs before/after `fragment-boot.sh` children in one persistent guest
session, with separately supplied matching ctl/module/blob paths and the
same BOOT flags. LKL is halted/reset/unloaded between children; the
fragmenter and every old pin remain. New pins are permitted and logged.
Each measurement retains `/usr/bin/time -p` BOOT wall time, actual step
statuses, snapshots (including available `ram_alloc_*` fields), logs and
before/after memory reports. A failed old BOOT does not prevent attempting
the new one; nonzero child statuses remain failures, not synthesized PASS.

The wired fixture is a negative/safety experiment, not a movable-reclaim
benchmark: it can make RAM allocation impossible for both builds. For slow
but successful reclaim use `fixtures/memory_movable` and `movable-boot.sh`.
The user fixture fully touches anonymous memory, applies `MADV_FREE` to each
stride's discarded pages, and retains touched unwired pages. Discarded pages
remain mapped and reclaimable; physical placement and continued residency
are not guaranteed. Start a fresh fixture per sample; the runner retains it
through BOOT and HALT/RESET/HALT/unload, then terminates and reaps it. It
records raw buddy tables and mincore observations without a zero-order2 gate.
The banked 3584MiB/stride4/keep1 experiment reproduced successful slow BOOTs,
but three alternating samples per build showed no v12c speedup. Bare K1
BOOTs currently expose zero RAM counters because the producer requires
`proc_up`; no extra BOOT flag fixes that visibility limitation.

## K7 committed core-backend matrix

`NOT_IMPLEMENTED` is an acceptance failure, never a passing or excluded gate.
Historical raw ledgers are immutable; new reports do not rewrite their original
statuses or evidence.

The native-only nightly entry point is the **release smoke**: one qualifying run (`--runs`, default 1) with an unchanged source/input fingerprint.
Hosted make-probe targets and `--backend legacy` are retired. Its default is a non-executing plan, not a qualification receipt:

```sh
python3 scripts/run-nightly-matrix.py --backend core \
  --driver-sha "$DRIVER_COMMIT" --pair-name "$PAIR_NAME" \
  --blob-pair "$PRODUCTION_EXPORT" --slots "$ASSIGNED_SLOTS" \
  --dry-run --output artifacts/core-matrix-plan.json
```

The smoke is four rows (`smoke-14`, `smoke-11`, `smoke-11.0`, `smoke-14m`), PRODUCTION blob only, one VM and one setup per tier (`scripts/core-smoke.py`, which
reuses the K2/K3/K4/K5/K0-pagecache gate functions unchanged on one shared `Qualification`). Per VM: K0 (five malformed-image loads, three load/`k0`/unload cycles),
boot 1 (fixture PID 1 + systemd service proof: K2, K3 process-timer/threads/signal-frame/signal-lifecycle, K4 provenance + reaping, K5 tty-pty + socket lifecycle),
HALT + scratch e2fsck + RESET, boot 2 (stock Ubuntu PID 1, K1 VFS proof, K5 network probe: getent/resolvectl/UDP DNS/dig/wget/curl, no apt), final HALT + unload, and
two K0-pagecache BOOT cycles. `14m` (the only MEMGUARD, INVARIANTS kernel) runs K0, K2, the lifecycle and the Ubuntu boot with its network device (no network probe, K3/K4/K5 or page-cache fill). `core-smoke.py` always brings its VM down and resets the slot on exit (qualified, failed step, exception, Ctrl-C, SIGTERM/SIGHUP; `tests/core_smoke_host.py`), so it never leaves a qemu behind. Slots: two give two waves
(~2x one VM); four slots run all tiers at once. On demand, not in the smoke: `--full` (the per-gate K0-K5 rows on both blobs: ~80 min wall on two slots),
`--full --include-k6 --k6-runs-11 30` (K6, for commits touching futex/scheduler/vcpu/lease code), the K4 `mm_revoke`/`mm_dirty` gates (`core-k4.py`, for mm/fault/projection
commits), K5 rfb, and the apt part of the network probe (`LKL_NETWORK_PACKAGE_APT=1`, the default of `core-k5.py network-package`). `--full` keeps the two-consecutive
contract only if `--runs 2` is passed.

`--blob-pair build/core-v11` selects that production export and its
`build/core-v11-test` sibling, each with `lkl-core.bin` and its own matching
complete sealed SDK in `bundle/`. Native drivers stage that entire SDK, not
selected headers or sources from another tree. Inputs are banked and hash-checked before
scheduling. Drivers are fetched with `git show COMMIT:path`; their full
committed tree is extracted once into a read-only cache keyed by commit SHA,
never copied from the working tree. Components use readonly hardlinked
views plus private build/artifact directories, not full source copies.
Views and the cache are removed after use; generated evidence is banked
outside them. Source data space is O(1) per matrix. The commit must include
the verified panic-recovery harness and recovery-budget module; there is
no working-tree fallback.

When adjacent `$EXPORT.build-inputs.json` proofs exist, both variants must
have them, their scoped digests/formats must match, and each must bind its
exact blob and bundle-manifest SHA. Full proofs are banked read-only; legacy
whole-tree dirty digests may differ in this case. Without detached proofs,
both nonempty whole-tree source identities must still match.

Replace `--dry-run` with `--execute` only after the coordinator assigns
the comma-separated slot pool. Slots must be 1–6; the matrix never infers
that another owner's guest is disposable. One worker serializes each slot,
with a fresh reset and final reset per component. K5 and K6 own their
up/staging and forwarding configuration; the outer runner must not pre-boot
them with incompatible forwards. Each source view and probe image is removed
after its verdict; only evidence is retained.

For an assigned slot still awaiting its owner's handoff, pass
`--defer-slots 1` (a subset of `--slots`). Other slots start immediately.
After **all** deferred owners return their reset slots, send SIGUSR1 to
`matrix_pid` in the matrix JSON to admit them. No guest action is issued on
deferred slots before that explicit signal; the matrix does not infer
availability from a stopped guest.

The core planner's default selection is a partial scope: K0–K4 (K1 test and
production) and all four K5 gates on 14/11, plus memory-safety gates on `14m`.
`--include-production` runs every K0–K5 gate against both sealed blobs;
K2–K5 derive their native build's `LKL_CORE_TEST` bit from the verified
blob header. No K2–K5 check currently calls test-only kernel operations.
Linux fixture markers named `selftest` are ordinary userspace tests, not
test-blob-only exclusions.

The smoke over all four tiers is `k7_complete_scope`; so is `--full` with `--include-production` (K6 optional: `--include-k6 --k6-runs-11 30` adds it).
With K6 this plans 72 rows: 40 K0–K5/memguard rows and 32 independent K6 rows
(30 on 11.4, two on 14.4). K0/K1 alone run on `14m`, including production
K1 with MEMGUARD. A partial selection is never `k7_complete_scope`.
A dry run records one nested matrix with all rows planned and no success.

### K0-pagecache (cache-filled BOOT)

`K0-pagecache` is a K0-class row (phase 0) on the production blob, one per tier (`14`, `11`, `11.0`; never `14m`), driven by
`scripts/kvm-kmod/pagecache_boot.py`. It builds the production loader and controller from the frozen bundle, writes a file of 80% of
physical memory, and per cycle re-reads it so the guest's RAM is mostly clean page cache (guest-side precondition: at least 1 GiB inactive
and fewer free pages than the BOOT needs), then `kldload`, `init`, `boot --ram-mib 2048`, which MUST exit 0 with state 2 and a
`shmem_init ok` log line, then halt and unload. Eight consecutive passes per tier, no retry. It is the regression gate for the v16.3 BOOT
ENOMEM (the native page allocator outrunning the page daemon; `kmod/lkl_loader/lkl_pagealloc.h`, `docs/KERNEL_LKL_KPI.md`). The pre-fix
loader failed 5 of 6 such cycles on 14.4. Standalone run on a slot with a reset VM:

```sh
python3 scripts/kvm-kmod/pagecache_boot.py --slot N --tier 14 --blob build/matrix-pair/core/lkl-core.bin --output artifacts/k0pc.jsonl
```

Smoke selection through the controller (`core_matrix.py` is its own entry point; `--rows` is refused by `run-nightly-matrix.py`, and a
subset record is never `k7_complete_scope`). Three K0-pagecache rows plus one K0 control, on slots 1 and 4; `--dry-run` plans and freezes the
sources without a VM:

```sh
python3 scripts/kvm-kmod/core_matrix.py --driver-sha "$COMMIT" --pair-name "$PAIR_NAME" --blob-pair "$PRODUCTION_EXPORT" --slots 1,4 \
  --components k0,k0-pagecache --tiers 14,11,11.0 \
  --rows k0-pagecache-14,k0-pagecache-11,k0-pagecache-11.0,k0-11 --output "$OUT/matrix.json" --dry-run   # then --execute
```

Host tests: `python3 -m pytest scripts/kvm-kmod/test_pagecache_boot.py`. The rows add 3 to the 72-row shape counted below (and to the
120-row plan with 11.0).

Each K6 row runs `--runs 1 --run-budget 900 --stall-timeout 120
--init-timeout 300`. These exact flags are recorded in the controller JSON.
The 900-second total includes recovery, failure capture and reset; no
recovery allowance is added outside it. The controller reserves three bounded
shutdown allowances within that cap for failure capture, reset and source cleanup.
Flat/near-flat syscall progress for 120 seconds captures diagnostics and aborts
failed. A timeout or DEAD is a failed row, never a retry. Every requested
summary must qualify, and any `dead_detected` signal fails the row and its tier
group. Observed v13b run spans were 141–202 seconds, not 36 minutes; measured
epochs and the unexecuted estimate are in
`artifacts/core-k6-observed-timing-v13-v14.json`.

Independent matrix rows do not relax the native acceptance entry point:
`run-ubuntu-pid1-acceptance.py` still requires two consecutive successful
authenticated-image runs with every external probe and cleanup assertion.

Retained session tracing requires known-schema metadata and an explicit
integer `trace_end.dropped` of zero in every batch, as well as zero lost
tickets and complete cursor coverage. Missing v15 accounting is rejected;
BUSY-slot drops receive no sequence ticket, so gap-free alone is not proof.

Stock-PID-1 K5/K6 gates require the corresponding blob variant's K2/K3/K4
to qualify; unrelated gates continue. Direct core-planner callers may select
`--components k0` on all three tiers; the nightly entry point rejects a
partial selection. The index retains real exit statuses (null when not
started), aggregate timeout, panic and DEAD flags, diagnostics, setup/cleanup
outcomes and ledgers, with results grouped by exact blob SHA256.

To start K0–K5 while a K6-only driver fix is being committed, supply
`--k6-driver-sha-file PATH`. K6 waits for SIGUSR2 unless its receipt already
has `driver_ready: true`. The receipt binds `base_source_commit`,
`driver_commit`, `driver_sha256`, `run_cap_seconds: 900`,
`stall_abort_seconds: 120`, and `init_timeout_seconds: 300`.
The controller fetches the committed driver,
checks its hash, banks it read-only, and replaces only the private K6
driver hardlink. Native sources, ABI bundle and shared cache remain at the
base commit; each row records both commits. No recovery time is added
outside the K6 cap.

K6 dispatches one row per explicitly assigned slot, with at most six in
flight. Thirty 11.4 rows use five waves on six slots (plus the 14.4 rows);
observed-time estimates are distinct from the 15-minute per-row failure cap.
`--k6-extra-slots-file PATH` accepts `{"slots": [5, 6]}` only after those
owners explicitly hand back reset slots; SIGUSR2 rereads the grant. Never
infer a handoff from an idle VM. Each row has its own summary, and the
tier gates require all requested 11.4 runs and both 14.4 rows to qualify.

`--resume-record PATH` reuses terminal baseline evidence after an
interrupted controller. Source commit, baseline driver hashes, per-row
blob variant and sealed blob hashes must match; active source views are
excluded. Original pass,
failure and blocked verdicts and ledgers are retained with provenance.
Successful gates are not rerun, and failed gates are not retried.

Before resetting any failed guest row, the controller banks bounded
`lklctl logs`, console-ring drain, core/tasks/census snapshots and
`procstat -kka` in that row's `driver-artifacts/failure-capture/`.
`capture.json` records the actual transport status; each diagnostic prints
its own exit status. Capture failure is retained and cannot prevent reset.

Host-only simulated orchestration, with no SSH/VM/driver execution:

```sh
python3 scripts/kvm-kmod/test_core_matrix.py \
  --output artifacts/kvm-core-matrix-simulation.json
python3 scripts/kvm-kmod/test_core_matrix.py --provenance-only
python3 scripts/kvm-kmod/test_core_matrix_k6.py -v
python3 scripts/kvm-kmod/test_k6_parallel.py
python3 scripts/kvm-kmod/test_matrix_resume.py
python3 scripts/kvm-kmod/test_core_stage_mode.py
```

Simulation results are explicitly tagged and never qualify a native matrix.

## WITNESS/INVARIANTS debug kernels

The `14d`, `11d` and `14m` tier names select independently sealed debug
images. Prepare one at a time in an explicitly assigned, otherwise idle
slot (`--slot` defaults to 1):

```sh
python3 scripts/kvm-kmod/prepare-debug.py --tier 14d --jobs 2 --timeout 14400 --output artifacts/debug-14d.json
python3 scripts/kvm-kmod/prepare-debug.py --tier 11d --jobs 2 --timeout 14400 --output artifacts/debug-11d.json
python3 scripts/kvm-kmod/prepare-debug.py --tier 14m --slot 1 --jobs 2 --timeout 14400 --output artifacts/debug-14m.json
python3 scripts/kvm-kmod.py up --slot 1 --tier 14d
```

Preparation verifies each release's source archive, installs full `/usr/src`,
builds `KLKLDEBUG` from GENERIC with WITNESS, INVARIANTS, INVARIANT_SUPPORT
and DEADLKRES, installs it, then reboots and verifies the running configuration.
The discovered kernel object directory is recorded as `KERNBUILDDIR` in
`/etc/make.conf`, so later kmods use the debug kernel's generated options.
Tier `14m` builds `KLKLMEMGUARD` by including that same `KLKLDEBUG` config
and adding `DEBUG_MEMGUARD`. It persists `vm.memguard.desc="lkl"` in
`/boot/loader.conf` and verifies the descriptor after reboot; its generated
object directory is `/usr/obj/usr/src/amd64.amd64/sys/KLKLMEMGUARD`.
Only after clean guest poweroff is the overlay sealed read-only and its
source/kernel/image hashes added to `/root/klkl/images/SHA256.json`.

Failed preparations retain their owned overlay and build records; resume
with the same command plus `--resume`, rather than discarding the build.
A completed, hash-matching kernel build is reused on resume.

The tier manifest records exact native WITNESS lock-name/file:line pairs
and the source serial-log digest. On 14d/14m the baseline is `callout`
(`kern_timeout.c:388`) → `sched lock 0` (`kern_timeout.c:390`) and
`vtnet0-rx0` (`if_vtnet.c:2240`) → `in6_multi_sx` (`in6_mcast.c:1217`).
11d's native clean-shutdown baseline is `ufs` (`vfs_mount.c:1329`) →
`devfs` (`vfs_subr.c:2618`). Full source paths are in the manifest.

Baseline exemptions apply only to a fresh `up` before caller code and to
controlled image preparation, which never loads LKL. Every ordinary `run`
is strict: even an exact baseline report after `kldload` fails, as does any
unrecognized WITNESS report or INVARIANTS assertion. Observed native boot
reports remain visible as `witness_observed`, `witness_reports` and
`witness_baseline_matches`; they are never dropped. Unexpected reports set
`witness_detected`; assertions set `assertion_detected`. Failures preserve
the actual guest status. Full serial logs, including baseline observations,
are banked under the slot's `findings/` as `serial_evidence`.

## Interactive Ubuntu guest (`scripts/core-interactive.py`)

Brings an Ubuntu guest up on the in-kernel core exactly like a K6 run (same authenticated image, same seed, `/sbin/init` systemd, `--netdev`) and leaves it
running for a human: no probes, no halt, no teardown. Use a slot nobody else holds, from a `git archive <commit>` checkout of the sealed release with the
sealed production blob and its `bundle/` copied under `build/` (the harness syncs repo-relative paths):

```sh
KVM_KMOD_KEY=vm/id_ed25519 python3 scripts/core-interactive.py up --slot 3 --tier 14 --blob build/core-vX/lkl-core.bin   # prints the ssh command
ssh -J kvmhost -p 2332 -i vm/id_ed25519 -o IdentitiesOnly=yes ubuntu@127.0.0.1                                           # key-only, passwordless sudo
python3 scripts/core-interactive.py down --slot 3 --poweroff-guest --reset-slot                                            # clean shutdown
```

The guest sshd is forwarded to `127.0.0.1:<ssh-port>` on kvmhost (default `2300+10*slot+2`; loopback only, hence `-J kvmhost`).
Interactive and K6 guests default to 6 GiB RAM (`--memory-mib`, 64..7680 MiB), 8 GiB native LKL swap, and an 8 GiB FreeBSD slot VM.
The swap disk is a sparse raw file beside the disposable root image in the slot overlay, attached after the NoCloud seed and activated by `--disk-swap` before PID 1.
No cloud-init swap setup or swappiness override is needed. `down --reset-slot` discards the overlay, including both disks. Host test: `tests/core_interactive_host.py`.

`--disk-size 12G` (`up`; > 4G, <= 16G) extends the private image copy (sparse) before BOOT, so the guest root disk starts larger, and `up` grows the mounted ext4 online
(`resize2fs`) once the guest sshd answers (waits at most 300 s).  Every `up` gets its own run id (`interactive-ubuntu-<timestamp>`: banked blob copy, work image, ring log;
nothing is overwritten), no `run` script backgrounds a process (FreeBSD `timeout(1)` waits for every descendant: the log follower is started from its own management ssh session),
and `down` stops that follower before `kldunload` (it holds the control device open; an unload with the follower alive is EBUSY).  A running guest's disk cannot be grown live:
the virtio-blk capacity is fixed when BOOT registers the device.

**Sealed prepared roots (`scripts/core-prepared.py`).** `seal` captures a powered-off interactive guest's root (Wine/Steam packages installed once) as a sparse image in the slot VM and streams a gzip to `kvmhost:/root/klkl/images/<name>.ext4.gz` with its raw sha256 in `<name>.sha256` (recorded in `artifacts/prepared-roots.json`); `stage --slot N` restores it into a slot VM and REFUSES (and deletes) an image whose sha256 differs from the record; `rerun --slot N` restarts the LKL guest from a fresh copy of it in the same slot VM in about 50 s (blob and kernel module stay loaded), so an N-run loop does not reinstall packages. Host test: `tests/core_prepared_host.py`.
The slot VM disk (22 GB: 4 GB base + one 11 GB work image) has room for exactly ONE full image: `seal` therefore makes no intermediate copy (it hashes and gzips the powered-off 16 GiB work image directly; it refuses any work image that is not 16 GiB), and `rerun --from-host` streams the sealed gzip straight into the new work image, truncates it to 16 GiB and verifies its sha256 before booting (mismatch: refuse and delete).  Every pipeline step reports the status of BOTH stages (remote `gunzip | dd` through a status file, local pipelines under `bash -o pipefail`): an earlier `dd ... | tail -1` hid an ENOSPC and a damaged root was sealed.
