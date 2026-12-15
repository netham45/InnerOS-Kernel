"""Printf/log format harvesting at a git commit (never the working tree).

Sources (all read with ``git show <commit>:<path>``):
  core         lkl-freebsd core/**: every string-literal group (``lkl_printf("ps5: ..."``, GPU_CTX_LOG, ...)
  kernel       lkl-freebsd kernel/** files that mention ``virtgpu-`` (guest pr_info/pr_warn sites)
  compositor   ps5_wayland compositor/src, common, gpu-server (ps5log, wlr_log, session sampler awk)

A ``Fmt`` is one concatenated C string literal (adjacent literals and PRI* macros joined) together with the
innermost enclosing call name.  ``fmt_to_pattern`` maps a format to a regex plus typed fields; families.py uses it
to generate and to verify its declarations against the code.
"""
import re
import subprocess
from dataclasses import dataclass

CORE_REPO = '/home/netham45/lkl-freebsd'
FRONT_REPO = '/home/netham45/ps5_wayland'

_PRI = {'PRIu64': 'llu', 'PRId64': 'lld', 'PRIx64': 'llx', 'PRIX64': 'llX', 'PRIu32': 'u', 'PRId32': 'd',
        'PRIx32': 'x', 'PRIuPTR': 'lu', 'PRIdPTR': 'ld', 'PRIxPTR': 'lx', 'PRIu16': 'u', 'PRIu8': 'u',
        'PRIuMAX': 'ju', 'PRIdMAX': 'jd'}


@dataclass(frozen=True)
class Fmt:
    repo: str        # 'core' | 'kernel' | 'front'
    path: str
    line: int
    fn: str          # innermost enclosing call identifier ('' if none)
    text: str        # concatenated literal

    def __str__(self):
        return f'{self.repo}:{self.path}:{self.line} {self.fn}({self.text!r})'


def git(repo, *args, check=True):
    p = subprocess.run(['git', '-C', repo, *args], capture_output=True)
    if check and p.returncode:
        raise RuntimeError(f'git {args}: {p.stderr.decode(errors="replace")[:200]}')
    return p.stdout


def git_show(repo, commit, path):
    return git(repo, 'show', f'{commit}:{path}').decode('utf-8', 'replace')


def git_files(repo, commit, *pathspecs):
    out = git(repo, 'ls-tree', '-r', '--name-only', commit, '--', *pathspecs)
    return [x for x in out.decode().split('\n') if x]


def git_grep_files(repo, commit, pattern, *pathspecs):
    out = git(repo, 'grep', '-l', '-I', '-e', pattern, commit, '--', *pathspecs, check=False)
    return [x.split(':', 1)[1] for x in out.decode().split('\n') if ':' in x]


_ESC = {'n': '\n', 't': '\t', 'r': '\r', '\\': '\\', '"': '"', "'": "'", '0': '\0', 'a': '\a', 'b': '\b',
        'f': '\f', 'v': '\v'}


def literal_groups(src):
    """Yield (line, fn, text) for each group of adjacent C string literals (PRI* macros inlined)."""
    i, n, line = 0, len(src), 1
    stack = []            # identifier before each open '(' (or '')
    last_ident = ''
    group = None          # [line, fn, parts]

    def close():
        nonlocal group
        if group is not None:
            yield (group[0], group[1], ''.join(group[2]))
            group = None

    while i < n:
        c = src[i]
        if c == '\n':
            line += 1
            i += 1
        elif c in ' \t\r\\':
            i += 1
        elif c == '/' and src.startswith('//', i):
            j = src.find('\n', i)
            i = n if j < 0 else j
        elif c == '/' and src.startswith('/*', i):
            j = src.find('*/', i + 2)
            j = n if j < 0 else j + 2
            line += src.count('\n', i, j)
            i = j
        elif c == '"':
            j, buf = i + 1, []
            while j < n and src[j] != '"':
                if src[j] == '\\' and j + 1 < n:
                    e = src[j + 1]
                    if e == '\n':
                        line += 1
                        j += 2
                        continue
                    if e == 'x':
                        k = j + 2
                        while k < n and src[k] in '0123456789abcdefABCDEF':
                            k += 1
                        buf.append(chr(int(src[j + 2:k] or '0', 16) & 0xff))
                        j = k
                        continue
                    buf.append(_ESC.get(e, e))
                    j += 2
                else:
                    buf.append(src[j])
                    j += 1
            if group is None:
                group = [line, stack[-1] if stack else last_ident, []]
            group[2].append(''.join(buf))
            i = j + 1
        elif c == "'":
            j = i + 1
            while j < n and src[j] != "'":
                j += 2 if src[j] == '\\' else 1
            yield from close()
            i = j + 1
        elif c.isalpha() or c == '_':
            j = i
            while j < n and (src[j].isalnum() or src[j] == '_'):
                j += 1
            word = src[i:j]
            if group is not None and word in _PRI:
                group[2].append(_PRI[word])
            else:
                yield from close()
                last_ident = word
            i = j
        elif c == '(':
            yield from close()
            stack.append(last_ident)
            last_ident = ''
            i += 1
        elif c == ')':
            yield from close()
            if stack:
                stack.pop()
            last_ident = ''
            i += 1
        else:
            yield from close()
            if not c.isdigit():
                last_ident = ''
            i += 1
    yield from close()


