#!/usr/bin/env python3
"""Parse bounded HP1 records without treating parallel lanes as additive wall time."""
import argparse
from collections import defaultdict
from pathlib import Path
import re


def fields(line):
    return dict(token.split('=', 1) for token in line.split() if '=' in token)


def parse(path):
    legends, processes, counters, lanes, environments, syscalls, waits = {}, {}, defaultdict(
        lambda: [0, 0, 0, 0]), [], [], {}, defaultdict(list)
    for text in Path(path).read_text(errors='replace').splitlines():
        marker = text.find('HP1_')
        if marker < 0:
            marker = text.find('HP1 pid=')
        if marker < 0:
            continue
        line = text[marker:]
        if len(line) >= 1000:
            raise ValueError(f'oversize instrumentation record ({len(line)} bytes)')
        label = line.split()[0]
        values = fields(line)
        if label == 'HP1_LEGEND':
            legends[int(values['id'])] = (values['class'], values['source'])
        elif label == 'HP1_PROCESS':
            processes[int(values['pid'])] = {k: int(v) for k, v in
                values.items() if k != 'pid'}
        elif label == 'HP1_SYSCALL':
            syscalls[int(values['pid'])] = [
                tuple(map(int, token.split(':'))) for token in line.split()
                if re.fullmatch(r'\d+:\d+:\d+', token)]
        elif label == 'HP1_WAIT':
            waits[int(values['pid'])].append({
                key: int(value) for key, value in values.items() if key != 'pid'})
        elif label == 'HP1_ENV':
            environments.append(values)
        elif label == 'HP1_LANE':
            lanes.append(values)
        elif label == 'HP1':
            pid = int(values['pid'])
            for token in line.split():
                if not re.match(r'^\d+:\d+:\d+:\d+:\d+$', token):
                    continue
                bucket, count, self_cycles, inclusive, maximum = map(int,
                    token.split(':'))
                key = (pid, values['lane'], bucket)
                row = counters[key]
                row[0] += count
                row[1] += self_cycles
                row[2] += inclusive
                row[3] = max(row[3], maximum)
    return legends, processes, counters, lanes, environments, syscalls, waits


def critical_process_intervals(processes, waits):
    """Partition PID 1's interval; bucket scopes are not exclusive."""
    root = processes.get(1)
    if not root or not root['first_ns'] or not root['exit_ns']:
        return {}
    totals = defaultdict(int)

    def walk(pid, begin, end, ancestry):
        if pid in ancestry:
            raise ValueError('child-wait cycle')
        cursor = begin
        for interval in sorted(waits[pid], key=lambda item: item['begin_ns']):
            first = max(cursor, interval['begin_ns'])
            last = min(end, interval['end_ns'])
            if last <= first:
                continue
            totals[pid] += first - cursor
            child = interval['child']
            if child not in processes or processes[child]['parent'] != pid:
                matches = [(item['exit_ns'], candidate) for candidate, item
                           in processes.items() if item['parent'] == pid and
                           item['first_ns'] <= last and item['exit_ns'] >= first and
                           abs(item['exit_ns'] - last) <= 10_000_000]
                child = max(matches)[1] if matches else None
            if child is not None and child in processes and child not in ancestry:
                child_first = max(first, processes[child]['first_ns'])
                child_end = min(last, processes[child]['exit_ns'])
                if child_end > child_first:
                    totals[pid] += child_first - first
                    walk(child, child_first, child_end, ancestry | {pid})
                    totals[pid] += last - child_end
                else:
                    totals[pid] += last - first
            else:
                totals[pid] += last - first
            cursor = last
        totals[pid] += end - cursor

    walk(1, root['first_ns'], root['exit_ns'], set())
    assert sum(totals.values()) == root['exit_ns'] - root['first_ns']
    return totals


