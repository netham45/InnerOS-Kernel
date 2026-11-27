#!/usr/bin/env python3
"""verify_unity.py ORIGINAL_BLOB_SOURCE  (git show REV:path) vs the working-tree file + its pieces:
the expanded text must equal the original ignoring blank lines and the generated header/marker comments."""
import re, subprocess, sys
rev, path = sys.argv[1], sys.argv[2]
orig = subprocess.check_output(['git', 'show', '%s:%s' % (rev, path)], text=True)
INC = re.compile(r'^#include "([^"]+\.inc)"\s*$')
import os
def expand(p):
    out = []
    for l in open(p).read().split('\n'):
        m = INC.match(l)
        if m:
            out += expand(os.path.join(os.path.dirname(p), m.group(1)))
        else:
            out.append(l)
    return out
def norm(lines, strip_generated):
    text = '\n'.join(lines)
    if strip_generated:
        text = re.sub(r'/\*\n \* [^\n]*\n \* Part of [^\n]*\n \* not compiled on its own\.\n \*/\n', '', text)
        text = re.sub(r'/\* ---- [^\n]* ---- \*/\n', '', text)
    return [l for l in text.split('\n') if l.strip()]
a = norm(orig.split('\n'), False)
b = norm(expand(path), True)
print('EQUAL' if a == b else 'DIFFERENT', len(a), len(b))
sys.exit(0 if a == b else 1)
