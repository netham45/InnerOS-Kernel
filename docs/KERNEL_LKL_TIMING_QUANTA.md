# Timing quanta: the supervisor-era solution and the in-kernel core

Status: research note updated 2026-11-14 with host and native VM measurements. "Old" = the supervisor-mode usermode LKL in
`~/lkl-freebsd` (paths prefixed `old:`); "new" = this repository (`~/lkl-kernel`, branch `kernel-lkl`). Facts carry file:line
citations or named measurement receipts; inference is marked **[INFERENCE]**. TSC-cycle constants are converted at the
measured PS5 TSC rate of 1.596 GHz (`ps5/KNOWN_FACTS.md:134`, #32).

## 1. Summary

The old tree's timing design is: **effective HZ 100** (the 1000 Hz request never took effect), `NO_HZ_IDLE` +
`HIGH_RES_TIMERS` with a **nanosecond one-shot clockevent**, a **calibrated-TSC clocksource** (host time is a syscall on the
PS5), and a **CPU lease with no time slice**: contenders sleep instead of spinning, a woken sleeper's reservation can be
barged only briefly, a long holder yields cooperatively at `cond_resched()` after ~313 µs while someone waits, and (M:N
fibers only) a fiber returns the lease to its carrier after 8 task switches or ~1.25 ms. **The in-kernel core already
carries every one of these over**, with three differences: the fiber budget has no counterpart because fibers are gone; the
host timer is a FreeBSD callout instead of a timer thread; and the courtesy now covers syscall tasks too. Nothing is missing.
Two items should be stated explicitly for the PS5 target (§5).

## 2. The old solution (`~/lkl-freebsd`)

### 2.1 HZ, tick and clock

| Item | Old fact | Citation |
|---|---|---|
| Requested HZ | the systemd fragment asks for 1000 Hz ("1 ms timer ticks for systemd's timer-driven startup waits") | `old:config/lkl-systemd.config:4-9` |
| **Effective HZ** | **100**: arch Kconfig defines `config HZ` as a plain `int` defaulting to 100 with no choice menu, so `HZ_1000` is never consulted | `old:kernel/arch/lkl/Kconfig:116-118`; effective configs `old:artifacts/guest/lkl-systemd-completed/effective-lkl.config:191` (`CONFIG_HZ=100`), `old:config/mn-kernel.config:214` (the M:N console runtime); recorded as a known non-effect in `docs/KERNEL_LKL_KPI.md:530` |
| Idle tick | `NO_HZ_IDLE` selected by arch Kconfig and defconfig; `HIGH_RES_TIMERS` on | `old:kernel/arch/lkl/Kconfig:1-15`, `old:kernel/arch/lkl/configs/defconfig:1-3`, `old:config/mn-kernel.config:61-66` |
| Clockevent | one `CLOCK_EVT_FEAT_ONESHOT` device "lkl"; `set_next_event` passes a nanosecond delta; min delta 1 ns, max `ULONG_MAX` | `old:kernel/arch/lkl/kernel/time.c:126-151,181-185` |
| Clocksource / `sched_clock` | continuous "lkl" source (rating 499) reading a calibrated TSC line, falling back to host `time()`; rationale: scheduler, nohz and hrtimer paths read time constantly and the PS5 host `time()` is a real `clock_gettime` syscall | `old:kernel/arch/lkl/kernel/time.c:59-122,169-181`; `old:host/freebsd/shared_kernel_rt.c:649-656` |
| Host timer | dedicated timer thread per timer; arm stores an absolute ns deadline and wakes the thread; the thread waits with a timed `_umtx_op(UMTX_OP_WAIT_UINT)`, rechecks, delivers once; no application rounding, slack or minimum delay | `old:host/freebsd/shared_kernel.c:342-398`, `old:host/freebsd/shared_kernel_rt.c:659-675` |
| Cost evidence | PS5 `CLOCK_THREAD_CPUTIME_ID` sampling ≈ 2.3 µs per syscall inflated fixed stages in F192, so lease CPU-time sampling defaults off | `old:kernel/arch/lkl/kernel/cpu_acct.inc:405-423` |

### 2.2 CPU lease quanta

| Quantum | Old value | Meaning | Citation |
|---|---|---|---|
| Lease time slice | **none** | a hold ends only at the outermost put / idle; nothing preempts it | `old:kernel/arch/lkl/kernel/cpu.c:227-239`, `old:kernel/arch/lkl/kernel/cpu_lease.inc:199-260,308-319` |
| Contender spinning | compiled default 50,000 TSC (~31 µs), **configured to (0, 0) at runtime** | waiters sleep on the lease semaphore ("no spinning anywhere") | `old:kernel/arch/lkl/kernel/cpu_lease.inc:30-47`; `old:src/lkl/worker_process_ext.inc:254-265`; `ps5/KNOWN_FACTS.md:125` (#26: owner µs/turn 18.7/23.9 at spin 0 vs 29.2/35.1 at 20 µs vs 39.7/35.9 at 80 µs) |
| Handoff reservation | barge allowed after **20,000 TSC (~12.5 µs)**, at most **4** barges per wake | keeps a just-woken sleeper from being overtaken forever without idling the CPU | `old:kernel/arch/lkl/kernel/cpu_acct.inc:815-832` |
| Fiber fairness (M:N only) | return the lease to the carrier after **8 switches** or **2,000,000 TSC (~1.25 ms)** when a host sleeper waits | bounded fiber-to-fiber lease passing | `old:kernel/arch/lkl/kernel/cpu_irq.inc:105-115,137-150` |
| Kthread courtesy | due after **500,000 TSC (~313 µs, "~300 us")** of hold while a waiter exists, at `cond_resched()` only; default action `usleep_range(100, 150)`; opt-in `lkl_courtesy_lease=1` parks until the next outermost get with a **2 ms** hrtimer safety | lets a waiting syscall thread in past background kthreads (F190: 48 s of >0.66 ms holds, a third by kthreads) | `old:kernel/arch/lkl/kernel/cpu_irq.inc:154-203`, `old:kernel/arch/lkl/kernel/cpu.c:17-25`, `old:kernel/arch/lkl/kernel/cpu_lease.inc:282-284` |
| Long-hold diagnostic | `1 << 20` TSC (~0.66 ms) | measurement threshold, not a limit | `old:kernel/arch/lkl/kernel/cpu_acct.inc` (same constant as new, §3.2) |
| Idle | the idle fiber enables IRQs and parks; the carrier then releases the lease — no fixed-duration poll | | `old:kernel/arch/lkl/kernel/cpu_irq.inc:338-354` |
| Supervisor owner loop | idle wait 100 ms, shortened to 1 ms with pending service | supervisor backstop, not a Linux quantum | `old:src/lkl/worker_process.c:161-164`, `old:src/lkl/worker_process_run.inc:1481-1505` |

### 2.3 Console evidence for these values

- F190: 63,148 long holds, 104.41 s wall, of which 80.98 s (77.6%) the holder was preempted/blocked in the host despite RT
  priority (`old:ps5/README.md:22449-22460`). F191 (spinning off): 68.5% off-core (`old:ps5/README.md:22564-22575`). A lease
  hold is therefore wall time the host may stretch; no nominal quantum is a latency guarantee.
- Courtesy on console: F192 23,122 sleeps, mean 531.8 µs, longest 156.24 ms (`old:ps5/README.md:22724-22729`); F193 30,070,
  mean 779.6 µs, longest 61.97 ms (`old:ps5/README.md:22803-22805`) — the requested 100–150 µs sleep overshoots on the PS5.
- No spinning (#26) and RT supervisor threads never spinning or polling (#4) are console facts (`ps5/KNOWN_FACTS.md:65-68,125`);
  M75 adopted "no spinning anywhere" and M76's owner-turn gate was rejected for a 3–5× slower boot (`old:ps5/RUNS.tsv:75-76`).
- No PS5 timer-wake p50/p99 was ever measured; the 1000 Hz rationale was never an A/B result and never took effect (§2.1).

## 3. The in-kernel core today (`~/lkl-kernel`)

### 3.1 HZ, tick and clock

| Item | New fact | Citation |
|---|---|---|
| HZ | **100** remains the explicit shipped baseline; kernel-host Kconfig offers 100/250/300/1000. A repeated native 100/1000 comparison has been measured (§3.1), but no new HZ policy has been selected | `config/lkl-systemd.config:3-10`, `kernel/arch/lkl/Kconfig:124-150`; `artifacts/parity-a1-hzbothfix-native-comparison-slot4.json` |
| Idle tick / clockevent | unchanged: `NO_HZ_IDLE`, `HIGH_RES_TIMERS`, one-shot ns clockevent, min delta 1 ns | `kernel/arch/lkl/configs/defconfig:1-3`, `kernel/arch/lkl/Kconfig:1-14`, `kernel/arch/lkl/kernel/time.c:124-211` |
| Clocksource | unchanged TSC line; calibration from CPUID or two ≥20 ms windows agreeing within 1/1000; fallback host `time()` = `nanouptime` (a direct kernel call, no syscall) | `kernel/arch/lkl/kernel/time.c:60-118`, `kernel/arch/lkl/kernel/ext_user/vdso.c:66-222`, `core/host/host_timer.c:411-429` |
| Host timer | FreeBSD callout: `callout_reset_sbt_on(c, sbt, 0, cb, t, -1, 0)` with the ns delta converted to 32.32 sbintime; zero cancels; the callout only marks the IRQ pending, the `lkl-irq` kthread delivers it under the lease | `core/host/host_timer.c:12-18,227-337` |
| Host-side rounding | with flags 0 FreeBSD derives precision from the delta (`tc_precexp`) and, for deltas above `sbt_tickthreshold`, anchors to the last hardclock + `tick_sbt` of the **host** hz | `vendor/freebsd-src/sys/kern/kern_timeout.c:876-916` (`~/lkl-freebsd`) |
| Timed host waits | absolute ns deadline, relative sbintime per sleep (≥1 unit, capped at 2^40 ns), rechecked after wake; no fixed quantum | `core/host/host_wait.c:324-370,410-455` |

Native 11.4/HZ1000 evidence on slot 4 found a **36,216 ns cross-host-CPU TSC skew** at a timekeeping boundary:
the guest vDSO counter was 272795684469 ns while its unchanged `cycle_last` was 272795720685 ns
(`artifacts/blobbuild2-hz1000-cycle-20261114T0225Z/clock.txt:3`). The read ran on host CPU AUX 1; the next,
normal read ran on AUX 0. The vDSO's unsigned delta and 64-bit clocksource mask turned that negative difference
into a transient **2^41 ns (~36-minute) forward CLOCK_MONOTONIC value**, while a direct clock_gettime syscall
remained continuous. The 60-second wake workload originally misreported two or three >1000 ms stalls because
its elapsed-time arithmetic observed this single-read glitch, not a blocked wake
(`artifacts/parity-a1-hz1000-tier11-slot4-trial1-failure.json`,
`artifacts/blobbuild2-hz1000-vvar-20261114T0217Z/clock.txt:3-4`). The kernel and vDSO both use the
same ordered TSC source; LKL now clamps the vDSO's negative cycle delta and selects
`CLOCKSOURCE_VALIDATE_LAST_CYCLE` for the kernel timekeeper. Cross-core TSC synchronisation on PS5 is
not established, so both guards apply there too.

The vDSO had a separate **fractional-rebase drift**: each timekeeping update
truncated its TSC-to-nanosecond product while the kernel continued to use the
original calibrated anchor. The observed loss was about 49 ns/s at HZ100 and
scales to about 0.5 µs/s at HZ1000; a vDSO-derived absolute timeout could then
expire before the corresponding syscall clock reached its deadline. The
`lkl_vdso_update_vsyscall()` path now publishes the unchanged calibrated line
at each update instead of rebasing it
(`kernel/arch/lkl/kernel/ext_user/vdso.c:251-280`,
`tests/core_vdso_line_model_host.py`). The HZ comparison must use blobs built
with **both** this correction and the cross-CPU skew clamps above; the earlier
clamp-only trials are diagnostics, not comparison samples.

The combined-fix, production-packed HZ1000 and HZ100 blobs from frozen sources differing only in
`config/lkl-systemd.config` each passed a 180-second native 11.4 monotonic-clock sample: **15,530,188**
samples at HZ1000 and **16,520,435** at HZ100, with **zero >1 s jumps** in either. Concurrent eight-mode
`wake_stress` passed on both, with zero lost wakes and zero >1 s stalls; K5 qualification, HALT,
module unload and slot reset succeeded. The binary, source and config hashes are recorded in
`artifacts/parity-a1-hzbothfix-variant-builds.json`; raw VM proof and sampler logs are
`artifacts/blobbuild2-hzboth-proof-hz1000-long-20261114T0322Z/proof.json` and
`artifacts/blobbuild2-hzboth-proof-hz100-20261114T0310Z/proof.json`.

On independent slot 5, both exact accepted blob SHAs passed `clk_bracket` for
MONOTONIC, REALTIME, BOOTTIME and MONOTONIC_RAW at boot and again after ten
minutes, with zero out-of-bracket kernel readings. Ten intermediate monotonic
checks per blob also passed; boot and post-soak `timeout_early` reported zero
early timeouts and exit 0. The raw proof logs are
`artifacts/contract-vdso/hz1000-both/proof.out` and
`artifacts/contract-vdso/hz100-both/proof.out`.

Two fresh A1-native trials per tier and HZ, each with complete 49+3+4 guest checks and four
measurement phases, produced these **per-tier medians**. IRQ-lease time is milliseconds of host CPU
lease per second of idle interval; getppid is 200,000 calls; lease latency uses the unchanged
four-hog workload. The wake test reports rounds per second and the largest mode's worst wake
in milliseconds (not a median of individual wakes).

| Native tier | HZ | Idle IRQ-lease ms/s | Idle host timer callouts/s | getppid p50 / p99 µs | Lease-wait p99 ms | Wake rounds/s | Wake worst ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| 11.4 | 100 | 3.74 | 120.10 | 10.99 / 39.30 | 11.95 | 39,353 | 65.0 |
| 11.4 | 1000 | 19.50 | 1130.84 | 0.85 / 22.78 | 4.81 | 38,240 | 53.0 |
| 14.4 | 100 | 3.30 | 122.15 | 2.75 / 14.47 | 11.69 | 43,718 | 138.5 |
| 14.4 | 1000 | 7.08 | 1168.54 | 9.28 / 20.46 | 4.67 | 42,647 | 73.5 |

Every trial had zero lost or >1 s stalled wake events and K5/HALT/unload/reset exit 0.
HZ1000 increased idle host timer callouts roughly tenfold and IRQ-lease occupancy, while
guest timer softirqs stayed near 17/s on both settings with `NO_HZ_IDLE`. The p99 four-hog
lease wait improved on both tiers, while wake throughput fell slightly; getppid p50 varied
substantially even between repeated same-HZ trials. These eight samples do **not** select
a shipped HZ without reviewing timing and Ubuntu behavior. Complete phase values and
every raw trial path: `artifacts/parity-a1-hzbothfix-native-comparison-slot4.json`;
exit statuses and exclusion of the earlier clamp-only diagnostic:
`artifacts/parity-a1-hzbothfix-slot4-trials.json`.

### 3.2 CPU lease quanta

| Quantum | New value | Citation |
|---|---|---|
| Time slice | none | `kernel/arch/lkl/kernel/cpu_lease.inc:92-154,322-417` |
| Spinning | none: the spin machinery (`LKL_CPU_SPIN_TSC`, `lkl_cpu_spin_configure`) was deleted 2026-11-21; waiters sleep on `cpu.sem` ("the lease is sleepable: no spinning") | `kernel/arch/lkl/kernel/cpu_lease.inc` |
| Lease semaphore order | FIFO host semaphore (not `wakeup_one` priority order) after 1.2–21 s stalls under unequal ULE priorities | `docs/KERNEL_LKL_KPI.md:325-337`, `core/host/host_sem.c:1-26` |
| Handoff reservation | 20,000 TSC, 4 barges (identical) | `kernel/arch/lkl/kernel/cpu_acct.inc:819-829` |
| Fiber fairness | **no counterpart** (fibers and M:N carriers are deleted, plan §2.3); release instead runs runnable Linux work before giving up the lease when no waiter is registered | `kernel/arch/lkl/kernel/cpu_lease.inc:333-385,407-422` |
| Courtesy | 500,000 TSC (identical), now for **every task in process context**, syscall tasks included (v16.2); same 100–150 µs default and opt-in lease-keyed 2 ms safety | `kernel/arch/lkl/kernel/cpu_irq.inc:118-171`, `kernel/arch/lkl/kernel/cpu.c:18-26`, `kernel/kernel/sched/core.c:7290-7305` |
| Long-hold diagnostic | `1 << 20` TSC | `kernel/arch/lkl/include/asm/cpu_acct.h:590-603` |
| Lease watchdog (new) | default off; when set (50–3,600,000 ms) a 10 ms sampler declares DEAD on a growing over-threshold hold; control threads have a 10,000 ms acquisition budget | `core/entry/lease.c:1-72,164-180`, `core/entry/boot.c:426-428` |
| Idle | `idle_host_task` releases the lease and blocks on `sched_sem` (no timeout) | `kernel/arch/lkl/kernel/cpu_irq.inc:277-307`, `kernel/arch/lkl/kernel/syscalls.c:98-126` |

Native evidence for the courtesy (v16.2): `lease_wait_latency` one hog, max 85→11 ms / p99 75→4.6 ms on 14.4 and 91→11 ms /
75→5.4 ms on 11.4; four hogs max 162→23 ms (14.4), 154→20 ms (11.4); fairness ratio 1.00 (`docs/KERNEL_LKL_KPI.md:382-384`,
`artifacts/wine-hold-20261113T132216/yield/`).

## 4. Old → new, item by item

| Item | Old | New | Status |
|---|---|---|---|
| HZ | 100 effective (1000 requested, ignored) | 100 explicit, 1000 selectable, repeated native comparison measured without changing the shipped policy | **carried over** (same effective value) |
| `NO_HZ_IDLE`, `HIGH_RES_TIMERS`, ns one-shot clockevent | yes | yes | carried over |
| TSC clocksource / `sched_clock` | yes (PS5 syscall cost) | yes | carried over |
| Host timer mechanism | timer thread + timed umtx, ns deadline | callout, ns→sbintime, IRQ kthread | equivalent design; both rely on FreeBSD's own sleep/callout precision [INFERENCE: umtx timed waits also go through FreeBSD's sleepqueue callouts] |
| Lease time slice | none | none | carried over |
| No spinning | runtime (0,0) | compiled 0 + BOOT (0,0) | carried over (stronger) |
| Handoff reservation 20k TSC / 4 | yes | yes | carried over |
| Courtesy 500k TSC, 100–150 µs, opt-in 2 ms | kthreads only | all process-context tasks | carried over and extended |
| Fiber budget 8 switches / 2M TSC | M:N fibers | — | not applicable (no fibers) |
| Owner idle 100 ms / 1 ms | supervisor | — | not applicable (no supervisor owner loop) |
| Lease watchdog | — | default off | new |

## 5. What should be carried over for the PS5 target

1. **HZ 100 for the PS5 build.** Every supervisor-era console run ran at effective 100 Hz (§2.1); that is the only HZ with PS5
   evidence. Keep 100 in `config/lkl-ps5.config` (or inherit it) unless the planned 100/1000 comparison
   (`docs/KERNEL_LKL_UBUNTU_PARITY.md:190-262`) selects otherwise, and then run the same comparison on the console before
   changing the PS5 value. Correct the record that the old tree "ran 1000 Hz": it did not (`docs/KERNEL_LKL_KPI.md:530`).
2. **TSC-cycle constants unchanged.** The courtesy (500,000), reservation (20,000) and long-hold (2^20) constants are TSC
   cycles that were sized on the PS5's 1.596 GHz TSC ("~300 us"), so the PS5 build reproduces the old console timing exactly.
   On the VM tiers the same cycle counts are shorter in wall time (faster host TSC) [INFERENCE]; if identical wall-time quanta
   are wanted on every target, convert them to nanoseconds through the existing TSC calibration — a behaviour change that needs
   the `lease_wait_latency`/`lease_fairness` measurements, not a carry-over.
3. **Nothing else is missing.** No spinning, no lease time slice, cooperative courtesy at `cond_resched()`, sleeping
   contenders on a FIFO semaphore and ns one-shot timers are already in the core. The PS5 courtesy overshoot (F192/F193 mean
   0.5–0.8 ms vs 100–150 µs requested) is host timer/scheduling lateness, to be re-measured on the console from the core's
   existing `kthread_courtesy` accounting rather than compensated in code.
4. **PS5 host timer facts to respect** (from `docs/PS5_RESEARCH_ANSWERS.md` §5): the PS5 kernel's `hz` image value is 1000
   and `tick_sbt` 4294967; `callout_reset_sbt_on` takes its flags on the stack; `CLOCK_MONOTONIC` is uptime + an offset. The core's
   callout path needs no change beyond the PS5 adapter binding.
