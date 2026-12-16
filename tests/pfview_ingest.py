"""Tests for pfview run splitting, session binding, provenance, the store and ingest.

Run on kvmhost only (no scratch files on the workstation):
  cd /root/pfview/src/pf && python3 -m unittest -v /root/pfview/src/tests/pfview_ingest.py
or  python3 -m unittest pfview_ingest  from the tests directory with PYTHONPATH=../ps5/pf.

Scratch space is $PFVIEW_TEST_TMP (default /root/pfview/test-tmp); the tests refuse to run
without it rather than fall back to /tmp. The integration classes need the real runs under
/root/.local/state/sottr/runs and are skipped when those are absent.
"""

import binascii
import json
import os
import shutil
import sys
import unittest
from array import array
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf'), HERE):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import ingest, provenance, sessions, store  # noqa: E402
import pf_analyze  # noqa: E402

TMP_ROOT = os.environ.get('PFVIEW_TEST_TMP', '/root/pfview/test-tmp')
RUNS = '/root/.local/state/sottr/runs'
MAIN_RUN = os.path.join(RUNS, 'collect-pf95b-20261214T222032Z')
LEGACY_RUN = os.path.join(RUNS, 'pf7-20261209T032419Z')


def scratch(name):
    path = os.path.join(TMP_ROOT, name)
    if os.path.exists(path):
        shutil.rmtree(path)
    os.makedirs(path)
    return path


def sha(n):
    return ('%02x' % n) * 32


def mirror_line(utc, seq, wall_ms, tag, body, level='info'):
    text = f'[{wall_ms} ms] {tag} {level}: {body}\n'.encode()
    return (f'{utc:.3f} PHASE3_ACK sys-buf off={seq:016x} len={len(text):04x} '
            f'{binascii.hexlify(text).decode()}\n').encode()


