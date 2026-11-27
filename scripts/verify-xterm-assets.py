#!/usr/bin/env python3
"""Verify browser/QR assets against their entries in sources.lock."""

import hashlib
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
locks = [
    json.loads((ROOT / "sources.lock.json").read_text())[name]
    for name in ("xterm", "xterm_fit", "qrcodegen")
]
failed = False
count = 0
for lock in locks:
    for relative, expected in sorted(lock["vendored"].items()):
        path = ROOT / relative
        actual = (hashlib.sha256(path.read_bytes()).hexdigest()
                  if path.is_file() else None)
        if actual != expected:
            print(f"VENDORED_ASSET_MISMATCH path={relative} "
                  f"expected={expected} actual={actual}", file=sys.stderr)
            failed = True
        count += 1
print(f"VENDORED_ASSETS versions={','.join(lock['version'] for lock in locks)} "
      f"files={count} status={'fail' if failed else 'pass'}")
sys.exit(1 if failed else 0)
