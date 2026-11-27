#!/usr/bin/env python3
"""Compare forwarder-stamped BusyBox lifecycle segments and work counts.

Stamps are collector forwarding times, NOT source timings; this is a coarse
historical comparison and cannot establish per-function attribution.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

STAMP = re.compile(r'^\[(\d+) ms\]')


def summarize(path):
    begin = end = None
    events = []
    counts = Counter()
    for line in Path(path).read_text(errors='replace').splitlines():
        match = STAMP.match(line)
        if not match:
            continue
        ms = int(match.group(1))
        if ' BEGIN ' in line and begin is None:
            begin = ms
        if ' EXIT ' in line:
            end = ms
        marker = line.find('RUNTIME {')
        if marker < 0:
            continue
        try:
            obj = json.loads(line[marker + len('RUNTIME '):])
        except json.JSONDecodeError:
            continue
        event = obj.get('event', '')
        counts[event] += 1
        if event in ('linux_process_ext_user_child', 'linux_process_ext_user_exit',
                     'linux_process_resources_reclaimed', 'native_runner_lifecycle',
                     'linux_process_runtime_stop'):
            events.append((ms, event, obj.get('guest_pid', obj.get('pid')),
                           obj.get('action', '')))
        if event == 'linux_process_runtime_stop':
            counts.update({key: obj[key] for key in
                           ('forks', 'execs', 'page_fetch_callbacks') if key in obj})
        if event == 'persistent_shared_alias_counts':
            counts['control_requests'] += obj.get('control_requests', 0)
    if begin is None or end is None:
        raise ValueError(f'{path}: missing BEGIN or EXIT')
    segments = Counter()
    for (a, event, _, _), (b, next_event, _, _) in zip(events, events[1:]):
        segments[f'{event} -> {next_event}'] += b - a
    return {'path': str(path), 'wall_ms': end - begin,
            'counts': dict(counts), 'segments_ms': dict(segments)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('logs', nargs='+', type=Path)
    args = parser.parse_args()
    for path in args.logs:
        print(json.dumps(summarize(path), sort_keys=True))


if __name__ == '__main__':
    main()
