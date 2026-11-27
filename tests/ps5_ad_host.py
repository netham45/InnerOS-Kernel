#!/usr/bin/env python3
"""Run PS5 adapter package host tests, the console netprobe, and the bridge/presenter integration test. Pass --no-mutants to skip packages' mutation passes."""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGES = ['wait', 'thread1', 'thread2', 'fpu', 'gdt', 'ldt', 'signal', 'fdnet', 'bridgenet', 'shmkq', 'shmmap', 'netprobe', 'bridge_presenter']
SCRIPTS = {'netprobe': 'tests/ps5_netprobe_host.py',
           'bridge_presenter': 'tests/ps5_bridge_presenter_host.py'}  # other packages: tests/ps5_ad_<pkg>_host.py


def main():
    extra = [a for a in sys.argv[1:] if a == '--no-mutants']
    failed = []
    for pkg in PACKAGES:
        r = subprocess.run([sys.executable, str(ROOT / SCRIPTS.get(pkg, f'tests/ps5_ad_{pkg}_host.py')), *extra], capture_output=True, text=True)
        tail = (r.stdout.strip().splitlines() or r.stderr.strip().splitlines() or [''])[-1][:160]
        print(f'{pkg}: exit {r.returncode} {tail}')
        if r.returncode:
            failed.append(pkg)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