def harvest_file(repo_tag, repo, commit, path, min_len=6):
    try:
        src = git_show(repo, commit, path)
    except RuntimeError:
        return []
    out = []
    for line, fn, text in literal_groups(src):
        if len(text) >= min_len and (('%' in text) or ' ' in text or '=' in text):
            out.append(Fmt(repo_tag, path, line, fn, text))
    return out


_CACHE = {}


def harvest(core_commit, front_commit, kernel_commit=None):
    """All formats at the commits.  Returns dict repo-tag -> [Fmt]."""
    key = (core_commit, front_commit, kernel_commit)
    if key in _CACHE:
        return _CACHE[key]
    kernel_commit = kernel_commit or core_commit
    core = []
    for p in git_files(CORE_REPO, core_commit, 'core', 'src', 'host'):
        if p.endswith(('.c', '.inc', '.h')):
            core += harvest_file('core', CORE_REPO, core_commit, p)
    kern = []
    for p in git_grep_files(CORE_REPO, kernel_commit, 'virtgpu-', 'kernel/drivers/gpu', 'kernel/arch/lkl'):
        kern += harvest_file('kernel', CORE_REPO, kernel_commit, p)
    front = []
    for p in git_files(FRONT_REPO, front_commit, 'compositor/src', 'common', 'gpu-server'):
        if p.endswith(('.c', '.h', '.inc')) and '/tests/' not in p and '/test/' not in p:
            front += harvest_file('front', FRONT_REPO, front_commit, p)
    res = {'core': core, 'kernel': kern, 'front': front}
    _CACHE[key] = res
    return res


def all_formats(h):
    return [f for v in h.values() for f in v]


# --- format -> pattern ----------------------------------------------------------------------------------------------

_CONV = re.compile(r'%(?:%|[-+ #0]*(?:\d+|\*)?(?:\.(?:\d+|\*))?(?:hh|h|ll|l|j|z|t|L)?([diouxXcsfFeEgGp]))')


@dataclass(frozen=True)
class Slot:
    name: str
    conv: str       # printf conversion char
    index: int      # position among the conversions


def fmt_slots(fmt):
    """Named conversion slots of a format.  A slot is named by the ``ident=`` / ``ident:`` / ``ident `` literal
    right before it; slash-packed groups ``a=%u/%u/%u`` become ``a``, ``a#1``, ``a#2``."""
    slots, last, prev_name, idx, k = [], 0, '', 0, 0
    for m in _CONV.finditer(fmt):
        if m.group(0) == '%%':
            continue
        lit = fmt[last:m.start()]
        last = m.end()
        nm = re.search(r'([A-Za-z_][\w.\[\]<>+-]*)[=: ]?$', lit)
        if lit.endswith('/') and prev_name:
            k += 1
            name = f'{prev_name.split("#")[0]}#{k}'
        else:
            k = 0
            name = nm.group(1) if nm else f'f{idx}'
            if name in {s.name for s in slots}:
                name = f'{name}~{idx}'
        slots.append(Slot(name, m.group(1), idx))
        prev_name = name
        idx += 1
    return slots


def literal_prefix_words(fmt):
    """Words before the first token containing '=' or a conversion: the family key words."""
    out = []
    for w in fmt.split(' '):
        if '=' in w or '%' in w or not w:
            break
        out.append(w)
    return out


def fmt_to_regex(fmt):
    """Regex with one group per conversion (in order) matching a rendered line of this format."""
    out, last = [], 0
    for m in _CONV.finditer(fmt):
        out.append(re.escape(fmt[last:m.start()]).replace(r'\ ', r'\s+'))
        c = m.group(1)
        if m.group(0) == '%%':
            out.append('%')
        elif c in 'di':
            out.append(r'(-?\d+)')
        elif c in 'ouxXp':
            out.append(r'((?:0x)?[0-9a-fA-F]+)')
        elif c in 'fFeEgG':
            out.append(r'(-?\d+(?:\.\d+)?(?:e[+-]?\d+)?|nan|inf)')
        elif c == 'c':
            out.append(r'(.)')
        else:
            out.append(r'(.*?)')
        last = m.end()
    out.append(re.escape(fmt[last:]).replace(r'\ ', r'\s+'))
    return ''.join(out).rstrip('\n')


def find_formats(fmts, *needles, fn=None):
    """Formats containing all needles (substring)."""
    return [f for f in fmts if all(n in f.text for n in needles) and (fn is None or f.fn == fn)]


def to_json(h, core_commit='', front_commit=''):
    import json
    return json.dumps({'core_commit': core_commit, 'front_commit': front_commit,
                       'formats': {k: [[f.path, f.line, f.fn, f.text] for f in v] for k, v in h.items()}})


def from_json(s):
    import json
    d = json.loads(s)
    return {k: [Fmt(k, p, ln, fn, tx) for p, ln, fn, tx in v] for k, v in d['formats'].items()}


def load_cache(path):
    with open(path) as fh:
        return from_json(fh.read())


if __name__ == '__main__':
    # python3 -m pfview.formats <core-commit> <front-commit>  > JSON on stdout (run where the git repos are)
    import sys
    cc, fc = sys.argv[1], sys.argv[2]
    sys.stdout.write(to_json(harvest(cc, fc), cc, fc))
