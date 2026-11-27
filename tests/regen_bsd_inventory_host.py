#!/usr/bin/env python3
"""Host test for scripts/regen-bsd-inventory.py's delta rewrite: moved source lines and the inventory hash are
re-derived from the regenerated inventory, unchanged records stay byte-identical, and a retired ID is reported."""
import hashlib
import importlib.util
import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('regen', ROOT / 'scripts/regen-bsd-inventory.py')
regen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(regen)


def entry(i, path, line):
    return {'id': i, 'sites': [{'path': path, 'line': line}], 'excluded_name_joins': []}


class RegenDelta(unittest.TestCase):
    def setUp(self):
        self.inventory = {'entries': [entry('a', 'core/x.c', 40), entry('b', 'core/y.h', 7), {'id': 'c', 'sites': [],
                          'excluded_name_joins': [{'path': 'core/z.c', 'line': 3}]}]}
        self.data = json.dumps(self.inventory).encode()
        rec = lambda i, src: {'id': i, 'source': src, 'tier_results': {}}
        self.delta = {'current_inventory_sha256': '0' * 64, 'entries': [rec('a', 'core/x.c:30'), rec('b', 'core/y.h:7'), rec('c', 'core/z.c:2')]}

    def test_moved_lines_and_hash_are_rederived(self):
        out, changed, retired = regen.rewrite_delta(self.delta, self.inventory, self.data)
        self.assertEqual(changed, ['a', 'c'])
        self.assertEqual([e['source'] for e in out['entries']], ['core/x.c:40', 'core/y.h:7', 'core/z.c:3'])
        self.assertEqual(out['current_inventory_sha256'], hashlib.sha256(self.data).hexdigest())
        self.assertEqual(retired, [])
        self.assertEqual(self.delta['entries'][0]['source'], 'core/x.c:30')   # input is not mutated

    def test_retired_id_is_reported_not_hidden(self):
        self.delta['entries'].append({'id': 'gone', 'source': 'core/q.c:1', 'tier_results': {}})
        out, _, retired = regen.rewrite_delta(self.delta, self.inventory, self.data)
        self.assertEqual(retired, ['gone'])
        self.assertEqual(out['entries'][-1]['source'], 'core/q.c:1')


if __name__ == '__main__':
    unittest.main()
