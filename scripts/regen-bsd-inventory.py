#!/usr/bin/env python3
"""Regenerate the BSD interface inventory for the exact Git index and stage the result.

Run from the repository root after staging a slice that moved inventoried source lines, KPI text or
interfaces:
    python3 scripts/regen-bsd-inventory.py
It freezes the index (scripts/freeze-staged-source.py) into build/bsd-regen-<pid>/source, runs
tools/bsd-iface-inventory.py there (writes artifacts/bsd-interface-inventory.json and
docs/BSD_INTERFACE_INVENTORY.md), rewrites the checkpoint delta's `source` lines and
`current_inventory_sha256` from the regenerated inventory (the proof tests compare both), stages the
three files with `git update-index --cacheinfo` (the worktree is not touched) and deletes the frozen
tree. It never invents interface IDs: a NEW or REMOVED ID still needs its own native proof and delta
entry, and the script reports the set difference instead of papering over it.
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DELTA = 'artifacts/bsd-interface-v163-checkpoint-delta.json'
INVENTORY = 'artifacts/bsd-interface-inventory.json'
DOC = 'docs/BSD_INTERFACE_INVENTORY.md'


def rewrite_delta(delta, inventory, inventory_bytes):
    """Return (new_delta, ids_whose_source_line_moved, delta_ids_missing_from_the_inventory)."""
    current = {entry['id']: entry for entry in inventory['entries']}
    recorded = {entry['id']: entry for entry in delta['entries']}
    retired = sorted(set(recorded) - set(current))
    out = json.loads(json.dumps(delta))
    changed = []
    for record in out['entries']:
        entry = current.get(record['id'])
        if entry is None:
            continue
        sites = entry['sites'] or entry['excluded_name_joins']
        source = f"{sites[0]['path']}:{sites[0]['line']}"
        if record['source'] != source:
            record['source'] = source
            changed.append(record['id'])
    out['current_inventory_sha256'] = hashlib.sha256(inventory_bytes).hexdigest()
    return out, changed, retired


def main():
    work = ROOT / 'build' / f'bsd-regen-{os.getpid()}'
    try:
        subprocess.run([sys.executable, str(ROOT / 'scripts/freeze-staged-source.py'), '--output', str(work / 'source')],
                       cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
        frozen = work / 'source'
        subprocess.run([sys.executable, 'tools/bsd-iface-inventory.py'], cwd=frozen, check=True, stdout=subprocess.DEVNULL)
        inventory_bytes = (frozen / INVENTORY).read_bytes()
        inventory = json.loads(inventory_bytes)
        staged_delta = subprocess.run(['git', 'show', ':' + DELTA], cwd=ROOT, check=True, capture_output=True, text=True).stdout
        delta, changed, retired = rewrite_delta(json.loads(staged_delta), inventory, inventory_bytes)
        if retired:
            print('delta lists IDs absent from the regenerated inventory (retired?): %s' % retired, file=sys.stderr)
            return 1
        delta_text = json.dumps(delta, indent=2) + '\n'
        files = {INVENTORY: inventory_bytes, DOC: (frozen / DOC).read_bytes(), DELTA: delta_text.encode()}
        for path, data in files.items():
            blob = subprocess.run(['git', 'hash-object', '-w', '--stdin'], cwd=ROOT, input=data, check=True, capture_output=True).stdout.decode().strip()
            mode = subprocess.run(['git', 'ls-files', '-s', path], cwd=ROOT, capture_output=True, text=True).stdout.split()
            subprocess.run(['git', 'update-index', '--add', '--cacheinfo', f'{mode[0] if mode else "100644"},{blob},{path}'], cwd=ROOT, check=True)
        print('regenerated: %d interfaces, %d delta source lines fixed' % (len(inventory['entries']), len(changed)))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
