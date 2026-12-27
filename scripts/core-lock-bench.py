#!/usr/bin/env python3
"""Ten guest threads on one short lock, in the core VM: fixtures/lock_bench.c on an explicitly selected blob.  Run it on two blobs to compare them.

    core-lock-bench.py --slot N --smp 8 --ncpus 8 --blob BLOB --output FILE
"""
import importlib.util
import json
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_lock_bench', ROOT / 'scripts/core-k2.py')
qualification = importlib.util.module_from_spec(spec)
spec.loader.exec_module(qualification)
qualification.ASM_FIXTURES = ()
qualification.C_FIXTURES = ('kmod_init', 'lock_bench')


def exercise(q):
    pid = q.spawn('lock-bench-spawn', q.fixture_dir_linux + '/lock_bench-linux')
    deadline = time.monotonic() + 300
    while True:
        q.logs('lock-bench-console')
        rows = [r for r in qualification.objects(q.console_text) if r.get('fixture') == 'lock_bench']
        q.check('lock-bench-health', all(r.get('ok') is True for r in rows), rows)
        if any(r.get('event') == 'done' for r in rows):
            break
        q.check('lock-bench-ends', time.monotonic() < deadline, rows)
        time.sleep(2)
    q.wait('lock-bench-wait', pid, expected_status=0)
    for row in {r.get('name', 'done'): r for r in rows}.values():
        print(json.dumps(row))


if __name__ == '__main__':
    if not any(arg == '--blob' or arg.startswith('--blob=') for arg in sys.argv[1:]):
        raise SystemExit('An explicit --blob is required.')
    raise SystemExit(qualification.Qualification('lock-bench').execute(exercise))