class SyntheticRun:
    """A small collector run: 4 sessions over 2 boots with pid reuse, built byte by byte."""

    OFFSET = (1_700_000_000_000, 1_700_500_000_000)

    def __init__(self, root):
        self.root = root
        main = bytearray()
        mirror = bytearray()
        self.entries = []
        specs = [
            # boot, pid, entry prefix, last prefix, tail
            (0, 10, 1000, 9000, [b'EXIT 0\n']),
            (0, 11, 20000, 25000, [b'ps5wl WATCHDOG heartbeat>1s phase=x phase_age_ms=1\n',
                                   b'ps5wl WATCHDOG interrupted main thread rip=0x1\n']),
            (1, 10, 500, 2000, []),
            (1, 12, 3000, 3500, [b'[3500 ms] ps5wl-compositor: fatal signal 11 caught\n']),
            (1, 10, 4000, 4400, []),
        ]
        seq = 0
        for boot, pid, entry, last, tail in specs:
            start = len(main)
            main += f'[{entry} ms] ps5wl-compositor: compositor entry pid={pid} uid=0; init\n'.encode()
            for p in range(entry + 100, last, 400):
                main += f'[{p} ms] ps5wl-compositor: host-memory: own-rss pid={pid}\n'.encode()
            main += f'[{last} ms] ps5wl-compositor: pf comp win w=1 t0=1 t1=2\n'.encode()
            for t in tail:
                main += t
            self.entries.append({'boot': boot, 'pid': pid, 'entry': entry, 'last': last,
                                 'lo': start, 'hi': len(main)})
            off = self.OFFSET[boot]
            utc = 1000.0 + 10 * len(self.entries)
            mirror += f'{utc:.3f} CONNECTED\n'.encode()
            mirror += mirror_line(utc, 0, off + entry - 5, 'manager', 'PC loader collector connected')
            mirror += f'{utc + .1:.3f} PHASE3_ACK kernel-bases a=1 b=2\n'.encode()
            mirror += mirror_line(utc + .2, 1, off + entry - 1, 'manager', 'venus-profile: removed')
            mirror += mirror_line(utc + .3, 2, off + entry, 'compositor',
                                  f'compositor entry pid={pid} uid=0; init')
            mirror += mirror_line(utc + .4, 3, off + last, 'compositor', 'host-memory: last')
        self.main_path = os.path.join(root, 'logs-9530.log')
        self.mirror_path = os.path.join(root, 'loader-ack-9634.log')
        Path(self.main_path).write_bytes(bytes(main))
        Path(self.mirror_path).write_bytes(bytes(mirror))
        mgr = [
            '[100 ms] inneros-manager-startup: main entered',
            '[100 ms] inneros-manager-startup: Bundle: build launcher tag=L1',
            '[100 ms] inneros-manager-startup: Bundle: build kernel tag=K1',
            '[100 ms] inneros-manager-startup: Bundle: build loader tag=K1',
            '[100 ms] inneros-manager-startup: Bundle: build frontend tag=F1',
            '[100 ms] inneros-manager-startup: Bundle: build images tag=I1',
            f'[101 ms] inneros-manager-startup: Bundle: staged lkl-core-ps5.blob sha256={sha(1)} path=/x',
            f'[102 ms] inneros-manager-startup: Bundle: staged ps5wl-compositor.elf sha256={sha(2)} path=/x',
            f'[890 ms] inneros-manager-startup: BigApp asset path=/n/bin/ps5wl-compositor.elf sha256={sha(2)}',
            '[900 ms] inneros-manager-startup: BigApp child=10 parent=1; attaching before exec',
            f'[19900 ms] inneros-manager-startup: BigApp asset path=/n/bin/ps5wl-compositor.elf sha256={sha(2)}',
            '[19950 ms] inneros-manager-startup: BigApp child=11 parent=1; attaching before exec',
            '[50 ms] inneros-manager-startup: main entered',
            '[50 ms] inneros-manager-startup: Bundle: build launcher tag=L2',
            '[50 ms] inneros-manager-startup: Bundle: build kernel tag=K2',
            '[50 ms] inneros-manager-startup: Bundle: build loader tag=K2',
            '[50 ms] inneros-manager-startup: Bundle: build frontend tag=F2',
            '[50 ms] inneros-manager-startup: Bundle: build images tag=I1',
            f'[51 ms] inneros-manager-startup: Bundle: staged lkl-core-ps5.blob sha256={sha(3)} path=/x',
            f'[52 ms] inneros-manager-startup: Bundle: staged ps5wl-compositor.elf sha256={sha(4)} path=/x',
            f'[390 ms] inneros-manager-startup: BigApp asset path=/n/bin/ps5wl-compositor.elf sha256={sha(4)}',
            '[400 ms] inneros-manager-startup: BigApp child=10 parent=1; attaching before exec',
            f'[2890 ms] inneros-manager-startup: BigApp asset path=/n/bin/ps5wl-compositor.elf sha256={sha(4)}',
            '[2900 ms] inneros-manager-startup: BigApp child=12 parent=1; attaching before exec',
            f'[3890 ms] inneros-manager-startup: BigApp asset path=/n/bin/ps5wl-compositor.elf sha256={sha(9)}',
            '[3900 ms] inneros-manager-startup: BigApp child=10 parent=1; attaching before exec',
        ]
        Path(root, 'logs-9645.log').write_text('\n'.join(mgr) + '\n')
        e = self.entries
        status = [{'utc': 1000.0, 'port': 9530, 'state': 'receiving', 'data_bytes': 10}]
        mstatus = [{'utc': 1000.0, 'port': 9645, 'state': 'receiving', 'data_bytes': 10}]
        # A ends clean (paired disconnect), B watchdog (alone), C paired, D signal (alone), E live
        status += [{'utc': 2000.0, 'state': 'disconnected', 'data_bytes': e[0]['hi']},
                   {'utc': 2001.0, 'state': 'receiving', 'data_bytes': e[0]['hi']},
                   {'utc': 3000.0, 'state': 'disconnected', 'data_bytes': e[1]['hi']},
                   {'utc': 4000.0, 'state': 'disconnected', 'data_bytes': e[2]['hi']},
                   {'utc': 5000.0, 'state': 'disconnected', 'data_bytes': e[3]['hi']},
                   {'utc': 5001.0, 'state': 'receiving', 'data_bytes': e[3]['hi']}]
        mstatus += [{'utc': 2001.5, 'state': 'disconnected', 'data_bytes': 99},
                    {'utc': 4002.0, 'state': 'disconnected', 'data_bytes': 99}]
        Path(root, 'status-9530.jsonl').write_text(''.join(json.dumps(x) + '\n' for x in status))
        Path(root, 'status-9645.jsonl').write_text(''.join(json.dumps(x) + '\n' for x in mstatus))


class SessionSplitTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = scratch('synthetic-run')
        cls.fixture = SyntheticRun(cls.root)
        cls.info = sessions.analyze_run(cls.root)

    def test_ids_and_boots(self):
        ids = [s.session_id for s in self.info.sessions]
        self.assertEqual(ids, ['b0-p10-1000', 'b0-p11-20000', 'b1-p10-500', 'b1-p12-3000', 'b1-p10-4000'])

    def test_byte_ranges_partition_the_main_log(self):
        e = self.fixture.entries
        for s, spec in zip(self.info.sessions, e):
            self.assertEqual((s.main_lo, s.main_hi), (spec['lo'], spec['hi']))
        self.assertEqual(self.info.sessions[-1].main_hi, os.path.getsize(self.fixture.main_path))

    def test_mirror_ranges_are_contiguous_and_start_at_the_preamble(self):
        mir = open(self.fixture.mirror_path, 'rb').read()
        ss = self.info.sessions
        self.assertEqual(ss[0].mirror_lo, 0)
        for a, b in zip(ss, ss[1:]):
            self.assertEqual(a.mirror_hi, b.mirror_lo)
            self.assertTrue(mir[b.mirror_lo:].startswith(b'%.3f CONNECTED' % (1000.0 + 10 * (b.index + 1))))
        self.assertEqual(ss[-1].mirror_hi, len(mir))

    def test_wall_offset_per_boot(self):
        for s, spec in zip(self.info.sessions, self.fixture.entries):
            self.assertEqual(s.wall_offset_ms, SyntheticRun.OFFSET[spec['boot']])

    def test_end_prefix_range(self):
        s = self.info.sessions[0]
        self.assertEqual(s.end_prefix_ms_lo, 9000)
        self.assertGreaterEqual(s.end_prefix_ms_hi, s.end_prefix_ms_lo)

    def test_binding_with_pid_reuse(self):
        a, b, c, d, e = self.info.sessions
        self.assertEqual((a.bundle['launcher'], a.bundle['kernel'], a.bundle['frontend']), ('L1', 'K1', 'F1'))
        self.assertTrue(a.bundle['verified'])
        self.assertEqual(b.bundle['launcher'], 'L1')
        self.assertTrue(b.bundle['verified'])
        # same pid 10 in the other boot binds the other block, not the earlier launch
        self.assertEqual(c.bundle['launcher'], 'L2')
        self.assertEqual(c.bundle['compositor_sha'], sha(4))
        self.assertTrue(c.bundle['verified'])
        self.assertTrue(d.bundle['verified'])
        self.assertEqual(e.bundle['launcher'], 'L2')
        self.assertFalse(e.bundle['verified'], 'asset sha differs from the staged sha')
        self.assertEqual(c.launch['prefix_ms'], 400)
        self.assertEqual(e.launch['prefix_ms'], 3900)

    def test_end_classes(self):
        classes = [s.end_class for s in self.info.sessions]
        self.assertEqual(classes, ['clean', 'watchdog-kill', 'abrupt-or-limit', 'signal-kill', 'open'])

    def test_paired_disconnect_evidence(self):
        self.assertTrue(any('paired' in x for x in self.info.sessions[2].end_evidence))
        self.assertFalse(any('paired' in x for x in self.info.sessions[1].end_evidence))

    def test_venus_profile_bound_to_next_entry(self):
        for s in self.info.sessions:
            self.assertEqual(s.venus_profile, 'venus-profile: removed')

    def test_table_prints_every_session(self):
        table = sessions.format_table(self.info)
        self.assertEqual(len(table.splitlines()), 6)
        self.assertIn('b1-p10-4000', table)

    def probe(self, name, offsets):
        """Two sessions whose prefixes keep increasing; only the mirror wall offset may differ."""
        root = scratch(name)
        main = bytearray()
        mirror = bytearray()
        for i, (entry, last) in enumerate(((1000, 5000), (6000, 9000))):
            main += f'[{entry} ms] ps5wl-compositor: compositor entry pid=20 uid=0; x\n'.encode()
            main += f'[{last} ms] ps5wl-compositor: host-memory: y\n'.encode()
            mirror += f'{100.0 * i:.3f} PHASE3_ACK kernel-bases a=1 b=2\n'.encode()
            mirror += mirror_line(100.0 * i + 1, 2, offsets[i] + entry, 'compositor',
                                  'compositor entry pid=20 uid=0; x')
        Path(root, 'logs-9530.log').write_bytes(bytes(main))
        Path(root, 'loader-ack-9634.log').write_bytes(bytes(mirror))
        return sessions.analyze_run(root)

    def test_boot_from_mirror_offset_when_prefix_does_not_decrease(self):
        info = self.probe('probe-split', (1_700_000_000_000, 1_700_000_000_000 + 600_000))
        self.assertEqual([s.boot_index for s in info.sessions], [0, 1])
        self.assertTrue(any('offset' in n for n in info.sessions[1].notes))
        info = self.probe('probe-same', (1_700_000_000_000, 1_700_000_000_000 + 2_000))
        self.assertEqual([s.boot_index for s in info.sessions], [0, 0])


