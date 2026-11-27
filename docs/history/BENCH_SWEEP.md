# Benchmark sweep: lmbench + stress-ng, PS5 vs native Linux

Uncommitted working notes (BenchSweep, 2026-10-22). Scripts, binaries, image and logs are under
`build/bench-sweep/`. PS5 evidence is in `artifacts/ps5/20261022T18*-bench{1..13}`; the image upload is in
`artifacts/ps5/20261022T182149Z-rootfs-transfer`.

## Headline (measured)

Pure user-mode loops (no syscalls in the timed region) are 90–581× slower on the PS5 than the native reference:

| pure user-mode work | native (5900X, WSL2) | PS5 | slowdown |
| --- | ---: | ---: | ---: |
| `bw_mem 1m cp` | 63,008 MB/s | 108.5 MB/s | 581× |
| `bw_mem 1m rd` | 109,876 MB/s | 223.5 MB/s | 492× |
| `stress-ng --memcpy` | 207.5 ops/s | 0.72 ops/s | 288× |
| `stress-ng --matrix` | 4,306 ops/s | 35.3 ops/s | 122× |
| `stress-ng --nop` | 447,400 ops/s | 4,949 ops/s | 90× |
| `stress-ng --qsort` | 30.4 ops/s | 0 ops in 5 s | — |

Null syscall: 80.4 µs on the PS5 against 0.171 µs native (471×).

## Feasibility (step 1)

| tool | static x86-64 build here | runs on PS5 without runtime changes |
| --- | --- | --- |
| lmbench 3 (intel/lmbench master, tarball sha256 `723c9c7b…`) | yes: lat_*/bw_* built by hand with `gcc -O2 -static`, stub `rpc/rpc.h`, `-DNO_PORTMAPPER`; `lat_select`/tcp/udp/rpc not built | yes |
| stress-ng V0.18.06 (sha256 `f3197c01…`) | yes: `STATIC=1 make` | yes, but 8 stressors crash the instance |
| perf bench | no: `/usr/bin/perf` is only the Ubuntu wrapper script, with no linux-tools binary; a static perf needs a kernel tree | not attempted |
| sysbench / UnixBench | not built: sysbench needs LuaJIT/autotools, and lmbench+stress-ng already cover its cpu/threads/mutex/memory tests | not attempted |
| Ubuntu canonical image | does not contain stress-ng/lmbench/sysbench; stage 7 hard-codes `/sbin/init` on a read-only root image | not used |

How the PS5 run works without runtime source changes:
- I used the existing BusyBox stage ELF from the build tree (`lklfb-busybox-init.elf`, built 12:21:47,
  sha256 `99e8a611…`; this is the xlate9 build-a: HEAD `492c7aa` plus XlateMove8's uncommitted 4-file
  diff, a copy of which is in `build/bench-sweep/stage/worktree-1221-approx.diff`).
- In a copy of it I changed one string: `/data/lklfb-p5-rootfs.ext4` to `/data/lklfb-p5-bnchfs.ext4`
  (same length, 4 bytes differ). Result: `build/bench-sweep/stage/lklfb-bench-busybox-init.elf`,
  sha256 `71083d9b…`. No code changed; the canonical BusyBox image is untouched.
- The bench image's `/init` is a small static wrapper that runs `/bin/sh /bench/run.sh` as PID 1. The
  stage-installed inittab is ignored.
- The stage bounds stay compiled in (145 s runner, 175 s watchdog), so `run.sh` resumes a persistent
  queue on each boot (`/bench/state/next` on the rw ext4 root). It starts items until 90 s have passed,
  writes the BusyBox proof file, runs `kill -9 -1`, then `exec poweroff -f`, as the stage's finish
  script does. A crashed item is skipped on the next boot.
- **To run longer in one boot (the user allowed 30 min) the stage needs a change:** the BusyBox
  `lkl_worker_process_run` timeout (145) and `hard_watchdog` sleep (175) in `ps5/stages/runtime_stage.c`,
  plus an optional `LKL_ROOT_IMAGE`-style override instead of the hard-coded image path. I made no
  such change; I used 13 boots instead, about 30 minutes of console time.

## Commands

