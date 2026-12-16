"""Tests for the pfview reliability report (deaths and factory resets per release).

A synthetic collector run (manager log, compositor stream, status files) is written under
$PFVIEW_TEST_TMP (default /root/pfview/test-tmp); the tests skip when that directory does not exist, so
nothing is scratched on the workstation.  Run on kvmhost:
  cd /root/pfview/src/pf && python3 /root/pfview/src/tests/pfview_reliability.py -v
The LiveService class checks the running page ($PFVIEW_URL, default http://192.168.3.159:8650) and is
skipped when the service is unreachable.
"""

import json
import os
import shutil
import sys
import threading
import time
import unittest
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf'), HERE):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import reliability as rel, reliability_web, web  # noqa: E402

TMP_ROOT = os.environ.get('PFVIEW_TEST_TMP', '/root/pfview/test-tmp')
LIVE_URL = os.environ.get('PFVIEW_URL', 'http://192.168.3.159:8650').rstrip('/')
T = 1_800_000_000.0


def scratch(name):
    path = os.path.join(TMP_ROOT, name)
    if os.path.exists(path):
        shutil.rmtree(path)
    os.makedirs(path)
    return path


class Synth:
    """A collector run built byte by byte; write() rewrites the files with everything added so far."""

    def __init__(self, runs_root, name='collect-synth-20260101T000000Z'):
        self.dir = os.path.join(runs_root, name)
        os.makedirs(self.dir, exist_ok=True)
        self.main = bytearray()
        self.mgr = bytearray()
        self.ms = []                      # main status events
        self.gs = []                      # manager status events
        self.segs = {}

    def boot(self, utc, prefix_ms, tag, reset=False, restart=False):
        if restart:                       # the app restarted: the manager stream reconnects
            self.gs.append({'utc': utc - 1, 'state': 'disconnected', 'data_bytes': len(self.mgr)})
        offset = len(self.mgr)
        text = [f'[{prefix_ms} ms] inneros-manager-startup: main entered',
                f'[{prefix_ms} ms] inneros-manager-startup: Bundle: build launcher tag=v0.1.1-{tag}',
                f'[{prefix_ms} ms] inneros-manager-startup: Bundle: build kernel tag=v0.1.2-k{tag}',
                f'[{prefix_ms} ms] inneros-manager-startup: Bundle: build frontend tag=v0.1.3-f{tag}',
                f'[{prefix_ms + 90} ms] inneros-manager-startup: Loading settings']
        if reset:
            text.insert(4, f'[{prefix_ms + 80} ms] inneros-manager-startup: Writing default settings')
            text.append(f'[{prefix_ms + 95} ms] inneros-manager-startup: First run: launch browser rc=0x0')
        self.mgr += ('\n'.join(text) + '\n').encode()
        self.gs.append({'utc': utc, 'state': 'connected', 'data_bytes': offset})
        self.gs.append({'utc': utc + 2, 'state': 'receiving', 'data_bytes': len(self.mgr)})

    def mgr_disconnect(self, utc):
        self.gs.append({'utc': utc, 'state': 'disconnected', 'data_bytes': len(self.mgr)})

    def seg(self, utc, pid, first, last, tail=(), lag=15, close=True):
        lo = len(self.main)
        self.main += f'[{first} ms] ps5wl-compositor: compositor entry pid={pid} uid=0; init\n'.encode()
        for p in range(first + 60_000, last, 60_000):
            self.main += f'[{p} ms] ps5wl-compositor: host-memory: tick pid={pid}\n'.encode()
        self.main += f'[{last} ms] ps5wl-compositor: pf comp clock w=1\n'.encode()
        for line in tail:
            self.main += line.encode()
        dur = (last - first) / 1000.0
        self.ms.append({'utc': utc, 'state': 'connected', 'data_bytes': lo})
        self.ms.append({'utc': utc + dur / 2, 'state': 'receiving', 'data_bytes': (lo + len(self.main)) // 2})
        self.ms.append({'utc': utc + dur, 'state': 'receiving', 'data_bytes': len(self.main)})
        if close:
            self.ms.append({'utc': utc + dur + lag, 'state': 'disconnected', 'data_bytes': len(self.main)})
        return utc + dur + lag

    def write(self):
        Path(self.dir, 'logs-9530.log').write_bytes(bytes(self.main))
        Path(self.dir, 'logs-9645.log').write_bytes(bytes(self.mgr))
        for port, ev in ((9530, self.ms), (9645, self.gs)):
            Path(self.dir, f'status-{port}.jsonl').write_text(''.join(json.dumps(e) + '\n' for e in ev))


def phase_one(s):
    s.boot(T, 100_000, 'L1')
    s.seg(T + 30, 10, 1000, 3_601_000, ['EXIT 0\n'])                                  # A: clean, 1.0 h
    end_b = s.seg(T + 3700, 11, 3_700_000, 5_500_000)                                 # B: 0.5 h, no marker
    s.mgr_disconnect(end_b)                                                           # console went away
    s.boot(T + 10_000, 120_000, 'L2', reset=True)                                     # reboot + factory reset
    s.seg(T + 10_050, 12, 200_000, 7_400_000, ['EXIT 0\n'])                           # C: clean, 2.0 h
    s.seg(T + 17_300, 13, 7_500_000, 8_100_000,                                       # D: watchdog kill, 600 s
          ['ps5wl WATCHDOG interrupted main thread rip=0x1\n'])
    s.seg(T + 17_950, 14, 8_200_000, 8_560_000)                                       # E: 360 s, no marker
    s.boot(T + 20_000, 100_000, 'L2')                                                 # reboot -> E is a death
    s.write()


def phase_two(s):
    s.boot(T + 20_600, 700_000, 'L3', restart=True)                                   # same uptime clock: app restart
    s.seg(T + 20_700, 15, 800_000, 4_400_000, close=False)                            # F: 1.0 h, still open
    s.write()


@unittest.skipUnless(os.path.isdir(TMP_ROOT), 'no $PFVIEW_TEST_TMP scratch directory')
class StatisticsTests(unittest.TestCase):
    def test_poisson_intervals_match_the_exact_tables(self):
        for k, lo, hi in ((0, 0.0, 3.689), (1, 0.0253, 5.572), (5, 1.623, 11.668), (30, 20.24, 42.83)):
            a, b = rel.poisson_ci(k)
            self.assertAlmostEqual(a, lo, delta=0.003 * max(1, lo), msg=k)
            self.assertAlmostEqual(b, hi, delta=0.003 * hi, msg=k)

    def test_rate_per_100_hours(self):
        r = rel.rate(3, 12.0)
        self.assertAlmostEqual(r['rate'], 25.0)
        self.assertLess(r['lo'], 25.0)
        self.assertGreater(r['hi'], 25.0)
        self.assertIsNone(rel.rate(2, 0.0)['rate'])


@unittest.skipUnless(os.path.isdir(TMP_ROOT), 'no $PFVIEW_TEST_TMP scratch directory')
class ModelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.runs = scratch('reliability-runs')
        cls.cache = scratch('reliability-cache')
        cls.synth = Synth(cls.runs)
        phase_one(cls.synth)
        cls.now = time.time()
        cls.model = rel.compute(cls.runs, cls.cache, now=cls.now)

    def test_boots_tags_and_resets(self):
        m = self.model
        self.assertEqual([b['tag'][-2:] for b in m['boots']], ['L1', 'L2', 'L2'])
        self.assertEqual([b['reset'] for b in m['boots']], [False, True, False])
        self.assertEqual([b['reboot'] for b in m['boots']], [True, True, True])
        self.assertEqual(len(m['segments']), 5)

    def test_runtime_hours_per_tag(self):
        by = {x['tag'][-2:]: x for x in self.model['tags']}
        self.assertAlmostEqual(by['L1']['hours'], 1.5, places=3)
        self.assertAlmostEqual(by['L2']['hours'], 2.0 + 600 / 3600 + 360 / 3600, places=3)

    def test_deaths_follow_the_last_unclean_session_of_a_boot(self):
        by = {x['tag'][-2:]: x for x in self.model['tags']}
        self.assertEqual((by['L1']['deaths'], by['L1']['deaths_paired']), (1, 1))     # B, paired with the manager
        self.assertEqual((by['L2']['deaths'], by['L2']['deaths_paired']), (1, 0))     # E, D is outlived by E
        kinds = [(s['end_kind'], s['death']) for s in self.model['segments']]
        self.assertEqual(kinds, [('clean', False), ('cut', True), ('clean', False), ('watchdog-kill', False),
                                 ('cut', True)])

    def test_reset_is_counted_under_the_release_that_ran_before(self):
        by = {x['tag'][-2:]: x for x in self.model['tags']}
        self.assertEqual((by['L1']['resets'], by['L1']['resets_booted_into']), (1, 0))
        self.assertEqual((by['L2']['resets'], by['L2']['resets_booted_into']), (0, 1))
        r = self.model['resets'][0]
        self.assertTrue(r['after_death'])
        self.assertTrue(r['tag_changed'])
        self.assertAlmostEqual(r['death_to_boot_s'], 10_000 - (3700 + 1800 + 15), delta=1)

    def test_rates_carry_intervals(self):
        o = self.model['overall']
        self.assertEqual((o['deaths'], o['resets']), (2, 1))
        self.assertAlmostEqual(o['death_rate']['rate'], 100 * 2 / o['hours'])
        self.assertLess(o['death_rate']['lo'], o['death_rate']['rate'])
        self.assertGreater(o['death_rate']['hi'], o['death_rate']['rate'])

    def test_text_report(self):
        text = rel.format_text(self.model)
        for needle in ('Per release', 'L1', 'L2', 'Factory resets', 'Console deaths', 'ALL'):
            self.assertIn(needle, text)

    def test_svg_and_page_render(self):
        for mode in ('time', 'boot'):
            root = ET.fromstring(reliability_web.timeline_svg(self.model, mode))
            self.assertTrue(root.tag.endswith('svg'))
            self.assertGreater(len(list(root.iter())), 20)
        ET.fromstring(reliability_web.rates_svg(self.model))
        page = reliability_web.render_page(self.model, {'busy': False, 'progress': '', 'error': None,
                                                        'updated': time.time()})
        self.assertIn('<svg', page)
        self.assertIn('Per release', page)

    def test_empty_runs_root(self):
        empty = scratch('reliability-empty')
        m = rel.compute(empty, None)
        self.assertEqual(m['overall']['sessions'], 0)
        ET.fromstring(reliability_web.timeline_svg(m))
        ET.fromstring(reliability_web.rates_svg(m))


@unittest.skipUnless(os.path.isdir(TMP_ROOT), 'no $PFVIEW_TEST_TMP scratch directory')
class IncrementalTests(unittest.TestCase):
    def test_appended_boots_and_sessions_appear_without_rereading(self):
        runs, cache = scratch('reliability-inc-runs'), scratch('reliability-inc-cache')
        s = Synth(runs)
        phase_one(s)
        stats = {}
        first = rel.compute(runs, cache, now=time.time(), stats=stats)
        self.assertEqual(stats['segments_read'], 5)
        self.assertEqual(len(first['boots']), 3)
        phase_two(s)
        stats = {}
        second = rel.compute(runs, cache, now=time.time(), stats=stats)
        self.assertEqual(stats['segments_read'], 1, 'only the new open session is read')
        self.assertEqual([b['reboot'] for b in second['boots']], [True, True, True, False])
        self.assertEqual(len(second['segments']), 6)
        f = second['segments'][-1]
        self.assertEqual(f['end_kind'], 'open')
        self.assertFalse(f['death'])
        by = {x['tag'][-2:]: x for x in second['tags']}
        self.assertAlmostEqual(by['L3']['hours'], 1.0, places=3)
        self.assertEqual(by['L3']['deaths'], 0)
        self.assertEqual(by['L2']['deaths'], 1, 'the app restart is not a console reboot, so L2 keeps exactly the death of E')
        # unchanged files: a third pass reads nothing
        stats = {}
        rel.compute(runs, cache, now=time.time(), stats=stats)
        self.assertEqual(stats['segments_read'], 1, 'the open session is the only one re-read')

    def test_manager_scan_only_reparses_the_last_boot(self):
        runs = scratch('reliability-mgr')
        s = Synth(runs)
        s.boot(T, 100_000, 'L1')
        s.boot(T + 1000, 90_000, 'L2')
        s.write()
        path = os.path.join(s.dir, 'logs-9645.log')
        state = {}
        boots = list(rel.scan_manager(path, state))
        self.assertEqual([b['launcher'][-2:] for b in boots], ['L1', 'L2'])
        first_obj = state['boots'][0]
        s.boot(T + 2000, 80_000, 'L3', reset=True)
        s.write()
        again = rel.scan_manager(path, state)
        self.assertIs(again[0], first_obj, 'closed boots are kept, not re-parsed')
        self.assertEqual([b['launcher'][-2:] for b in again], ['L1', 'L2', 'L3'])
        self.assertTrue(again[2]['reset'])
        self.assertFalse(again[1]['reset'])


@unittest.skipUnless(os.path.isdir(TMP_ROOT), 'no $PFVIEW_TEST_TMP scratch directory')
class WebTests(unittest.TestCase):
    def test_page_is_served_and_refreshed_in_process(self):
        runs = scratch('reliability-web-runs')
        root = scratch('reliability-web-root')
        s = Synth(runs)
        phase_one(s)
        old = os.environ.get('PFVIEW_RUNS')
        os.environ['PFVIEW_RUNS'] = runs
        try:
            srv = web.Server(('127.0.0.1', 0), root)
        finally:
            if old is None:
                os.environ.pop('PFVIEW_RUNS')
            else:
                os.environ['PFVIEW_RUNS'] = old
        srv.reliability.interval = 1
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        base = 'http://127.0.0.1:%d' % srv.server_address[1]
        try:
            body = ''
            for _ in range(50):
                body = urllib.request.urlopen(base + '/reliability').read().decode()
                if 'Per release' in body:
                    break
                time.sleep(0.2)
            self.assertIn('Per release', body)
            self.assertIn('href="/reliability"', body, 'nav link')
            model = json.loads(urllib.request.urlopen(base + '/reliability.json').read())
            self.assertEqual(len(model['boots']), 3)
            for path in ('/reliability/timeline.svg', '/reliability/timeline.svg?axis=boot', '/reliability/rates.svg'):
                ET.fromstring(urllib.request.urlopen(base + path).read())
            phase_two(s)
            for _ in range(60):
                model = json.loads(urllib.request.urlopen(base + '/reliability.json').read())
                if len(model['boots']) == 4:
                    break
                time.sleep(0.25)
            self.assertEqual(len(model['boots']), 4, 'the appended boot shows up on the next refresh')
        finally:
            srv.shutdown()
            srv.server_close()


class LiveService(unittest.TestCase):
    def test_live_page_and_json(self):
        try:
            body = urllib.request.urlopen(LIVE_URL + '/reliability', timeout=5).read().decode()
        except OSError:
            self.skipTest('service unreachable')
        self.assertTrue('Per release' in body or 'Building the model' in body)


if __name__ == '__main__':
    unittest.main()