class LegacyRunTests(unittest.TestCase):
    def test_single_session_signal_kill(self):
        root = scratch('legacy-run')
        Path(root, 'pf.log').write_text('pf comp win w=1 t0=5 t1=6\n')
        lines = [{'seq': 1, 'ms': 5000, 'source': 'compositor', 'level': 'info',
                  'text': 'compositor entry pid=102 uid=0; x'},
                 {'seq': 2, 'ms': 9000, 'source': 'manager', 'level': 'error',
                  'text': 'Compositor pid=102 terminated by signal 9 (wait status=0x9)'}]
        Path(root, 'manager-ws.log').write_text(''.join(json.dumps(x) + '\n' for x in lines))
        Path(root, 'result.json').write_text(json.dumps({'ok': True, 'outcome': 'passed'}))
        info = sessions.analyze_run(root)
        self.assertEqual(info.kind, 'legacy')
        (s,) = info.sessions
        self.assertEqual((s.session_id, s.end_class), ('b0-p102-0', 'signal-kill'))
        self.assertEqual(s.end_prefix_ms_lo, 4000)


class StoreTests(unittest.TestCase):
    def window(self, wid, n, t0, comm=0):
        cols = {name: array(code) for name, code, _ in store.REC_COLUMNS}
        for i in range(n):
            vals = {'win': wid, 'layer': i % 3, 'kind': 7 + i % 5, 't': t0 + (n - i) * 10, 'dur': i,
                    'tid': 100 + i % 4, 'a': (1 << 63) + i, 'b': i * 3, 'c': 2 ** 64 - 1 - i,
                    'tgid': 50, 'comm': comm, 'ident': i % 4}
            for k, v in vals.items():
                cols[k].append(v)
        rows = [(wid, 'core', t0, t0 + 125, n, n, 0, 0, 0, 0, 0, 0, 'complete')]
        return (0, wid), cols, rows

    def test_round_trip(self):
        root = scratch('store-rt')
        w = store.StoreWriter(root, 'run1', 'b0-p1-1')
        expect = {}
        order = [w for base in range(1, 151, 5) for w in range(base + 4, base - 1, -1)]
        for wid in order:                        # locally out of order, like decoder completion
            key, cols, rows = self.window(wid, 5 + wid % 7, wid * 1000)
            expect[wid] = cols
            w.add_window(key, cols, rows)
        w.add_identity([(1, 2, 3, 'comm\tx', 5, 6, 'line'), (1, 2, 3, 'comm\tx', 7, 9, 'line'),
                        (1, 2, 3, 'comm\tx', 20, 21, 'line')])
        w.add_events([(30, 'prefix', 'lap', 'main', 'a\tb\nc\\d'), (10, 'journal', 'journal', 'mirror', 'first')])
        w.set_series_table([(0, 'fam', 'k', 'f', 'gauge', 'ms', 'every 2s')])
        w.add_points([(0, 1, 1.5, 0), (0, 2, 2.5, 1)])
        w.add_points([(0, 3, 3.5, 0)])
        path = w.finalize({'run': 'run1', 'session_id': 'b0-p1-1', 'counts': {'lap_notices': 2, 'lost_lines': 1}},
                          {'core': {'7': {'name': 'X', 'doc': 'd'}}}, ['', 'comm'])
        self.assertEqual(path, os.path.join(root, 'run1', 'b0-p1-1'))
        self.assertFalse(os.path.exists(path + '.tmp'))
        st = store.Store(path)
        self.assertEqual(st.meta['schema'], 1)
        self.assertEqual(st.meta['counts']['records'], sum(len(c['win']) for c in expect.values()))
        self.assertEqual(st.meta['counts']['windows'], 150)
        segs = st.segments()
        self.assertEqual(len(segs), 3)
        self.assertEqual(sum(s['rows'] for s in segs), st.meta['counts']['records'])
        self.assertTrue(all(s['win_hi'] - s['win_lo'] < 100 for s in segs))
        seen = 0
        for seg, cols in st.iter_segments():
            t = cols['t']
            self.assertEqual(list(t), sorted(t), 'rows sorted by t inside a segment')
            self.assertEqual(len(cols['a']), seg['rows'])
            for wid in set(cols['win']):
                self.assertTrue(seg['win_lo'] <= wid <= seg['win_hi'])
            seen += len(t)
        self.assertEqual(seen, st.meta['counts']['records'])
        # one window comes back with exactly its own values
        seg, cols = next(st.iter_segments(win_lo=77, win_hi=77))
        pick = [i for i, w in enumerate(cols['win']) if w == 77]
        got = sorted((cols['t'][i], cols['a'][i], cols['c'][i], cols['kind'][i]) for i in pick)
        want = sorted(zip(expect[77]['t'], expect[77]['a'], expect[77]['c'], expect[77]['kind']))
        self.assertEqual(got, want)
        self.assertEqual(len(st.windows()), 150)
        ident = st.identity()
        self.assertEqual([(r['win_from'], r['win_to']) for r in ident], [(5, 9), (20, 21)])
        self.assertEqual(ident[0]['comm'], 'comm\tx')
        events = list(st.events())
        self.assertEqual([e['class'] for e in events], ['journal', 'lap'])
        self.assertEqual(events[1]['text'], 'a\tb\nc\\d')
        chunks = list(st.points(chunk_points=2))
        self.assertEqual([list(c[1]) for c in chunks], [[1, 2], [3]])
        self.assertEqual(st.series_table()[0]['family'], 'fam')
        self.assertEqual(st.strings(), ['', 'comm'])
        self.assertEqual(st.kinds()['core']['7']['name'], 'X')

    def test_atomic_replace_keeps_old_until_rename(self):
        root = scratch('store-atomic')
        for run in range(2):
            w = store.StoreWriter(root, 'r', 's')
            w.add_window(*self.window(1, 3, 10 * run))
            if run == 1:
                self.assertTrue(os.path.isdir(os.path.join(root, 'r', 's')))
                self.assertTrue(os.path.isdir(os.path.join(root, 'r', 's.tmp')))
            w.finalize({'run': 'r', 'session_id': 's'}, {}, [])
        self.assertEqual(sorted(os.listdir(os.path.join(root, 'r'))), ['s'])
        w = store.StoreWriter(root, 'r', 's')
        w.abort()
        self.assertEqual(sorted(os.listdir(os.path.join(root, 'r'))), ['s'])

    def test_tsv_escape_round_trip(self):
        for s in ('plain', 'a\tb', 'x\ny', 'back\\slash', '\\t literal', 'cr\r'):
            self.assertEqual(store.tsv_unescape(store.tsv_escape(s)), s)


