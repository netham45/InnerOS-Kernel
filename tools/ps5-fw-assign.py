#!/usr/bin/env python3
"""Owner family of every registry ID (ps5/fw/assignment.json rules over ps5/fw/registry.json; docs/PS5_FW_DISCOVERY_SPEC.md).

  ps5-fw-assign.py                 counts per family (exit 1 if any ID is unassigned)
  ps5-fw-assign.py --family NAME   the IDs (with kind and golden value) owned by NAME, one per line
  ps5-fw-assign.py --json          {family: [records]} on stdout
"""
import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def load_records(registry):
    data = json.loads(Path(registry).read_text())
    return data['records'] if isinstance(data, dict) else data


def family_of(record, rules):
    for rule in rules:
        if record['kind'] not in rule['kinds']:
            continue
        if 'struct_re' in rule and not re.search(rule['struct_re'], record.get('struct') or ''):
            continue
        if 'id_re' in rule and not re.search(rule['id_re'], record['id']):
            continue
        return rule['family']
    return None


def assign(registry=ROOT / 'ps5/fw/registry.json', rules=ROOT / 'ps5/fw/assignment.json'):
    rule_list = json.loads(Path(rules).read_text())['rules']
    out = defaultdict(list)
    for record in load_records(registry):
        out[family_of(record, rule_list) or 'UNASSIGNED'].append(record)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--family')
    ap.add_argument('--json', action='store_true')
    ap.add_argument('--registry', default=str(ROOT / 'ps5/fw/registry.json'))
    ap.add_argument('--rules', default=str(ROOT / 'ps5/fw/assignment.json'))
    args = ap.parse_args()
    fams = assign(args.registry, args.rules)
    if args.json:
        json.dump(fams, sys.stdout, indent=1)
        print()
    elif args.family:
        for r in sorted(fams.get(args.family, []), key=lambda r: r['id']):
            print(r['id'], r['kind'], r.get('struct') or '-', json.dumps(r['value']))
    else:
        for name in sorted(fams):
            print(f'{name:20s} {len(fams[name])}')
    return 1 if fams.get('UNASSIGNED') and not args.family else 0


if __name__ == '__main__':
    sys.exit(main())