```sh
cd build/bench-sweep
STATIC=1 make -C src/stress-ng-0.18.06            # -> bin/stress-ng
# lmbench: gcc -O2 -static -w -fcommon -Isrc/lmbench-master/stub -DNO_PORTMAPPER -DHAVE_uint \
#   -DHAVE_uint64_t -DHAVE_int64_t -DHAVE_DRAND48 -DHAVE_SCHED_SETAFFINITY -D_GNU_SOURCE \
#   lat_X.c lib_unix.c lib_timing.c lib_mem.c lib_stats.c lib_debug.c getopt.c lib_sched.c -lm
./build-image.sh          # rootfs/ + lklfb-bench-rootfs.ext4 (64 MiB, sha256 97a79769…)
./build-receiver.sh       # content-bound receiver -> /data/lklfb-p5-bnchfs.ext4
python3 ps5/storage/transfer.py --image build/bench-sweep/lklfb-bench-rootfs.ext4 \
    --receiver build/bench-sweep/lklfb-bench-receiver.elf          # one-time upload, PASS
flock ~/.ps5-console.lock python3 ps5/run-probe.py build/bench-sweep/stage/lklfb-bench-busybox-init.elf \
    --port 9625 --deadline 180 --stage benchN                       # N = 1..13
./native-run.sh results/native-unpinned.log -                       # reference
./native-run.sh results/native-cpu2.log 2                           # reference pinned to one CPU (lmbench only)
python3 parse.py results/native-unpinned-merged.log artifacts/ps5/*-benchN/04-payload-log.stdout
```

Parameters were identical on both sides:
- lmbench: `ENOUGH=5000 LOOP_O=0 TIMING_O=0`, `-N 3`.
- stress-ng, one stressor per invocation: `--<s> 1 --timeout 5s --metrics-brief --temp-path /tmp
  --clone-max 8 --zombie-max 16 --pthread-max 16 --exec-max 4 --vfork-max 1 --mmap-bytes 16M
  --mremap-bytes 16M --vm-bytes 16M --malloc-bytes 4M --malloc-max 64 --mutex-procs 2 --yield-procs 2`.
- Each item is wrapped in `timeout -s KILL 40`.

The full `--class os,vm,memory,pipe` is 292 stressors × 5 s, so I used a curated set of 60 stressors
mapped to the cost buckets.

Reference: the same static binaries and the same `run.sh` (BusyBox `/bin/sh`), run in an unprivileged
user-namespace chroot of `rootfs/` with tmpfs `/tmp` and bind-mounted `/dev`, `/proc`, `/sys`. Machine:
Ryzen 9 5900X, 24 threads, WSL2 kernel 6.6.114.1. Guest: LKL 6.12, `nproc=1`, 256 MiB.

Rates are bogo-ops/s (real time). The slowdown is PS5/ref for latencies and ref/PS5 for rates, so a
bigger number is always worse.

## Ranked slowdown (reference = native, unpinned)