class ProvenanceTests(unittest.TestCase):
    def test_text_tree_matches_path_parser(self):
        root = scratch('kinds')
        k = Path(root, 'kernel/core/include')
        f = Path(root, 'frontend/common/ps5log')
        k.mkdir(parents=True)
        f.mkdir(parents=True)
        headers = {
            'core/include/lkl_pf_kinds_a.h': 'PF_KIND(SYS_CALL, 0x01, "syscall")\nPF_KIND(WAIT_OUT, 2, "wait out")\n',
            'core/include/lkl_pf_kinds_b.h': 'PF_KIND(MEM_FAULT, 0x10, "fault")\n',
        }
        fheaders = {'common/ps5log/pf_kinds_comp.h': 'PF_KIND(COMP_FRAME, 0x01, "frame")\n',
                    'common/ps5log/pf_kinds_radv.h': 'PF_KIND(RADV_GPU, 0x20, "radv gpu")\n'}
        for rel, text in headers.items():
            Path(root, 'kernel', rel).write_text(text)
        for rel, text in fheaders.items():
            Path(root, 'frontend', rel).write_text(text)
        want = pf_analyze.read_kinds(Path(root, 'kernel'), Path(root, 'frontend'))
        snap = {'kernel_headers': headers, 'frontend_headers': fheaders}
        got = provenance.read_kinds_from_snapshot(snap)
        self.assertEqual(got, want)
        doc = provenance.kinds_json(got)
        self.assertEqual(doc['core']['1'], {'name': 'SYS_CALL', 'doc': 'syscall'})
        self.assertEqual(doc['comp']['32']['name'], 'RADV_GPU')
        self.assertEqual(provenance.kind_family('RADV_GPU'), 'radv')

    def test_manager_binding_requires_no_prefix_decrease(self):
        lines = [b'[9000 ms] inneros-manager-startup: main entered\n',
                 b'[9000 ms] inneros-manager-startup: Bundle: build launcher tag=L\n',
                 f'[9001 ms] inneros-manager-startup: Bundle: staged ps5wl-compositor.elf sha256={sha(1)} path=/\n'.encode(),
                 b'[5 ms] inneros-manager-startup: BigApp child=7 parent=1; attaching before exec\n']
        mlog = provenance.ManagerLog.parse(lines)
        bound = provenance.bind_launch(mlog, 7, 50)
        self.assertIsNotNone(bound)
        self.assertIsNone(bound['bundle'], 'a prefix decrease between block and launch voids the block')

    def test_capability_matrix(self):
        facts = {'cmdline_pf': '1', 'pf_targets': 'sottr'}
        cap = provenance.capability(facts, {'core', 'comp'}, {'radv'},
                                    {'first_set': False, 'start_rc': 22, 'stopped_errno': 78},
                                    'venus-profile: removed')
        self.assertEqual(cap['layers'], {'core': 'on', 'comp': 'on', 'gpud': 'enabled-but-failed',
                                         'radv': 'on', 'venus': 'off', 'hcpu': 'enabled-but-failed'})
        cap = provenance.capability({}, set(), set(), {}, None)
        self.assertTrue(all(v == 'unknown' for v in cap['layers'].values()))
        self.assertEqual(provenance.parse_cmdline_pf('a pf=1 b pf_targets=x,y'), ('1', 'x,y'))