def report(path):
    legends, processes, counters, lanes, environments, syscalls, waits = parse(path)
    if not counters:
        raise ValueError('no HP1 bucket records')
    freq = next((int(env['tsc_freq']) for env in environments
                 if env.get('tsc_errno') == '0' and int(env['tsc_freq'])), 0)
    print(f'source={path} tsc_freq={freq} process_count={len(processes)}')
    if not freq:
        print('TSC frequency unavailable: times remain in cycles')
    root = processes.get(1)
    if root:
        print('T2 process intervals (source-stamped; NOT an exclusive child-wait DAG):')
        for pid, values in sorted(processes.items(),
                                  key=lambda row: row[1]['first_ns']):
            first, exit_ns = values['first_ns'], values['exit_ns']
            print(f'  pid={pid} parent={values["parent"]} first_ns={first}'
                  f' exit_ns={exit_ns} lifetime_ms={(exit_ns-first)/1e6:.3f}'
                  if first and exit_ns else f'  pid={pid} incomplete={values}')
    for pid, intervals in sorted(waits.items()):
        wait_ns = sum(max(0, item['end_ns'] - item['begin_ns'])
                      for item in intervals)
        children = sorted({item['child'] for item in intervals
                           if item['child'] > 0 and item['child'] in processes})
        print(f'  pid={pid} wait_count={len(intervals)}'
              f' wait_ms={wait_ns/1e6:.3f} observed_children={children}')
    critical = critical_process_intervals(processes, waits)
    if critical:
        print('T2 source-stamped critical process partition (bucket timing'
              ' within each interval remains unassigned):')
        root_ns = processes[1]['exit_ns'] - processes[1]['first_ns']
        for pid, duration in sorted(critical.items(), key=lambda item: -item[1]):
            print(f'  pid={pid} critical_ms={duration/1e6:.3f}'
                  f' pct_root={duration*100/root_ns:.2f}%')
    totals = defaultdict(lambda: [0, 0, 0, 0])
    for (_, _, bucket), row in counters.items():
        dest = totals[bucket]
        dest[0] += row[0]
        dest[1] += row[1]
        dest[2] += row[2]
        dest[3] = max(dest[3], row[3])
    print('T1 observed bucket self (parallel process/thread lanes NOT additive on wall):')
    for rank, (bucket, row) in enumerate(sorted(totals.items(),
             key=lambda item: -item[1][1])[:25], 1):
        classification, source = legends.get(bucket, ('UNKNOWN', 'UNKNOWN'))
        ms = (row[1] * 1000 / freq) if freq else 0
        print(f'  {rank} {bucket} {source} {classification} count={row[0]}'
              f' self_ms={ms:.3f} self_cycles={row[1]}'
              f' incl_cycles={row[2]} max_cycles={row[3]}')
    print('Top Linux syscall numbers by source-stamped LKL time per process:')
    for pid, entries in sorted(syscalls.items()):
        print('  pid=' + str(pid) + ' ' +
              ' '.join(f'{number}:{count}:{cycles*1000/freq:.3f}ms'
                       for number, count, cycles in entries) if freq
              else f'  pid={pid} cycles={entries}')
    print('T3 independent lanes:')
    for lane in lanes:
        print('  ' + ' '.join(f'{key}={value}' for key, value in lane.items()))
    print('T4 source fingerprints:')
    for env in environments:
        print('  ' + ' '.join(f'{key}={value}' for key, value in env.items()))
    if root and freq and root['first_ns'] and root['exit_ns']:
        wall = root['exit_ns'] - root['first_ns']
        owner = sum(row[1] for (pid, lane, _), row in counters.items()
                    if pid == 1 and lane == 'owner')
        driver = sum(row[1] for (pid, lane, _), row in counters.items()
                     if pid == 1 and lane == 'driver')
        lower = min(wall, max(owner, driver) * 1_000_000_000 / freq)
        print(f'Conservative root-lane observed lower bound={100*lower/wall:.2f}%'
              ' (NOT whole-boot critical-path coverage: child-wait DAG unavailable)')
    else:
        print('Whole-boot critical-path coverage unavailable')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    report(parser.parse_args().log)
