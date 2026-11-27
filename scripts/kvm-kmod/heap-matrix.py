#!/usr/bin/env python3
"""VM-only executable malloc size matrix; owns slot1 and preserves JSON evidence."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'scripts/kvm-kmod.py'
PREFIX = '/home/builder/lkl-kernel/scripts/kvm-kmod/fixtures/heap_exec'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tier', choices=('11', '14'), required=True)
    parser.add_argument('--blob-allocation', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.blob_allocation < 1:
        parser.error('blob allocation must be positive')
    rows = []

    def call(action, *extra, probe=None):
        result = subprocess.run([sys.executable, str(HARNESS), action, '--slot', '1', *extra], capture_output=True, text=True)
        if result.stderr:
            print(result.stderr, end='', file=sys.stderr)
        row = json.loads(result.stdout)
        row['harness_exit_status'] = result.returncode
        if probe is not None:
            row['probe'] = probe
        rows.append(row)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps({'tier': args.tier, 'blob_allocation': args.blob_allocation, 'records': rows}, indent=2) + '\n')
        print(json.dumps(row), flush=True)
        if probe is not None and row.get('panic_detected'):
            assert result.returncode == 1 and row['recovery'] and not row['timed_out'], row
            assert row['dumps']['exit_status'] == 0 and row['dumps']['archive'], row
        else:
            assert result.returncode == 0 and row['exit_status'] == 0 and not row['timed_out'], row
        return row

    call('up', '--tier', args.tier)
    cases = [(args.blob_allocation, 0), (16, 0), (4096, 0), (65536, 0)]
    if args.tier == '14':
        cases += [(16, 1), (4096, 1)]
    for size, api in cases:
        call('sync', 'scripts/kvm-kmod/fixtures/heap_exec')
        call('run', '--', f'make -C {PREFIX} clean && make -C {PREFIX} LKL_CORE_TEST=1 HEAP_EXEC_SIZE={size} HEAP_USE_EXEC_API={api} && sync')
        probe = {'bytes': size, 'allocator': 'malloc_exec' if api else 'malloc', 'm_exec': args.tier == '14'}
        loaded = call('run', '--', f'kldload {PREFIX}/klkl_heap_exec.ko', probe=probe)
        if not loaded.get('panic_detected'):
            call('run', '--', 'kldunload klkl_heap_exec')
        call('run', '--', 'uptime; dumpon -l')
    call('down')
    call('reset')


if __name__ == '__main__':
    main()
