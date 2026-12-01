#!/usr/bin/env python3
"""Run inside an SMP LKL guest with procps and stress-ng installed."""
import argparse
from collections import Counter
import json
import math
import os
from pathlib import Path
import re
import subprocess
import time


PROC = Path('/proc')
CLK_TCK = os.sysconf('SC_CLK_TCK')


def snapshot(carriers):
    now = time.monotonic()
    with (PROC / 'stat').open() as stat:
        cpu = {}
        for line in stat:
            fields = line.split()
            if not fields[0].startswith('cpu'):
                break
            cpu[fields[0]] = [int(value) for value in fields[1:9]]
    load = (PROC / 'loadavg').read_text().strip()
    task_ticks = {}
    for name, path in carriers.items():
        fields = path.read_text().rsplit(') ', 1)[1].split()
        task_ticks[name] = int(fields[11]) + int(fields[12])
    return now, cpu, load, task_ticks


def print_top():
    top = subprocess.run(['top', '-b', '-d', '1', '-n', '3', '-w', '160'],
                         check=True, text=True, capture_output=True).stdout
    print(top[top.rfind('top - '):], flush=True)


def measure(name, seconds, carriers):
    start, cpu0, load0, tasks0 = snapshot(carriers)
    time.sleep(seconds)
    end, cpu1, load1, tasks1 = snapshot(carriers)
    cpu_delta = {name: [b - a for a, b in zip(values, cpu1[name])]
                 for name, values in cpu0.items()}
    delta = cpu_delta.pop('cpu')
    elapsed = end - start
    decay = math.exp(-elapsed / 60)
    demand = (float(load1.split()[0]) - float(load0.split()[0]) * decay) / (1 - decay)
    result = dict(phase=name, seconds=elapsed, cpu_ticks=delta,
                  per_cpu_busy_pct={
                      name: 100 * (sum(ticks) - ticks[3] - ticks[4]) / elapsed / CLK_TCK
                      for name, ticks in cpu_delta.items()},
                  idle_pct=100 * delta[3] / sum(delta),
                  iowait_pct=100 * delta[4] / sum(delta),
                  busy_pct=100 * (sum(delta) - delta[3] - delta[4]) / sum(delta),
                  load_before=load0, load_after=load1,
                  active_estimate=demand,
                  carrier_pct={comm: 100 * (tasks1[comm] - old) / CLK_TCK / elapsed
                               for comm, old in tasks0.items()})
    print(json.dumps(result, sort_keys=True), flush=True)
    return result


