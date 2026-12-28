# PS5 tree

The PS5 **core backend** is not part of the current in-kernel LKL state: nothing here has been run on the console since the K7 cutover, and no
PS5 core capability is claimed. The independent interface-test module below is a probe of surveyed native kernel interfaces, not an LKL core
or a replacement for the user's Phase 3 loader. The supervisor-era PS5 runtime (supervisor, runners, translator, 16 KiB granule-group
projection) and its console build scripts were retired.

## What stays, and stays fail closed

* `ps5/console.py` (with `ps5/loader_run.py` and the `loader_*.py` modules): the only way to upload or launch anything on the console. A launch needs
  the confirmed idle process baseline (`ps5/live/baseline-loader.json`: counts plus the resident payload set) and no stray payload process (`console.py ps`).
  Never call `ps5ctl` upload/run/launch directly. `AGENTS.md` "PS5 console runs" applies.
* `ps5/KNOWN_FACTS.md` (read it before proposing designs), `ps5/RUNS.tsv`, `ps5/live/` (`baseline-loader.json`, the freeze ledger and evidence records),
  `ps5/storage/sha256.*` (used by `tools/lklctl`), `ps5/probes` (`ps5log` and the hello-log payload), the SDK pin `ps5/sdk.lock.json`, `ps5/env` (the
  rootless Podman cross-build image; `ps5/env/run COMMAND...`) and `ps5/cross` + `ps5/compat` (the payload cross toolchain).
* Retired 2026-11-19 (clean cutover, the legacy supervisor-runtime harness): `console_gate.py` and `console-safe.json` (runtime-tree allowlist),
  `run-probe.py`, `run-ubuntu.py`, `provision-*`, `ps5/launcher`, `ps5/native`, `ps5/stages`, `ps5/from-ps5_wayland`, the `ps5/live` scripts and `baseline.json`,
  the standalone probes and guest scripts of `ps5/probes`, and the receivers/builders of `ps5/storage`. Their history is in git and `ps5/history/`.

GitHub builds restore public LKL and loader shallow checkouts from the
`deps-cache` pre-release, using `.github/git-sources.lock` to verify their
SHA-256 and checking out the exact pinned commit. Only unmirrored pins use
the normal Git checkout (with the existing token for private loader sources).
The SDK and BusyBox fixture are also verified from the same mirror before
use. Publish new versioned assets and update `SHA256SUMS` when rotating a pin;
never upload private sources or remove assets used by older builds.

CI shares the pinned Core build image and completed LKL intermediate in
`ghcr.io/netham45/inneros-kernel-ci-cache`; the image and internal LKL input
identity are part of the cache keys. The native cache still checks its output
hashes, and CI links, validates and seals a new Core blob on every run.
Compiler seed snapshots never skip the build or host tests. The `INNEROS_CACHE`
lines identify the store, key, compressed bytes and timing.

`ps5/env/run make -C ps5/probes host-bfs-probe` builds an opt-in native `pwritev` diagnostic for the storage audit. The coordinator must use the approved, idle-console payload route; no core or guest image is needed. Attach the `ps5log` collector to TCP **9642** before the probe begins: it seeds two anonymous-by-unlink 32 MiB scratch files under `/data/inneros`, times equal-duration 4/64 KiB random positioned writes on one vs two vnodes with buffered vs explicitly requested direct fds, and checks post-`fsync` readback. The 52-second watchdog bounds the file workload. Unsupported direct calls are printed as such, not retried via the buffered path. Successful `O_DIRECT` flags and writes do not alone prove that BFS bypassed every cache. This observes userspace PS5 VFS service, not raw NVMe speed or the exact in-core `UIO_SYSSPACE` path.

## Persistent PF session capture

`ps5/pf/sottr-bench-run.sh` starts `collect-session.py` before launching the
manager, and stops it during run cleanup. To collect an independently initiated
session, start `python3 ps5/pf/collect-session.py PS5_IP RUN_DIR COOKIE_FILE LOGIN_JSON`
on kvmhost **before** boot; use a new directory and keep this process running.
Stop any other TCP 9634 collector first: that port accepts only one PC. Inspect
`python3 ps5/pf/collect-session.py --status RUN_DIR` for each port's connection/
retry state, last status age and durable byte count. Status JSONL files are
separate from the payload logs; a recent `never-connected` entry does not erase
earlier captured loader records.

TCP 9645 starts with the manager's early `ps5log`; 9640 and authenticated
`/ws/logs?from=0` become available after manager HTTP startup; 9634 is owned
by the manager when its PC-collector option is enabled. The loader listens on
the same port on 127.0.0.1 only, so a PC never reaches it and can't start or
end a core; the manager passes its lines on. 9530 opens with the compositor and
allows an additional PC alongside the manager. Outputs are `logs-9645.log`,
`manager-ws.log` (and filtered `pf.log`), `loader-ack-9634.log`, and
`logs-9530.log`, respectively. All reconnect; the WebSocket replays from
sequence zero and deduplicates old records on reconnect.

## Native interface-test module (10.60)

