# P3 battery binary set (offline host evidence)

`tools/ps5-battery-bins.py` builds, runs and packages the Linux-ABI C/assembly fixtures and a selected LTP 20260930 syscall subset in `build/ps5core-p3/battery-bin/`. It **does not build an image** and does not touch the console. Evidence labels: **host-proven** means a subprocess returned on this Linux host with the recorded exit and result markers; **inferred** means a proposed outcome in the quartet guest, not console evidence. No guest result is asserted here.

Run from the project root: `nice -n 19 python3 tools/ps5-battery-bins.py`; subsequently `python3 tools/ps5-battery-bins.py --check`. The builder copies `build/ltp-20260930-ia32exec-source` into `build/ps5core-p3/ltp-build` (excluding `.git`/build debris), runs the shipped `./configure --prefix=<copy>/installed CFLAGS='-O2 -static' LDFLAGS='-static'`, builds `make -C lib -j2`, and builds only the enumerated `testcases/kernel/syscalls/<family>/<case>` targets with `make -C <family> <case>`. C fixtures compile using `gcc -std=gnu11 -O2 -static -pthread -fno-pie -no-pie`; x86-64 assembly fixtures use `gcc -static -nostdlib -no-pie -Wl,-e,_start`. All binaries are stripped after host qualification; `--check` validates SHA-256 and byte length, executable mode, x86-64 static ELF and absence of PT_INTERP and PT_DYNAMIC, as well as manifest verdicts/counts. The LTP original source tree is never modified. Every build/test command, status and untruncated stdout/stderr is retained under the unique `manifest.json:host_log_dir`; latest exclusions are `build/ps5core-p3/battery-dropped.json` and per-run `host_log_dir/battery-dropped.json`.