def idle_census(report_only):
    sched_debug = Path('/sys/kernel/debug/sched/debug')
    time.sleep(max(0, 125 - time.clock_gettime(time.CLOCK_BOOTTIME)))
    start, cpu0, load0, _ = snapshot({})
    states = Counter()
    for sample in range(30):
        if sample:
            time.sleep(max(0, start + 3 * sample - time.monotonic()))
        active = []
        for path in PROC.glob('[0-9]*/task/[0-9]*/stat'):
            if path.parent.name == str(os.getpid()):
                continue
            try:
                pid_comm, rest = path.read_text().rsplit(') ', 1)
            except (FileNotFoundError, ProcessLookupError):
                continue
            pid, comm = pid_comm.split(' (', 1)
            state = rest.split(' ', 1)[0]
            if state in ('R', 'D') or comm in ('host1', 'host2', 'lkl-launcher', 'lkl-umh'):
                active.append(f'{state}:{pid}:{comm}')
        states.update(active)
        sched_uninterruptible = sum(map(int, re.findall(
            r'^\s*\.nr_uninterruptible\s*:\s*(-?\d+)', sched_debug.read_text(),
            re.MULTILINE))) if sample in (0, 14, 29) and sched_debug.exists() else None
        print(json.dumps(dict(sample=sample, tasks=active,
                              load=(PROC / 'loadavg').read_text().strip(),
                              sched_uninterruptible=sched_uninterruptible)), flush=True)
    time.sleep(max(0, start + 90 - time.monotonic()))
    end, cpu1, load1, _ = snapshot({})
    delta = [b - a for a, b in zip(cpu0['cpu'], cpu1['cpu'])]
    old, new = float(load0.split()[0]), float(load1.split()[0])
    decay = math.exp(-(end - start) / 60)
    demand = (new - old * decay) / (1 - decay)
    idle_pct = 100 * delta[3] / sum(delta)
    print(json.dumps(dict(phase='settled-idle', idle_pct=idle_pct,
                          load_before=load0, load_after=load1, active_estimate=demand,
                          task_samples=states.most_common())), flush=True)
    if not report_only and not (idle_pct >= 98 and new < 0.65 and demand < 0.55):
        raise SystemExit('settled idle load average is outside expected bounds')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stress-ng', default='stress-ng')
    parser.add_argument('--report-only', action='store_true',
                        help='record an unfixed baseline without asserting metrics')
    parser.add_argument('--per-cpu-only', action='store_true',
                        help='measure one pinned worker instead of the full idle/load gate')
    parser.add_argument('--idle-census', action='store_true',
                        help='sample task states and load after guest uptime exceeds two minutes')
    args = parser.parse_args()
    os.environ['LC_ALL'] = 'C'
    cpu_count = len(os.sched_getaffinity(0))
    if cpu_count < 2:
        raise SystemExit('SMP guest required')
    if args.idle_census:
        idle_census(args.report_only)
        return 0
    if args.per_cpu_only:
        target = max(os.sched_getaffinity(0))
        cmd = ['taskset', '-c', str(target), args.stress_ng, '--cpu', '1',
               '--cpu-method', 'int64', '--timeout', '11s', '--metrics-brief']
        with subprocess.Popen(cmd) as run:
            time.sleep(2)
            result = measure('pinned', 7, {})
            if run.poll() is not None or run.wait(timeout=8) != 0:
                raise SystemExit('pinned stress-ng did not complete the measurement')
        busy = result['per_cpu_busy_pct']
        pinned = busy.pop(f'cpu{target}')
        if not args.report_only and not (75 <= pinned <= 125 and max(busy.values()) <= 20):
            raise SystemExit('CPU time was not attributed to the pinned worker CPU')
        return 0
    carriers = {}
    for path in PROC.glob('[0-9]*/comm'):
        try:
            name = path.read_text().strip()
        except (FileNotFoundError, ProcessLookupError):
            continue
        if name.startswith('idle_host/'):
            carriers[name] = path.with_name('stat')
    print(f'CPUs={cpu_count} USER_HZ={CLK_TCK} carriers={sorted(carriers)}', flush=True)
    print_top()
    # Do not run top or other observers within the idle load sample.
    time.sleep(6)
    idle = measure('idle', 25, carriers)
    workers = cpu_count // 2
    with subprocess.Popen([args.stress_ng, '--cpu', str(workers), '--cpu-method',
                           'int64', '--timeout', '22s', '--metrics-brief']) as run:
        time.sleep(2)
        print_top()
        busy = measure('cpu', 15, carriers)
        if run.poll() is not None:
            raise SystemExit('stress-ng exited during measurement')
        if run.wait(timeout=10) != 0:
            raise SystemExit('stress-ng failed')
    if not args.report_only:
        expected_busy = 100 * workers / cpu_count
        if not (idle['idle_pct'] >= 98 and
                abs(sum(idle['cpu_ticks']) / idle['seconds'] /
                    (cpu_count * CLK_TCK) - 1) <= 0.08 and
                max(idle['carrier_pct'].values(), default=0) < 2 and
                max(busy['carrier_pct'].values(), default=0) < 2 and
                abs(busy['busy_pct'] - expected_busy) <= 8 and
                idle['active_estimate'] < 1.5 and
                busy['active_estimate'] >= workers / 2):
            raise SystemExit('SMP idle CPU accounting is outside expected bounds')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
