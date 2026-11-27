"""Conservative literal-include closure for freestanding ABI/native CLI inputs.

Scan every conditional branch. Quoted includes must resolve inside the bundle;
angle includes directly declared by the native controller are external FreeBSD
SDK inputs, not Linux build-host headers. No project header may introduce an
unresolved include not declared by that native SDK boundary.
"""
from pathlib import Path
import re
import shlex

# Freestanding headers may first appear in a public native helper header.
COMPILER_HEADERS = {'float.h', 'iso646.h', 'limits.h', 'stdalign.h', 'stdarg.h',
                    'stdatomic.h', 'stdbool.h', 'stddef.h', 'stdint.h', 'stdnoreturn.h'}


def directives(path):
    text = path.read_text().replace('\\\n', '')
    text = re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)
    result = []
    for match in re.finditer(r'^\s*#\s*include\s*(.+?)\s*$', text, re.M):
        literal = re.fullmatch(r'([<"])([^>"]+)[>"]', match[1])
        if not literal:
            raise ValueError('nonliteral include in ' + str(path) + ': ' + match[1])
        result.append((literal[2], literal[1] == '"'))
    return result


def controller_roots(root):
    directory = root / 'tools/lklctl'
    text = (directory / 'Makefile').read_text().replace('\\\n', ' ')
    roots = []
    for match in re.finditer(r'^\s*(?:CPPFLAGS|CFLAGS|INCLUDES)\s*[+:?]?=\s*(.*?)$', text, re.M):
        words = iter(shlex.split(match[1], comments=True))
        for word in words:
            if word == '-I':
                path = next(words)
            elif word.startswith('-I'):
                path = word[2:]
            else:
                continue
            target = (directory / path).resolve()
            if not target.is_relative_to(root.resolve()):
                raise ValueError('controller project include root escapes source tree: ' + path)
            relative = str(target.relative_to(root.resolve()))
            if relative not in roots:
                roots.append(relative)
    return roots


def controller_inputs(root):
    """Compute literal native sources, headers and assets from their Makefile."""
    root = root.resolve()
    directory = root / 'tools/lklctl'
    text = (directory / 'Makefile').read_text().replace('\\\n', ' ')
    inputs = {Path('tools/lklctl/Makefile')}
    suffixes = {'.c', '.h', '.inc', '.S', '.s', '.js', '.css'}
    for line in text.splitlines():
        if not line or line[0].isspace() or line.startswith('#'):
            continue
        assignment = re.match(r'^(?:SOURCES|HEADERS|ASSETS)\s*[+:?]?=\s*(.*?)$', line)
        if assignment:
            words = shlex.split(assignment[1], comments=True)
        elif ':' in line and ':=' not in line:
            words = shlex.split(line.split(':', 1)[1], comments=True)
        else:
            continue
        for word in words:
            if word == '|' or '$' in word or '%' in word:
                if assignment:
                    raise ValueError('nonliteral native controller input: ' + word)
                continue
            path = (directory / word).resolve()
            if path.suffix not in suffixes:
                if assignment:
                    raise ValueError('unsupported native controller input: ' + word)
                continue
            if not path.is_relative_to(root):
                raise ValueError('native controller input escapes source tree: ' + word)
            if not path.is_file():
                raise ValueError('unresolved native controller input: ' + word)
            inputs.add(path.relative_to(root))
    if not any(path.suffix == '.c' for path in inputs):
        raise ValueError('native controller Makefile declares no C sources')
    return sorted(inputs)


def closure(root, entries, roots, system_headers=None):
    """Return all reached project files and the explicit native-SDK boundary."""
    root = root.resolve()
    entries = [Path(entry) for entry in entries]
    roots = [root / path for path in roots]
    if system_headers is None:
        system_headers = sorted(COMPILER_HEADERS | {
            name for entry in entries if entry.suffix == '.c'
            for name, quoted in directives(root / entry) if not quoted})
    allowed = set(system_headers)
    pending, visited = list(entries), set()
    while pending:
        relative = pending.pop()
        if relative in visited:
            continue
        path = (root / relative).resolve()
        if not path.is_relative_to(root) or not path.is_file():
            raise ValueError('unresolved bundled include entry: ' + str(relative))
        visited.add(relative)
        for name, quoted in directives(path):
            candidates = ([path.parent / name] if quoted else []) + [directory / name for directory in roots]
            found = next((candidate.resolve() for candidate in candidates if candidate.is_file()), None)
            if found is not None:
                if not found.is_relative_to(root):
                    raise ValueError('project include escapes source tree: ' + name)
                pending.append(found.relative_to(root))
            elif quoted or name not in allowed:
                raise ValueError('unresolved bundled include: ' + str(relative) + ': ' + name)
    return sorted(visited), sorted(allowed)