class FakeAsm:
    def __init__(self):
        self.fed, self.laps, self.flushed = [], [], None

    def feed_line(self, source, prefix, line):
        self.fed.append((source, prefix, bytes(line) if isinstance(line, (bytes, bytearray)) else line.encode()))

    def note_lap(self, prefix, lost=0):
        self.laps.append((prefix, lost))

    def completed(self):
        return iter(())


class FakeTp:
    def __init__(self):
        self.fed = []

    def feed_line(self, source, prefix, line):
        self.fed.append((source, prefix, line))

    def drain_points(self):
        return []

    def drain_events(self):
        return []


class RoutingTests(unittest.TestCase):
    def test_line_reader_drops_a_partial_live_tail(self):
        root = scratch('reader')
        path = os.path.join(root, 'f.log')
        Path(path).write_bytes(b'aa\nbb\ncc-partial')
        whole = ingest.LineReader(path, 0, 16)
        self.assertEqual(list(whole), [b'aa', b'bb', b'cc-partial'])
        self.assertEqual(whole.consumed, 16)
        live = ingest.LineReader(path, 0, 16, drop_partial_tail=True)
        self.assertEqual(list(live), [b'aa', b'bb'])
        self.assertEqual(live.consumed, 6, 'watermark stops at the last whole line')
        small = ingest.LineReader(path, 3, 6)
        self.assertEqual(list(small), [b'bb'])

    def test_main_pf_lines_to_assembler_text_to_parser_mirror_merged_by_prefix(self):
        root = scratch('routing')
        main = Path(root, 'main.bin')
        main.write_bytes(
            b'[100 ms] ps5wl-compositor: compositor entry pid=1\n'
            b'[200 ms] ps5wl-compositor: pf core win w=1 t0=1\n'
            b'[300 ms] ps5wl-compositor: pfb core w=1 n=1 AAAA\n'
            b'[400 ms] ps5wl-compositor: ps5log: client lapped, lost 3 lines\n'
            b'ps5wl WATCHDOG heartbeat>1s\n'
            b'[900 ms] ps5wl-compositor: tail text\n')
        mirror = [(250, 'compositor', 'info', 'pf comp win w=1 t0=2'),
                  (350, 'compositor', 'info', 'host-memory: x'),
                  (950, 'compositor', 'info', 'ps5log: client lapped, lost 9 lines')]
        asm, tp = FakeAsm(), FakeTp()
        pump = ingest.Pump(asm, tp, store.StoreWriter(root, 'r', 'x'), ({}, {}))
        last = ingest.run_main_stream(
            pump, ingest.LineReader(str(main), 0, main.stat().st_size), iter(mirror))
        self.assertEqual(last, 900)
        self.assertEqual([(s, p) for s, p, _ in asm.fed],
                         [('main', 200), ('mirror', 250), ('main', 300)])
        self.assertEqual(asm.laps, [(400, 3), (950, 9)])
        self.assertEqual([(s, p, l) for s, p, l in tp.fed][:1], [('main', 100, 'compositor entry pid=1')])
        self.assertIn(('main', None, 'ps5wl WATCHDOG heartbeat>1s'), tp.fed)
        self.assertEqual([x for x in tp.fed if x[0] == 'mirror'], [], 'mirror text waits for the second pass')
        pump.mirror_for_text(mirror[1])
        pump.mirror_for_text(mirror[0])
        self.assertEqual([x[2] for x in tp.fed if x[0] == 'mirror'], ['compositor info: host-memory: x'])
        pump.writer.abort()

    def test_store_is_current_follows_the_watermarks(self):
        root = scratch('current')
        w = store.StoreWriter(root, 'r', 'b0-p1-1')
        w.finalize({'run': 'r', 'session_id': 'b0-p1-1', 'end_class': 'clean',
                    'watermarks': {'logs9530': 100, 'mirror': 50}}, {}, [])
        path = os.path.join(root, 'r', 'b0-p1-1')
        sess = sessions.Session(0, 'collect', 1, 1, main_hi=100, mirror_hi=50, end_class='clean')
        self.assertTrue(ingest.store_is_current(path, sess))
        sess.main_hi = 101
        self.assertFalse(ingest.store_is_current(path, sess), 'the log grew')
        sess.main_hi = 100
        sess.end_class = 'open'
        self.assertFalse(ingest.store_is_current(path, sess), 'an open session is always re-read')


