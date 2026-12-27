# The two build profiles

Every release is built twice from the same commits:

- **profiled**: with everything that measures. This is what every build was before.
- **release**: the same code without any of it, so it costs nothing.

One switch chooses, in every repo: `INNEROS_PROFILE=profiled` (default) or `INNEROS_PROFILE=release`.

```sh
INNEROS_PROFILE=release ps5/release/build-core.sh NAME                 # the PS5 core
make core-blob INNEROS_PROFILE=release                                 # the FreeBSD test build
INNEROS_PROFILE=release env/run ...                                    # InnerOS-Frontend: any build step
bash package/build.sh --profile release --out build/package-release    # InnerOS-Launcher
```

## What the release profile leaves out

| Where | What | Switch behind `INNEROS_PROFILE` |
|---|---|---|
| core | the per-frame recorder with its ring, threads and log channel, the host wait sampler, the heartbeat and vitals lines | `LKL_PF=0` |
| core | function timers, missed-wake counters, futex and workqueue sums, fault phase sums, the lease sampler and its stack reads | `LKL_PROF_GROUPS=0` |
| core | `ps5: gtl` frame lines, the display pipeline trace, GPU context, resource, fence, blob, region and slow-job traces | `LKL_GPU_TIMELINE`, `LKL_GPU_PIPE`, `LKL_GPU_*`, `LKL_TARGET_GPU_CTX_TRACE` |
| core | the boot ledger, the census, creation-step counters, the thread creation observer, endpoint names in the priority log | `LKL_BOOT_LEDGER`, `LKL_CENSUS`, `LKL_PROC_STEPS`, `LKL_PRI_BORN`, `LKL_PRI_EPT_NAMES` |
| core | the per-thread wait recorder (two clock reads and a record for every entry into Linux), the `ps5: stats` lines, the timers of every page-table operation | `LKL_PROFILING=0` |
| Linux | the fault time split, the futex word probe, the CPU token sampler | the `KCFLAGS` in `core/build/core.mk` and `ps5/release/core.env` |
| Linux | the stage times of every syscall (several clock reads each) and the log of lease holds | `CONFIG_LKL_PROFILING` in `config/lkl-release.fragment` |
| Linux | ftrace and all tracepoints, `/proc/lkl_projection`, `/proc/lkl_shmem`, `/proc/lkl_virtq` | `config/lkl-release.fragment` |
| compositor, wlroots | per-frame capture, last-gasp datagrams to the PC, the CPU sampler | `PS5WL_PF=0`, `PS5WL_PROFILING=0` |
| compositor, Mesa | the census: every allocation booked to its call site, thread and owner | `PS5WL_ALLOC_CENSUS=false`, `PS5WL_HEAP_ACCOUNTING=0` |
| gpud | phase, fence and lock histograms, draw-section timing, slow-request timing | `PS5WL_GPUD_PHASE_HIST=0`, `PS5WL_GPUD_DRAW_SECTIONS=0`, `PS5WL_GPUD_SLOW_REQUEST=0` |
| gpud | Venus ring timing and the PC sampler (about 125 signals a second) | `PS5WL_PROFILING=0` |
| RADV, Zink | GPU timestamps and the capture hooks | `PS5WL_PF=0` |

`ps5/release/core.env` and InnerOS-Frontend's `env/profile.sh` are the two places that turn the profile into these switches.

A Linux program that needs tracefs or tracepoints (`trace-cmd`, `bpftrace`) finds none in a release build. The launcher's profiling settings do nothing in it.

## What stays in both

- The panic record in memory that the launcher reads after a crash (`core/target/ps5_diag/`), with its section of counters.
- The trail, the wake watchdog and the stacks of hung Linux tasks: what a freeze leaves behind.
- The frontend's fatal handler, its stall reports, and the table of loaded modules it names addresses with.
- The launcher's log of each risky step.
- The process heap. Only its accounting goes.
- The accounting of the CPU leases, which the guest's CPU times, the panic record and the wake watchdog are made of.
- In Linux, some timers that only the core's recorder switches on. Without it nobody does, and each costs the test of a flag.

Asserts are off in both (`NDEBUG`), and both are optimised the same (`-O2`).

The module loader, `usbipd`, the installer and the launcher's own manager have no profiling in them. They are built once and are the same in both launchers.

**Shader caches are shared.** No profiling flag changes what the shader compiler puts out, so both profiles have the same RADV and Zink cache ids
(`deps/mesa/build.py` always takes them from the profiled build's flags, and CI checks both builds against `env/shader-cache-ids.json`).

## In CI and in a release

| Stage | Profiled | Release |
|---|---|---|
| InnerOS-Kernel `core.yml`, a job each | artifact `inneros-core` | artifact `inneros-core-release` |
| InnerOS-Kernel `tests.yml`, job `vm` | `vm (profiled)` | `vm (release)` |
| InnerOS-Frontend `frontend.yml`, a job each | artifact `inneros-frontend`, on the profiled core | artifact `inneros-frontend-release`, on the release core |
| GitHub releases of both | `core.manifest.json`, `ps5wl-compositor.elf`, ... | the same names after `release-` |
| InnerOS-Launcher `package.yml`, one job | `inneros-launcher.elf`, `bundle-contents.json` | `inneros-launcher-release.elf`, `release-bundle-contents.json` |

- One tag and one pin per component cover both profiles. `deps/pins.json` has not changed.
- `ps5/release/check-profile.py` and the frontend's `.github/check_profile.py` stop a build that is not of its profile.
- The manifests, `bundle-contents.json`, `bundle-versions.json` and the launcher's first log line (`build tags profile=...`) say which one it is. Packaging refuses to mix them.
- Each profile has compiler and dependency caches of its own, with `release` or `cc-v2r` in the key.
- `release.py` counts a release as finished when it has the files of both.
- The release check runs on the profiled build. `testbed/desktop/check.py --profile release` runs it on the other.