| rank | benchmark | bucket | reference | PS5 | slowdown | PS5 rc / wall s |
| ---: | --- | --- | ---: | ---: | ---: | --- |
| 1 | sng-sem | ctxsw | 4.019e+06 ops/s | 178.1 ops/s | 22560.9x | 0 / 6.4 |
| 2 | sng-mutex | ctxsw | 7.133e+05 ops/s | 40.06 ops/s | 17807.0x | 0 / 7.0 |
| 3 | sng-fstat | syscall | 2463 ops/s | 0.2 ops/s | 12317.0x | 0 / 6.4 |
| 4 | sng-pthread | threads | 6543 ops/s | 0.56 ops/s | 11683.5x | 0 / 22.9 |
| 5 | sng-yield | ctxsw | 3.824e+06 ops/s | 3829 ops/s | 998.7x | 0 / 6.3 |
| 6 | sng-x86syscall | syscall | 6.291e+06 ops/s | 9850 ops/s | 638.6x | 0 / 7.4 |
| 7 | bw_mem-1m-cp | user cpu | 6.301e+04 MB/s | 108.5 MB/s | 580.8x | 0 / 3.8 |
| 8 | bw_mem-1m-rd | user cpu | 1.099e+05 MB/s | 223.5 MB/s | 491.6x | 0 / 3.6 |
| 9 | lat_syscall-null | syscall | 0.1708 us | 80.4 us | 470.7x | 0 / 3.7 |
| 10 | lat_proc-shell | fork/exec | 730.7 us | 2.853e+05 us | 390.5x | 0 / 6.0 |
| 11 | sng-mprotect | fault/projection | 6.331e+05 ops/s | 1631 ops/s | 388.0x | 0 / 6.3 |
| 12 | sng-null | syscall | 4.111e+05 ops/s | 1083 ops/s | 379.5x | 0 / 6.3 |
| 13 | lat_sig-install | signal | 0.2407 us | 88.13 us | 366.1x | 0 / 3.5 |
| 14 | sng-sigq | signal | 5.168e+05 ops/s | 1515 ops/s | 341.1x | 0 / 6.3 |
| 15 | sng-fifo | pipe | 6.022e+05 ops/s | 1835 ops/s | 328.1x | 0 / 6.3 |
| 16 | lat_proc-fork | fork/exec | 196.9 us | 5.99e+04 us | 304.2x | 0 / 6.1 |
| 17 | lat_syscall-write | syscall | 0.269 us | 81.43 us | 302.7x | 0 / 3.4 |
| 18 | sng-sigfd | signal | 7.416e+05 ops/s | 2501 ops/s | 296.5x | 0 / 6.3 |
| 19 | sng-memcpy | user cpu | 207.5 ops/s | 0.72 ops/s | 288.2x | 0 / 6.8 |
| 20 | lat_syscall-read | syscall | 0.2867 us | 82.5 us | 287.8x | 0 / 3.6 |
| 21 | sng-vm | fault/projection | 1.905e+04 ops/s | 70.35 ops/s | 270.8x | 0 / 6.3 |
| 22 | sng-zombie | fork/exec | 5705 ops/s | 21.1 ops/s | 270.4x | 0 / 6.6 |
| 23 | sng-malloc | fault/projection | 4.037e+04 ops/s | 150.6 ops/s | 268.2x | 0 / 6.5 |
| 24 | sng-zero | syscall | 3.107e+06 ops/s | 1.176e+04 ops/s | 264.2x | 0 / 6.3 |
| 25 | sng-pipe | pipe | 1.353e+06 ops/s | 5386 ops/s | 251.1x | 0 / 6.3 |
| 26 | lat_proc-exec | fork/exec | 438.4 us | 1.064e+05 us | 242.7x | 0 / 4.5 |
| 27 | sng-sigpending | signal | 2.816e+05 ops/s | 1175 ops/s | 239.7x | 0 / 6.3 |
| 28 | sng-fork | fork/exec | 4414 ops/s | 18.55 ops/s | 238.0x | 0 / 6.5 |
| 29 | sng-access | syscall | 2865 ops/s | 12.58 ops/s | 227.8x | 0 / 6.4 |
| 30 | lat_syscall-fstat | syscall | 0.3745 us | 82.51 us | 220.3x | 0 / 3.7 |
| 31 | lat_sig-prot | signal/fault | 0.4358 us | 89.15 us | 204.6x | 0 / 9.4 |
| 32 | sng-signal | signal | 3.47e+05 ops/s | 1697 ops/s | 204.5x | 0 / 6.3 |
| 33 | sng-sockpair | pipe | 1.888e+05 ops/s | 964 ops/s | 195.9x | 0 / 6.9 |
| 34 | sng-vm-splice | pipe | 3.84e+05 ops/s | 2905 ops/s | 132.2x | 0 / 6.3 |
| 35 | sng-matrix | user cpu | 4306 ops/s | 35.28 ops/s | 122.1x | 0 / 6.4 |
| 36 | sng-futex | syscall | 4.404e+05 ops/s | 3833 ops/s | 114.9x | 0 / 6.3 |
| 37 | sng-sysinfo | syscall | 8.771e+04 ops/s | 773.4 ops/s | 113.4x | 0 / 6.3 |
| 38 | lat_mmap-4m | fault/projection | 46 us | 5122 us | 111.3x | 0 / 3.5 |
| 39 | sng-sigpipe | signal | 4.776e+05 ops/s | 4365 ops/s | 109.4x | 0 / 6.3 |
| 40 | sng-stack | fault/projection | 3626 ops/s | 34.79 ops/s | 104.2x | 0 / 6.4 |
| 41 | sng-dup | syscall | 677.1 ops/s | 7.1 ops/s | 95.4x | 0 / 6.3 |
| 42 | sng-nop | user cpu | 4.474e+05 ops/s | 4949 ops/s | 90.4x | 0 / 6.2 |
| 43 | lat_sig-catch | signal | 1.649 us | 143.7 us | 87.2x | 0 / 6.6 |
| 44 | sng-splice | pipe | 7.495e+04 ops/s | 900.7 ops/s | 83.2x | 0 / 6.3 |
| 45 | lat_syscall-stat | syscall | 1.167 us | 85.52 us | 73.3x | 0 / 3.7 |
| 46 | lat_syscall-open | syscall | 2.717 us | 169.8 us | 62.5x | 0 / 3.6 |
| 47 | sng-ring-pipe | pipe | 1.256e+05 ops/s | 2117 ops/s | 59.3x | 0 / 6.3 |
| 48 | lat_pagefault | fault/projection | 0.2521 us | 14.93 us | 59.2x | 0 / 6.8 |
| 49 | sng-open | syscall | 5.581e+04 ops/s | 943.2 ops/s | 59.2x | 0 / 6.4 |
| 50 | sng-sigsuspend | signal | 6.895e+04 ops/s | 1178 ops/s | 58.5x | 0 / 6.3 |
| 51 | sng-poll | syscall | 3.918e+04 ops/s | 725.8 ops/s | 54.0x | 0 / 6.3 |
| 52 | sng-sigrt | signal | 3.636e+04 ops/s | 686.1 ops/s | 53.0x | 0 / 6.3 |
| 53 | sng-kill | signal | 1.981e+04 ops/s | 434.1 ops/s | 45.6x | 0 / 6.3 |
| 54 | sng-mmap | fault/projection | 104 ops/s | 2.55 ops/s | 40.8x | 0 / 6.4 |
| 55 | sng-clone | fork/exec | 658.2 ops/s | 19.1 ops/s | 34.5x | 0 / 6.6 |
| 56 | bw_unix | pipe | 9536 MB/s | 329.4 MB/s | 29.0x | 0 / 13.3 |
| 57 | sng-alarm | signal | 1.379e+04 ops/s | 582.5 ops/s | 23.7x | 0 / 6.3 |
| 58 | sng-fault | fault/projection | 6639 ops/s | 293.5 ops/s | 22.6x | 0 / 6.3 |
| 59 | lat_unix | pipe | 49.9 us | 415.9 us | 8.3x | 0 / 3.3 |
| 60 | sng-wait | fork/exec | 2799 ops/s | 339.1 ops/s | 8.3x | 0 / 6.3 |
| 61 | lat_pipe | pipe | 53.63 us | 402.3 us | 7.5x | 0 / 7.9 |
| 62 | sng-eventfd | syscall | 8742 ops/s | 1238 ops/s | 7.1x | 0 / 6.3 |
| 63 | sng-tee | pipe | 3286 ops/s | 699.6 ops/s | 4.7x | 0 / 6.3 |
| 64 | bw_pipe | pipe | 1427 MB/s | 313.4 MB/s | 4.6x | 0 / 13.0 |
| 65 | sng-itimer | signal | 249.8 ops/s | 99.61 ops/s | 2.5x | 0 / 6.3 |
| 66 | lat_ctx-s16-8 | ctxsw | 26.71 us | 55 us | 2.1x | 0 / 6.8 |
| 67 | sng-mremap | fault/projection | 89.76 ops/s | 49.62 ops/s | 1.8x | 0 / 6.3 |
| 68 | lat_ctx-s0-2 | ctxsw | 24.75 us | 31.49 us | 1.3x | 0 / 6.5 |
| 69 | sng-sendfile | pipe | 6010 ops/s | 4772 ops/s | 1.3x | 0 / 6.3 |
| 70 | sng-context | user cpu | 4553 ops/s | - | - | not run |
| 71 | sng-exec | fork/exec | - | - | - | 0 / 1.2 |
| 72 | sng-exit-group | fork/exec | 505.4 ops/s | - | - | not run |
| 73 | sng-get | syscall | 4.658e+05 ops/s | - | - | not run |
| 74 | sng-madvise | fault/projection | 4.16 ops/s | - | - | 137 / 48.0 |
| 75 | sng-mq | ctxsw | 5.94e+05 ops/s | - | - | 0 / 1.3 |
| 76 | sng-pidfd | fork/exec | 4598 ops/s | - | - | not run |
| 77 | sng-qsort | user cpu | 30.4 ops/s | 0 ops/s | - | 0 / 6.3 |
| 78 | sng-sigchld | signal | 5023 ops/s | - | - | not run |
| 79 | sng-sigsegv | signal/fault | 2.119e+05 ops/s | - | - | not run |
| 80 | sng-spawn | fork/exec | - | - | - | 0 / 1.2 |
| 81 | sng-switch | ctxsw | 5.102e+04 ops/s | - | - | not run |
| 82 | sng-vfork | fork/exec | 1.16e+04 ops/s | - | - | 137 / 40.4 |

