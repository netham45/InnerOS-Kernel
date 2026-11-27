#!/usr/bin/env python3
"""Static per-case call plan (write-ahead option A): what a case will call, with which arguments.

The plan is derived from the PS5 family sources (ps5/iface/families/*.h), not measured: it names the
dispatch arm of the case, every function reachable from it in those sources (bounded depth), the bound
kernel interfaces each function references (PS5_BINDING_* tokens mapped back to inventory IDs), every
call expression in source order with its literal argument text, and every assertion message. It goes
into the BEGIN record, which the gateway makes durable before the runtime is allowed to execute the
case, so after a crash the last BEGIN names the interface, parameters and steps that were about to run.
Runtime-derived values (allocated addresses, live object contents) are NOT in it.
"""
import json
from pathlib import Path
import re

MAX_DEPTH = 3
MAX_ARG_CHARS = 400
MAX_PLAN_BYTES = 96 * 1024
SKIP_CALLEES = {'if', 'while', 'for', 'switch', 'sizeof', 'return', 'defined', '_Static_assert', 'offsetof',
                '__alignof__', 'typeof', 'else'}
KEYWORDS = SKIP_CALLEES | {'do', 'case', 'goto'}


def strip_comments(text):
    """Remove comments and keep every newline, so line numbers still match the file."""
    out, i, n = [], 0, len(text)
    while i < n:
        two = text[i:i + 2]
        if two == '/*':
            end = text.find('*/', i + 2)
            end = n if end < 0 else end + 2
            out.append(re.sub(r'[^\n]', ' ', text[i:end]))
            i = end
        elif two == '//':
            end = text.find('\n', i)
            end = n if end < 0 else end
            out.append(' ' * (end - i))
            i = end
        elif text[i] in '"\'':
            quote, j = text[i], i + 1
            while j < n and text[j] != quote:
                j += 2 if text[j] == '\\' else 1
            out.append(text[i:j + 1])
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return ''.join(out)


def strip_preprocessor(text):
    """Blank preprocessor directives (and their continuations); macros are not functions."""
    out, lines, continued = [], text.split('\n'), False
    for line in lines:
        directive = continued or line.lstrip().startswith('#')
        continued = directive and line.rstrip().endswith('\\')
        out.append('' if directive else line)
    return '\n'.join(out)


def match_close(text, open_index, opener, closer):
    depth, i, n = 0, open_index, len(text)
    while i < n:
        c = text[i]
        if c in '"\'':
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            i = j
        elif c == opener:
            depth += 1
        elif c == closer:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


