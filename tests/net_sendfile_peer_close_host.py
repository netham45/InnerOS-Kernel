#!/usr/bin/env python3
"""Runs fixtures/net_sendfile_peer_close.py on the workstation's NATIVE Linux: the reference behaviour the LKL guest must match."""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
result = subprocess.run([sys.executable, os.path.join(ROOT, 'fixtures/net_sendfile_peer_close.py')], capture_output=True, text=True, timeout=180)
ok = result.returncode == 0 and 'NET_SENDFILE_PEER_CLOSE_RESULT PASS' in result.stdout
print(json.dumps({'test': 'net_sendfile_peer_close_host', 'exit': result.returncode, 'checks': sum(1 for l in result.stdout.splitlines() if l.startswith('ok ')),
                  'tail': result.stdout.strip().splitlines()[-1:], 'ok': ok}))
sys.exit(0 if ok else 1)
