#!/usr/bin/env python3
"""Runs fixtures/net_proc_diag.py on the workstation's NATIVE Linux: the fixture's expectations (row format, header lines, state numbers, inet_diag message layout,
bytecode filter) are the reference behaviour the LKL host-socket views must match, so the fixture itself must pass here.  The same script runs in the LKL guest."""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    if not os.path.exists('/proc/net/tcp'):
        print(json.dumps({'test': 'net_proc_diag_host', 'skipped': 'no /proc/net/tcp', 'ok': True}))
        return 0
    result = subprocess.run([sys.executable, os.path.join(ROOT, 'fixtures/net_proc_diag.py'), '--allow-missing-diag'], capture_output=True, text=True, timeout=120)
    ok = result.returncode == 0 and 'NET_PROC_DIAG_RESULT PASS' in result.stdout
    print(json.dumps({'test': 'net_proc_diag_host', 'exit': result.returncode, 'checks': result.stdout.count('\nok ') + result.stdout.startswith('ok '),
                      'tail': result.stdout.strip().splitlines()[-3:], 'ok': ok}))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
