#!/usr/bin/env python3
"""Host checks of the K5 rfb diagnosability (v16.3 k5-rfb-11.0 bare-EIO failure): desktop_guest's audio_loopback names the failing condition (writei/readi
short count vs checksum mismatch, with counts and checksums) and the rfb gate takes the core ring + snapshots on failure BEFORE any cleanup."""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures = []


def check(name, ok):
    if not ok:
        failures.append(name)


source = open(os.path.join(ROOT, 'fixtures/desktop_guest.c')).read()
for needle in ('audio-fail', 'audio_fail("writei"', 'audio_fail("readi"', 'audio_fail("checksum"', 'audio-mismatch', 'differing_samples'):
    check('desktop_guest.c has ' + needle, needle in source)
compile_run = subprocess.run(['gcc', '-fsyntax-only', '-Wall', '-Wextra', '-Werror', '-std=gnu11', '-I' + os.path.join(ROOT, 'include'), '-I' + os.path.join(ROOT, 'src/lkl'),
                              os.path.join(ROOT, 'fixtures/desktop_guest.c')], capture_output=True, text=True)
check('desktop_guest.c compiles -Wall -Wextra -Werror', compile_run.returncode == 0)
k5 = open(os.path.join(ROOT, 'scripts/core-k5.py')).read()
capture = k5.index("q.run('rfb-failure-capture'")
check('rfb failure capture precedes the status checks', capture < k5.index("q.check('probe-exit-status'"))
check('rfb failure capture uses the halt capture command (ring, snapshots, procstat)', 'common.halt_failure_capture_command(q.ctl_path)' in k5[capture - 200:capture + 200])
print(json.dumps({'test': 'k5_rfb_diag_host', 'failures': failures, 'ok': not failures}))
sys.exit(1 if failures else 0)
