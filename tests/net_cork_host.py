#!/usr/bin/env python3
"""Runs fixtures/net_cork.py on the workstation's NATIVE Linux: the reference behaviour the LKL guest must match.
A failure is never opaque: the JSON line carries every FAIL line of the fixture (name + detail), and the fixture's whole stdout/stderr goes to this test's stderr, so the frozen
suite's .stderr file names the failing subcase (a gate once failed with only `NET_CORK_RESULT FAIL fails=1` retained)."""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
result = subprocess.run([sys.executable, os.path.join(ROOT, 'fixtures/net_cork.py')], capture_output=True, text=True, timeout=180)
ok = result.returncode == 0 and 'NET_CORK_RESULT PASS' in result.stdout
lines = result.stdout.splitlines()
print(json.dumps({'test': 'net_cork_host', 'exit': result.returncode, 'checks': sum(1 for l in lines if l.startswith('ok ')),
                  'failed': [l for l in lines if l.startswith('FAIL ')], 'tail': lines[-1:], 'ok': ok}))
if not ok:
    sys.stderr.write(result.stdout + '\n--- fixture stderr ---\n' + result.stderr)
sys.exit(0 if ok else 1)
