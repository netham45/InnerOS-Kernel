# FreeBSD 4 KiB projection qualification handoff

The P3 16 KiB projection machinery was executing on FreeBSD even though the
host and LKL page sizes are both 4 KiB.  The 4 KiB path now directly applies
MAP, UNMAP, and PROTECT and bypasses projection mirrors, scratch mappings,
mixed-block synchronization, and its stop/barrier protocol.

## Final status

- The fetch failure is case 2: a guest instruction fault, not a stale
  executable mapping.  PID1 reproduced PC `0x372b4fe0` in Linux PID/TID 433
  immediately after syscall 15 (`rt_sigreturn`).  The authoritative VMA
  `[0x3729f000,0x37309000)` and its present PTE both had protection 3
  (read/write, no execute).  The projection registry and native vmmap were
  present at the same physical offset and also non-executable.
- That `-EFAULT` is now preserved as an instruction page-fault event and
  re-entered through `lkl_ext_user_page_fault`; the runtime continued after
  the reproduced fault instead of aborting.
- H parity run `20261018T040953191048Z` passed all 48 cases and all 62
  fixtures with stable source fingerprint
  `851deedfd189b2d891422da91e31d9282365622ae28d09e9915ebc64ec3bccd2`.
- C PID1 has not reached SSH acceptance.  Runs after the fetch fix advanced
  beyond the former failure, then failed independently when a native control
  resume/copy request timed out, poisoned the control page with
  `RUNNER_POISON_NATIVE_FAILURE`, and killed the runner.  Run
  `20261018T042534450709Z` instead reached the outer timeout after 60 failed
  SSH attempts.  No `ssh.service` or 100x `/bin/true` timing is available.

## Changes

- `host/freebsd/worker.c` no longer retries fetch `-EFAULT` from projection
  metadata.  It preserves authoritative translation-fetch failures as
  `GUEST_WORKER_FAULT` events and leaves host/protocol failures fail-stop.
- `src/lkl/worker_process.c` snapshots the Linux VMA/PTE and independent
  projection-registry/native-vmmap state at the failed fetch, traces the
  preceding syscall/action, and sends the synthetic instruction fault back
  through Linux signal delivery.
- `patches/lkl/0100-ext-user.patch` exports the read-only
  `lkl_ext_user_page_state` diagnostic.  It uses `vma_lookup` and the
  authoritative LKL page tables while holding the mm read lock.
- `include/guest_worker.h` exposes the fault origin and diagnostic projection
  state.  Patch and rebuilt-library hashes are pinned in `sources.lock.json`
  and `scripts/distribute-ext-user-parity.py`.

## Evidence

- `artifacts/ext-user-parity-fetch-fault-final.json`
- `artifacts/fetch-fault-focused.log`
- `artifacts/ubuntu-pid1-acceptance/20261018T042011424133Z/run-1/guest-runtime.log`
- `artifacts/ubuntu-pid1-acceptance/20261018T041421368729Z/run-1/guest-runtime.log`
- `artifacts/ubuntu-pid1-acceptance/20261018T042534450709Z/run-1/result.json`
