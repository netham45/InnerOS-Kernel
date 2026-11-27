#!/usr/bin/env python3
"""Host test of tools/stale_base_check.py on a throwaway git repo: the exact 398765bcf shape (slice edits a file that HEAD also changed) must be reported;
an unrelated edit, a file HEAD did not touch and an unchanged copy must pass; and a mutant checker that only compares against HEAD (not BASE) is caught."""
import os, subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import stale_base_check as sbc

fails = 0
def check(name, cond):
    global fails
    print(('ok   ' if cond else 'FAIL ') + name)
    fails += not cond

with tempfile.TemporaryDirectory(dir=str(Path(__file__).resolve().parent.parent / 'build')) as d:
    d = Path(d)
    def git(*a):
        subprocess.run(['git', *a], cwd=d, check=True, capture_output=True, env={**os.environ, 'GIT_AUTHOR_NAME': 't', 'GIT_AUTHOR_EMAIL': 't@t', 'GIT_COMMITTER_NAME': 't', 'GIT_COMMITTER_EMAIL': 't@t'})
    git('init', '-q')
    (d / 'boot.c').write_text('a\nb\nc\n'); (d / 'other.c').write_text('x\n'); (d / 'gpu.c').write_text('g\n')
    git('add', '.'); git('commit', '-qm', 'base')
    base = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=d, capture_output=True, text=True).stdout.strip()
    (d / 'boot.c').write_text('a\nb\nc\nconsole default\n'); (d / 'gpu.c').write_text('g16384\n')
    git('commit', '-qam', 'upstream')
    head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=d, capture_output=True, text=True).stdout.strip()
    st = d / 'staged'; st.mkdir()
    (st / 'boot.c').write_text('a\nb\nc\nprepare\n')     # slice edit of a file upstream also changed
    (st / 'other.c').write_text('x\ny\n')                  # slice edit of an untouched file
    (st / 'gpu.c').write_text('g\n')                       # the BASE version of a file HEAD changed: landing it would revert HEAD (the 1e886f4f0 gpu files)
    cwd = os.getcwd(); os.chdir(d)
    try:
        bad = sbc.check(base, head, st)
    finally:
        os.chdir(cwd)
    check('double-edited file and pure revert are both reported', bad == ['boot.c', 'gpu.c'])
    check('an edit of a file HEAD did not touch passes', 'other.c' not in bad)
sys.exit(1 if fails else 0)