`tools/lkl-ifacetest/ps5_catalog.py` joins the source-derived 697 runnable native per-interface IDs at this checkpoint (the sealed v16.2 inventory had 675) to the authoritative survey and `ps5/iface/ps5_bindings.json`. All 22 newly runnable IDs lack a matching older survey entry and remain unproven/NOT_IMPLEMENTED pending actual proof; none inherits native execution from v16.2. A proven raw address, offset, constant or prototype is **not** an executable result. Only the original explicit bindings and the reviewed families admitted by `ps5/iface/approved_families.json` execute; a compiled-only assertion is reported `STATIC_ONLY`, and a dangerous call is recorded `FORBIDDEN` without executing it. Other IDs return `NOT_IMPLEMENTED`, count as failures, and are never skips or passes. The typed table retains separate provenance, proof status and per-target operands for every retained native ID; four source-proved name collisions have no runnable case. `ps5/build_iface_module.py` generates the offsets used by the direct cases and
admitted family cases from those typed records, compiles the independent PIC module, and wraps it as a
`PS5BLB1` v1 container (init syscall 500, dispatch syscall 504); `ps5/iface_module.c` uses separately
relocated TEXT and DATA bases. Host build and the user's loader validator do not establish any console
result. E27 runs four stock user-vector fault instructions and reports signal, `si_code`, `si_addr`,
`mc_trapno` and `mc_err`.

The default-off, mode-gated patches for the user's standalone loader (`~/ps5_module_loader`, never modified; patches apply to a recorded build copy via
`ps5/build_module_loader.py`), the loader lock, receipts and the run procedure are in `ps5/loader-patches/README.md`; the only runner is `ps5/loader_run.py`
(dry run by default; no ELF/blob allowlist). `tools/lkl-ifacetest/ps5_iface_gateway.py` attaches to the patched loader's TCP 9634 listener and writes a durable BEGIN/RESULT record
before acknowledging each step; an E27 sub-observation is also acknowledged. For FreeBSD, `iface_collector.py` and `iface_runner.py` use
the same durable BEGIN/RESULT protocol around the existing native CLI. `iface_runner.py` stages and verifies the sealed test blob and the
guest-built test-access loader before starting any case when `IFACE_GUEST_SLOT` is set; configure `IFACE_GUEST_CLI`, `IFACE_GUEST_LOADER`,
`IFACE_GUEST_BLOB`, and `IFACE_GUEST_BLOB_SHA256` for that guest. Every record carries firmware, build target, timing, checks and status;
use a unique output directory and run ID for each invocation. No PS5 console launch is authorized by these files.

Callback cases are a final, simplest-first phase after all standard results have been acknowledged. A case arms a real kernel-to-module handler, waits bounded for its callback, then unregisters or restores the hook and drains it before RESULT. BEGIN is durably ACKed before the handler can run. Callback-reachable kernel memory stays pinned for the session even on success. A timeout reports a FAIL with its stage, pins module and private vector, records every remaining callback as NOT_RUN, and ends the suite; no later callback executes. The mode-only, unapplied loader patch provides a 64-byte clone-vector extension (owner, active counter, original native sendsig and original syscall/fetch/return/trap callback pointers) so argless hooks have writable state outside the RX module. The runtime joins its sole triggering fault sibling before restoring a private hook. `docs/PS5_IFACE_CASE_CONTRACT.md` defines the per-case safety and witness ABI.

## Interface harness change log

- 2026-11-14: The v16.3 source scan found 23 additional retained IDs (22 runnable, one false name join). The sealed v16.2 proof remains pinned to its own 678-ID inventory; no new native tier execution is claimed. Typed PS5 bindings for the 22 new cases remain unproven and NOT_IMPLEMENTED. The PS5 gateway derives the catalog count from the current runnable IDs, negotiates it before the first case, and keeps E27 at the last derived index; every ordinary case still requires BEGIN/ACK and RESULT/ACK.

- 2026-11-14: Added target-typed family admission, independent live-object and compile-local result categories, the RX-only PS5BLB1 module, user-witness and callback-phase protocols, and a mode-only, unapplied loader patch. FreeBSD retains its original CLI and per-ID assertions behind the same durable network BEGIN/RESULT collector. Host checks and native streamed reruns are separate evidence; no PS5 console execution is claimed.
- 2026-11-14: Kept the FreeBSD `loader.bcmp` assertion executable on stock 14.4: its Clang accepts the direct `bcmp(a, b, n)` call but not the bare `bcmp` designator passed through a shared assertion macro, so the native adapter calls `bcmp` directly without changing the observed comparison.
- 2026-11-14: Native detached-thread fixture cleanup now initializes the never-owned PCB TSS/iomap pointer before freeing an unlinked `kern_thr_alloc`/`thread_alloc` result. FreeBSD can reuse a kstack whose PCB contents were not initialized by `cpu_thread_alloc`; the production endpoint path instead copies its parent's PCB and exits its linked thread normally.

## History

* `ps5/history/README-lab-notebook.md` is the former `ps5/README.md` (the supervisor-era F-series lab notebook, 25 497 lines): every
  `ps5/README.md:NNNN` citation in `ps5/KNOWN_FACTS.md` and `REPO_RULES.md` refers to it with unchanged line numbers.
* `ps5/history/K7-terminology-substitutions.md` lists the retired implementation names that were replaced by descriptive phrases in
  `ps5/KNOWN_FACTS.md`, `ps5/live/README.md` and `ps5/storage/README.md` so the K7 cutover gate passes; no rule,
  count, commit id or evidence reference changed.
