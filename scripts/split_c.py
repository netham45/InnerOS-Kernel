#!/usr/bin/env python3
"""Mechanical C file splitter (function bodies are moved verbatim).

  split_c.py PLAN.json            # writes the new files, does not delete the source

PLAN.json:
  {"source": "path/to/big.c",
   "header": "path/to/big_internal.h",
   "guard": "BIG_INTERNAL_H",
   "segments": [{"file": "path/to/big_census.c", "start": 1},
                {"file": "path/to/big_core.c",   "start": 1280}, ...]}

A segment owns every function / file-scope static object whose first line
(including a directly preceding comment) is >= start and < the next start.
Everything else (includes, macros, types, extern declarations, `static inline`
functions) stays in the shared header in original order.  File-scope statics
used from another segment lose `static` and get a prototype / extern in the
header (wrapped in the same #if chain they had).  `static const` objects used
from several segments are copied into the header (unused attribute).
Conditional-compilation context of every moved item is re-created around it.
"""
import json
import re
import sys
from collections import defaultdict

WORD = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')


def strip_comments_strings(text):
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(' ' * (j - i))
            i = j
        elif text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif c == '"' or c == "'":
            q = c
            j = i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == '\\' else 1
            out.append(' ' * (j + 1 - i))
            i = j + 1
        else:
            out.append(c)
            i += 1
    return ''.join(out)


class Item:
    def __init__(self, kind, start, end, name=None):
        self.kind = kind      # 'func' 'inline' 'proto' 'data' 'text'
        self.start = start    # 0-based first line (comment included)
        self.end = end        # 0-based last line inclusive
        self.name = name
        self.cond = []        # list of #if-chain condition strings (outer -> inner)
        self.seg = None


def cond_text(kind, rest):
    rest = rest.strip()
    if kind == 'ifdef':
        return 'defined(%s)' % rest.split()[0]
    if kind == 'ifndef':
        return '!defined(%s)' % rest.split()[0]
    return rest


