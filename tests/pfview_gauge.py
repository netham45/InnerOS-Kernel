"""pfview INFRA_GAUGE (pf P1): kind header, identity mode, Agg.scan and the report's gauge table, on a synthetic store.

  cd ps5/pf && python3 -m unittest -v ../../tests/pfview_gauge.py     (or PYTHONPATH=ps5/pf python3 -m unittest tests/pfview_gauge.py)
The encoder side (ps5_gauge_pack in C) is round-tripped by tests/ps5_vitals_host.py.
"""
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5/pf'))

import pf_analyze as pa  # noqa: E402
from pfview import native, records, report  # noqa: E402
from pfview.aggregate import Agg  # noqa: E402

NS = 1_000_000_000


def pack(gset, phase, w, vals):
    """Python twin of ps5_gauge_pack for the synthetic records."""
    a = gset | (phase << 8) | ((w & 0xffffffff) << 32)
    return a, vals[0] | (vals[1] << 32), vals[2] | (vals[3] << 32)


class FakeStore:
    meta = {'run': 'r', 'session_id': 's'}

    def __init__(self, rows):
        self.rows = rows        # (win, layer, kind, a, b, c)

    def kinds(self):
        return {'core': {'4': {'name': 'INFRA_GAUGE', 'doc': ''}, '2': {'name': 'THR_CPU', 'doc': ''}}}

    def windows(self):
        return [dict(win=w, layer='core', t0_guest_ns=w * 4 * NS, t1_guest_ns=w * 4 * NS + NS // 8, state='complete') for w in (10, 11)]

    def strings(self):
        return ['']

    def segments(self):
        return [0]

    def segment_column(self, seg, name):
        idx = {'win': 0, 'layer': 1, 'kind': 2, 'a': 3, 'b': 4, 'c': 5}
        if name == 'dur':
            return [0] * len(self.rows)
        if name in idx:
            return [r[idx[name]] for r in self.rows]
        return [0] * len(self.rows)

    def events(self):
        return []

    def identity(self):
        return []


class Gauge(unittest.TestCase):
    def test_kind_header_and_mode(self):
        found = {n: (int(v, 0), d) for n, v, d in pa.KIND_LINE.findall((ROOT / 'core/include/lkl_pf_kinds_infra.h').read_text())}
        self.assertEqual(found['INFRA_GAUGE'][0], 4)
        self.assertIn('window low32<<32', found['INFRA_GAUGE'][1])
        self.assertEqual(records.kind_mode_names('core', 'INFRA_GAUGE'), native.MODE_NONE)

    def test_scan_and_report(self):
        g0 = (101, 102, 103, 4)
        g1 = (105, 106, 107, 108)
        rows = []
        for win, phase, d in ((10, 0, 0), (10, 1, 10), (11, 0, 20)):          # window 11 has no close edge
            for gset, vals in ((0, tuple(v + d for v in g0)), (1, tuple(v + d for v in g1))):
                rows.append((win, 0, 4, *pack(gset, phase, win, vals)))
        agg = Agg(FakeStore(rows)).scan()
        self.assertEqual(agg.gauge[10]['open']['pt_free'], 101)
        self.assertEqual(agg.gauge[10]['close']['blk_workers'], 118)
        self.assertNotIn('close', agg.gauge[11])
        text = '\n'.join(report.Report(agg, None).gauges(agg.windows, 0, 100 * NS))
        self.assertIn('CORE GAUGES AT WINDOW OPEN > CLOSE', text)
        self.assertIn('101>111', text)         # window 10 pt_free open>close
        self.assertIn('121>-', text)           # window 11: close edge not recorded
        for name in pa.GAUGE_SETS[0] + pa.GAUGE_SETS[1]:
            self.assertIn(name, text)


if __name__ == '__main__':
    unittest.main()
