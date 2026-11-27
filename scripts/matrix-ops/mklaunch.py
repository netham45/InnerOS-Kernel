#!/usr/bin/env python3
"""scripts/matrix-ops/mklaunch.py RECEIPT.json [OUTDIR]: writes the dry-run and launch shell scripts (dry.sh, launch.sh; OUTDIR defaults to build/matrix-ops) from the prepared receipt's command."""
import json, os, shlex, subprocess, sys
from pathlib import Path
REPO = Path(__file__).resolve().parents[2]
r = json.load(open(sys.argv[1])); cmd = r['command']; src = r['source_root']
dry = [c for c in cmd[:cmd.index('--output')] if c != '--execute']
pre = f"#!/bin/sh\ncd {src}\nexport GIT_DIR={r.get('git_object_directory') or subprocess.check_output(['git', 'rev-parse', '--git-dir'], cwd=REPO).decode().strip()}\n"
pre += '[ -n "${KVM_KMOD_KEY:-}" ] || export KVM_KMOD_KEY=$HOME/lkl-freebsd/vm/id_ed25519\n'
here = Path(sys.argv[2]) if len(sys.argv) > 2 else REPO / 'build/matrix-ops'
here.mkdir(parents=True, exist_ok=True)
(here / 'dry.sh').write_text(pre + 'exec ' + ' '.join(map(shlex.quote, dry)) + '\n')
(here / 'launch.sh').write_text(pre + 'exec ' + ' '.join(map(shlex.quote, cmd)) + '\n')
print(r['index'])
