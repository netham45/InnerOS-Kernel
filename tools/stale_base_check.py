#!/usr/bin/env python3
"""Refuse to land a staged tree over a HEAD that moved on (the 398765bcf regression: a slice staged on an older base was copied file-by-file over a HEAD
that had since changed the same files, silently reverting 19d033ef9 (VT console default), 1e886f4f0 (gpu resource table) and 0d9d6c97a (ia32 TLS hint)).

usage: stale_base_check.py --base BASE --head HEAD STAGED_ROOT   [--files LIST]
  For every staged file whose content differs from HEAD's, HEAD's version must still equal BASE's; otherwise copying it would overwrite upstream work
  (either a pure revert of what HEAD changed, or a file both sides edited): it is reported and the exit status is 1 (3-way merge it first: git merge-file).
  Files absent from STAGED_ROOT are not examined.  Exit 0 = every changed file is safe to copy."""
import argparse
import subprocess
import sys
from pathlib import Path


def blob(rev, path):
    r = subprocess.run(['git', 'show', f'{rev}:{path}'], capture_output=True)
    return r.stdout if r.returncode == 0 else None


def check(base, head, staged, files=None):
    staged = Path(staged)
    if files is None:
        files = sorted(str(p.relative_to(staged)) for p in staged.rglob('*') if p.is_file() and '.git/' not in str(p))
    bad = []
    for f in files:
        mine = (staged / f).read_bytes()
        b = blob(base, f)
        h = blob(head, f)
        if mine == h:
            continue                      # landing it changes nothing
        if h != b:
            bad.append(f)                 # HEAD moved on from BASE and the staged copy differs from HEAD: a pure revert (staged == BASE) or a double edit that needs a merge
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--base', required=True)
    ap.add_argument('--head', required=True)
    ap.add_argument('--files')
    ap.add_argument('staged')
    a = ap.parse_args()
    files = Path(a.files).read_text().split() if a.files else None
    bad = check(a.base, a.head, a.staged, files)
    for f in bad:
        print('STALE-BASE', f)
    print('stale_base_check:', len(bad), 'file(s) need a merge')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
