#!/usr/bin/env python3
"""Cut a big C file into consecutive pieces that are #included back in place.

The result is still ONE translation unit with the same text in the same order
(so the object code is the same; only __LINE__ / __FILE__ differ) but each piece
is a cohesive, reviewable file.

  split_unity.py PLAN.json

PLAN.json:
 {"source": "path/to/big.c",
  "pieces": [{"file": "path/to/big_census.inc", "from": "first_function_of_the_piece",
              "title": "native memory census and diagnostics stream"}, ...]}

`from` names the first function (or data object) of the piece; the piece starts at its
leading comment.  Every cut must be outside any #if block.  The text before the first
cut stays in the source file, followed by one #include per piece.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import split_c  # noqa: E402


def main(plan_path):
    plan = json.load(open(plan_path))
    src = plan['source']
    text = open(src).read()
    lines = text.split('\n')
    if lines[-1] == '':
        lines.pop()
    import re
    # conditional depth at every line
    depth = [0] * (len(lines) + 1)
    d = 0
    for i, l in enumerate(lines):
        m = re.match(r'\s*#\s*(if|ifdef|ifndef|endif)\b', l)
        if m and m.group(1) == 'endif':
            d -= 1
        depth[i] = d
        if m and m.group(1) != 'endif':
            d += 1
    cuts = []
    for p in plan['pieces']:
        name = p['from']
        idx = [i for i, l in enumerate(lines) if (re.match(r'^%s\(' % re.escape(name), l) or re.match(r'^(static\s+)?[\w\s\*]*\b%s\s*(\[|=|;)' % re.escape(name), l) or re.match(r'^[A-Za-z_][\w\s\*]*\b%s\s*\(' % re.escape(name), l)) and not l.startswith(' ')]
        def is_def(i):
            txt = ''
            for k in range(i, min(i + 12, len(lines))):
                txt += lines[k] + '\n'
                m_ = re.search(r'[{;]', txt)
                if m_ and txt.count('(') <= txt.count(')'):
                    return m_.group(0) == '{'
            return False
        idx = [i for i in idx if is_def(i)]
        if len(idx) != 1:
            sys.exit('%s: %d matches for %s' % (plan['source'], len(idx), name))
        i = idx[0]
        # step over the storage/return type line(s) above the name
        while i > 0 and re.match(r'^(static|extern|inline|const|unsigned|signed|struct|enum|int|long|void|bool|char|uint\w+_t|int\w+_t|size_t|ssize_t|_Atomic|__attribute__|[A-Za-z_]\w*\s*\*?)\b[\w\s\*\(\)]*$', lines[i - 1]) and not lines[i - 1].rstrip().endswith((';', '}', '{')) and lines[i - 1].strip() and not lines[i - 1].startswith((' ', '#', '/', '*')):
            i -= 1
        # attached comment block
        j = i
        while j > 0 and lines[j - 1].strip() and (lines[j - 1].lstrip().startswith(('/*', '*', '//')) or lines[j - 1].rstrip().endswith('*/')):
            j -= 1
        if depth[j] != 0:
            sys.exit('cut at %s is inside a conditional (depth %d)' % (name, depth[j]))
        cuts.append(j)
    if cuts != sorted(cuts):
        sys.exit('pieces are not in source order')
    base = os.path.basename(src)
    out_main = lines[:cuts[0]]
    bounds = cuts + [len(lines)]
    for k, p in enumerate(plan['pieces']):
        body = lines[bounds[k]:bounds[k + 1]]
        while body and not body[0].strip():
            body.pop(0)
        while body and not body[-1].strip():
            body.pop()
        head = ['/*', ' * %s: %s.' % (base, p['title']),
                ' * Part of %s, #included by it in place (one translation unit);' % base,
                ' * not compiled on its own.', ' */']
        open(p['file'], 'w').write('\n'.join(head + [''] + body) + '\n')
        out_main += ['', '/* ---- %s ---- */' % p['title'], '#include "%s"' % os.path.basename(p['file'])]
    open(src, 'w').write('\n'.join(out_main) + '\n')
    print('%s: %d lines -> %d + %s' % (src, len(lines), len(out_main),
                                         ' + '.join(str(bounds[k + 1] - bounds[k]) for k in range(len(cuts)))))


if __name__ == '__main__':
    main(sys.argv[1])
