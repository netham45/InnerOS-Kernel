#!/usr/bin/env python3
"""Check a console run's decoded core log ring against an ordered list of expected regexes.

usage: ring_expect.py <artifacts/ps5/<run>/ack-markers.log> <expected.ring> [--previous]

expected.ring: one regex per line, matched IN ORDER against the ring's text lines (a line may be matched by only one pattern; unmatched ring lines in between are fine);
  `#` starts a comment line, blank lines are ignored, a line starting with `!` is a FORBIDDEN regex (no ring line may match it, anywhere).
--previous reads the `ring0` lines instead (the ring of the image that was in place BEFORE that run's re-init: what the previous process/the exit handler left).
Exit 0 = every expected pattern found in order and no forbidden pattern; 1 = a failure (printed); 2 = usage/ring problem.
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import core_ring  # noqa: E402


def ring_lines(ack_log, previous=False):
    chunks = core_ring.parse_ack_lines(open(ack_log), previous=previous)
    blob = b''.join(chunks[k] for k in sorted(chunks))
    # the ring's records carry binary framing between the text lines: keep printable text only
    return [re.sub(r'[^ -~]', '', line.decode('latin1')) for line in blob.split(b'\n') if line.strip(b'\x00')]


def check(lines, expected_text):
    expected, forbidden = [], []
    for raw in expected_text.splitlines():
        text = raw.rstrip()
        if not text or text.lstrip().startswith('#'):
            continue
        (forbidden if text.startswith('!') else expected).append(re.compile(text[1:] if text.startswith('!') else text))
    problems = []
    position = 0
    for pattern in expected:
        for index in range(position, len(lines)):
            if pattern.search(lines[index]):
                position = index + 1
                break
        else:
            problems.append(f'missing (in order): /{pattern.pattern}/')
    for pattern in forbidden:
        for line in lines:
            if pattern.search(line):
                problems.append(f'forbidden /{pattern.pattern}/ matched: {line[:160]}')
                break
    return problems


def main(argv):
    args = [a for a in argv[1:] if not a.startswith('--')]
    if len(args) != 2:
        print(__doc__)
        return 2
    try:
        lines = ring_lines(args[0], '--previous' in argv)
    except (OSError, ValueError) as error:
        print(f'ring unreadable: {error}')
        return 2
    problems = check(lines, Path(args[1]).read_text())
    for problem in problems:
        print('FAIL', problem)
    print(f'{len(lines)} ring lines checked: {"FAIL" if problems else "OK"}')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
