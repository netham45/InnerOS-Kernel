#!/usr/bin/env python3
"""Runs fixtures/net_epoll_race.py on the workstation's NATIVE Linux: the reference behaviour the LKL guest must match."""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
result = subprocess.run([sys.executable, os.path.join(ROOT, 'fixtures/net_epoll_race.py'), '600', '6'], capture_output=True, text=True, timeout=300)
ok = result.returncode == 0 and 'NET_EPOLL_RACE_RESULT PASS' in result.stdout
print(json.dumps({'test': 'net_epoll_race_host', 'exit': result.returncode, 'modes': sum(1 for l in result.stdout.splitlines() if 'failures=0' in l and 'pairs=' in l),
                  'tail': result.stdout.strip().splitlines()[-1:], 'ok': ok}))
sys.exit(0 if ok else 1)
