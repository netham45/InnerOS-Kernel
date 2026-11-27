#!/usr/bin/env bash
# port_patch.sh PLAN.json BASE_COMMIT WORK_COMMIT_OR_BRANCH   (run in a repo root on the split layout)
# Takes your edits to the OLD single-file layout (BASE..WORK of the plan's source file) and applies them to the
# split layout: expand the pieces into one file, apply your diff, cut it again with the same plan.
# Leaves the working tree modified; review with git diff.
set -euo pipefail
plan=$1; base=$2; work=$3
src=$(python3 -c "import json;print(json.load(open('$plan'))['source'])")
tmp=$(mktemp -d)
git diff "$base" "$work" -- "$src" > "$tmp/edit.patch"
python3 - "$src" "$tmp/expanded.c" <<'PY'
import re, sys, os
src, out = sys.argv[1:]
INC = re.compile(r'^#include "([^"]+\.inc)"\s*$')
GEN1 = re.compile(r'/\*\n \* [^\n]*\n \* Part of [^\n]*\n \* not compiled on its own\.\n \*/\n\n?')
def expand(p):
    res = []
    for l in open(p).read().split('\n'):
        m = INC.match(l)
        if m:
            res.append(expand(os.path.join(os.path.dirname(p), m.group(1))))
        else:
            res.append(l)
    text = '\n'.join(res)
    return text
text = expand(src)
text = GEN1.sub('', text)
text = re.sub(r'\n/\* ---- [^\n]* ---- \*/\n', '\n', text)
open(out, 'w').write(text)
PY
cp "$tmp/expanded.c" "$tmp/old_layout.c"
# the expanded file differs from BASE's file only by blank lines around the cuts; patch with fuzz
patch -l -F3 "$tmp/old_layout.c" < "$tmp/edit.patch" >/dev/null || { echo "patch did not apply cleanly; see $tmp"; exit 1; }
# drop the old pieces, restore the single file, cut again
python3 - "$plan" <<'PY'
import json, sys, os
p = json.load(open(sys.argv[1]))
for piece in p['pieces']:
    if os.path.exists(piece['file']):
        os.remove(piece['file'])
PY
cp "$tmp/old_layout.c" "$src"
python3 scripts/split_unity.py "$plan"
echo "ported; review with: git diff"
