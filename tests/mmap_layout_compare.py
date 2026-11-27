#!/usr/bin/env python3
"""Compare fixture placement classes and actual maps from Linux and a core guest.

Both inputs have cases keyed by <binary>/<mode>; each case contains the real
exit_status, timed_out, and parsed fixtures/mmap_layout.c JSON in record.
This gate deliberately compares classes, not randomized absolute addresses.
"""
import argparse
import json
from pathlib import Path
import re

LIMIT = 0x7ffffffff000
FOUR_GIB = 1 << 32


def validate(case):
    failures = []
    if case.get('exit_status') != 0 or case.get('timed_out') is not False:
        return ['fixture failed or did not complete']
    record = case.get('record', {})
    if record.get('failures') != 0:
        failures.append('fixture reported placement failures')
    regions = []
    for line in record.get('maps', []):
        match = re.match(r'^([0-9a-f]+)-([0-9a-f]+)\s+(\S+)\s+\S+\s+\S+\s+\S+\s*(.*)', line)
        if not match:
            failures.append('unparseable proc maps line')
            continue
        regions.append((int(match[1], 16), int(match[2], 16), match[3], match[4].strip()))
    for field in ('image', 'anonymous_first', 'anonymous_second', 'stack', 'vdso'):
        address = record.get(field, -1)
        matches = [r for r in regions if r[0] <= address < r[1]]
        if not matches:
            failures.append(f'{field} is not in an actual mapping')
        elif field in ('stack', 'vdso') and not any(r[3] == f'[{field}]' for r in matches):
            failures.append(f'{field} is not in its labelled mapping')
        if address >= LIMIT or address < (0 if field == 'image' and record.get('elf_type') == 2 else FOUR_GIB):
            failures.append(f'{field} is outside its placement class')
    if record.get('has_interp'):
        address = record.get('interpreter', -1)
        if not FOUR_GIB <= address < LIMIT or not any(r[0] <= address < r[1] for r in regions):
            failures.append('interpreter has no high-user mapping')
    brk = record.get('brk', -1)
    if not any(r[0] <= brk <= r[1] and r[3] == '[heap]' for r in regions):
        failures.append('brk is not backed by the actual heap VMA')
    allocation = 'topdown' if record.get('anonymous_second', 0) < record.get('anonymous_first', 0) else 'legacy'
    if record.get('classes', {}).get('allocation') != allocation:
        failures.append('allocation class contradicts the returned addresses')
    vvar = [r for r in regions if r[3] == '[vvar]']
    if not vvar or any(r[0] < FOUR_GIB or r[1] > LIMIT for r in vvar):
        failures.append('vvar has no high-user VMA')
    for field in ('map32', 'highhint32'):
        address = record.get(field, -1)
        if not 0x40000000 <= address < 0x80000000 or not any(r[0] <= address < r[1] for r in regions):
            failures.append(f'{field} is not mapped in the x86 MAP_32BIT window')
    if record.get('lowhint32') != 0x20000 or not any(r[0] <= 0x20000 < r[1] for r in regions):
        failures.append('MAP_32BIT did not honor its valid low hint')
    if record.get('fixed32') != record.get('anonymous_first'):
        failures.append('MAP_FIXED did not override MAP_32BIT')
    if record.get('oversized32_errno') != 12:
        failures.append('oversized MAP_32BIT did not return Linux ENOMEM')
    return failures


def compare(reference, guest):
    failures = []
    expected = reference.get('cases', {})
    actual = guest.get('cases', {})
    if not expected:
        failures.append('reference has no cases')
    for name, ref_case in expected.items():
        if name not in actual:
            failures.append(f'{name}: missing guest case')
            continue
        for side, case in [('reference', ref_case), ('guest', actual[name])]:
            failures.extend(f'{name}/{side}: {failure}' for failure in validate(case))
        ref_record, guest_record = ref_case.get('record', {}), actual[name].get('record', {})
        for field in ('elf_type', 'has_interp', 'classes'):
            if ref_record.get(field) != guest_record.get(field):
                failures.append(f'{name}: {field} differs from Linux')
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference', type=Path)
    parser.add_argument('guest', type=Path)
    args = parser.parse_args()
    reference, guest = (json.loads(path.read_text()) for path in (args.reference, args.guest))
    failures = compare(reference, guest)
    print(json.dumps({'test': 'mmap_layout_compare', 'cases': len(reference.get('cases', {})), 'failures': failures}))
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
