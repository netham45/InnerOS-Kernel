#!/usr/bin/env python3
"""Run inside an SMP LKL guest with procps and stress-ng installed."""
import argparse
import json
import math
import os
from pathlib import Path
import subprocess
import time


PROC = Path('/proc')
CLK_TCK = os.sysconf('SC_CLK_TCK')


def snapshot(carriers):
    now = time.monotonic()
    with (PROC / 'stat').open() as stat:
        cpu = [int(value) for value in stat.readline().split()[1:9]]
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
    delta = [b - a for a, b in zip(cpu0, cpu1)]
    elapsed = end - start
    decay = math.exp(-elapsed / 60)
    demand = (float(load1.split()[0]) - float(load0.split()[0]) * decay) / (1 - decay)
    result = dict(phase=name, seconds=elapsed, cpu_ticks=delta,
                  idle_pct=100 * delta[3] / sum(delta),
                  iowait_pct=100 * delta[4] / sum(delta),
                  busy_pct=100 * (sum(delta) - delta[3] - delta[4]) / sum(delta),
                  load_before=load0, load_after=load1,
                  active_estimate=demand,
                  carrier_pct={comm: 100 * (tasks1[comm] - old) / CLK_TCK / elapsed
                               for comm, old in tasks0.items()})
    print(json.dumps(result, sort_keys=True), flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stress-ng', default='stress-ng')
    parser.add_argument('--report-only', action='store_true',
                        help='record an unfixed baseline without asserting metrics')
    args = parser.parse_args()
    os.environ['LC_ALL'] = 'C'
    cpu_count = len(os.sched_getaffinity(0))
    if cpu_count < 2:
        raise SystemExit('SMP guest required')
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