@unittest.skipUnless(os.path.isdir(MAIN_RUN), 'collect-pf95b run not present')
class RealRunTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cache = os.path.join(os.path.dirname(TMP_ROOT), 'cache')
        cls.info = sessions.analyze_run(MAIN_RUN, cache)

    # The collector keeps appending to logs-9530.log, so the run grows by whole sessions at the end.
    # Everything below pins the first seven sessions by id (their byte ranges are fixed once a later
    # session has started) and asserts only invariants about the rest of the run.
    PINNED = ['b0-p105-486865', 'b1-p104-867534', 'b2-p109-362060', 'b3-p110-218689',
              'b3-p5432-2694855', 'b3-p6837-2805240', 'b4-p105-212540']

    def pinned(self):
        by = {s.session_id: s for s in self.info.sessions}
        return [by[i] for i in self.PINNED]

    def test_first_seven_sessions_are_stable(self):
        ids = [s.session_id for s in self.info.sessions]
        self.assertEqual(ids[:7], self.PINNED, 'the run only grows at its end')
        self.assertEqual([s.entry_pid for s in self.pinned()], [105, 104, 109, 110, 5432, 6837, 105])
        # sessions tile the log: each starts where the previous one ends
        for a, b in zip(self.info.sessions, self.info.sessions[1:]):
            self.assertEqual(a.main_hi, b.main_lo)
        self.assertEqual(self.info.sessions[0].main_lo, 0)

    def test_boot_epochs(self):
        boots = [s.boot_index for s in self.info.sessions]
        self.assertEqual(boots[:7], [0, 1, 2, 3, 3, 3, 4])
        self.assertEqual(len(set(boots[:6])), 4, '4 epochs before the second 105')
        self.assertEqual(boots, sorted(boots), 'boot epochs never go backwards')
        self.assertEqual(boots[0], 0)
        self.assertTrue(all(b - a in (0, 1) for a, b in zip(boots, boots[1:])))

    def test_bindings(self):
        s = self.pinned()
        first = s[0].bundle
        self.assertEqual((first['launcher'], first['kernel'], first['frontend']),
                         ('v0.1.143-pf95', 'v0.1.72-pf74', 'v0.1.67-pf95'))
        for x in s[3:6]:
            b = x.bundle
            self.assertEqual((b['launcher'], b['kernel'], b['frontend']),
                             ('v0.1.143-pf97', 'v0.1.72-pf76', 'v0.1.67-pf97'), x.session_id)
            self.assertTrue(b['verified'], x.session_id)
        # pid 105 occurs twice and binds to different launches
        self.assertNotEqual(s[0].launch['prefix_ms'], s[6].launch['prefix_ms'])
        self.assertEqual(s[6].bundle['kernel'], 'v0.1.72-pf76')
        for x in self.info.sessions:
            self.assertTrue(x.bundle and x.bundle['verified'], x.session_id)

    def test_end_classes(self):
        s = self.pinned()
        classes = {x.entry_pid: x.end_class for x in s[3:6]}
        self.assertEqual(classes, {110: 'watchdog-kill', 5432: 'clean', 6837: 'abrupt-or-limit'})
        # b4-p105 was the last session when this was written (abrupt-or-limit); once a later session
        # started it is classified from its own, now closed, byte range.
        self.assertEqual(s[6].end_class, 'clean')
        known = {'clean', 'watchdog-kill', 'abrupt-or-limit', 'signal-kill', 'open'}
        for x in self.info.sessions:
            self.assertIn(x.end_class, known, x.session_id)