def parse(lines):
    n = len(lines)
    items = []
    stack = []        # per level: list of arm cond strings; last = current arm
    i = 0
    pending_comment = None

    def current_cond():
        out = []
        for arms, is_else in stack:
            parts = ['!(%s)' % a for a in arms[:-1]]
            if not is_else:
                parts.append('(%s)' % arms[-1])
            out.append(' && '.join(parts))
        return out

    def add(item):
        item.cond = current_cond()
        items.append(item)

    while i < n:
        l = lines[i]
        m = re.match(r'\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)', l)
        if m:
            d, rest = m.group(1), m.group(2)
            j = i
            while lines[j].rstrip().endswith('\\') and j + 1 < n:
                j += 1
                rest += ' ' + lines[j]
            rest = rest.replace('\\', ' ')
            if d in ('if', 'ifdef', 'ifndef'):
                stack.append(([cond_text(d, rest)], False))
            elif d == 'elif':
                arms, _ = stack[-1]
                stack[-1] = (arms + [cond_text('if', rest)], False)
            elif d == 'else':
                arms, _ = stack[-1]
                stack[-1] = (arms, True)
            elif d == 'endif':
                stack.pop()
            items.append(Item('text', i, j))
            items[-1].cond = None
            i = j + 1
            pending_comment = None
            continue
        if re.match(r'\s*#', l):
            j = i
            while lines[j].rstrip().endswith('\\') and j + 1 < n:
                j += 1
            items.append(Item('text', i, j)); items[-1].cond = None
            i = j + 1
            pending_comment = None
            continue
        if not l.strip():
            items.append(Item('text', i, i)); items[-1].cond = None
            i += 1
            pending_comment = None
            continue
        # comment block (top-level)
        if l.lstrip().startswith('/*') and not l.startswith(' '):
            j = i
            while '*/' not in lines[j]:
                j += 1
            items.append(Item('text', i, j)); items[-1].cond = None
            pending_comment = (i, j)
            i = j + 1
            continue
        if l.startswith('//'):
            items.append(Item('text', i, i)); items[-1].cond = None
            pending_comment = (i, i)
            i += 1
            continue
        first = l[0]
        if first.isspace() or first in '}{)':
            items.append(Item('text', i, i)); items[-1].cond = None
            i += 1
            continue
        # collect a top-level statement/definition
        j = i
        depth_paren = 0
        depth_brace = 0
        seen_brace = False
        text = ''
        kind = None
        sig_end = None
        while j < n:
            seg = strip_comments_strings(lines[j])
            if seg.lstrip().startswith('#') and j > i and depth_brace == 0 and depth_paren == 0:
                break
            for ch in seg:
                if ch == '(':
                    depth_paren += 1
                elif ch == ')':
                    depth_paren -= 1
                elif ch == '{':
                    if depth_brace == 0 and sig_end is None:
                        sig_end = j
                    depth_brace += 1
                    seen_brace = True
                elif ch == '}':
                    depth_brace -= 1
            text += seg + '\n'
            if depth_paren == 0 and depth_brace == 0 and (seen_brace and lines[j].startswith('}') or ';' in seg and not seen_brace):
                break
            if depth_paren == 0 and depth_brace == 0 and seen_brace and seg.rstrip().endswith(('}', '};')):
                break
            j += 1
        end = min(j, n - 1)
        stmt = text
        head = stmt.split('{', 1)[0]
        pre_eq = head.split('=', 1)[0]
        is_func = ('(' in pre_eq and seen_brace and ';' not in head and
                   not re.match(r'\s*(typedef|struct|union|enum)\b[^()]*$', pre_eq) and
                   not re.match(r'\s*(typedef)\b', pre_eq))
        item = None
        start = i
        if pending_comment and pending_comment[1] == i - 1:
            start = pending_comment[0]
            # the comment item is re-owned by this item
            while items and items[-1].start >= start and items[-1].kind == 'text':
                items.pop()
        pending_comment = None
        if is_func:
            sig = re.sub(r'__attribute__\s*\(\(.*?\)\)', ' ', pre_eq, flags=re.S)
            names = WORD.findall(sig.split('(')[0])
            name = names[-1] if names else None
            kind = 'inline' if re.search(r'\binline\b', sig.split('(')[0]) else 'func'
            item = Item(kind, start, end, name)
        elif re.match(r'\s*typedef\b', stmt) or re.match(r'\s*(struct|union|enum)\b', stmt) and not re.match(r'\s*(struct|union|enum)\b[^=;()]*\b\w+\s*(\[|=|;)', head) and False:
            item = Item('text', start, end)
        elif re.match(r'\s*(static|_Atomic|const|volatile)\b', stmt) and '(' not in pre_eq.replace('_Atomic(', '').replace('__attribute__', '').split(';')[0] or \
                re.match(r'\s*static\b', stmt) and not is_func and stmt.rstrip().endswith(';') and '=' in stmt.split('(')[0]:
            names = WORD.findall(declarator(stmt))
            item = Item('data', start, end, names[-1] if names else None)
        elif re.match(r'\s*static\b', stmt) and re.search(r'\)\s*(__attribute__\s*\(\(.*?\)\))?\s*;\s*$', stmt, re.S):
            sig = re.sub(r'__attribute__\s*\(\(.*?\)\)', ' ', stmt, flags=re.S)
            names = WORD.findall(sig.split('(')[0])
            item = Item('proto', start, end, names[-1] if names else None)
        else:
            item = Item('text', start, end)
        if item.kind == 'text':
            item.cond = None
            items.append(item)
        else:
            add(item)
        i = end + 1
    return items


def declarator(stmt):
    out = []
    depth = 0
    for ch in stmt:
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
        elif depth == 0:
            out.append(ch)
    t = ''.join(out)
    t = re.split(r'=|;', t, 1)[0]
    return re.sub(r'\[[^\]]*\]', '', t)