Pinned reference (taskset to one CPU; this is lmbench's classic same-core setup) for the IPC rows that
depend on scheduling: lat_pipe 6.26 µs (64×), lat_unix 9.64 µs (43×), lat_ctx 2p/0k 2.06 µs (15×),
lat_ctx 8p/16k 2.6 µs (21×), bw_pipe 4,159 MB/s (13×), bw_unix 5,041 MB/s (15×). Full table:
`build/bench-sweep/results/ratio-cpu2-lmbench.md`.

## Mapping to cost buckets

| bucket | representative | slowdown | note |
| --- | --- | ---: | --- |
| **user CPU (translated code)** | bw_mem rd/cp, memcpy, matrix, nop, qsort | **90–580×** | |
| syscall entry | lat_syscall null/read/write/fstat = 80–82 µs | 220–470× | |
| signals | sig install 88 µs, catch 144 µs, prot fault 89 µs; sigq/sigfd/signal 200–340× | 90–400× | |
| fork/exec | fork+exit 60 ms (304×), fork+exec 106 ms (243×), sh -c 285 ms (390×); sng fork 238×, zombie 270× | 240–390× | |
| faults/projection | lat_pagefault 14.9 µs (59×), mmap 4 MB 5.1 ms (111×), sng mprotect 388×, vm 271×, malloc 268×, fault 23× | 23–390× | |
| context switch / sync | sng sem 22,561×, mutex 17,807×, yield 999×; lat_ctx 15–21× (pinned) | up to 22,000× | sem 178 ops/s, mutex 40 ops/s, pthread 0.56 ops/s |
| pipes | sng pipe 251×, fifo 328×, sockpair 196×; lat_pipe 64× (pinned), bw_pipe 13× (pinned) | 13–330× | |

Largest outliers: `sem` 22,561×, `mutex` 17,807×, `fstat` 12,317×, `pthread` 11,684× (0.56 ops/s), `yield` 999×, `x86syscall` 639×; `qsort` completed 0 ops.

## Stressors that crash or hang the LKL instance (each costs a whole boot)

| item | boot | failure |
| --- | --- | --- |
| `stress-ng --get` | bench3 | runner resolve -8 at stage `decode` (`failure_pc 0xad8bfb`, guest_pc 0xb3ab09) → poison 6 → runtime_error -5 |
| `stress-ng --context` | bench11 | the same runner resolve -8 `decode` failure (event_kind 4, guest_pc 0x4722b1) |
| `stress-ng --sigsegv` | bench5 | terminal runner exit 0 while Linux expected it to run → runtime_error -5 stage poll |
| `stress-ng --sigchld` | bench6 | runtime_error -19 stage `finish`, SIGSEGV trap 14 at 0xb2e0de |
| `stress-ng --switch` | bench9 | runtime_error -19 stage `finish`, SIGSEGV trap 14 at 0xace8c0 |
| `stress-ng --pidfd` | bench12 | runtime_error -22 stage poll |
| `stress-ng --exit-group` | bench8 | hang → EXIT 124 hard_watchdog |
| `stress-ng --clone` (finished) | bench7 | after poweroff, clone children survived `kill -9 -1` (pause_requested) → process_runtime_timeout → EXIT 124 |
| `lat_fifo` | bench2 | lmbench bug, also natively: the parent is killed and its children spin on EINVAL writing to the shared output file. Excluded from results. |

`madvise` and `vfork` were SIGKILLed by the 40 s timeout on the PS5 (both finish in 5 s natively).
`exec` and `spawn` skip themselves as root, natively too. `mq` produced no metrics on the PS5.
Boots that powered off cleanly still report `FAIL status=-5 root_exit=0 orderly=1`. That is the
stage's own BusyBox check; it is not a benchmark failure. No boot left an `lklfb` process behind
(pre/post `ps` compared on every run). The PS5 did not need a restart.

## Caveats

- Reference is WSL2 on a Ryzen 9 5900X; the PS5 is Zen 2. No clock normalization was applied.
- Two orphaned native `lat_fifo` processes overlapped the unpinned native `bw_*` and `sng-get`; `bw_*` was re-run cleanly (`results/native-unpinned-bw.log`). `sng-get` has no PS5 value (it crashed).
- PS5 times include the stage's always-on unbuffered trace stream (about 18k JSON lines per boot).