class PlanIndex:
    def __init__(self, root, bindings_path=None):
        self.root = Path(root)
        self.files = {}
        self.functions = {}
        for path in sorted((self.root / 'ps5/iface/families').glob('*.h')):
            text = strip_preprocessor(strip_comments(path.read_text(errors='replace')))
            self.files[path.name] = text
            self._index_functions(path.name, text)
        self.ids = self._load_ids(bindings_path or self.root / 'ps5/iface/ps5_bindings.json')

    @staticmethod
    def _load_ids(path):
        data = json.loads(Path(path).read_text())
        ids = [r['id'] for r in data['records']] + list(data.get('helpers', {}))
        table = {re.sub(r'[^A-Za-z0-9]', '_', i).upper(): i for i in ids}
        return sorted(table.items(), key=lambda kv: -len(kv[0]))

    def interface_for(self, token):
        for key, ident in self.ids:
            if token == key or token.startswith(key + '_'):
                return ident
        return None

    def _index_functions(self, name, text):
        depth, segment_start, i, n = 0, 0, 0, len(text)
        while i < n:
            c = text[i]
            if c in '"\'':
                j = i + 1
                while j < n and text[j] != c:
                    j += 2 if text[j] == '\\' else 1
                i = j
            elif c == '{':
                if depth == 0:
                    segment = text[segment_start:i]
                    m = re.search(r'(\w+)\s*\(', segment)
                    close = match_close(text, i, '{', '}')
                    if m and m.group(1) not in KEYWORDS and close > 0:
                        self.functions.setdefault(m.group(1), (name, text.count('\n', 0, i) + 1, text[i:close + 1]))
                    if close > 0:
                        i = close
                        segment_start = close + 1
                        continue
                depth += 0
            elif c in ';}' and depth == 0:
                segment_start = i + 1
            i += 1

    def arm(self, macro):
        """Text of `case <macro>_INDEX:` through its break/return, plus the dispatch tail when it breaks out."""
        label = re.compile(r'case\s+' + re.escape(macro) + r'_INDEX\s*:')
        for fname, (file, line, body) in self.functions.items():
            m = label.search(body)
            if not m:
                continue
            pos = m.end()
            while True:  # shared arms: skip further labels
                nxt = re.match(r'\s*case\s+\w+\s*:', body[pos:])
                if not nxt:
                    break
                pos += nxt.end()
            end = len(body)
            depth = 0
            for k in range(pos, len(body)):
                ch = body[k]
                depth += ch == '{'
                depth -= ch == '}'
                if depth < 0:
                    end = k
                    break
                if depth == 0 and re.match(r'\s*(case\s+\w+\s*:|default\s*:)', body[k:k + 80]) and k > pos \
                        and body[k - 1] in '\n ;}':
                    end = k
                    break
            arm = body[pos:end].strip()
            tail = ''
            if re.search(r'\bbreak\s*;\s*$', arm):
                sw = body.find('switch', 0)
                if sw >= 0:
                    open_ = body.find('{', sw)
                    close = match_close(body, open_, '{', '}')
                    if close > 0:
                        tail = body[close + 1:].strip()
            return dict(dispatch=fname, file=file, line=line + body[:m.start()].count('\n'),
                        text=arm, tail=tail)
        return self.index_arm(macro)

    def index_arm(self, macro):
        """Layout/loader families dispatch with `if (index == MACRO_INDEX)`: use that block (or the lines around
        the token) and mark the enclosing function as a shared dispatcher."""
        token = macro + '_INDEX'
        for fname, (file, line, body) in self.functions.items():
            m = re.search(r'index\s*==\s*' + re.escape(token) + r'\s*\)\s*\{', body) or re.search(re.escape(token), body)
            if not m:
                continue
            if body[m.end() - 1] == '{':
                close = match_close(body, m.end() - 1, '{', '}')
                text = body[m.start():close + 1] if close > 0 else body[m.start():m.start() + 800]
            else:
                a = max(0, body.rfind('\n', 0, max(0, m.start() - 200)))
                text = body[a:m.end() + 400]
            return dict(dispatch=fname, file=file, line=line + body[:m.start()].count('\n'), text=text.strip(),
                        tail='', shared_dispatcher=True)
        return None

    def analyse(self, text, base_file, depth, seen, functions):
        interfaces, calls, checks, helpers = [], [], [], []
        for token in re.findall(r'PS5_(?:BINDING|CASE)_(\w+?)(?:_TEXT_OFFSET|_DATA_OFFSET|_FIELD_OFFSET|_VALUE|_SIZE|_OFFSET)\b', text):
            ident = self.interface_for(token)
            if ident and ident not in interfaces:
                interfaces.append(ident)
        for m in re.finditer(r'\b([A-Za-z_]\w*)\s*\(', text):
            callee = m.group(1)
            if callee in SKIP_CALLEES:
                continue
            close = match_close(text, m.end() - 1, '(', ')')
            if close < 0:
                continue
            args = re.sub(r'\s+', ' ', text[m.end():close]).strip()
            if args.startswith('*'):  # `(type (*)(...))` cast, not a call
                continue
            if callee == 'iface_check':
                literals = re.findall(r'"((?:[^"\\]|\\.)*)"', args)
                checks.append(literals[-1] if literals else args[:MAX_ARG_CHARS])
                continue
            calls.append(dict(callee=callee, args=args[:MAX_ARG_CHARS] + ('...' if len(args) > MAX_ARG_CHARS else ''),
                              defined_in_families=callee in self.functions))
            if callee in self.functions:
                helpers.append(callee)
        entry = dict(interfaces=interfaces, calls=calls, checks=checks)
        if depth < MAX_DEPTH:
            for callee in helpers:
                if callee in seen:
                    continue
                seen.add(callee)
                file, line, body = self.functions[callee]
                sub = self.analyse(body, file, depth + 1, seen, functions)
                functions.append(dict(name=callee, file=file, line=line, depth=depth + 1, **sub))
        return entry

    def plan(self, case):
        binding = case.get('binding') or {}
        macro = binding.get('macro')
        plan = dict(inventory_id=case['inventory_id'], macro=macro, source='static: ps5/iface/families (not measured)',
                    setup=binding.get('setup'), cleanup=binding.get('cleanup'), invariant=binding.get('invariant'),
                    execution=binding.get('execution'), runtime_owner=binding.get('runtime_owner'),
                    phase=binding.get('phase'), kernel_callbacks=binding.get('kernel_callbacks'),
                    supporting_bindings=sorted((binding.get('supporting_bindings') or {})))
        if not macro:
            plan['note'] = 'no family case: native or host-bound ID'
            return plan
        arm = self.arm(macro)
        if arm is None:
            plan['error'] = f'no dispatch arm for {macro}_INDEX in ps5/iface/families'
            return plan
        functions = []
        text = arm['text'] + '\n' + arm['tail']
        top = self.analyse(text, arm['file'], 0, {arm['dispatch']}, functions)
        plan.update(arm=dict(dispatch=arm['dispatch'], file=arm['file'], line=arm['line'],
                             text=re.sub(r'\s+', ' ', arm['text'])[:1200],
                             tail=re.sub(r'\s+', ' ', arm['tail'])[:1200] or None),
                    arm_interfaces=top['interfaces'], arm_calls=top['calls'], functions=functions)
        if arm.get('shared_dispatcher'):
            plan['arm']['shared_dispatcher'] = True
        encoded = json.dumps(plan, sort_keys=True)
        if len(encoded) > MAX_PLAN_BYTES:
            for f in functions:
                f['calls'] = f['calls'][:40]
                f['checks'] = f['checks'][:40]
            plan['truncated'] = True
        return plan
