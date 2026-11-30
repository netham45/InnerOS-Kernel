#!/usr/bin/env python3
"""Run the SMP private futex lost-wake litmus and its mutants with herd7.

Pass the pinned Linux tools/memory-model directory (the upstream checkout,
not the overlay). An unfenced atomic_inc is relaxed in LKMM, regardless of
whether the corresponding x86 instruction happens to be fully ordered.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile


RESERVE = 'atomic_inc(count);'
A = 'smp_mb__after_atomic();'
WORD = 'r0 = READ_ONCE(*word);'
RELEASE = 'WRITE_ONCE(*word, 1);'
B = 'smp_mb();'
COUNT = 'r0 = atomic_read(count);'

CASES = (
    ('ordered', (RESERVE, A, WORD), (RELEASE, B, COUNT), 'Never'),
    ('noA', (RESERVE, WORD), (RELEASE, B, COUNT), 'Sometimes'),
    ('noB', (RESERVE, A, WORD), (RELEASE, COUNT), 'Sometimes'),
    ('noAB', (RESERVE, WORD), (RELEASE, COUNT), 'Sometimes'),
    ('earlyCount', (RESERVE, A, WORD), (COUNT, B, RELEASE), 'Sometimes'),
    ('earlyWord', (WORD, RESERVE, A), (RELEASE, B, COUNT), 'Sometimes'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('memory_model', type=Path)
    parser.add_argument('--herd', default='herd7')
    parser.add_argument('--libdir', type=Path, help='herd7 library directory for an uninstalled executable')
    args = parser.parse_args()
    tests = []
    with tempfile.TemporaryDirectory() as tmp:
        for name, waiter, waker, _ in CASES:
            path = Path(tmp) / f'{name}.litmus'
            path.write_text(f'''C FutexWake-{name}

{{
  atomic_t count = ATOMIC_INIT(0);
  int word = 0;
}}

P0(atomic_t *count, int *word)
{{
  int r0;
  {' '.join(waiter)}
}}

P1(atomic_t *count, int *word)
{{
  int r0;
  {' '.join(waker)}
}}

exists (0:r0=0 /\\ 1:r0=0)
''')
            tests.append(path)
        cmd = [args.herd, '-conf', 'linux-kernel.cfg']
        if args.libdir:
            cmd += ['-set-libdir', args.libdir.resolve()]
        log = subprocess.check_output([*cmd, *tests], cwd=args.memory_model, text=True, timeout=30)
    print(log, end='')
    observed = dict(re.findall(r'^Observation FutexWake-(\w+) (Never|Sometimes|Always) ', log, re.M))
    assert observed == {name: expected for name, _, _, expected in CASES}, observed


if __name__ == '__main__':
    main()
