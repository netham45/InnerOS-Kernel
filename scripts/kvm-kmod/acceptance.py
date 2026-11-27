#!/usr/bin/env python3
"""Explicit VM-only hello/load/unload and deliberate-panic acceptance, slot1."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'scripts/kvm-kmod.py'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tier', choices=('11', '14'), required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    records = []
    def call(action, *extra, panic=False, probe=False):
        command = [sys.executable, str(HARNESS), action, '--slot', '1', *extra]
        result = subprocess.run(command, capture_output=True, text=True, check=False)
        print(result.stdout, end='', flush=True)
        if result.stderr:
            print(result.stderr, file=sys.stderr, end='', flush=True)
        row = json.loads(result.stdout)
        row['harness_exit_status'] = result.returncode
        records.append(row)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps({'tier':args.tier,'records':records}, indent=2)+'\n')
        if panic or (probe and row.get('panic_detected')):
            assert result.returncode == 1, row
            assert row['panic_detected'] and row['recovery'], row
            assert not row['timed_out'], row
            assert row['dumps']['exit_status'] == 0 and row['dumps']['archive'], row
            assert any('/vmcore.' in path for path in row['dumps']['files']), row
        else:
            assert result.returncode == 0 and row['exit_status'] == 0 and not row['timed_out'], row
        return row
    call('up', '--tier', args.tier)
    call('sync', 'scripts/kvm-kmod/fixtures')
    call('kmod-build', 'scripts/kvm-kmod/fixtures/hello')
    prefix = '/home/builder/lkl-kernel/scripts/kvm-kmod/fixtures'
    call('run', '--', f'kldload {prefix}/hello/klkl_hello.ko && kldstat -n klkl_hello && kldunload klkl_hello')
    call('run', '--', f'su -m builder -c "make -C {prefix}/panic LKL_CORE_TEST=1"')
    call('run', '--', f'kldload {prefix}/panic/klkl_panic.ko', panic=True)
    call('run', '--', 'uptime; dumpon -l; test -f /usr/src/sys/conf/kmod.mk')
    # A panic can lose recently synced files that have not reached disk.
    call('sync', 'scripts/kvm-kmod/fixtures')
    call('run', '--', f'su -m builder -c "make -C {prefix}/heap_exec LKL_CORE_TEST=1"')
    heap = call('run', '--', f'kldload {prefix}/heap_exec/klkl_heap_exec.ko', probe=True)
    if not heap.get('panic_detected'):
        call('run', '--', 'kldunload klkl_heap_exec')
    call('run', '--', 'uptime; dumpon -l')
    call('down')
    call('reset')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
