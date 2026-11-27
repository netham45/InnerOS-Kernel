#!/usr/bin/env python3
"""Host test of scripts/slot_owner_guard.py: only the recorded owner passes; missing record / slot / other owner / garbage refuse."""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'scripts'))
import slot_owner_guard as guard  # noqa: E402

failures = []


def expect(name, got, want):
    if got != want:
        failures.append(f'{name}: got {got!r} want {want!r}')


with tempfile.TemporaryDirectory() as tmp:
    record = Path(tmp) / 'owners.json'
    expect('missing record', guard.check(4, 'HostOps', record)[0], False)
    record.write_text(json.dumps({'4': 'HostOps', '1': 'WaylandBridge'}))
    expect('own slot', guard.check(4, 'HostOps', record)[0], True)
    expect('lent slot', guard.check(1, 'HostOps', record)[0], False)
    expect('unlisted slot', guard.check(6, 'HostOps', record)[0], False)
    record.write_text('[1, 2]')
    expect('not an object', guard.check(4, 'HostOps', record)[0], False)
    record.write_text('{broken')
    expect('garbage', guard.check(4, 'HostOps', record)[0], False)
    record.write_text(json.dumps({'4': 'HostOps'}))
    for slot, owner, rc in ((4, 'HostOps', 0), (4, 'Other', 3), (1, 'HostOps', 3)):
        run = subprocess.run([sys.executable, str(ROOT / 'scripts/slot_owner_guard.py'), str(slot), owner, '--record', str(record)], capture_output=True, text=True)
        expect(f'cli {slot} {owner}', run.returncode, rc)
print(json.dumps({'test': 'slot_owner_guard_host', 'failures': failures, 'ok': not failures}))
sys.exit(1 if failures else 0)
