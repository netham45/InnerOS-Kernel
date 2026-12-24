#!/usr/bin/env python3
"""Host policy test (docs/PS5_PORT_PLAN.md 2.1): core/include/lkl_target.h is the single target-selection point.

  * no portable core directory tests target identity in a preprocessor condition
    (`LKL_TARGET_PS5`, `LKL_TARGET_FREEBSD`, `LKL_TARGET_ID`, `__PROSPERO__`, `PS5`);
    portable code may compile features in or out using constants set by lkl_target.h;
  * target-specific code lives only in core/target/<t>/ and is compiled only when core.mk selects that target;
  * the FreeBSD default of lkl_target.h keeps the 16 KiB blob alignment (the native loader refuses anything else).
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PORTABLE = ('entry', 'host', 'dev', 'net', 'mm', 'proc', 'vec', 'console', 'frame', 'bridge')
CONDITION = re.compile(
    r'^\s*#\s*(?:if|ifdef|ifndef|elif)\b.*\b(?:LKL_TARGET_(?:PS5|FREEBSD|ID)|__PROSPERO__|PS5)\b',
    re.I,
)
failures = []


def check(cond, message):
    if not cond:
        failures.append(message)
        print('FAIL', message)


def target_tests(root):
    for directory in PORTABLE:
        for path in sorted((root / 'core' / directory).rglob('*')):
            if not path.is_file() or path.suffix not in ('.c', '.h', '.S', '.inc'):
                continue
            for number, line in enumerate(path.read_text(errors='replace').splitlines(), 1):
                if CONDITION.search(line):
                    yield f'{path.relative_to(root)}:{number}: target test in a portable directory: {line.strip()}'


def test_condition():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        entry = root / 'core/entry/probe.c'
        entry.parent.mkdir(parents=True)
        entry.write_text('#if LKL_TARGET_NET_ICMP\n#endif\n#if defined(LKL_TARGET_PS5)\n#endif\n')
        check(list(target_tests(root)) == [
            'core/entry/probe.c:3: target test in a portable directory: #if defined(LKL_TARGET_PS5)',
        ], 'portable entry allows feature gates but rejects target identity')
    for line in ('#elif defined(LKL_TARGET_FREEBSD)', '#ifdef __PROSPERO__',
                 '#if PS5', '#if LKL_TARGET_ID == 2'):
        check(CONDITION.search(line), f'policy detects target identity: {line}')


def main():
    test_condition()
    for violation in target_tests(ROOT):
        check(False, violation)
    header = (ROOT / 'core/include/lkl_target.h').read_text()
    check('#define LKL_TARGET_BLOB_ALIGN  16384' in header and '#define LKL_TARGET_BLOB_ALIGN  4096' in header,
          'lkl_target.h alignments')
    check(header.index('LKL_TARGET_PS5') < header.index('#define LKL_TARGET_FREEBSD'), 'lkl_target.h: ps5 branch first, freebsd default')
    mk = (ROOT / 'core/build/core.mk').read_text()
    check('ifeq ($(LKL_TARGET),ps5)' in mk and 'core/target/ps5/entry_ps5.S' in mk, 'core.mk PS5 source selection')
    depth, inside, outside = 0, [], []
    ps5_depth = None
    for line in mk.splitlines():
        word = line.split()[0] if line.split() else ''
        if word in ('ifeq', 'ifneq', 'ifdef', 'ifndef'):
            depth += 1
            if '$(LKL_TARGET),ps5' in line.replace(' ', ''):
                ps5_depth = depth
        elif word == 'endif':
            if ps5_depth == depth:
                ps5_depth = None
            depth -= 1
        if 'core/target/' in line and not line.lstrip().startswith('#'):
            (inside if ps5_depth is not None else outside).append(line)
    check(inside and not outside, f'core/target sources outside the PS5 conditional: {outside}')
    out = subprocess.run(['git', '-C', str(ROOT), 'ls-files', 'core/target'], capture_output=True, text=True).stdout.split()
    check(all(re.match(r'core/target/ps5(_\w+)?/', p) for p in out), 'only the PS5 target (ps5/ and its ps5_* libraries) exists')
    print(f'core_target_policy_host: {len(failures)} failures')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
