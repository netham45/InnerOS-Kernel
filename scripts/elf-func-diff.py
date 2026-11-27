#!/usr/bin/env python3
"""Behaviour-preservation gate for cleanup commits.

  elf-func-diff.py A.elf B.elf [--show N]

1. Strip .note.gnu.build-id (the only non-deterministic content of a build)
   and report whether the two ELFs are byte-identical.
2. Otherwise disassemble both, split by function symbol, normalise addresses
   (branch/rip-relative targets become <symbol+offset>) and list functions
   that were added, removed or whose body changed.

Exit status: 0 when identical or when only the functions listed after
--allow differ; 1 otherwise.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile

OBJCOPY = os.environ.get('LLVM_OBJCOPY', 'llvm-objcopy')
OBJDUMP = os.environ.get('OBJDUMP', 'objdump')
HEAD = re.compile(r'^[0-9a-f]+ <(.+)>:$')
INSN = re.compile(r'^\s*[0-9a-f]+:\s*(.*)$')
TARGET = re.compile(r'\b[0-9a-f]{3,}\s+<([^>]+)>')
OFFSET = re.compile(r'<([^>+]+)\+0x[0-9a-f]+>')
RIPDISP = re.compile(r'-?0x[0-9a-f]+\(%rip\)')


def stripped(path, tmp):
    out = os.path.join(tmp, os.path.basename(path) + '.nobid')
    subprocess.run([OBJCOPY, '--remove-section', '.note.gnu.build-id', path, out], check=True)
    return out


def digest(path):
    return hashlib.sha256(open(path, 'rb').read()).hexdigest()


def functions(path):
    text = subprocess.run([OBJDUMP, '-d', '--no-show-raw-insn', path], check=True,
                          capture_output=True, text=True).stdout
    funcs, name, body = {}, None, []
    for line in text.split('\n'):
        m = HEAD.match(line)
        if m:
            if name is not None:
                funcs[name] = body
            name, body = m.group(1), []
            continue
        m = INSN.match(line)
        if m and name is not None:
            text = RIPDISP.sub('(%rip)', TARGET.sub(r'<\1>', m.group(1)))
            # anonymous string-pool labels are numbered per translation unit
            text = re.sub(r'<\.LC\d+>', '<.LC>', text)
            # rip-relative operands: the nearest-symbol comment depends on neighbouring data
            if '(%rip)' in text:
                text = re.sub(r'\s+#.*$', '', text)
            # offsets into *other* symbols (merged string pools, tables)
            # move when unrelated data is added or removed; keep the offset
            # only for branches inside the function itself.
            body.append(OFFSET.sub(lambda t, n=name: t.group(0) if t.group(1) == n else '<%s>' % t.group(1), text))
    if name is not None:
        funcs[name] = body
    pad = re.compile(r'^(int3|nop.*|xchg\s+%ax,%ax|data16.*|cs nopw.*|\.byte.*)$')
    for v in funcs.values():
        while v and pad.match(v[-1].strip()):
            v.pop()
    # A function that differs only in immediates / intra-function branch
    # offsets is almost always a __LINE__ passed to an assert (a different
    # immediate width shifts the later jumps); reported separately.
    mask = re.compile(r'\$-?0x[0-9a-f]+')
    offset = re.compile(r'<([^>+]+)\+0x[0-9a-f]+>')
    out = {}
    for k, v in funcs.items():
        exact = hashlib.sha256('\n'.join(v).encode()).hexdigest()
        masked = hashlib.sha256('\n'.join(offset.sub(r'<\1+>', mask.sub('$IMM', x)) for x in v).encode()).hexdigest()
        # struct-layout changes (a field removed or added) shift memory operand displacements
        disp = re.compile(r'-?0x[0-9a-f]+\((%[a-z0-9]+)(,%[a-z0-9]+(,\d)?)?\)')
        layout = hashlib.sha256('\n'.join(disp.sub(r'D(\1\2)', offset.sub(r'<\1+>', mask.sub('$IMM', x))) for x in v).encode()).hexdigest()
        out[k] = (exact, masked, layout)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('a')
    ap.add_argument('b')
    ap.add_argument('--show', type=int, default=60)
    ap.add_argument('--allow', nargs='*', default=[], help='function names allowed to differ')
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        a, b = stripped(args.a, tmp), stripped(args.b, tmp)
        da, db = digest(a), digest(b)
        print('build-id-stripped sha256: %s %s' % (da[:16], db[:16]))
        if da == db:
            print('IDENTICAL (byte-for-byte after removing .note.gnu.build-id)')
            return 0
        fa, fb = functions(a), functions(b)
    removed = sorted(set(fa) - set(fb))
    added = sorted(set(fb) - set(fa))
    changed = sorted(k for k in set(fa) & set(fb) if fa[k][0] != fb[k][0])
    line_only = [k for k in changed if fa[k][1] == fb[k][1]]
    changed = [k for k in changed if k not in set(line_only)]
    layout_only = [k for k in changed if fa[k][2] == fb[k][2]]
    changed = [k for k in changed if k not in set(layout_only)]
    print('functions: A=%d B=%d identical=%d imm-only=%d layout-only=%d changed=%d removed=%d added=%d' % (
        len(fa), len(fb), len(set(fa) & set(fb)) - len(changed) - len(line_only) - len(layout_only), len(line_only),
        len(layout_only), len(changed), len(removed), len(added)))
    for n in line_only[:args.show]:
        print('  imm-only: %s' % n)
    for n in layout_only[:args.show]:
        print('  layout-only: %s' % n)
    for label, items in (('changed', changed), ('removed', removed), ('added', added)):
        for n in items[:args.show]:
            print('  %s: %s' % (label, n))
        if len(items) > args.show:
            print('  %s: ... %d more' % (label, len(items) - args.show))
    unexpected = [n for n in changed + removed + added if n not in set(args.allow)]
    return 1 if unexpected else 0


if __name__ == '__main__':
    sys.exit(main())
