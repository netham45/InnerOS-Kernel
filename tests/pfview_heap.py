"""Tests for the host heap panel of the pfview overview (aggregate.py HEAP_* records, families.py text families, overview.py).

Run on kvmhost only (no scratch files on the workstation):
  cd /root/pfh/ps5/pf && PFVIEW_TEST_TMP=/root/pfh/tmp python3 /root/pfh/tests/pfview_heap.py -v

The fixtures are host-generated: a synthetic store with the pf records common/census/ps5wl_heap_account.c emits (kinds 0x140b-0x1412,
layout in InnerOS-Frontend common/ps5log/pf_kinds_heap.h), and a second store that has only the text lines (`fe: heap`, `heap:`,
`heap-owner:`, `heap-module:`, `heap-thread:`).  The rendered overview.svg of each is left under $PFVIEW_TEST_TMP/<name>/out.
"""

import os
import shutil
import sys
import unittest
import xml.etree.ElementTree as ET
from array import array

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf'), HERE):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import aggregate, families, overview, store, viewspec  # noqa: E402

NS = 1_000_000_000
MIB = 1 << 20
TMP_ROOT = os.environ.get('PFVIEW_TEST_TMP', '/root/pfview/test-tmp')
RUN, SID = 'run-heap', 'sess-heap'
K_TOTAL, K_DROPS, K_MODULE, K_NAME, K_THREAD, K_FLOW, K_OWNER, K_SITE = range(0x140b, 0x1413)
KINDS = {
    'core': {'1289': {'name': 'DRM_ATOMIC', 'doc': ''}},
    'gpud': {},
    'comp': {str(k): {'name': n, 'doc': ''} for k, n in (
        (K_TOTAL, 'HEAP_TOTAL'), (K_DROPS, 'HEAP_DROPS'), (K_MODULE, 'HEAP_MODULE'), (K_NAME, 'HEAP_NAME'), (K_THREAD, 'HEAP_THREAD'),
        (K_FLOW, 'HEAP_THREAD_FLOW'), (K_OWNER, 'HEAP_OWNER'), (K_SITE, 'HEAP_SITE'))},
}
MODULES = ('ps5wl', 'vulkan_radeon', 'gallium', 'EGL', 'other')
NWIN = 25


def scratch(name):
    path = os.path.join(TMP_ROOT, name)
    if os.path.exists(path):
        shutil.rmtree(path)
    os.makedirs(path)
    return path


def name_words(s):
    raw = s.encode().ljust(16, b'\0')
    return int.from_bytes(raw[:8], 'little'), int.from_bytes(raw[8:], 'little')