def split_comment(text):
    """(leading comment block, rest)"""
    m = re.match(r'((?:\s*/\*.*?\*/[ \t]*\n|\s*//[^\n]*\n)*)(.*)', text, re.S)
    return m.group(1), m.group(2)


def wrap(cond, body):
    out = []
    for c in cond:
        out.append('#if %s' % c)
    out.append(body.rstrip('\n'))
    for _ in cond:
        out.append('#endif')
    return '\n'.join(out) + '\n'


def main(plan_path):
    plan = json.load(open(plan_path))
    src = plan['source']
    lines = open(src).read().split('\n')
    if lines and lines[-1] == '':
        lines.pop()
    items = parse(lines)
    segs = plan['segments']
    starts = [s['start'] - 1 for s in segs]

    def seg_of(line):
        k = 0
        for idx, s in enumerate(starts):
            if line >= s:
                k = idx
        return k

    movable = [it for it in items if it.kind in ('func', 'data', 'proto')]
    for it in movable:
        it.seg = seg_of(it.start)
    funcs = {it.name: it for it in movable if it.kind == 'func'}
    datas = {it.name: it for it in movable if it.kind == 'data'}
    protos = {}
    for it in movable:
        if it.kind == 'proto':
            protos.setdefault(it.name, []).append(it)
    # identifiers used per segment (code of moved items; header text excluded)
    used = defaultdict(set)
    for it in movable:
        if it.kind == 'proto':
            continue
        body = strip_comments_strings('\n'.join(lines[it.start:it.end + 1]))
        for w in set(WORD.findall(body)):
            used[it.seg].add(w)
    # macros in the header may expand to these names; scan header text too and
    # attribute it to nobody (conservative: names that appear in header macros
    # are exported).
    header_words = set()
    for it in items:
        if it.kind == 'text':
            header_words |= set(WORD.findall(strip_comments_strings('\n'.join(lines[it.start:it.end + 1]))))
    for it in items:
        if it.kind == 'inline':
            header_words |= set(WORD.findall(strip_comments_strings('\n'.join(lines[it.start:it.end + 1]))))
    for nm_ in plan.get('header_funcs', []):
        if nm_ in funcs:
            it_ = funcs[nm_]
            header_words |= set(WORD.findall(strip_comments_strings('\n'.join(lines[it_.start:it_.end + 1]))))
    shared = set()
    for name, it in list(funcs.items()) + list(datas.items()):
        users = {s for s, ws in used.items() if name in ws and s != it.seg}
        if users or name in header_words:
            shared.add(name)
    # `static` protos for items that stay local move with the item; for shared
    # items they vanish (the header gets one prototype).
    hdr_funcs = set(plan.get('header_funcs', []))
    hdr_bodies = []
    out = {s['file']: [] for s in segs}
    header = []
    extern_block = []
    const_in_header = set()

    def text_of(it):
        return '\n'.join(lines[it.start:it.end + 1]) + '\n'

    def unstatic(text):
        # remove the storage class on the signature only (first occurrence)
        return re.sub(r'^(\s*)static\s+', r'\1', text, count=1, flags=re.M)

    for it in items:
        if it.kind in ('text', 'inline'):
            header.append(text_of(it))
            continue
        seg = segs[it.seg]['file']
        if it.kind == 'proto':
            if it.name in shared and (it.name in funcs):
                continue
            tgt = funcs[it.name].seg if it.name in funcs else it.seg
            out[segs[tgt]['file']].append(wrap(it.cond, text_of(it)))
            continue
        if it.kind == 'func':
            body = text_of(it)
            if it.name in hdr_funcs:
                comment, rest = split_comment(body)
                if not re.match(r'\s*static\b', rest):
                    rest = 'static ' + rest
                rest = re.sub(r'^(\s*static)\b', r'\1 __attribute__((unused))', rest, count=1)
                hdr_bodies.append(wrap(it.cond, comment + rest))
                continue
            if it.name in shared:
                sig_text = split_comment(body)[1]
                protoText = re.sub(r'\n\{.*', '', unstatic(sig_text), count=1, flags=re.S)
                # take everything up to the first line that is exactly '{' or the first '{' ending a line
                m = re.match(r'(.*?)\s*\{\s*(\n|$)', unstatic(sig_text), flags=re.S)
                # signature = text before the first '{' at depth 0 (function bodies start with it)
                sigtxt = unstatic(sig_text).split('\n{', 1)[0] if '\n{' in sig_text else None
                if sigtxt is None:
                    sigtxt = re.split(r'\)\s*\{', unstatic(sig_text), 1)[0] + ')'
                # strip leading comment lines from the prototype
                sig_lines = sigtxt.split('\n')
                while sig_lines and (sig_lines[0].lstrip().startswith(('/*', '*', '//')) or not sig_lines[0].strip()):
                    sig_lines.pop(0)
                extern_block.append(wrap(it.cond, '\n'.join(sig_lines) + ';'))
                body = unstatic(body)
            out[seg].append(wrap(it.cond, body))
            continue
        if it.kind == 'data':
            body = text_of(it)
            is_const = re.match(r'\s*static\s+const\b', body) is not None
            if it.name in shared:
                comment, rest = split_comment(body)
                anon = re.match(r'\s*static\s+struct\s*\{', rest)
                if is_const:
                    decl = re.sub(r'^(\s*static\s+const\b.*?)(\s*=)', r'\1 __attribute__((unused))\2', body, count=1, flags=re.S)
                    header.append(wrap(it.cond, decl))
                    continue
                if anon:
                    a = rest.index('{')
                    depth = 0
                    for k in range(a, len(rest)):
                        depth += rest[k] == '{'
                        depth -= rest[k] == '}'
                        if depth == 0:
                            break
                    tag = 'struct %s_s' % it.name
                    header.append(wrap(it.cond, tag + ' ' + rest[a:k + 1] + ';'))
                    extern_block.append(wrap(it.cond, 'extern %s %s;' % (tag, it.name)))
                    body = comment + '%s %s;' % (tag, rest[k + 1:].strip().rstrip(';').strip()) + '\n' if '=' not in rest[k:] else comment + tag + rest[k + 1:]
                else:
                    head = rest.split('=', 1)[0].split(';', 1)[0]
                    head = re.sub(r'^\s*static\s+', '', head)
                    extern_block.append(wrap(it.cond, 'extern ' + head.strip() + ';'))
                    body = comment + unstatic(rest)
            out[seg].append(wrap(it.cond, body))
            continue

    guard = plan['guard']
    hdr = '#ifndef %s\n#define %s\n\n' % (guard, guard)
    hdr += ''.join(header)
    hdr += '\n/* Items that were file-scope statics of %s and are used by several of its parts. */\n' % src.split('/')[-1]
    hdr += '#pragma GCC visibility push(hidden)\n' + '\n'.join(extern_block) + '\n#pragma GCC visibility pop\n'
    if hdr_bodies:
        hdr += '\n/* Small helpers every part uses (kept as file-static copies so they inline exactly as before). */\n' + '\n'.join(hdr_bodies)
    hdr += '#endif\n'
    open(plan['header'], 'w').write(hdr)
    inc = plan['header'].split('/')[-1]
    for s in segs:
        text = '#include "%s"\n\n' % inc + '\n'.join(out[s['file']])
        open(s['file'], 'w').write(text)
    print('items: %d funcs %d data %d; shared %d' % (len(items), len(funcs), len(datas), len(shared)))
    json.dump(sorted(shared), open(plan_path + '.shared.json', 'w'))


if __name__ == '__main__':
    main(sys.argv[1])
