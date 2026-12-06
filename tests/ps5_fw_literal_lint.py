#!/usr/bin/env python3
"""Require explicit provenance for numeric literals in the PS5 core sources."""
import argparse
import hashlib
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from ps5_fw_baseline import files as baseline_files, read_bytes as baseline_bytes
ALLOWLIST = ROOT / 'ps5/fw/literal_allowlist.json'
NUMBER = re.compile(r'(?<![\w.])(?:0[xX][\da-fA-F]+|\d+)(?:ULL|UL|LL|U|L|ull|ul|ll|u|l)?\b')


def sources(paths):
    files = set()
    for pattern in paths:
        if any(c in pattern for c in '*?['):
            files.update(ROOT.glob(pattern))
        else:
            candidate = ROOT / pattern
            files.update(p for p in candidate.rglob('*') if p.is_file() and p.suffix in ('.c', '.h', '.inc', '.S')) if candidate.is_dir() else files.add(candidate)
    return sorted(p for p in files if p.name != 'ps5_fw_ids.h')


def baseline_sources(paths):
    """Select the same C sources from the frozen tree, including removed files."""
    import fnmatch
    result = []
    for path in baseline_files():
        if pathlib.PurePosixPath(path).name == 'ps5_fw_ids.h':
            continue
        if any(fnmatch.fnmatchcase(path, pattern) if any(c in pattern for c in '*?[')
               else path == pattern or (path.startswith(pattern.rstrip('/') + '/')
                                        and pathlib.PurePosixPath(path).suffix in ('.c', '.h', '.inc', '.S'))
               for pattern in paths):
            result.append(ROOT / path)
    return result


def source_text(file, baseline):
    if not baseline:
        return file.read_text()
    return baseline_bytes(file.relative_to(ROOT).as_posix()).decode()

def sanitized(source):
    """Blank C comments and strings, retaining newlines and character columns."""
    out = list(source)
    i = 0
    state = None
    while i < len(source):
        c, nxt = source[i], source[i + 1] if i + 1 < len(source) else ''
        if state is None:
            if c == '/' and nxt == '*':
                state = 'block'; out[i] = out[i + 1] = ' '; i += 2; continue
            if c == '/' and nxt == '/':
                state = 'line'; out[i] = out[i + 1] = ' '; i += 2; continue
            if c in ('"', "'"):
                state = c; out[i] = ' '; i += 1; continue
        elif state == 'block' and c == '*' and nxt == '/':
            out[i] = out[i + 1] = ' '; state = None; i += 2; continue
        elif state == 'line' and c == '\n':
            state = None
        elif state in ('"', "'") and c == '\\':
            out[i] = ' '; i += 1
            if i < len(source): out[i] = ' '
            i += 1; continue
        elif state == c and state in ('"', "'"):
            state = None
        if state and c != '\n': out[i] = ' '
        i += 1
    return ''.join(out)


def key(path, line, literal):
    digest = hashlib.sha256(line.strip().encode()).hexdigest()[:16]
    return f'{path}:{digest}:{literal.lower()}'


def literals(paths, baseline=False):
    for file in baseline_sources(paths) if baseline else sources(paths):
        path = file.relative_to(ROOT).as_posix()
        original = source_text(file, baseline)
        clean = sanitized(original).splitlines()
        for number, (text, line) in enumerate(zip(original.splitlines(), clean), 1):
            for match in NUMBER.finditer(line):
                token = match.group()
                bare = re.sub(r'(?i)(ull|ul|ll|u|l)$', '', token)
                value = int(bare, 16 if bare.lower().startswith('0x') else 10)
                if baseline:
                    if value < 16 and not (re.match(r'^\s*#define\b', line) or
                                           '_Static_assert' in line or
                                           re.search(r'\b(?:kab|rd64|fld|flag|state|SIG|PTE|EV_)\b', line)):
                        continue
                    if re.search(r'\[\s*' + re.escape(token) + r'\s*\]', line):
                        continue
                    if re.search(r'(?:\bfor\s*\(|\bwhile\s*\().*(?:<|<=)\s*' + re.escape(token), line):
                        continue
                yield path, number, text, token, value


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument('--live', action='store_true', help='audit current source (the default)')
    mode.add_argument('--baseline', action='store_true', help='audit frozen pre-cutover sources')
    args = ap.parse_args()
    allow = json.loads(ALLOWLIST.read_text())
    if allow.get('schema') != 1:
        raise ValueError('unsupported allowlist schema')
    entries = allow['entries' if args.baseline else 'live_entries']
    baseline_paths = ({file.relative_to(ROOT).as_posix() for file in baseline_sources(allow['paths'])}
                      if args.baseline else set())
    consumers = set()
    compound_lines = set()
    shift_lines = set()
    if args.baseline:
        records = json.loads((ROOT / 'ps5/fw/registry.json').read_text())['records']
        consumers = {(consumer['path'], consumer['line'], int(row['value'], 16))
                     for row in records if row['kind'] not in ('bytes', 'cfi_route')
                     for consumer in row['consumers']}
        compound_lines = {(consumer['path'], consumer['line']) for row in records
                          if row['kind'] in ('bytes', 'cfi_route') for consumer in row['consumers']}
        for file in baseline_sources(allow['paths']):
            path = file.relative_to(ROOT).as_posix()
            for line, text in enumerate(source_text(file, True).splitlines(), 1):
                match = re.match(r'^\s*#define\s+\w+\s+\(?\s*(\d+)(?:ULL|UL|LL|U|L|ull|ul|ll|u|l)?\s*<<\s*(\d+)\s*\)?', text)
                if match and (path, line, int(match[1]) << int(match[2])) in consumers:
                    shift_lines.add((path, line))
    failures = []
    used = set()
    present = set()
    for path, line, text, token, value in literals(allow['paths'], args.baseline):
        item = key(path, text, token)
        if item in entries:
            present.add(item)
        if args.baseline and ((path, line, value) in consumers or
                              (path, line) in compound_lines or (path, line) in shift_lines):
            continue
        if item not in entries:
            failures.append(f'{path}:{line}: {token}: {text.strip()}')
        elif not isinstance(entries[item], str) or not entries[item].strip():
            failures.append(f'{item}: empty reason')
        else:
            used.add(item)
    for item in sorted(set(entries) - (present if args.baseline else used)):
        if args.baseline and item.split(':', 1)[0] not in baseline_paths:
            continue  # Post-cutover files have no frozen source to audit.
        failures.append(f'stale allowlist entry: {item}')
    if failures:
        print('\n'.join(failures))
        return 1
    print('PS5 literal lint (%s): %d allowlisted site/literal keys, 0 unlisted' %
          ('baseline' if args.baseline else 'live', len(used)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
