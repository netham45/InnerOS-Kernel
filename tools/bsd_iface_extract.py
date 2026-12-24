"""Source evidence for the BSD interface inventory; no PS5 availability guesses.

This is a lexical C inventory, not a substitute for compiling either native
adapter. Unknown configuration branches are retained. Native header declarations
resolve names; macro expansion exposes token-pasted KABI accesses and globals
hidden behind APIs such as FOREACH_PROC_IN_SYSTEM. Every result carries its
source location. The frontend supplies an ELF explicitly, never a guessed build.
"""
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass
import ast
import hashlib
import json
import importlib.util
import os
from pathlib import Path
import re
import struct
import subprocess


_LEX = re.compile(r'/\*[\s\S]*?\*/|//[^\n]*|"(?:\\[\s\S]|[^"\\])*"|'
                  r"'(?:\\[\s\S]|[^'\\])*'|[A-Za-z_]\w*|0[xX][0-9A-Fa-f]+\w*|"
                  r'\d[\w.]*|##|->|<<=|>>=|\+\+|--|[+*/%&|^!<>=-]=|<<|>>|[^\s]')
_IDENT = re.compile(r'^[A-Za-z_]\w*$')
_DIRECTIVE = re.compile(r'^[ \t]*\#[^\n]*(?:\n|$)', re.M)
_WORDS = set('if for while switch return sizeof __alignof __alignof__ _Alignof '
             'typeof __typeof __typeof__ __attribute __attribute__ __asm __asm__ '
             'asm _Static_assert _Generic _Atomic defined void char short int long '
             'signed unsigned const volatile static extern inline typedef struct '
             'union enum _Bool bool do else case default break continue goto'.split())
_ASSIGN = {'=', '+=', '-=', '*=', '/=', '%=', '|=', '&=', '^=', '<<=', '>>='}


@dataclass(frozen=True)
class Token:
    value: str
    start: int
    end: int
    definition: tuple | None = None
    expansions: tuple = ()


def tokens(text):
    return [Token(m.group(), m.start(), m.end()) for m in _LEX.finditer(text)
            if not m.group().startswith(('/*', '//'))]


def pairs(ts):
    stack = []
    result = {}
    for i, t in enumerate(ts):
        if t.value in ('(', '[', '{'):
            stack.append(i)
        elif t.value in (')', ']', '}'):
            if stack and ts[stack[-1]].value == {')': '(', ']': '[', '}': '{'}[t.value]:
                j = stack.pop()
                result[i] = j
                result[j] = i
    return result


def arguments(ts):
    """Split a C argument/declarator list, not its nested commas."""
    result, start, level = [], 0, 0
    for i, t in enumerate(ts):
        level += t.value in ('(', '[', '{')
        level -= t.value in (')', ']', '}')
        if t.value == ',' and not level:
            result.append(ts[start:i])
            start = i + 1
    result.append(ts[start:])
    return result


def spelling(ts):
    return ' '.join(t.value for t in ts)


def declarator(ts):
    """The named declarator in the table/header's ordinary C declarations."""
    text = spelling(ts)
    m = re.search(r'\(\s*\*\s*([A-Za-z_]\w*)\s*\)', text)
    if m:
        return m[1]
    match, i = pairs(ts), 0
    qualifiers = {'extern', 'static', 'typedef', 'const', 'volatile', 'restrict',
                  'register', 'signed', 'unsigned', 'short', 'long'}
    builtin = {'void', 'char', 'int', 'float', 'double', '_Bool'}
    have_type = False
    while i < len(ts):
        value = ts[i].value
        if value in qualifiers or value in builtin:
            have_type |= value in builtin or value in {'signed', 'unsigned', 'short', 'long'}
            i += 1
        elif value in ('struct', 'union', 'enum'):
            have_type = True
            i += 1
            if i < len(ts) and _IDENT.fullmatch(ts[i].value):
                i += 1
            if i in match and ts[i].value == '{':
                i = match[i] + 1
        elif not have_type and _IDENT.fullmatch(value):
            # A typedef or type-producing macro is the declaration specifier.
            have_type = True
            i += 1
            if i in match and ts[i].value == '(':
                i = match[i] + 1
        else:
            break
    while i < len(ts) and ts[i].value in ('*', 'const', 'volatile', 'restrict'):
        i += 1
    if i < len(ts) and _IDENT.fullmatch(ts[i].value):
        return ts[i].value
    # Later comma-separated declarators and typedef names following a body
    # contain no repeated type specifier.
    if len(ts) == 1 and _IDENT.fullmatch(ts[0].value):
        return ts[0].value
    return None


def _tier(conditions, configuration=None):
    """Classify version branches without assuming unknown config predicates."""
    # Both native tiers compile the loader as kernel C, never lint, C++ or
    # standalone firmware. Other configuration predicates remain unknown.
    known = {'lint': 0, '__cplusplus': 0, '_STANDALONE': 0, '__STDC__': 1}
    known.update(configuration or {})
    def evaluate(node, version):
        if isinstance(node, ast.Expression):
            return evaluate(node.body, version)
        if isinstance(node, ast.Constant) and isinstance(node.value, (int, bool)):
            return node.value
        if isinstance(node, ast.Name):
            return version if node.id == '__FreeBSD_version' else known.get(node.id)
        if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
            value = evaluate(node.operand, version)
            return None if value is None else not value
        if isinstance(node, ast.BoolOp):
            values = [evaluate(x, version) for x in node.values]
            if isinstance(node.op, ast.And):
                return False if False in values else (None if None in values else True)
            return True if True in values else (None if None in values else False)
        if isinstance(node, ast.Compare) and len(node.ops) == 1:
            a, b = evaluate(node.left, version), evaluate(node.comparators[0], version)
            if a is None or b is None:
                return None
            operations = {ast.Lt: lambda: a < b, ast.LtE: lambda: a <= b,
                          ast.Gt: lambda: a > b, ast.GtE: lambda: a >= b,
                          ast.Eq: lambda: a == b, ast.NotEq: lambda: a != b}
            operation = operations.get(type(node.ops[0]))
            return operation() if operation else None
        return None

    possible = []
    for version in (1104000, 1404000):
        allowed = True
        for condition in conditions:
            expression = re.sub(
                r'defined\s*(?:\(\s*(\w+)\s*\)|(\w+))',
                lambda m: str(int(bool(known[m[1] or m[2]])))
                if (m[1] or m[2]) in known else 'CONFIG_UNKNOWN', condition)
            expression = expression.replace('&&', ' and ').replace('||', ' or ')
            expression = re.sub(r'!(?!=)', ' not ', expression).strip()
            try:
                value = evaluate(ast.parse(expression, mode='eval'), version)
                if value is not None and not value:
                    allowed = False
            except SyntaxError:
                pass
        possible.append(allowed)
    return {(True, False): '11-only', (False, True): '14-only',
            (False, False): 'neither-11-nor-14'}.get(tuple(possible), 'unconditional')


def _execution_scope(conditions):
    flags = ('LKL_IFACETEST_NATIVE', 'LKL_LOADER_TEST_ACCESS')
    if not any(flag in condition for flag in flags for condition in conditions):
        return 'shared-or-config-conditional'
    if _tier(conditions, dict.fromkeys(flags, 0)) == 'neither-11-nor-14':
        return 'ifacetest-only'
    configurations = ({flags[0]: first, flags[1]: second}
                      for first, second in ((1, 0), (0, 1), (1, 1)))
    if all(_tier(conditions, values) == 'neither-11-nor-14' for values in configurations):
        return 'production-only'
    return 'shared-or-config-conditional'