The host runner uses `nice -n 19`, finite per-case deadlines and unprivileged `bwrap`: host `/` is read-only, writable `build/ps5core-p3/host-tmp` is rebound at `/tmp` and `/dev/shm`, and the host device tree remains accessible. Thus fixtures hardcoding `/tmp` do not write to host `/tmp`, while static `/dev/zero` and `/proc` work. Inside the eventual guest, provide writable ext4 `/tmp` (or tmpfs), mounted `/proc`, `/dev/zero`, writable `/dev/shm`, and `/bin/sh` (for the manifest's `shell`-dependent exec fixtures). The battery runner must set `TMPDIR` and `LTP_TMPDIR` to an existing writable guest directory, invoke manifest paths and exact `argv` under the declared `timeout_s`, check `expect_exit`, `expect_stdout`, `expect_json` counters and `expect_ltp` (`min_passed:1`, failures/broken/skipped/warnings all zero), continue after failures, and emit the per-case plus final summary to `/dev/kmsg`. For older LTP tests the `TPASS  :` legacy format is counted as well as new `TPASS:` and new-format `Summary:` counts. The host selection rejects every TFAIL, TBROK, TCONF, TWARN, timeout or nonzero exit; a printed PASS with failed process exit is never accepted.

No root/host device, ptrace, GPU, Wayland, network peer, i386/FreeBSD-only or PID-1/service-contract tests enter this subset. Specifically: `kmod_init` must be PID 1 and is not a finite host fixture; `kmod_endpoint_probe` needs externally supplied controller input; `systemd_service_proof` requires parent PID 1 and `/run` service orchestration; `k5_setup`/`desktop_guest` require service bridges; `kmod_mm_dirty` uses `/proc/vmstat` global dirty counters, not an isolated per-guest invariant; `tls_threads` deliberately uses i386 `int $0x80`; `vfork_loop` defaults to external `/usr/bin/busybox`; `mm_prefault_semantics` needs writable memcg control files/root for its full case; `mm_prot_matrix` is a measurement that returns zero without asserting expected Linux outcomes; `threads_many` can create 2000 concurrent threads, unsuitable for a 64 MiB guest; `mem_integrity` uses an unconstrained combined multiprocess memory workload, unsuitable for 64 MiB. LTP tests with `.needs_root`, `.needs_device`, `.mount_device`, `.all_filesystems`, hugepages, cgroup controllers or external helper commands are rejected before execution. Every attempted but missing, failed or TCONF case is individually listed with reason and observed counts in `battery-dropped.json`, not silently included.

**Host-proven:** fixture process exits and output markers, individual LTP TPASS/TFAIL/TBROK/TCONF/TWARN counts, and payload SHA/size are in `battery-bin/manifest.json` and the per-run logs. **Inferred:** the same static programs should see equivalent Linux ABI behavior through the quartet kernel and PS5 endpoint; this is precisely what the one-boot battery measures. Linux host success does not prove a PS5 boot or any guest result. Static glibc drives payload substantially above the aspirational 40 MiB; do not size an image from the old 16 MiB P3 root image.

## Host run and payload (2026-11-20)

**Host-proven:** 92 direct test executions returned exit 0: 27 Linux-ABI
fixtures and 65 LTP cases. The host run captured a positive result marker
or nonzero LTP TPASS for every included entry, with no LTP TFAIL, TBROK,
TCONF or TWARN. Source tree: LTP VERSION `20260930`, source git revision
`2279d708c817db657611a30c427c7d06c4360049` (unmodified original).
The exact per-execution command, stdout, stderr and exit code are in
`build/ps5core-p3/host-logs/20261120T150806060302Z-986869/`.

`battery-bin/manifest.json`: SHA-256
`a86acb1d3933e89264d13c269f2d853b32d419928b70aeedc58f5d09b2223755`.
The **total ELF payload is 103,609,472 bytes (98.81 MiB)**, including the
1,286,568-byte `execve01_child` companion. This is **not** under the
aspirational 40 MiB because these are independent static-glibc LTP ELFs;
size the ext4 root above the payload plus filesystem metadata and scratch.
The companion is listed under the manifest's `companions` envelope, static
and hash-checked but not a standalone test: `execve01` requires it in PATH,
and passes its canary through exec with intentionally restricted child env.
Companion SHA-256:
`95e541cc4ac310e93b3d0d4aae08b9a135d60aa7c9cdcadd12120e65989b9da4`.
`cow_stress` uses `4:2 4 0 1024`: four writers, two forkers,
four seconds, 1024 pages (4 MiB), instead of its 16 MiB default. Exact
guest argv for every other fixture is in the manifest.

The fixture PASS table (each result is exit 0 **plus** the indicated
marker/counter unless explicitly silent):

| Fixtures | Host verdict |
|---|---|
| `kmod_threads`, `linux_signal_frame`, `process_timer_abi`, `sigctx_probe`, `signal_race`, `gs_stress`, `gsbase_probe`, `fpu_clone` | PASS; `process_timer_abi` silent exit 0, others selftest/PASS/ok result markers |
| `kmod_fork_provenance`, `kmod_mm_revoke`, `reap_exit`, `ext_user_lifecycle`, `exec_threads`, `exec_noexec`, `exec_txtbsy`, `exec_txtbsy_leak`, `hello` | PASS; lifecycle printed `hello` twice, reap completed 200 cycles |
| `quartet_probe`, `cow_stress`, `fork_race`, `fault_loop`, `guard_grow`, `file_map`, `futex_mmap_race` | PASS; quartet 0 failures, COW 0 child errors, `fault_loop` silent exit 0, futex/map/fault ops all >0 |
| `mm_semantics_probe`, `zero_fill`, `clone_try` | PASS; `clone_try` returned thread_fail=0, fork_fail=0, thread_ok=12, fork_ok=12 |

LTP host pass table (number in parentheses is **TPASS** count; every case
had process exit 0 and TFAIL/TBROK/TCONF/TWARN all zero):

| Area | Passing cases (TPASS) |
|---|---|
| fork/exec/wait/process | `fork01` (2), `clone01` (2), `vfork01` (8), `wait401` (3), `waitpid01` (146), `execve01` (1), `getpid01` (100), `gettid01` (2), `uname01` (2), `getrlimit01` (16), `prctl01` (2) |
| signals | `sigaction01` (4), `sigaction02` (3), `sigprocmask01` (1), `sigaltstack01` (1), `sigsuspend01` (1), `rt_sigaction01` (155), `rt_sigprocmask01` (1) |
| clocks | `nanosleep01` (7), `nanosleep02` (2), `gettimeofday01` (3), `timerfd01` (12) |
| memory | `mmap01` (1), `mmap02` (1), `munmap01` (2), `mprotect01` (3), `mprotect02` (2), `mremap01` (1), `brk01` (2) |
| file descriptors | `pipe01` (1), `pipe02` (1), `pipe2_01` (7), `dup01` (2), `dup02` (2), `dup201` (4), `dup202` (6), `dup3_01` (2), `fcntl02` (6) |
| file IO | `read01` (1), `read02` (5), `write01` (1), `write02` (2), `pread01` (1), `pwrite01` (1), `lseek01` (4), `lseek02` (15), `ftruncate01` (2), `open01` (2), `openat01` (5), `close01` (3), `close02` (2) |
| namespace/files | `stat02` (2), `fstat02` (6), `lstat01` (1), `link02` (2), `unlink05` (2), `rmdir01` (1) |
| futex/event multiplexing | `futex_wait01` (4), `futex_wait02` (1), `futex_wake01` (6), `futex_wake02` (11), `eventfd01` (4), `epoll_ctl01` (3), `epoll_wait01` (3), `poll01` (6) |

Dropped from the candidate manifest: `exec_fsbase` (host exit 1, glibc
reported `*** stack smashing detected ***`); `fcntl01` (exit 0 but
printed no TPASS); `select01` (24 TPASS but two TCONF for unavailable ABI
variants); `fork02`, `waitpid02`, `kill01`, `fstat01`, `unlink01`, `link01`,
`symlink01`, `mkdir01`, `epoll01` (these source names are absent);
`clock_gettime01`, `madvise01`, `madvise02`, `fsync01`, `open02`,
`stat01`, `rename01`, `getdents01` (source declares root/device/mount
or external command requirements). Nothing with a nonpass/TCONF verdict
appears among the 92 manifest test entries. The per-case JSON report
retains each actual failure status/count, not just these labels.

The `fixtures/guest-checks/guest-checks.sh` suite was surveyed and is not
part of this 64 MiB, no-network-peer battery: it invokes `sudo`, mount,
apt, network endpoints and curl, rather than standalone static fixture ELFs.