def build_record_store(root):
    """25 windows (4 s apart); from window 10 a burst of 15 contexts each holding ~55 MiB of 'vulkan_radeon' heap, context 28 grows steadily."""
    w = store.StoreWriter(os.path.join(root, 'store'), RUN, SID)
    for k in range(NWIN):
        t0 = k * 4 * NS
        t = t0 + 1000
        cols = {name: array(code) for name, code, _ in store.REC_COLUMNS}

        def rec(kind, tid, a=0, b=0, c=0):
            for name, v in (('win', 100 + k), ('layer', 2), ('kind', kind), ('t', t), ('dur', 0), ('tid', tid),
                            ('a', a), ('b', b), ('c', c), ('tgid', 0), ('comm', 0), ('ident', 0)):
                cols[name].append(v)
        burst = k >= 10
        ctxs = {0: 120 * MIB, 28: (300 + 20 * k) * MIB}
        if burst:
            ctxs.update({100 + i: 55 * MIB for i in range(15)})
        live = sum(ctxs.values())
        rec(K_TOTAL, 0, live, live + 10 * MIB, live * 9 // 10)
        rec(K_DROPS, 0)
        mods = [live * 3 // 100, live * 75 // 100, live * 12 // 100, live * 2 // 100, live * 8 // 100]
        for i, m in enumerate(mods):
            rec(K_MODULE, i, m, m // 4096, k * 1000 + i)
            rec(K_NAME, i, *name_words(MODULES[i]))
        for ctx, b in ctxs.items():
            rec(K_OWNER, ctx, b, b + 5 * MIB, 3 | (k * 7 << 32))
        slot = 0
        for ctx, b in ctxs.items():
            for role in (7, 8):
                rec(K_THREAD, slot, b // 2, b // 2 + MIB, ctx | (role << 32))
                slot += 1
        rec(K_SITE, 1, 1 << 48 | 0x1234, 1 << 48 | 0x99, live // 3)
        rows = [(100 + k, 'core', t0, t0 + NS // 8, 10, 10, 0, 0, 1, 0, 0, 0, 'complete'),
                (100 + k, 'comp', t0, t0 + NS // 8, 10, 10, 0, 0, 1, 0, 0, 0, 'complete')]
        w.add_window((0, 100 + k), cols, rows)
    w.set_series_table([])
    w.add_points([])
    w.add_events([])
    meta = {'run': RUN, 'session_id': SID, 'end_class': 'clean',
            'capability': {'layers': {'core': 'on', 'comp': 'on', 'gpud': 'on', 'hcpu': 'on'}},
            'bundle': {'kernel': 'k', 'frontend': 'f'}, 'sources': {'kind': 'synthetic'}}
    w.finalize(meta, KINDS, ['', 'x'])


def build_text_store(root):
    """Same story through the text lines only; windows carry no heap records."""
    w = store.StoreWriter(os.path.join(root, 'store'), RUN, SID)
    for k in range(NWIN):
        t0 = k * 4 * NS
        cols = {name: array(code) for name, code, _ in store.REC_COLUMNS}
        for name, v in (('win', 100 + k), ('layer', 0), ('kind', 1289), ('t', t0), ('dur', 0), ('tid', 1),
                        ('a', 0), ('b', 0), ('c', 0), ('tgid', 0), ('comm', 0), ('ident', 0)):
            cols[name].append(v)
        w.add_window((0, 100 + k), cols, [(100 + k, 'core', t0, t0 + NS // 8, 10, 10, 0, 0, 1, 0, 0, 0, 'complete'),
                                          (100 + k, 'comp', t0, t0 + NS // 8, 10, 10, 0, 0, 1, 0, 0, 0, 'complete')])
    fe = families.RULES['fe5'].text
    hm = families.RULES['hostmem15'].text
    table = [(0, 'fe: heap', '', 'live', 'gauge', 'B', fe), (1, 'fe: heap', '', 'peak', 'gauge', 'B', fe),
             (2, 'heap:', '', 'live', 'gauge', 'B', hm), (3, 'heap:', '', 'libc_inuse', 'gauge', 'B', hm)]
    sid = 4
    ids = {}
    for fam, keys in (('heap-owner:', ('ctx=0', 'ctx=28', 'ctx=101')), ('heap-thread:', ('slot=0', 'slot=1', 'slot=2'))):
        for key in keys:
            ids[(fam, key)] = sid
            table.append((sid, fam, key, 'live', 'gauge', 'B', hm))
            sid += 1
    for key in ('ps5wl', 'vulkan_radeon'):
        ids[('heap-module:', key)] = sid
        table.append((sid, 'heap-module:', key, 'live', 'gauge', 'B', hm))
        sid += 1
    w.set_series_table(table)
    pts = []
    for i in range(1, 21):
        t = i * 5 * NS
        pts += [(0, t, float(i * 40 * MIB), 0), (1, t, float(i * 45 * MIB), 0)]
        if i % 3 == 0:
            pts += [(2, t, float(i * 40 * MIB), 0), (3, t, float(i * 36 * MIB), 0)]
            for j, (key, sidv) in enumerate(((k[1], v) for k, v in ids.items())):
                pts.append((sidv, t, float((j + 1) * i * 4 * MIB), 0))
    w.add_points(pts)
    w.add_events([])
    meta = {'run': RUN, 'session_id': SID, 'end_class': 'clean',
            'capability': {'layers': {'core': 'on', 'comp': 'on', 'gpud': 'on', 'hcpu': 'on'}},
            'bundle': {'kernel': 'k', 'frontend': 'f'}, 'sources': {'kind': 'synthetic'}}
    w.finalize(meta, {'core': {'1289': {'name': 'DRM_ATOMIC', 'doc': ''}}, 'gpud': {}, 'comp': {}}, ['', 'x'])


def render(root):
    spec = viewspec.default(RUN, SID, root)
    out = os.path.join(root, 'out')
    overview.run(spec, root, out)
    with open(os.path.join(out, 'overview.svg'), encoding='utf-8') as f:
        text = f.read()
    ET.fromstring(text)
    return text


class HeapRecords(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = scratch('heap-rec')
        build_record_store(cls.root)
        cls.agg = aggregate.Agg(store.Store(viewspec.store_dir(cls.root, RUN, SID))).scan()

    def test_scan_decodes_heap_records(self):
        h = self.agg.heap
        self.assertEqual(len(h['total']), NWIN)
        self.assertEqual(h['name'][1], 'vulkan_radeon')
        self.assertEqual(len(h['owner']), 17)                                   # ctx 0, 28 and the 15 burst contexts
        self.assertEqual(h['owner'][28][-1][1], (300 + 20 * (NWIN - 1)) * MIB)
        self.assertEqual(h['owner'][100][0][1], 55 * MIB)
        self.assertEqual(h['thread'][0][0][3], 0)                              # owner low32 of slot 0
        self.assertEqual(h['thread'][1][0][3], 0)

    def test_subsystem_has_heap_kinds(self):
        self.assertEqual(aggregate.subsystem_of('HEAP_OWNER'), 'host heap')

    def test_overview_renders_heap_panel(self):
        text = render(self.root)
        for want in ('host heap: live / peak / libc in-use (pf HEAP_TOTAL)', 'host heap by owner (context): largest six',
                     'host heap by module (library / executable)', 'host heap by thread: largest six',
                     'largest owner', 'vulkan_radeon', 'owner #1', 'thread #6'):
            self.assertIn(want, text)
        self.assertNotIn('no data in this session', text.split('host heap: live')[1].split('jbd2')[0])


class HeapText(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = scratch('heap-text')
        build_text_store(cls.root)

    def test_overview_renders_text_heap_panel(self):
        text = render(self.root)
        for want in ('host heap: live / peak / libc in-use (text)', 'host heap by owner (context): largest six (text)',
                     'host heap by module (library / executable) (text)', 'host heap by thread: largest six (text)', 'vulkan_radeon'):
            self.assertIn(want, text)


class Families(unittest.TestCase):
    def test_heap_lines_parse(self):
        fams = families.checked_families()
        for p in ('fe: heap', 'heap:', 'heap-owner:', 'heap-module:', 'heap-thread:', 'heap-site:'):
            self.assertIn(p, fams)
        self.assertTrue(fams['heap-module:'].label)
        self.assertEqual(fams['heap-owner:'].keys, ('ctx',))


if __name__ == '__main__':
    unittest.main()