@unittest.skipUnless(os.path.isdir(LEGACY_RUN), 'pf7 run not present')
class LegacyRealRunTests(unittest.TestCase):
    def test_bundle_from_published_elf_and_pins(self):
        cache = os.path.join(os.path.dirname(TMP_ROOT), 'cache')
        info = sessions.analyze_run(LEGACY_RUN, cache)
        (s,) = info.sessions
        self.assertEqual(s.entry_pid, 102)
        self.assertEqual(s.end_class, 'signal-kill')
        self.assertEqual(s.bundle['launcher'], 'v0.1.143-pf7')
        self.assertEqual(s.bundle['kernel'], 'v0.1.72-pf7')
        self.assertEqual(s.bundle['frontend'], 'v0.1.67-pf7')
        self.assertTrue(s.bundle['verified'])


def _have_decoders():
    try:
        from pfview import records, text  # noqa: F401
        return True
    except ImportError:
        return False


@unittest.skipUnless(os.path.isdir(MAIN_RUN) and _have_decoders(), 'needs the real run and records/text')
class IngestIntegrationTests(unittest.TestCase):
    def test_ingest_s6837_complete_store(self):
        out = scratch('ingest-out')
        cache = os.path.join(os.path.dirname(TMP_ROOT), 'cache')
        info = sessions.analyze_run(MAIN_RUN, cache)
        sess = [s for s in info.sessions if s.entry_pid == 6837][0]
        path, stats = ingest.ingest_session(info, sess, out, cache, force=True)
        st = store.Store(path)
        self.assertEqual(st.meta['session_id'], 'b3-p6837-2805240')
        self.assertTrue(st.meta['bundle']['verified'])
        self.assertEqual(st.meta['bundle']['kernel'], 'v0.1.72-pf76')
        self.assertEqual(st.meta['watermarks']['logs9530'], sess.main_hi)
        self.assertGreater(st.meta['counts']['records'], 900_000)
        total = 0
        for seg, cols in st.iter_segments():
            total += len(cols['t'])
            self.assertEqual(list(cols['t']), sorted(cols['t']))
        self.assertEqual(total, st.meta['counts']['records'])
        for name in ('windows.tsv', 'identity.tsv', 'events.tsv', 'kinds.json', 'strings.json',
                     'series/series.tsv', 'series/points.i32', 'meta.json'):
            self.assertTrue(os.path.exists(os.path.join(path, name)), name)
        self.assertEqual(st.meta['capability']['layers']['hcpu'], 'enabled-but-failed')
        # a second run without --force finds the store current
        again, stats2 = ingest.ingest_session(info, sess, out, cache)
        self.assertIsNone(stats2)


if __name__ == '__main__':
    unittest.main()