class Source:
    def __init__(self, path, root):
        self.path = Path(path).resolve()
        root = Path(root).resolve()
        if self.path.is_relative_to(root):
            self.relative = self.path.relative_to(root).as_posix()
        else:
            marker = root / '.private-source.json'
            if marker.is_file():
                origin = Path(json.loads(marker.read_text())['original_root']).resolve()
            else:
                origin = next((ancestor for ancestor in (root, *root.parents)
                               if (ancestor / '.git').exists()), None)
                if origin is None:
                    raise ValueError(f'{root}: external native headers require '
                                     '.private-source.json with original_root')
            self.relative = os.path.relpath(self.path, origin)
        self.data = self.path.read_bytes()
        self.text = self.data.decode('utf-8')
        self.newlines = [-1] + [m.start() for m in re.finditer('\n', self.text)]
        self.comments = [(m.start(), m.end(), m.group()) for m in
                         re.finditer(r'/\*[\s\S]*?\*/|//[^\n]*', self.text)]
        # Join backslash continuations without changing offsets/line numbers.
        logical = self.text.replace('\\\n', '  ')
        self.macros = defaultdict(list)
        self.macro_events = defaultdict(list)
        self.includes = []
        blank = list(self.text)
        self.condition_points = [(0, ())]
        branches = []
        for m in _DIRECTIVE.finditer(logical):
            line = m.group()
            branch = re.match(r'\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b\s*(.*)', line)
            if branch:
                op, expression = branch.groups()
                if op in ('if', 'ifdef', 'ifndef'):
                    if op != 'if':
                        expression = ('!' if op == 'ifndef' else '') + 'defined(' + expression.strip() + ')'
                    branches.append({'seen': [expression], 'current': expression})
                elif op == 'endif' and branches:
                    branches.pop()
                elif branches:
                    frame = branches[-1]
                    previous = ' || '.join('(' + x + ')' for x in frame['seen'])
                    frame['current'] = '!(' + previous + ')'
                    if op == 'elif':
                        frame['current'] += ' && (' + expression + ')'
                        frame['seen'].append(expression)
                self.condition_points.append((m.end(), tuple(x['current'] for x in branches)))
            inc = re.match(r'\s*#\s*include\s*([<"])([^>"]+)[>"]', line)
            if inc:
                self.includes.append((inc[2], inc[1], m.start()))
            define = re.match(r'\s*#\s*define\s+([A-Za-z_]\w*)(\([^)]*\))?\s*(.*)', line)
            if define:
                params = None if define[2] is None else [x.strip() for x in define[2][1:-1].split(',') if x.strip()]
                body_start = m.start() + define.start(3)
                location = (self.relative, self.line(body_start), tuple(self.conditions(m.start())))
                body = [Token(t.value, t.start + body_start, t.end + body_start, location)
                        for t in tokens(define[3])]
                self.macros[define[1]].append((params, body, m.start(), m.end()))
                self.macro_events[define[1]].append((m.start(), self.macros[define[1]][-1]))
            undef = re.match(r'\s*#\s*undef\s+([A-Za-z_]\w*)', line)
            if undef:
                self.macro_events[undef[1]].append((m.start(), None))
            for n in range(m.start(), m.end()):
                if blank[n] != '\n':
                    blank[n] = ' '
        self.ts = tokens(''.join(blank))
        self.match = pairs(self.ts)
        self.functions = []
        self.prototypes = {}
        level, statement = 0, 0
        for i, t in enumerate(self.ts):
            if (level == 0 and _IDENT.fullmatch(t.value) and t.value not in _WORDS
                    and i + 1 < len(self.ts) and self.ts[i + 1].value == '('):
                close = self.match.get(i + 1)
                if close is not None:
                    after = close + 1
                    while after < len(self.ts) and self.ts[after].value.startswith('__'):
                        if after + 1 < len(self.ts) and self.ts[after + 1].value == '(':
                            after = self.match.get(after + 1, len(self.ts)) + 1
                        else:
                            after += 1
                    if after < len(self.ts) and self.ts[after].value in (';', '{') and '=' not in [x.value for x in self.ts[statement:i]]:
                        self.prototypes[t.value] = (self.ts[statement].start, self.ts[after].end)
                        if self.ts[after].value == '{' and after in self.match:
                            end = self.match[after]
                            self.functions.append((t.start, self.ts[end].end, t.value))
            level += t.value == '{'
            level -= t.value == '}'
            if level == 0 and t.value in (';', '}'):
                statement = i + 1

    def line(self, at):
        return bisect_right(self.newlines, at)

    def expression(self, at):
        start = self.text.rfind('\n', 0, at) + 1
        end = self.text.find('\n', at)
        return self.text[start:end if end >= 0 else len(self.text)].strip()

    def conditions(self, at):
        i = bisect_right(self.condition_points, (at, ('\uffff',))) - 1
        return [*getattr(self, 'inclusion_conditions', ()), *self.condition_points[max(i, 0)][1]]

    def declaration(self, start, end=None):
        conditions = self.conditions(start)
        result = {'path': self.relative, 'line': self.line(start),
                  'text': self.expression(start) if end is None else self.text[start:end].strip(),
                  'conditions': conditions, 'tier_branch': _tier(conditions)}
        if hasattr(self, 'native_version'):
            result['native_header_version'] = self.native_version
            result['native_header_tier'] = {11: '11-only', 14: '14-only'}.get(self.native_version // 100000)
        if getattr(self, 'include_contexts', None):
            result['include_contexts'] = self.include_contexts
        return result

    def contract(self, at):
        found = []
        line_end = self.text.find('\n', at)
        if line_end < 0:
            line_end = len(self.text)
        for start, end, text in self.comments:
            if at <= start <= line_end or (end <= at and not self.text[end:at].strip()):
                found.append(text)
        return '\n'.join(found)

    def site(self, at, role, expression=None, **extra):
        conditions = self.conditions(at)
        return {'path': self.relative, 'line': self.line(at),
                'expression': expression or self.expression(at), 'role': role,
                'conditions': conditions, 'tier_branch': _tier(conditions),
                'function': next((name for a, b, name in self.functions if a <= at < b), None),
                'execution_scope': _execution_scope(conditions),
                **({'include_contexts': self.include_contexts} if getattr(self, 'include_contexts', None) else {}),
                **extra}


def _macro_calls(source, name):
    ts, match = source.ts, source.match
    for i, t in enumerate(ts[:-1]):
        if t.value == name and ts[i + 1].value == '(' and i + 1 in match:
            end = match[i + 1]
            yield t, arguments(ts[i + 2:end]), end


def _table_members(source, name):
    ts, match = source.ts, source.match
    for i in range(len(ts) - 2):
        if [t.value for t in ts[i:i + 3]] == ['struct', name, '{']:
            start = i + 3
            end = match[i + 2]
            for j in range(start, end):
                if ts[j].value == '{' and [t.value for t in ts[start:j]] in (['union'], ['struct']):
                    start = j + 1                           # an anonymous member: its fields are the table's own
                elif ts[j].value == ';':
                    if ts[start].value != '}':
                        part = ts[start:j + 1]
                        yield declarator(part), part
                    start = j + 1
            return
    raise ValueError(f'{source.relative}: struct {name} not found')


def _x_list(source, macro):
    definitions = source.macros.get(macro, [])
    if len(definitions) != 1:
        raise ValueError(f'{source.relative}: expected one definition of {macro}')
    _, ts, _, _ = definitions[0]
    match = pairs(ts)
    for i, t in enumerate(ts[:-1]):
        if t.value == 'X' and ts[i + 1].value == '(' and i + 1 in match:
            args = arguments(ts[i + 2:match[i + 1]])
            yield [spelling(x) for x in args], t.start, ts[match[i + 1]].end


class MacroScope:
    """Resolve local redefinitions at the invocation, not at end of file."""
    def __init__(self, source, inherited):
        self.source, self.inherited = source, inherited

    def definitions(self, name, position):
        events = self.source.macro_events.get(name)
        if not events:
            return self.inherited.get(name)
        # The inherited map also contains this source's definitions; none of
        # those may become visible before their #define.
        own = self.source.macros.get(name, [])
        active = [d for d in self.inherited.get(name, []) if d not in own]
        invocation_conditions = self.source.conditions(position)
        for at, definition in events:
            if at >= position:
                break
            conditions = self.source.conditions(at)
            if _tier(conditions) == 'neither-11-nor-14':
                continue
            if all(c in invocation_conditions for c in conditions):
                active = [] if definition is None else [definition]
            elif definition is not None and definition not in active:
                # Unknown configuration alternatives remain source evidence.
                active.append(definition)
        return active


def _expand(ts, macros, disabled=(), depth=0, limit=None):
    """Bounded lexical CPP expansion, unioning conditional macro definitions.

    This intentionally does not evaluate target/configuration conditions. The
    original call site remains the evidence, and expansions are labelled as such.
    """
    if depth >= 16:
        return ts
    if limit is None:
        # The bound scales with the input: a large loader source legitimately expands to many times its size (every kernel locking macro, unioned over
        # all tier definitions, is ~3000 tokens); 16x the source is far above any real expansion and still stops a runaway.
        limit = max(32768, 16 * len(ts))
    out, i, match = [], 0, pairs(ts)
    while i < len(ts):
        token = ts[i]
        defs = (macros.definitions(token.value, token.start) if isinstance(macros, MacroScope)
                else macros.get(token.value)) if token.value not in disabled else None
        if not defs:
            out.append(token)
            i += 1
            continue
        consumed = i
        replaced = False
        for params, body, _, _ in defs:
            definition = body[0].definition if body else None
            trace = (*token.expansions, (token.value, definition))
            mapping = {}
            if params is not None:
                if i + 1 >= len(ts) or ts[i + 1].value != '(' or i + 1 not in match:
                    continue
                consumed = match[i + 1]
                args = arguments(ts[i + 2:consumed])
                if not params and args == [[]]:
                    args = []
                if len(params) != len(args):
                    continue   # Variadic native macros remain explicit interfaces.
                mapping = dict(zip(params, args))
            replacement, k = [], 0
            while k < len(body):
                t = body[k]
                if t.value == '#' and k + 1 < len(body) and body[k + 1].value in mapping:
                    k += 1
                    value = spelling(mapping[body[k].value]).replace('\\', '\\\\').replace('"', '\\"')
                    replacement.append(Token('"' + value + '"', token.start, token.end,
                                             t.definition, trace))
                else:
                    replacement.extend(Token(arg.value, arg.start, arg.end, arg.definition,
                                             tuple(dict.fromkeys((*trace, *arg.expansions))))
                                       for arg in mapping.get(t.value, [Token(t.value, token.start, token.end, t.definition)]))
                k += 1
            pasted, j = [], 0
            while j < len(replacement):
                t = replacement[j]
                if t.value == '##' and pasted and j + 1 < len(replacement):
                    prev = pasted.pop()
                    j += 1
                    pasted.append(Token(prev.value + replacement[j].value, token.start, token.end,
                                        prev.definition, tuple(dict.fromkeys((*prev.expansions, *replacement[j].expansions)))))
                else:
                    pasted.append(t)
                j += 1
            out.extend(_expand(pasted, macros, (*disabled, token.value), depth + 1, limit))
            replaced = True
        if not replaced:
            out.append(token)
        i = consumed + 1
        if len(out) > limit:
            # No silent truncation: abort instead of issuing a complete inventory.
            raise ValueError('interface macro expansion exceeds %d tokens' % limit)
    return out


class NativeHeaders:
    def __init__(self, root, files, load, source_root=None):
        configured = str(source_root) if source_root is not None else os.environ.get('FREEBSD_SRC')
        candidates = [Path(configured).expanduser()] if configured else [
            root / 'vendor/freebsd-src/sys', Path.home() / 'lkl-freebsd/vendor/freebsd-src/sys']
        self.root = next((p if (p / 'sys/param.h').is_file() else p / 'sys'
                          for p in candidates
                          if (p / 'sys/param.h').is_file() or (p / 'sys/sys/param.h').is_file()), None)
        self.sources = []
        self.macros = defaultdict(list)
        self.functions, self.globals, self.types, self.constants = {}, {}, {}, {}
        self.structs = defaultdict(dict)
        self.struct_declarations = {}
        if self.root is None:
            return
        param = load(self.root / 'sys/param.h')
        version = re.search(r'^\s*#\s*define\s+__FreeBSD_version\s+(\d+)', param.text, re.M)
        self.version = int(version[1]) if version else 0
        todo, visited = [], set()
        for s in files:
            todo.extend((name, s.path.parent if quote == '"' else None) for name, quote, _ in s.includes)
        while todo:
            name, local = todo.pop()
            candidates = [local / name] if local else []
            candidates.append(self.root / name)
            if name.startswith(('machine/', 'x86/')):
                arch, tail = name.split('/', 1)
                candidates.insert(0, self.root / ('amd64' if arch == 'machine' else 'x86') / 'include' / tail)
            path = next((p.resolve() for p in candidates if p.is_file() and self.root.resolve() in p.resolve().parents), None)
            if path is None or path in visited:
                continue
            visited.add(path)
            s = load(path)
            s.native_version = self.version
            s.native_include = self.include_name(path)
            self.sources.append(s)
            todo.extend((n, s.path.parent if q == '"' else None) for n, q, _ in s.includes)
            for key, defs in s.macros.items():
                self.macros[key].extend(d for d in defs
                                        if _tier(s.conditions(d[2])) != 'neither-11-nor-14')
            for key, span in s.prototypes.items():
                if _tier(s.conditions(span[0])) != 'neither-11-nor-14':
                    self.functions.setdefault(key, (s, *span, name))
            ts, match = s.ts, s.match
            for i, t in enumerate(ts):
                if _tier(s.conditions(t.start)) == 'neither-11-nor-14':
                    continue
                if t.value in ('extern', 'typedef'):
                    j = i + 1
                    while j < len(ts):
                        if ts[j].value == '{' and j in match:
                            j = match[j]
                        elif ts[j].value == ';':
                            break
                        j += 1
                    parts = arguments(ts[i + 1:j])
                    for part in parts:
                        ident = declarator(part)
                        if ident is None:
                            continue
                        row = (s, t.start, ts[min(j, len(ts) - 1)].end, name)
                        if t.value == 'extern' and not any(x.value == '(' for x in part):
                            self.globals.setdefault(ident, row)
                        elif t.value == 'typedef':
                            # A typedef containing a struct body has its name after }.
                            close = max((n for n, x in enumerate(part) if x.value == '}'), default=-1)
                            ident = declarator(part[close + 1:]) if close >= 0 else ident
                            if ident:
                                self.types.setdefault(ident, row)
                if (t.value in ('struct', 'union', 'enum') and i + 2 < len(ts)
                        and ts[i + 2].value == '{' and i + 2 in match):
                    tag, end = ts[i + 1].value, match[i + 2]
                    if t.value == 'enum':
                        for part in arguments(ts[i + 3:end]):
                            if part and _IDENT.fullmatch(part[0].value):
                                self.constants.setdefault(part[0].value, (s, part[0].start, part[-1].end, name))
                    else:
                        self.struct_declarations.setdefault(tag, (s, t.start, ts[i + 2].end, name))
                        start = i + 3
                        j = start
                        while j < end:
                            if ts[j].value == '{' and j in match:
                                j = match[j]
                            elif ts[j].value == ';':
                                for part in arguments(ts[start:j]):
                                    ident = declarator(part)
                                    if ident:
                                        self.structs[tag][ident] = (s, ts[start].start, ts[j].end, name)
                                start = j + 1
                            j += 1
        # vnode_if.h is generated, not checked into the FreeBSD source tree.
        # Resolve its operation names from the canonical generator input.
        vnode_spec = self.root / 'kern/vnode_if.src'
        vnode_generator = self.root / 'tools/vnode_if.awk'
        if vnode_spec.is_file() and vnode_generator.is_file():
            s = load(vnode_spec)
            s.native_version = self.version
            load(vnode_generator)
            for declaration in re.finditer(r'(?m)^(vop_[a-z0-9_]+)\s*\{[\s\S]*?^\};', s.text):
                self.functions.setdefault(declaration[1].upper(),
                                          (s, declaration.start(), declaration.end(), None))
        # malloc types are declared through an extern-producing macro.
        extern_macros = {key: defs for key, defs in self.macros.items()
                         if any(params and 'extern' in [x.value for x in body]
                                for params, body, _, _ in defs)}
        for s in self.sources:
            for macro in extern_macros:
                for token, args, end in _macro_calls(s, macro):
                    expanded = _expand(s.ts[next(i for i, t in enumerate(s.ts) if t is token):end + 1], self.macros)
                    for i, t in enumerate(expanded):
                        if t.value != 'extern':
                            continue
                        j = i + 1
                        while j < len(expanded) and expanded[j].value != ';':
                            j += 1
                        for part in arguments(expanded[i + 1:j]):
                            name = declarator(part)
                            if name and not any(x.value == '(' for x in part):
                                self.globals.setdefault(name,
                                                        (s, token.start, s.ts[end].end, self.include_name(s.path)))

    def include_name(self, path):
        for source in self.sources:
            if source.path == path and hasattr(source, 'native_include'):
                return source.native_include
        relative = path.relative_to(self.root).as_posix()
        if relative.startswith('amd64/include/'):
            return 'machine/' + relative[len('amd64/include/'):]
        if relative.startswith('x86/include/'):
            return 'x86/' + relative[len('x86/include/'):]
        return relative

    def macro_declaration(self, name):
        for s in self.sources:
            if name in s.macros:
                _, _, a, b = s.macros[name][0]
                return s, a, b, self.include_name(s.path)
        return None


def _import_call(ts, index, match):
    after = index + 1
    while after < len(ts) and ts[after].value == ')':
        opening = match.get(after, 0)
        # Parenthesized callee, not an enclosing call f(import)(...).
        if opening and _IDENT.fullmatch(ts[opening - 1].value) and ts[opening - 1].value not in _WORDS:
            return False
        after += 1
    return after < len(ts) and ts[after].value == '('


def _role(ts, index):
    """Native-object access role, including stores through FLD/TF lvalues."""
    left = index
    while left and ts[left - 1].value not in (';', '{', '}'):
        left -= 1
    right = index + 1
    while right < len(ts) and ts[right].value not in (';', '{', '}'):
        right += 1
    part = ts[left:right]
    pos = index - left
    assignments = [i for i, t in enumerate(part) if t.value in _ASSIGN]
    if assignments and pos < assignments[0]:
        return 'writer'
    if any(t.value in ('++', '--') for t in part[max(0, pos - 2):pos + 3]):
        return 'writer'
    pm = pairs(part)
    for i, t in enumerate(part[:-1]):
        if t.value.startswith(('__atomic_store', '__atomic_exchange', '__atomic_fetch_', '__atomic_compare_')) and part[i + 1].value == '(':
            close = pm.get(i + 1, i)
            args = arguments(part[i + 2:close])
            if args and args[0] and args[0][0].start <= ts[index].start <= args[0][-1].end:
                return 'writer'
    return 'reader'


def _receiver(ts, arrow, match):
    """Find the declared receiver through LIST_*'s parenthesized arguments."""
    end = arrow - 1
    while end >= 0 and ts[end].value == ')' and end in match:
        start = match[end]
        if end - start == 2 and _IDENT.fullmatch(ts[start + 1].value):
            return ts[start + 1].value
        end -= 1
    return ts[end].value if end >= 0 and _IDENT.fullmatch(ts[end].value) else None


def _native_variables(source, native):
    """Resolve the loader's explicit struct/typedef declarations, not guesses."""
    aliases = {}
    for name, (s, a, b, _) in native.types.items():
        ts = tokens(s.text[a:b])
        if len(ts) < 3 or [t.value for t in ts[:2]] != ['typedef', 'struct']:
            continue
        tag = ts[2].value
        close = max((i for i, t in enumerate(ts) if t.value == '}'), default=2)
        aliases[name] = (tag, any(t.value == '*' for t in ts[close + 1:-1]))
    variables, declarations = {}, []
    ts = source.ts
    for i, t in enumerate(ts):
        pointer_alias = False
        if t.value == 'struct' and i + 2 < len(ts) and ts[i + 1].value in native.struct_declarations:
            tag, j = ts[i + 1].value, i + 2
        elif t.value in aliases:
            (tag, pointer_alias), j = aliases[t.value], i + 1
        else:
            continue
        while j < len(ts):
            pointer = pointer_alias
            while j < len(ts) and ts[j].value in ('*', 'const', 'volatile'):
                pointer |= ts[j].value == '*'
                j += 1
            if j >= len(ts) or not _IDENT.fullmatch(ts[j].value) or ts[j].value in _WORDS:
                break
            name, at = ts[j].value, j
            if j + 1 >= len(ts) or ts[j + 1].value not in (',', ';', '=', '[', ')'):
                break
            function = source.site(ts[j].start, 'reader')['function']
            variables[(function, name)] = tag
            declarations.append((name, tag, not pointer, at))
            j += 1
            while j < len(ts) and ts[j].value not in (',', ';', ')', '{'):
                if ts[j].value in ('(', '[') and j in source.match:
                    j = source.match[j]
                j += 1
            if j >= len(ts) or ts[j].value != ',':
                break
            j += 1
    return variables, declarations


def _local_bindings(source, native):
    """Function-scope C names must not join unrelated header function names."""
    result = defaultdict(lambda: defaultdict(list))
    ts, match = source.ts, source.match
    type_words = set('void char short int long signed unsigned float double _Bool bool '
                     'const volatile static struct union enum'.split()) | native.types.keys()
    for start, end, function in source.functions:
        first = next(i for i, t in enumerate(ts) if t.start == start)
        close = match.get(first + 1)
        if close is None:
            continue

        def remember(part, binding_start, binding_end):
            name = declarator(part)
            if name and name not in _WORDS and part:
                result[function][name].append({
                    'declaration': source.declaration(part[0].start, part[-1].end),
                    'start': binding_start, 'end': binding_end})
            return name

        for part in arguments(ts[first + 2:close]):
            remember(part, start, end)
        for i in range(close + 1, len(ts)):
            if ts[i].start >= end:
                break
            if (ts[i].value not in type_words or not i
                    or ts[i - 1].value not in (';', '{', '}', '(')):
                continue
            j = i
            while j < len(ts) and ts[j].start < end:
                if ts[j].value in (';', '='):
                    break
                if ts[j].value in ('(', '[', '{') and j in match:
                    j = match[j]
                j += 1
            parts = arguments(ts[i:j])
            if parts and declarator(parts[0]):
                blocks = [b for a, b in match.items() if a < i < b and ts[a].value == '{']
                binding_end = ts[min(blocks)].end if blocks else end
                for part in parts:
                    remember(part, ts[i].start, binding_end)
    return result


def _member_declarations(source, ts, match):
    """Aggregate members occupy a separate namespace from native globals."""
    result = {}
    for i, token in enumerate(ts):
        if token.value not in ('struct', 'union'):
            continue
        j, tag = i + 1, '<anonymous>'
        if j < len(ts) and _IDENT.fullmatch(ts[j].value):
            tag, j = ts[j].value, j + 1
        if j >= len(ts) or ts[j].value != '{' or j not in match:
            continue
        end, start, k = match[j], j + 1, j + 1
        while k < end:
            if ts[k].value in ('(', '[', '{') and k in match:
                k = match[k]
            elif ts[k].value == ';':
                for part in arguments(ts[start:k]):
                    name = declarator(part)
                    if not name or name in _WORDS:
                        continue
                    declaration = source.declaration(part[0].start, ts[k].end)
                    declaration.update(binding_kind='aggregate-member',
                                       aggregate=token.value + ' ' + tag)
                    for member in part:
                        if member.value == name:
                            result[(member.start, name)] = declaration
                start = k + 1
            k += 1
    return result


def extract(root: Path) -> dict:
    root = Path(root).resolve()
    sources = {}

    def load(path):
        path = Path(path).resolve()
        if path not in sources:
            sources[path] = Source(path, root)
        return sources[path]

    files = []
    for directory in ('core', 'kmod/lkl_loader'):
        for path in sorted((root / directory).rglob('*')):
            if path.suffix not in ('.c', '.h', '.S') or set(path.relative_to(root / directory).parts[:-1]) & {'test', 'tests', 'build'}:
                continue
            # core/target/ps5 is the PS5 (Sony 10.60) target: raw kernel offsets, its own adapters and probes.  It is not part of the FreeBSD tier interface inventory
            # (docs/PS5_PORT_PLAN.md: the portable core directories never reference it; core/include/lkl_target.h is the single selection point).
            if path.relative_to(root).parts[:3] == ('core', 'target', 'ps5'):
                continue
            files.append(load(path))
    # A header included exclusively by default-off fixture code is not a
    # production dependency merely because the directory scan also sees it.
    file_by_path = {s.path: s for s in files}
    includes = defaultdict(list)
    for source in files:
        for name, quote, at in source.includes:
            target = (source.path.parent / name).resolve()
            if quote == '"' and target in file_by_path:
                includes[target].append({'path': source.relative, 'line': source.line(at),
                                         'conditions': source.conditions(at)})
    for path, contexts in includes.items():
        header = file_by_path[path]
        if header.path.suffix == '.h' and all(
                _execution_scope(c['conditions']) == 'ifacetest-only' for c in contexts):
            header.include_contexts = contexts
            header.inclusion_conditions = [
                ' || '.join('(' + ' && '.join('(' + c + ')' for c in context['conditions']) + ')'
                            for context in contexts)]
    imports = load(root / 'core/include/lkl_kimports.h')
    kabi = load(root / 'core/include/lkl_kabi.h')
    tables = load(root / 'kmod/lkl_loader/lkl_tables.c')
    native = NativeHeaders(root, files, load)
    native_sources = [native]
    configured_11 = os.environ.get('FREEBSD_SRC_11')
    eleven_candidates = [Path(configured_11).expanduser()] if configured_11 else [
        root / 'build/ifacetest-headers-11',
        Path.home() / 'lkl-kernel/build/ifacetest-headers-11']
    eleven_root = next((p for p in eleven_candidates if
                        (p / 'sys/param.h').is_file() or (p / 'sys/sys/param.h').is_file()), None)
    if configured_11 and eleven_root is None:
        raise FileNotFoundError('FREEBSD_SRC_11 selects a missing native source root: ' + configured_11)
    if eleven_root and native.root and eleven_root.resolve() != native.root.resolve():
        eleven = NativeHeaders(root, files, load, source_root=eleven_root)
        if eleven.version // 100000 != 11:
            raise ValueError('FREEBSD_SRC_11 does not contain FreeBSD 11 headers')
        native_sources.append(eleven)
        for attribute in ('functions', 'globals', 'types', 'constants', 'struct_declarations'):
            destination = getattr(native, attribute)
            for key, value in getattr(eleven, attribute).items():
                destination.setdefault(key, value)
        for tag, fields in eleven.structs.items():
            for field, row in fields.items():
                native.structs[tag].setdefault(field, row)
        for name, definitions in eleven.macros.items():
            existing = {(tuple(params) if params is not None else None, spelling(body))
                        for params, body, _, _ in native.macros[name]}
            for definition in definitions:
                params, body, _, _ = definition
                identity = (tuple(params) if params is not None else None, spelling(body))
                if identity not in existing:
                    native.macros[name].append(definition)
                    existing.add(identity)
        native.sources.extend(eleven.sources)
    diagnostics = {'unresolved_declarations': [], 'missing_providers': [], 'unmatched_uses': []}
    if native.root is None:
        diagnostics['unresolved_declarations'].append({
            'path': 'kmod/lkl_loader/lkl_tables.c', 'line': 1, 'severity': 'error',
            'message': 'Native headers unavailable; set FREEBSD_SRC to a FreeBSD source tree or its sys directory'})
    entries = {}

    def add(ident, category, name, source, start, end=None, **extra):
        if ident not in entries:
            entries[ident] = {'id': ident, 'category': category, 'name': name,
                              'declaration': source.declaration(start, end), 'sites': [],
                              'source_contract': source.contract(start), **extra}
        return entries[ident]

    def site(entry, source, at, role, expression=None, **extra):
        row = source.site(at, role, expression, **extra)
        if row not in entry['sites']:
            entry['sites'].append(row)

    required = [args[0] for args, _, _ in _x_list(imports, 'LKL_KIMPORTS_REQUIRED')]
    optional = [args[0] for args, _, _ in _x_list(imports, 'LKL_KIMPORTS_OPTIONAL')]
    optional += [args[0] for args, _, _ in _x_list(imports, 'LKL_KIMPORTS_LOADER')]
    metadata = {'magic', 'version', 'size', 'target_major', 'reserved0', 'reserved', 'earlier_reserved'}
    import_fields = {}
    for name, ts in _table_members(imports, 'lkl_kimports'):
        if name in metadata:
            continue
        if not name:
            raise ValueError('unparsed import declaration: ' + spelling(ts))
        entry = add('kimports.' + name, 'kimports', name, imports, ts[0].start, ts[-1].end,
                    signature=imports.text[ts[0].start:ts[-1].end], required=name in required, header=None)
        import_fields[name] = entry
    declared = set(import_fields)
    listed = required + optional
    if declared != set(listed) or len(listed) != len(set(listed)):
        diagnostics['unmatched_uses'].append({'path': imports.relative, 'line': 35, 'severity': 'error',
            'message': 'Import declarations differ from required/optional lists',
            'unlisted': sorted(declared - set(listed)), 'undeclared': sorted(set(listed) - declared),
            'duplicates': sorted(k for k, v in Counter(listed).items() if v > 1)})
    kabi_fields = {}
    for macro, category, prefix, req in (
            ('LKL_KABI_OFFSETS', 'kabi_offset', 'offset', True),
            ('LKL_KABI_OPTIONAL_OFFSETS', 'kabi_offset', 'offset', False),
            ('LKL_KABI_SIZES', 'kabi_size', 'size', True),
            ('LKL_KABI_CONSTS', 'kabi_constant', 'constant', True)):
        providers = [t for t, _, _ in _macro_calls(tables, macro)]
        for args, start, end in _x_list(kabi, macro):
            name = '.'.join(args)
            field = args[0] + '_' + args[1] if category == 'kabi_offset' else ('sizeof_' if category == 'kabi_size' else 'k_') + args[0]
            extra = {'required': req}
            if category == 'kabi_offset':
                extra.update({'struct': args[0], 'field': args[1]})
            entry = add('kabi.' + prefix + '.' + name, category, name, kabi, start, end, **extra)
            if field in kabi_fields:
                raise ValueError('duplicate KABI field ' + field)
            kabi_fields[field] = entry
            for token in providers:
                site(entry, tables, token.start, 'provider')
            if not providers:
                diagnostics['missing_providers'].append({'path': tables.relative, 'line': 1, 'severity': 'error', 'message': f'No loader expansion of {macro}', 'id': entry['id']})
    # Binding syntax is checked against the independent struct declaration.
    for token, args, end in _macro_calls(tables, 'BIND'):
        if len(args) != 2:
            raise ValueError('unparsed BIND invocation')
        field, expression = spelling(args[0]), spelling(args[1])
        if field not in import_fields:
            diagnostics['unmatched_uses'].append({'path': tables.relative, 'line': tables.line(token.start), 'severity': 'error', 'message': 'BIND names an undeclared import', 'name': field})
            continue
        site(import_fields[field], tables, token.start, 'provider', tables.text[token.start:tables.ts[end].end])
        import_fields[field].setdefault('provider_expressions', []).append(expression)
    for i, t in enumerate(tables.ts[:-3]):
        if t.value == 'i' and tables.ts[i + 1].value == '->' and tables.ts[i + 3].value == '=':
            field = tables.ts[i + 2].value
            if field not in import_fields:
                if field not in metadata:
                    diagnostics['unmatched_uses'].append({'path': tables.relative, 'line': tables.line(t.start), 'severity': 'error', 'message': 'Assignment names an undeclared import', 'name': field})
                continue
            j = i + 4
            while j < len(tables.ts) and tables.ts[j].value != ';':
                j += 1
            site(import_fields[field], tables, t.start, 'provider')
            import_fields[field].setdefault('provider_expressions', []).append(spelling(tables.ts[i + 4:j]))
    for entry in import_fields.values():
        if entry['required'] and not any(s['role'] == 'provider' for s in entry['sites']):
            diagnostics['missing_providers'].append({'path': imports.relative, 'line': entry['declaration']['line'], 'severity': 'error', 'id': entry['id'], 'message': 'Required import lacks a native binding'})
        # Follow a native adapter to the API it calls rather than naming its .c file as a native header.
        for expression in entry.get('provider_expressions', []):
            for name in re.findall(r'[A-Za-z_]\w*', expression):
                row = native.functions.get(name) or native.globals.get(name)
                if row:
                    entry['header'] = '<' + row[3] + '>' if row[3] else None
                    break
    own_functions = {name for s in files for name in s.prototypes}
    loader_functions = {name for s in files if s.relative.startswith('kmod/') for name in s.prototypes}
    include_dirs = [root / 'core' / part for part in
                    ('include', 'host', 'dev', 'vec', 'mm', 'proc', 'net', 'frame', 'console')]
    include_dirs.append(root / 'kernel/arch/lkl/include')

    def scoped_macros(source):
        result, seen = {}, set()

        def visit(s):
            if s.path in seen:
                return
            seen.add(s.path)
            for name, quote, _ in s.includes:
                if quote != '"':
                    continue
                paths = [s.path.parent / name, *(p / name for p in include_dirs)]
                path = next((p for p in paths if p.is_file()), None)
                if path:
                    visit(load(path))
            result.update(s.macros)

        visit(source)
        return result

    def native_entry(name, source, at, role, expansion=None, token=None, collision=None):
        row = native.globals.get(name)
        if row:
            category, ident, kind = 'symbol', 'symbol.' + name, 'global'
        else:
            row = native.functions.get(name)
            kind = 'function'
            if not row:
                row = native.macro_declaration(name)
                kind = 'macro'
            if not row:
                row = native.constants.get(name) or native.types.get(name)
                kind = 'enum_constant' if name in native.constants else 'type'
            if not row:
                return None
            category, ident = 'loader', 'loader.' + name
        ns, a, b, header = row
        entry = add(ident, category, name, ns, a, b, header='<' + header + '>' if header else None, api_kind=kind)
        if header is None and name.startswith('VOP_'):
            entry['api_kind'] = 'generated_vnode_operation'
            entry['generated_header'] = '"vnode_if.h"'
        if collision is not None:
            evidence = source.site(at, 'reader', local_declaration=collision,
                                   rejection_reason=collision.get('binding_kind', 'function-scope')
                                   + ' C declarator, not the same-named native API')
            if evidence not in entry.setdefault('excluded_name_joins', []):
                entry['excluded_name_joins'].append(evidence)
            return entry
        trace = [{'name': name, 'definition': {'path': definition[0], 'line': definition[1],
                  'conditions': list(definition[2]), 'tier_branch': _tier(definition[2])} if definition else None}
                 for name, definition in token.expansions] if token else []
        conditions = source.conditions(at) + [c for item in trace if item['definition']
                                              for c in item['definition']['conditions']]
        assertion_only = any(re.fullmatch(r'[A-Z_]*ASSERT(?:_[A-Z_]*)?|MPASS', item['name'])
                             for item in trace)
        site(entry, source, at, role, **({'expanded_expression': expansion} if expansion else {}),
             macro_expansions=trace, activation_conditions=conditions,
             execution_scope=_execution_scope(conditions), assertion_only=assertion_only)
        return entry

    for s in files:
        ts = s.ts
        is_loader = s.relative.startswith('kmod/')
        bindings = _local_bindings(s, native) if is_loader else {}
        # Include the raw spelling as well as expansion: macros themselves are APIs.
        local_macros = scoped_macros(s)
        macros = {**native.macros, **local_macros} if is_loader else local_macros
        expanded = _expand(ts, MacroScope(s, macros))
        for scan, expanded_pass in ((ts, False), (expanded, True)):
            match = pairs(scan)
            member_declarations = _member_declarations(s, scan, match) if is_loader else {}
            for i, t in enumerate(scan):
                value = t.value
                if value in kabi_fields:
                    entry = kabi_fields[value]
                    role = 'provider' if s is tables and i and scan[i - 1].value == '->' and i + 1 < len(scan) and scan[i + 1].value == '=' else (_role(scan, i) if entry['category'] == 'kabi_offset' else 'reader')
                    site(entry, s, t.start, role, **({'expanded_expression': spelling(scan[max(0, i - 8):i + 9])} if expanded_pass else {}))
                if value in import_fields and i and scan[i - 1].value in ('->', '.'):
                    role = 'caller' if _import_call(scan, i, match) else 'reader'
                    if s is tables:
                        role = 'provider'
                    site(import_fields[value], s, t.start, role)
                if is_loader:
                    # Only native-header-resolved identifiers are classified. Local
                    # function names and C keywords do not become guessed BSD APIs.
                    call = i + 1 < len(scan) and scan[i + 1].value == '('
                    member = i and scan[i - 1].value in ('->', '.', 'struct', 'union', 'enum')
                    function = s.site(t.start, 'reader')['function']
                    collision = next((b['declaration'] for b in reversed(bindings.get(function, {}).get(value, []))
                                      if b['start'] <= t.start < b['end']), None)
                    collision = member_declarations.get((t.start, value), collision)
                    if collision and not member and (value in native.functions or value in native.globals):
                        native_entry(value, s, t.start, 'reader', token=t, collision=collision)
                    elif value not in _WORDS and value not in loader_functions and not member:
                        if value in native.globals:
                            native_entry(value, s, t.start, _role(scan, i), spelling(scan[max(0, i - 6):i + 7]) if expanded_pass else None, token=t)
                        elif value in native.types or value in native.constants or (value in native.macros and not call):
                            native_entry(value, s, t.start, 'reader', token=t)
                        elif call and (value in native.functions or value in native.macros):
                            native_entry(value, s, t.start, 'caller', spelling(scan[i:min(match.get(i + 1, i + 1) + 1, i + 80)]) if expanded_pass else None, token=t)
                        elif value in native.functions and (expanded_pass or (i and scan[i - 1].value in ('&', '='))):
                            native_entry(value, s, t.start, 'provider',
                                         spelling(scan[max(0, i - 4):i + 5]) if expanded_pass else None, token=t)
        # Native APIs used as addresses by the import table are providers, not calls.
        if is_loader:
            for entry in import_fields.values():
                for provider in entry.get('provider_expressions', []):
                    for name in re.findall(r'[A-Za-z_]\w*', provider):
                        for t in ts:
                            if t.value == name:
                                native_entry(name, s, t.start, 'provider')
        # Explicit assembly and asserted layouts are assumptions, not kernel symbols.
        for i, t in enumerate(ts[:-1]):
            if t.value not in ('__asm__', '__asm', 'asm', '_Static_assert'):
                continue
            j = i + 1
            if ts[j].value in ('volatile', '__volatile__'):
                j += 1
            if j >= len(ts) or ts[j].value != '(' or j not in s.match:
                continue
            end = s.match[j]
            expression = s.text[t.start:ts[end].end]
            kind = 'layout_assert' if t.value == '_Static_assert' else 'assembly'
            digest = hashlib.sha256(spelling(ts[i:end + 1]).encode()).hexdigest()[:12]
            name = s.relative.replace('/', '.') + '.' + kind + '.' + digest
            entry = add('inline.' + name, 'inline', name, s, t.start, ts[end].end, api_kind=kind)
            site(entry, s, t.start, 'reader', expression)
        if s.path.suffix == '.S':
            name = s.relative.replace('/', '.')
            entry = add('inline.' + name, 'inline', name, s, 0, len(s.text), api_kind='assembly_file')
            site(entry, s, 0, 'provider')
        # Callback installation in a sysent/sysentvec clone, after expanding the
        # field-access helper. The native member is the stable interface identity.
        for field, entry in kabi_fields.items():
            if entry['category'] != 'kabi_offset' or entry['struct'] not in ('sysentvec', 'sysent'):
                continue
            for i, t in enumerate(expanded):
                if t.value != field or _role(expanded, i) != 'writer':
                    continue
                j = i
                while j < len(expanded) and expanded[j].value not in (';', '{', '}'):
                    j += 1
                part = expanded[i:j]
                assign = next((n for n, x in enumerate(part) if x.value == '='), None)
                if assign is None:
                    continue
                rhs = part[assign + 1:]
                targets = [x.value for x in rhs if x.value in own_functions]
                if not targets:
                    continue
                name = entry['struct'] + '.' + entry['field']
                hook = add('hook.' + name, 'hook', name, kabi,
                           next(a for args, a, _ in _x_list(kabi, 'LKL_KABI_OFFSETS' if entry['required'] else 'LKL_KABI_OPTIONAL_OFFSETS') if args == [entry['struct'], entry['field']]),
                           native_targets=sorted(set(targets)))
                hook['native_targets'] = sorted(set(hook['native_targets']) | set(targets))
                site(hook, s, t.start, 'provider')
    # The native loader also compiles real BSD structures, outside the opaque
    # blob ABI. Record those compiler-resolved offsets and by-value sizes too.
    for s in files:
        if not s.relative.startswith('kmod/'):
            continue
        variables, declarations = _native_variables(s, native)
        local_macros = scoped_macros(s)
        expanded = _expand(s.ts, MacroScope(s, {**native.macros, **local_macros}))

        def layout_entry(tag, field=None):
            key = tag + '_' + field if field else 'sizeof_' + tag
            if key in kabi_fields:
                return kabi_fields[key]
            row = native.structs.get(tag, {}).get(field) if field else native.struct_declarations.get(tag)
            if row is None:
                return None
            ns, a, b, header = row
            name = tag + '.' + field if field else tag
            return add('inline.' + ('struct.' if field else 'sizeof.') + name,
                       'inline', name, ns, a, b, struct=tag, field=field,
                       header='<' + header + '>',
                       api_kind='native_member_offset' if field else 'native_struct_size')

        for name, tag, by_value, at in declarations:
            if by_value:
                entry = layout_entry(tag)
                if entry:
                    site(entry, s, s.ts[at].start, 'provider')
                # moduledata_t and other positional native callback tables.
                j = at + 1
                if j + 1 < len(s.ts) and [x.value for x in s.ts[j:j + 2]] == ['=', '{'] and j + 1 in s.match:
                    values = arguments(s.ts[j + 2:s.match[j + 1]])
                    for field, value in zip(native.structs.get(tag, {}), values):
                        targets = [t.value for t in value if t.value in own_functions]
                        if targets:
                            row = native.structs[tag][field]
                            ns, a, b, header = row
                            hook = add('hook.' + tag + '.' + field, 'hook', tag + '.' + field,
                                       ns, a, b, native_targets=sorted(set(targets)), header='<' + header + '>')
                            site(hook, s, value[0].start, 'provider', callback_expression=spelling(value))
        for scan, is_expanded in ((s.ts, False), (expanded, True)):
            match = pairs(scan)
            for i in range(1, len(scan) - 1):
                if scan[i].value not in ('->', '.') or not _IDENT.fullmatch(scan[i + 1].value):
                    continue
                base, field = scan[i - 1], scan[i + 1]
                function = s.site(base.start, 'reader')['function']
                receiver = _receiver(scan, i, match)
                tag = variables.get((function, receiver), variables.get((None, receiver)))
                if tag is None:
                    continue
                entry = layout_entry(tag, field.value)
                if entry:
                    site(entry, s, field.start, _role(scan, i + 1),
                         **({'expanded_expression': spelling(scan[max(0, i - 4):i + 5])} if is_expanded else {}))
                elif not is_expanded:
                    diagnostics['unresolved_declarations'].append({
                        'path': s.relative, 'line': s.line(field.start), 'severity': 'warning',
                        'message': 'Native member declaration was not resolved', 'struct': tag, 'field': field.value})
        # A designated function pointer initializer may be nested (the bootstrap
        # syscall lives in syscall_helper_data.new_sysent.sy_call).
        for i in range(1, len(s.ts) - 2):
            if s.ts[i - 1].value != '.' or s.ts[i + 1].value != '=':
                continue
            field = s.ts[i].value
            candidates = [(tag, fields[field]) for tag, fields in native.structs.items() if field in fields]
            if len(candidates) != 1:
                continue
            j = i + 2
            while j < len(s.ts) and s.ts[j].value not in (',', ';', '}'):
                j += 1
            targets = [t.value for t in s.ts[i + 2:j] if t.value in own_functions]
            if targets:
                tag, (ns, a, b, header) = candidates[0]
                hook = add('hook.' + tag + '.' + field, 'hook', tag + '.' + field,
                           ns, a, b, native_targets=sorted(set(targets)), header='<' + header + '>')
                hook['native_targets'] = sorted(set(hook['native_targets']) | set(targets))
                site(hook, s, s.ts[i].start, 'provider')
    # Function-pointer parameters are native callback interfaces even when a
    # wrapper forwards a runtime-selected callback instead of a named function.
    callbacks = {}
    for name, entry in import_fields.items():
        ts = tokens(entry['signature'])
        match = pairs(ts)
        for i in range(2, len(ts) - 2):
            if ts[i].value == name and [x.value for x in ts[i - 2:i]] == ['(', '*'] and ts[i + 2].value == '(' and i + 2 in match:
                for n, part in enumerate(arguments(ts[i + 3:match[i + 2]])):
                    callback = re.search(r'\(\s*\*\s*([A-Za-z_]\w*)\s*\)', spelling(part))
                    if callback:
                        callbacks.setdefault(name, []).append((n, callback[1], spelling(part)))
                break
    for s in files:
        ts = _expand(s.ts, MacroScope(s, scoped_macros(s)))
        match = pairs(ts)
        for i, t in enumerate(ts):
            if t.value not in callbacks or not i or ts[i - 1].value not in ('->', '.') or not _import_call(ts, i, match):
                continue
            j = i + 1
            while j < len(ts) and ts[j].value == ')':
                j += 1
            if j not in match:
                continue
            args = arguments(ts[j + 1:match[j]])
            for n, name, signature in callbacks[t.value]:
                value = [x.value for x in args[n]] if n < len(args) else []
                noncast = [x for x in value if x not in ('(', ')', '*', 'void', 'const', 'volatile')]
                if n >= len(args) or noncast == ['NULL'] or (len(noncast) == 1 and re.fullmatch(r'0[uUlL]*', noncast[0])):
                    continue
                imported = import_fields[t.value]
                hook_name = 'kimports.' + t.value + '.' + name
                hook = add('hook.' + hook_name, 'hook', hook_name, imports,
                           next(part[0].start for field, part in _table_members(imports, 'lkl_kimports') if field == t.value),
                           signature=signature, native_targets=[])
                hook['native_targets'] = sorted(set(hook['native_targets']) | {x.value for x in args[n] if x.value in own_functions})
                site(hook, s, t.start, 'provider', callback_expression=spelling(args[n]))
    # Calls absent from both this source and the indexed native headers remain
    # visible diagnostics, not fabricated API declarations (notably 11-only KPIs
    # when indexing a 14.4 tree).
    callable_variables = set()
    for s in files:
        aliases = set(re.findall(r'\btypedef\b[^;]*?\(\s*\*\s*(\w+)\s*\)', s.text))
        for i, t in enumerate(s.ts[:-1]):
            if t.value in aliases and _IDENT.fullmatch(s.ts[i + 1].value):
                callable_variables.add(s.ts[i + 1].value)
    for s in files:
        if not s.relative.startswith('kmod/'):
            continue
        local = scoped_macros(s)
        bindings = _local_bindings(s, native)
        for i, t in enumerate(s.ts[:-1]):
            if (_IDENT.fullmatch(t.value) and s.ts[i + 1].value == '(' and t.value not in _WORDS
                    and t.value not in own_functions and t.value not in local
                    and t.value not in callable_variables and t.value not in native.functions
                    and not any(binding['start'] <= t.start < binding['end']
                                for binding in bindings.get(s.site(t.start, 'caller')['function'], {}).get(t.value, ()))
                    and t.value not in native.macros and not t.value.startswith('__builtin_')
                    and (not i or s.ts[i - 1].value not in ('->', '.'))):
                diagnostics['unresolved_declarations'].append({
                    'path': s.relative, 'line': s.line(t.start), 'severity': 'warning',
                    'message': 'Direct call unresolved by available native headers',
                    'name': t.value, 'tier_branch': _tier(s.conditions(t.start))})
                entry = add('loader.' + t.value, 'loader', t.value, s, t.start,
                            header=None, api_kind='source_call_unresolved_header')
                site(entry, s, t.start, 'caller')
    # Source-owned malloc types are native globals even though their declaration
    # is generated by a native macro rather than an explicit `extern` statement.
    for s in files:
        for t, args, end in _macro_calls(s, 'MALLOC_DEFINE'):
            if args and len(args[0]) == 1:
                name = args[0][0].value
                entry = add('symbol.' + name, 'symbol', name, s, t.start, s.ts[end].end, api_kind='malloc_type', header='<sys/malloc.h>')
                site(entry, s, t.start, 'provider')
                for other in files:
                    if other.relative.startswith('kmod/'):
                        for token in other.ts:
                            if token.value == name:
                                site(entry, other, token.start, 'reader')
    # Highlight imported declarations whose use/binding was not mistaken for a
    # native symbol. No claim of PS5 address availability is made here.
    # Preserve the native declarations for BOTH tiers, not just the preferred
    # header used for the entry's primary declaration. Adapter dependencies are
    # traced through their actual source bodies, never a name-to-header guess.
    for entry in entries.values():
        names = {entry['name']}
        if entry['category'] == 'kimports':
            for expression in entry.get('provider_expressions', []):
                names.update(re.findall(r'[A-Za-z_]\w*', expression))
            for source in files:
                if not source.relative.startswith('kmod/'):
                    continue
                for a, b, name in source.functions:
                    if name in names:
                        names.update(t.value for t in source.ts if a <= t.start < b and _IDENT.fullmatch(t.value))
        declarations = []
        native_names = set()
        for index in native_sources:
            rows = []
            if entry['category'] in ('kimports', 'loader', 'symbol'):
                for name in sorted(names):
                    row = index.functions.get(name) or index.globals.get(name) or index.types.get(name) or index.constants.get(name)
                    if row:
                        rows.append(row)
                        native_names.add(name)
            elif entry['category'] == 'kabi_offset' or entry.get('api_kind') == 'native_member_offset':
                row = index.structs.get(entry['struct'], {}).get(entry['field'])
                if row:
                    rows.append(row)
            elif entry['category'] == 'kabi_size' or entry.get('api_kind') == 'native_struct_size':
                row = index.struct_declarations.get(entry['name'])
                if row:
                    rows.append(row)
            for source, a, b, header in rows:
                declaration = source.declaration(a, b)
                if declaration not in declarations:
                    declarations.append(declaration)
                if entry['category'] == 'kimports' and entry.get('header') is None and header:
                    entry['header'] = '<' + header + '>'
        if declarations:
            entry['native_declarations'] = declarations
        if entry['category'] == 'kimports':
            entry['native_symbols'] = sorted(native_names)
    result = sorted(entries.values(), key=lambda e: e['id'])
    for entry in result:
        scopes = sorted({s['execution_scope'] for s in entry['sites']})
        entry['execution_scopes'] = scopes
        entry['assertion_only'] = bool(entry['sites']) and all(s.get('assertion_only', False) for s in entry['sites'])
        if not entry['sites'] and entry.get('excluded_name_joins'):
            entry['dependency_class'] = 'non-dependency-name-collision'
        elif scopes == ['ifacetest-only']:
            entry['dependency_class'] = 'ifacetest-only'
        elif entry['assertion_only']:
            entry['dependency_class'] = 'assertion-only'
        else:
            entry['dependency_class'] = 'production-or-config-conditional'
        entry['native_binding_required'] = entry['dependency_class'] != 'non-dependency-name-collision'
        entry['production_dependency'] = entry['dependency_class'] not in (
            'non-dependency-name-collision', 'ifacetest-only')
        entry['exercise_policy'] = ('do-not-trigger-assertion' if entry['assertion_only']
                                    else 'not-applicable' if not entry['native_binding_required']
                                    else 'requires-native-case')
        calls = [s for s in entry['sites'] if s['role'] == 'caller']
        entry['call_evidence'] = {
            'production_nonassertion': sum(s['execution_scope'] != 'ifacetest-only'
                                           and not s.get('assertion_only', False) for s in calls),
            'production_assertion_only': sum(s['execution_scope'] != 'ifacetest-only'
                                             and s.get('assertion_only', False) for s in calls),
            'ifacetest_only': sum(s['execution_scope'] == 'ifacetest-only' for s in calls),
            'proof_scope': 'potential source dependencies; not compiled reachability or runtime execution'}
        if entry['assertion_only']:
            entry['assertion_activation'] = 'configuration-dependent assertion and failed predicate; no claim of runtime reachability'
        entry['sites'].sort(key=lambda x: (x['path'], x['line'], x['role'], x['expression'], x.get('expanded_expression', '')))
    native_provenance = []
    for index in native_sources:
        if index.root is None:
            continue
        item = {'native_header_source_root': str(index.root),
                'native_header_version': index.version,
                'header_evidence_tier': {11: '11-only', 14: '14-only'}.get(index.version // 100000),
                'git_revision': None, 'git_tree': None}
        probe = subprocess.run(['git', '-C', str(index.root), 'rev-parse', '--show-toplevel'],
                               capture_output=True, text=True, check=False)
        # An rsynced header cache inside the project is NOT a FreeBSD git tree.
        if probe.returncode == 0 and Path(probe.stdout.strip()).resolve() in (index.root.resolve(), index.root.parent.resolve()):
            revision = subprocess.run(['git', '-C', str(index.root), 'rev-parse', 'HEAD', 'HEAD^{tree}'],
                                      capture_output=True, text=True, check=False)
            values = revision.stdout.splitlines()
            item.update(git_revision_exit=revision.returncode,
                        git_revision=values[0] if len(values) == 2 else None,
                        git_tree=values[1] if len(values) == 2 else None)
        else:
            item['source_kind'] = 'header_snapshot'
        native_provenance.append(item)
    provenance = {**(native_provenance[0] if native_provenance else {}), 'native_sources': native_provenance}
    provenance['extractor_sha256'] = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    return {'entries': result,
            'source_sha256': {s.relative: hashlib.sha256(s.data).hexdigest() for s in sorted(sources.values(), key=lambda x: x.relative)},
            'diagnostics': diagnostics,
            'provenance': provenance,
            'coverage': {'method': 'lexical C plus header-resolved names and bounded macro expansion',
                         'preprocessor': 'local #define/#undef lifetime; union of unknown configuration branches; excludes lint, C++ and standalone branches; not a per-build preprocessor trace',
                         'native_header_root': str(native.root) if native.root else None,
                         'counts': dict(sorted(Counter(e['category'] for e in result).items())),
                         'elf': 'not_supplied'}}


def extract_elf(path: Path) -> dict:
    """Inspect exactly the caller-selected ELF, including DYNSYM and all RELAs."""
    path = Path(path).resolve()
    reader = Path(__file__).resolve().parents[1] / 'core/build/elf.py'
    spec = importlib.util.spec_from_file_location('_bsd_iface_elf', reader)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    elf = module.ELF(path)
    undefined, dynamic_imports = [], []
    for section in elf.sections:
        if section['type'] not in (2, 11):
            continue
        names = elf.contents(elf.sections[section['link']])
        for at in range(section['offset'], section['offset'] + section['size'], section['entsize']):
            name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', elf.data, at)
            name = elf.string(names, name)
            if name and shndx == 0:
                row = {'name': name, 'binding': info >> 4, 'type': info & 15, 'table': section['name']}
                undefined.append(row)
                if section['type'] == 11:
                    dynamic_imports.append(row)
    relocations = [{'offset': offset, 'type': kind, 'symbol_index': symbol, 'addend': addend}
                   for offset, kind, symbol, addend in elf.relocations()]
    bad = [r for r in relocations if r['type'] != 8 or r['symbol_index'] != 0]
    return {'status': 'inspected', 'path': str(path), 'sha256': hashlib.sha256(elf.data).hexdigest(),
            'undefined_symbols': undefined, 'dynamic_imports': dynamic_imports,
            'relocations': relocations,
            'closure': {'static_pie': elf.type == 3, 'no_undefined_symbols': not undefined,
                        'relative_relocations_only': not bad, 'invalid_relocations': bad,
                        'relocation_count': len(relocations),
                        'codegen': 'not_run; use tests/core_blob_closure_host.py for FP/SIMD/red-zone closure'},
            'reader': {'path': str(reader), 'sha256': hashlib.sha256(reader.read_bytes()).hexdigest()}}
