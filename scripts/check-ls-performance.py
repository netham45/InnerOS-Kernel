#!/usr/bin/env python3
"""Check translated `ls -R /usr` wall time against the recorded native run."""

import json
from pathlib import Path
import re
import sys

if len(sys.argv) != 3:
    print(f"usage: {sys.argv[0]} NATIVE_TIME_LOG TRANSLATED_LOG", file=sys.stderr)
    raise SystemExit(2)

native_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
guest_text = Path(sys.argv[2]).read_text(encoding="utf-8", errors="replace")
native_match = re.search(r"(?m)^real\s+([0-9]+(?:\.[0-9]+)?)\s*$", native_text)
guest_match = re.search(r"(?m)^LKL_LS_SECONDS=([0-9]+(?:\.[0-9]+)?)\s*$", guest_text)
if native_match is None or guest_match is None:
    print("ls performance timing marker missing", file=sys.stderr)
    raise SystemExit(1)

native = float(native_match.group(1))
guest = float(guest_match.group(1))
if native <= 0:
    print("native ls timing is not positive", file=sys.stderr)
    raise SystemExit(1)
ratio = guest / native
passed = ratio <= 5.0
print(json.dumps({
    "event": "ls_recursive_performance",
    "native_seconds": native,
    "translated_seconds": guest,
    "ratio": round(ratio, 3),
    "limit": 5.0,
    "passed": passed,
}, sort_keys=True, separators=(",", ":")))
print("| workload | native s | translated s | ratio | target |")
print("|---|---:|---:|---:|---:|")
print(f"| ls -R /usr | {native:.3f} | {guest:.3f} | {ratio:.3f}x | <=5x |")
raise SystemExit(0 if passed else 1)
