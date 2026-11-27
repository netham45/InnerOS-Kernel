"""Conditional-compilation evaluator + C function body extractor shared by the loader source host tests."""
import re


def preprocess(text, defined):
    """#ifdef / #ifndef / #if defined(..) [&&, ||] / #else / #elif / #endif evaluated for the defined macro set; every other line is kept."""
    out, stack = [], []
    active = True
    for line in text.split('\n'):
        m = re.match(r'\s*#\s*(ifdef|ifndef|if|else|endif|elif)\b(.*)', line)
        if not m:
            if active:
                out.append(line)
            continue
        kind, rest = m.group(1), m.group(2).strip()

        def cond():
            if kind == 'ifdef':
                return rest in defined
            if kind == 'ifndef':
                return rest not in defined
            expr = re.sub(r'defined\s*\(?\s*(\w+)\s*\)?', lambda k: 'True' if k.group(1) in defined else 'False', rest)
            expr = expr.replace('&&', ' and ').replace('||', ' or ').replace('!', ' not ')
            return bool(eval(expr, {'__builtins__': {}}, {'True': True, 'False': False}))   # noqa: S307: only True/False/and/or/not remain
        if kind in ('ifdef', 'ifndef', 'if'):
            c = cond() if active else False
            stack.append((active, c, active and c))
            active = active and c
        elif kind == 'else':
            parent, taken, _ = stack.pop()
            stack.append((parent, True, parent and not taken))
            active = parent and not taken
        elif kind == 'elif':
            parent, taken, _ = stack.pop()
            c = cond() if parent and not taken else False
            stack.append((parent, taken or c, parent and c))
            active = parent and c
        elif kind == 'endif':
            parent, _, _ = stack.pop()
            active = parent
    return '\n'.join(out)


def function_body(text, name):
    """The C function `static ... name(...)` with its braces (the opening brace on the same line or the next one)."""
    m = re.search(r'^static [^\n]*\b' + name + r'\([^)]*\)\s*\{', text, re.M)
    assert m, name
    depth, i = 0, m.end() - 1
    while True:
        depth += text[i] == '{'
        depth -= text[i] == '}'
        i += 1
        if depth == 0:
            return text[m.start():i]
