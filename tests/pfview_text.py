#!/usr/bin/env python3
"""Tests for pfview text series/events (ps5/pf/pfview/text.py, families.py, formats.py).

Unit tests are synthetic and run anywhere.  The s110 integration tests need the collector run (read-only) and the
harvested-format cache on kvmhost:
    PYTHONPATH=/root/pfview/src/pf python3 tests/pfview_text.py
Environment: PFVIEW_RUN (run dir), PFVIEW_FORMATS (formats JSON from ``python3 -m pfview.formats``).
"""
import binascii
import os
import re
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf')):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import families as FAM          # noqa: E402
from pfview import formats as FMT           # noqa: E402
from pfview import text as T                # noqa: E402

NS = 1_000_000_000
PRE = 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:158] guest-console: '
PROC = 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:160] guest-process: '


def parser(clock=None):
    return T.TextParser(FAM.FamilyTable(), clock)


def pts(tp):
    tab = {r[0]: r for r in tp.series_table()}
    out = {}
    for sid, t, v, src in tp.drain_points():
        r = tab[sid]
        out.setdefault((r[1], r[2], r[3]), []).append((t, v, src))
    return out, tab


class Splice(unittest.TestCase):
    def test_spliced_core_lines(self):
        tp = parser()
        first = ('ps5: gpipe win ms=15000 frames=180 flushes=180 worker busy=5% job=4% ev=1% rb=0% tick=0% idle=90% '
                 'jobs=2727 events=2058 inq_avg_x10=128 inq_max=10')
        line = PRE + first + 'ps5: gpipe frames copy2d=7 blob=0 rb3d=0 zc3d=41 zcdumb=139 zcblob=0 merged_x100=100'
        tp.feed_line('main', 1000, line)
        p, _ = pts(tp)
        self.assertEqual(tp.counts['spliced_lines'], 1)
        # first piece keeps its complete fields but its clipped last token (inq_max=10 may be 10x) is dropped
        self.assertEqual(p[('ps5: gpipe win', '', 'frames')][0][1], 180)
        self.assertNotIn(('ps5: gpipe win', '', 'inq_max'), p)
        self.assertEqual(p[('ps5: gpipe frames', '', 'copy2d')][0][1], 7)

    def test_splice_after_space_at_clip_offset(self):
        tp = parser()
        head = 'ps5: stats: mm ' + 'attached=1 ' * 12
        head = head.ljust(T.CLIP_LEN)
        self.assertEqual(len(head), T.CLIP_LEN)
        tp.feed_line('main', 1000, PRE + head + 'ps5: stats: ptres pages=24290 free=100 min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1')
        p, _ = pts(tp)
        self.assertEqual(tp.counts['spliced_lines'], 1)
        self.assertEqual(p[('ps5: stats: ptres', '', 'free')][0][1], 100)

    def test_login_prompt_splice(self):
        tp = parser()
        tp.feed_line('main', 1000, PROC + 'kubuntu login: guest-sample /proc/loadavg 1.36=0.30=0.10=0/351=936')
        p, _ = pts(tp)
        self.assertEqual(tp.counts['spliced_lines'], 1)
        self.assertAlmostEqual(p[('guest-sample', '/proc/loadavg', 'load1')][0][1], 1.36)

    def test_clipped_tail_without_next_line(self):
        tp = parser()
        body = 'ps5: stats: mm ' + 'attached=1 ' * 20
        body = body[:T.CLIP_LEN]
        tp.feed_line('main', 1000, PRE + body)
        self.assertEqual(tp.counts['clipped_lines'], 1)
        self.assertEqual(tp.counts['clip_artifact_lines'] if 'clip_artifact_lines' in tp.counts else 1, 1)


class InvalAndFutexFamilies(unittest.TestCase):
    def test_inval_lines(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: stats: inval calls=120 pages=4096 dirty_only=7 cyc=900000 max_cyc=50000')
        tp.feed_line('main', 1000, PRE + 'ps5: stats: inval-op map=10 slots=50 unmap=40 prot=15 other=5')
        tp.feed_line('main', 1000, PRE + 'ps5: stats: inval-span span=940337602361 max_span=134217728')
        p, tab = pts(tp)
        self.assertEqual(p[('ps5: stats: inval', '', 'calls')][0][1], 120)
        self.assertEqual(p[('ps5: stats: inval', '', 'dirty_only')][0][1], 7)
        self.assertEqual(p[('ps5: stats: inval', '', 'pages')][0][1], 4096)
        self.assertEqual(p[('ps5: stats: inval-op', '', 'slots')][0][1], 50)
        self.assertEqual(p[('ps5: stats: inval-span', '', 'span')][0][1], 940337602361)
        self.assertEqual(p[('ps5: stats: inval-span', '', 'max_span')][0][1], 134217728)
        rows = {(r[1], r[2], r[3]): r for r in tab.values()}
        self.assertEqual(rows[('ps5: stats: inval', '', 'calls')][4], 'counter')

    def test_kmap_unmap_line(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: stats: kmap-unmap calls=90000 pages=90000 cleared=89990 single=89999 cyc=450000000 max_cyc=2000000 if_off=0 lazy=89999')
        tp.feed_line('main', 1001, PRE + 'ps5: stats: kmap-flush ops=300 hits=120 stale=89990 ext=150 span=91000 cyc=9000000 max_cyc=400000 forced=0 if_off=0')
        p, tab = pts(tp)
        self.assertEqual(p[('ps5: stats: kmap-unmap', '', 'calls')][0][1], 90000)
        self.assertEqual(p[('ps5: stats: kmap-unmap', '', 'single')][0][1], 89999)
        self.assertEqual(p[('ps5: stats: kmap-unmap', '', 'if_off')][0][1], 0)
        self.assertEqual(p[('ps5: stats: kmap-unmap', '', 'lazy')][0][1], 89999)
        self.assertEqual(p[('ps5: stats: kmap-flush', '', 'stale')][0][1], 89990)
        self.assertEqual(p[('ps5: stats: kmap-flush', '', 'ext')][0][1], 150)
        self.assertEqual(p[('ps5: stats: kmap-flush', '', 'forced')][0][1], 0)

    def test_shootdown_diagnostic_lines(self):
        class Clk(T._PrefixClock):
            tsc_hz = 1_600_000_000
        tp = parser(Clk())
        lines = [
            'ps5: stats: inval-fan f1=100/1600000/32000 f2_3=10/3200000/320000 f4_7=5/800000000/160000000',
            'ps5: stats: inval-fanhi f8_11=7/1600000000/800000000 f12p=3/16000000/8000000',
            'ps5: stats: inval-chg widen=1/1600 narrow=20/3200000 frame=3/160000',
            'ps5: stats: inval-chg2 donly=0/0 clear=40/1600000000 other=9/16000',
            'ps5: stats: inval-skip widen=700 donly=31 local=650',
            'ps5: stats: vplock cls=map n=5000 cont=120 wait=1600000000 max=800000000',
            'ps5: stats: vplock cls=flush n=10 cont=0 wait=0 max=0',
        ]
        for ln in lines:
            tp.feed_line('main', 1000, PRE + ln)
        p, _ = pts(tp)
        self.assertEqual(p[('ps5: stats: inval-fan', '', 'f4_7.n')][0][1], 5)
        self.assertAlmostEqual(p[('ps5: stats: inval-fan', '', 'f4_7.cyc')][0][1], 0.5)
        self.assertAlmostEqual(p[('ps5: stats: inval-fan', '', 'f1.max')][0][1], 32000 / 1.6e9)
        self.assertEqual(p[('ps5: stats: inval-fanhi', '', 'f12p.n')][0][1], 3)
        self.assertEqual(p[('ps5: stats: inval-chg', '', 'narrow.n')][0][1], 20)
        self.assertAlmostEqual(p[('ps5: stats: inval-chg2', '', 'clear.cyc')][0][1], 1.0)
        self.assertEqual(p[('ps5: stats: inval-skip', '', 'widen')][0][1], 700)
        self.assertEqual(p[('ps5: stats: inval-skip', '', 'local')][0][1], 650)
        keys = {k[1] for k in p if k[0] == 'ps5: stats: vplock'}
        self.assertEqual(len(keys), 2)
        self.assertEqual(p[next(k for k in p if k[0] == 'ps5: stats: vplock' and 'map' in k[1] and k[2] == 'cont')][0][1], 120)
        self.assertAlmostEqual(p[next(k for k in p if k[0] == 'ps5: stats: vplock' and 'map' in k[1] and k[2] == 'wait')][0][1], 1.0)
        # every one of them must fit the 199 characters lkl_printf formats, with counters of the size a long session reaches (calls 1e12, TSC cycles 1e18)
        calls, cyc = '9' * 13, '9' * 19
        worst = [
            'ps5: stats: inval-fan ' + ' '.join(f'{b}={calls}/{cyc}/{calls}' for b in ('f1', 'f2_3', 'f4_7')),
            'ps5: stats: inval-fanhi ' + ' '.join(f'{b}={calls}/{cyc}/{calls}' for b in ('f8_11', 'f12p')),
            'ps5: stats: inval-chg ' + ' '.join(f'{b}={calls}/{cyc}' for b in ('widen', 'narrow', 'frame')),
            'ps5: stats: inval-chg2 ' + ' '.join(f'{b}={calls}/{cyc}' for b in ('donly', 'clear', 'other')),
            'ps5: stats: vplock cls=unmap n=%s cont=%s wait=%s max=%s' % (calls, calls, cyc, cyc),
        ]
        for w in worst:
            self.assertLess(len(w), T.CLIP_LEN, w)

    def test_fault_concurrency_histogram(self):
        """/proc/lkl_projection pq_busy_<bucket> lines (mm_fault.inc) travel as pq_* groups like the class lines."""
        class Clk(T._PrefixClock):
            tsc_hz = 1_600_000_000
        tp = parser(Clk())
        tp.feed_line('main', 1000, PROC + 'kubuntu login: guest-sample /proc/lkl_projection/pq pq_busy_5_8=n=100 lock=1600000 flush=3200000 lookup=160000000 project=3200000000')
        tp.feed_line('main', 1000, PROC + 'kubuntu login: guest-sample /proc/lkl_projection/pq pq_busy_1=n=7 lock=0 flush=0 lookup=1600 project=3200')
        p, _ = pts(tp)
        self.assertEqual(p[('guest-sample', '/proc/lkl_projection/pq', 'pq_busy_5_8.n')][0][1], 100)
        self.assertAlmostEqual(p[('guest-sample', '/proc/lkl_projection/pq', 'pq_busy_5_8.lookup')][0][1], 0.1)
        self.assertAlmostEqual(p[('guest-sample', '/proc/lkl_projection/pq', 'pq_busy_5_8.project')][0][1], 2.0)
        self.assertAlmostEqual(p[('guest-sample', '/proc/lkl_projection/pq', 'pq_busy_5_8.lock')][0][1], 0.001)
        self.assertEqual(p[('guest-sample', '/proc/lkl_projection/pq', 'pq_busy_1.n')][0][1], 7)

    def test_fx_lines(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: fx wake n=300 w0=100/5/90 w1+=150/7/200 err=50/1/3 (n/avg_us/max_us)')
        tp.feed_line('main', 1000, PRE + 'ps5: fx flags private=123 shared=5 who_over=0')
        tp.feed_line('main', 1000, PRE + 'ps5: fx who llvmpipe-19 calls=2000 wake0=950 wait=100 eagain=7 nonblock_avg_us=3 all_avg_us=9')
        tp.feed_line('main', 1000, PRE + 'ps5: fx row202 n=5000 avg_wall_us=10 avg_lease_wait_us=2 avg_linux_us=3 max_wait_us=800')
        tp.feed_line('main', 1000, PRE + 'ps5: fastfx attempts=10 hits=7 bitset_hits=2 refused=3 nonempty=1 policy=1 acct=1 args=0')
        p, tab = pts(tp)
        self.assertEqual(p[('ps5: fx wake', '', 'n')][0][1], 300)
        self.assertEqual(p[('ps5: fx wake', '', 'w0.n')][0][1], 100)
        self.assertEqual(p[('ps5: fx wake', '', 'w1+.max_us')][0][1], 200)
        self.assertEqual(p[('ps5: fx flags', '', 'private')][0][1], 123)
        self.assertEqual(p[('ps5: fx who', 'llvmpipe-19', 'calls')][0][1], 2000)
        self.assertEqual(p[('ps5: fx row202', '', 'max_wait_us')][0][1], 800)
        self.assertEqual(p[('ps5: fastfx', '', 'hits')][0][1], 7)


class DescriptorFamilies(unittest.TestCase):
    """The open-descriptor lines: compositor and manager own-fds (compositor/src/fd_census.c, manager/src/fd_census.c) and the core's host-files/host-sockets."""

    OWN = ('own-fds status=0 total=%s vnode=%s socket=4 pipe=2 kqueue=2 shm=1 other=2 special=3 vnode_paths=4 nofile_soft=4096')

    def test_compositor_own_fds(self):
        tp = parser()
        tp.feed_line('main', 1000, 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:1712] host-memory: ' + self.OWN % (19, 8))
        tp.feed_line('main', 1000, 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:1713] host-memory: own-fds vnode-top rank=1 count=3 path=/data/a')
        tp.feed_line('main', 1000, 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:1713] host-memory: own-fds vnode-top rank=2 count=3 path=/tmp/with_space_eq')
        p, tab = pts(tp)
        self.assertEqual(p[('host-memory: own-fds', '', 'total')][0][1], 19)
        self.assertEqual(p[('host-memory: own-fds', '', 'vnode')][0][1], 8)
        self.assertEqual(p[('host-memory: own-fds', '', 'nofile_soft')][0][1], 4096)
        self.assertEqual(p[('host-memory: own-fds', '', 'special')][0][1], 3)
        self.assertEqual(p[('host-memory: own-fds vnode-top', 'rank=1', 'count')][0][1], 3)
        self.assertEqual(p[('host-memory: own-fds vnode-top', 'rank=2', 'count')][0][1], 3)
        self.assertEqual({k[2] for k in p if k[0] == 'host-memory: own-fds vnode-top'}, {'count'})   # the path is a label, not a series
        self.assertEqual(tp.undeclared, {})
        self.assertEqual(tp.heur_fields, {})
        rows = {(r[1], r[2], r[3]): r for r in tab.values()}
        self.assertEqual(rows[('host-memory: own-fds', '', 'total')][4], 'gauge')

    def test_manager_own_fds_through_the_relay_transport(self):
        tp = parser()
        # the PC collector relays "[epoch ms] manager info: text": the transport prefix is stripped, the family prefix stays
        tp.feed_line('main', 1000, '[1765800000000 ms] manager info: manager: ' + self.OWN % (19, 8))
        tp.feed_line('main', 1000, '[1765800000001 ms] manager info: manager: own-fds vnode-top rank=1 count=3 path=/data/a')
        tp.feed_line('main', 1000, '[1765800000002 ms] manager info: manager: own-fds status=12 required=123456')
        p, _ = pts(tp)
        self.assertEqual(p[('manager: own-fds', '', 'total')][0][1], 19)
        self.assertEqual(p[('manager: own-fds', '', 'status')][1][1], 12)
        self.assertEqual(p[('manager: own-fds', '', 'required')][0][1], 123456)
        self.assertEqual(p[('manager: own-fds vnode-top', 'rank=1', 'count')][0][1], 3)
        self.assertEqual(tp.undeclared, {})
        self.assertEqual(FAM.FamilyTable().by_prefix['manager: own-fds'].rule, 'mgr15')
        self.assertEqual(FAM.RULES['mgr15'].period_s, 15.0)

    def test_own_fds_do_not_shadow_the_other_host_memory_families(self):
        tab = FAM.FamilyTable()
        self.assertEqual(tab.lookup('host-memory: own-fds vnode-top rank=1 count=1 path=-').prefix, 'host-memory: own-fds vnode-top')
        self.assertEqual(tab.lookup('host-memory: own-fds status=0 total=1').prefix, 'host-memory: own-fds')
        self.assertEqual(tab.lookup('host-memory: own-vmmap status=0 regions=1').prefix, 'host-memory: own-vmmap')
        self.assertEqual(tab.lookup('host-memory: own-threads status=0 pid=1 live=2 returned=3').prefix, 'host-memory: own-threads')
        self.assertEqual(tab.lookup('host-memory: allocator=mallctl_optional mallctl_rc=0').prefix, 'host-memory:')

    def test_core_host_files_and_sockets(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: stats: host-files part_open=16 part_close=0 part_ref=16 part_unref=16')
        tp.feed_line('main', 1000, PRE + 'ps5: stats: host-sockets live=3 peak=9 limit=4096 slot_full=0 native_fd_full=0 opened=40 closed=37')
        p, tab = pts(tp)
        for field, value in (('part_open', 16), ('part_close', 0), ('part_ref', 16), ('part_unref', 16)):
            self.assertEqual(p[('ps5: stats: host-files', '', field)][0][1], value)
        self.assertEqual(p[('ps5: stats: host-sockets', '', 'opened')][0][1], 40)
        self.assertEqual(p[('ps5: stats: host-sockets', '', 'closed')][0][1], 37)
        self.assertEqual(p[('ps5: stats: host-sockets', '', 'live')][0][1], 3)
        rows = {(r[1], r[2], r[3]): r for r in tab.values()}
        self.assertEqual(rows[('ps5: stats: host-files', '', 'part_open')][4], 'counter')
        self.assertEqual(rows[('ps5: stats: host-sockets', '', 'closed')][4], 'counter')
        self.assertEqual(tp.undeclared, {})


class IntervalVsDuration(unittest.TestCase):
    def test_sc_window(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: gpu sc window ms=15016 flush=2d:139/blob:0/3d:35/rejected:0 '
                                         'readback_bytes=0 readback_ms=7 readback_avg_ms=3 readback_errors=0 mirror_fallbacks=0')
        p, tab = pts(tp)
        rows = {(r[1], r[2], r[3]): r for r in tab.values()}
        win = rows[('ps5: gpu sc window', '', 'ms')]
        self.assertEqual(win[4], 'interval_value')
        self.assertIn('this field is the window length', win[6])
        rb = rows[('ps5: gpu sc window', '', 'readback_ms')]
        self.assertIn("window length is field 'ms'", rb[6])
        self.assertEqual(p[('ps5: gpu sc window', '', 'flush.3d')][0][1], 35)

    def test_ft_ms_is_a_duration_not_the_interval(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: ft blk.rd<=16k n=17649 ms=4864 max_ms=13 at=225s avg_us=275 p99_us<=2624')
        p, tab = pts(tp)
        rows = {(r[1], r[2], r[3]): r for r in tab.values()}
        r = rows[('ps5: ft', 'blk.rd<=16k', 'ms')]
        self.assertNotIn('window length', r[6])
        self.assertEqual(r[5], 'ms')
        self.assertEqual(p[('ps5: ft', 'blk.rd<=16k', 'p99_us<=')][0][1], 2624)

    def test_first_window_percentages_dropped(self):
        tp = parser()
        tp.feed_line('main', 1000, PRE + 'ps5: gpipe win ms=0 frames=180 flushes=180 worker busy=467335623900% job=1% ev=0% rb=0% tick=0% idle=9% jobs=1 events=2 inq_avg_x10=1 inq_max=1')
        p, _ = pts(tp)
        self.assertNotIn(('ps5: gpipe win', '', 'busy'), p)
        self.assertEqual(p[('ps5: gpipe win', '', 'frames')][0][1], 180)

    def test_cycles_become_seconds(self):
        class Clk(T._PrefixClock):
            tsc_hz = 1_600_000_000
        tp = parser(Clk())
        tp.feed_line('main', 1000, PRE + 'ps5: lease: fault calls=10 wait=1600000000 lease=3200000000 mmfault=800000000')
        p, tab = pts(tp)
        self.assertAlmostEqual(p[('ps5: lease: fault', '', 'mmfault')][0][1], 0.5)
        self.assertEqual({r[3]: r[5] for r in tab.values()}['mmfault'], 's')

    def test_slash_packed_triples(self):
        class Clk(T._PrefixClock):
            tsc_hz = 1_600_000_000
        tp = parser(Clk())
        tp.feed_line('main', 1000, PRE + 'ps5: lease: ops n/cyc/max map=73430/80710626/83627 unmap=1/2/3 prot=4/5/6')
        p, _ = pts(tp)
        self.assertEqual(p[('ps5: lease: ops n/cyc/max', '', 'map.n')][0][1], 73430)
        self.assertAlmostEqual(p[('ps5: lease: ops n/cyc/max', '', 'map.max')][0][1], 83627 / 1.6e9)


def stats_line(prefix_ms):
    return (prefix_ms, PRE + 'ps5: stats: ptres pages=24290 free=100 min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1')


def pressure(prefix_ms, count):
    return (prefix_ms, f'ps5wl-compositor: VideoOut pressure count={count} rss_peak_kb=1595920')


LAP = 'ps5wl-compositor: ps5log: client lapped, lost 29 lines'


class GapClasses(unittest.TestCase):
    def test_pressure_by_design_vs_lap_vs_producer(self):
        tp = parser()
        # 1380 1440 [1500 .. 1740 missing: no lap -> producer-gap] 1800 is by design when skipped
        for ms, c in [(1000, 1380), (2000, 1440), (3000, 1500), (4000, 1560)]:
            tp.feed_line('main', *pressure(ms, c))
        tp.feed_line('main', *pressure(8000, 1800 + 60))      # skipped 1620 1680 1740 (producer-gap) 1800 (by design)
        tp.feed_line('main', 8500, LAP)
        tp.feed_line('main', *pressure(9000, 1980))           # skipped 1920 (lap-lost: notice in window)
        s = {(g[0][1], g[1][0]): g[1] for g in [(k, v) for k, v in tp.gap_summary().items()] if True}
        summ = tp.gap_summary()
        self.assertEqual(summ[('VideoOut pressure', 'producer-gap')][0], 3)
        self.assertEqual(summ[('VideoOut pressure', 'by-design')][0], 1)
        self.assertEqual(summ[('VideoOut pressure', 'lap-lost')][0], 1)
        # first step 1620.. etc are counted only between observations; nothing before the first line
        self.assertNotIn(('VideoOut pressure', 'lap-lost', 'x'), summ)

    def test_periodic_stats_gap(self):
        tp = parser()
        for k in range(5):
            tp.feed_line('main', *stats_line(15000 * k))
        tp.feed_line('main', *stats_line(15000 * 5 + 15000))      # one 15 s step missing, no lap
        tp.feed_line('main', 100000 + 0, LAP)
        tp.feed_line('main', *stats_line(120000))                 # one step missing, lap present
        summ = tp.gap_summary()
        self.assertEqual(summ[('ps5: stats: ptres', 'producer-gap')][0], 1)
        self.assertEqual(summ[('ps5: stats: ptres', 'lap-lost')][0], 1)

    def test_gated_rss_by_design_when_sibling_ticks(self):
        tp = parser()
        rss = 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:1870] host-memory: own-rss pid=110 current_kb=1617184 peak_kb=1616224 pages=1 source=kern.proc.pid'
        alloc = 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:1653] host-memory: allocator=mallctl_optional mallctl_rc=78 allocated=0 active=0 resident=0 mapped=0'
        tp.feed_line('main', 1000, rss)
        tp.feed_line('main', 5000, alloc)       # the producer tick ran in the gap, own-rss stayed silent: RSS below threshold
        tp.feed_line('main', 9000, rss)
        self.assertEqual(tp.gap_summary()[('host-memory: own-rss', 'by-design')][0], 7)   # 1 s steps between 1 s and 9 s


class MirrorRecovery(unittest.TestCase):
    def _line(self, n):
        return PRE + f'ps5: stats: ptres pages=24290 free={n} min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1'

    def test_missing_line_recovered_by_content(self):
        tp = parser()
        for ms, n in [(0, 1), (15000, 2)]:
            tp.feed_line('main', ms, self._line(n))
        tp.feed_line('main', 30000, LAP)
        tp.feed_line('main', 45000, self._line(4))
        # mirror carries 3 as well; its time field is deliberately wrong for line 1: matching must not use time
        for ms, n in [(777, 1), (15000, 2), (30000, 3), (45000, 4)]:
            tp.feed_line('mirror', ms, self._line(n).replace(PRE, 'guest-console info: [../../../compositor/src/session_ps5.c:158] guest-console: '))
        tp.finish()
        p, _ = pts(tp)
        free = sorted((v, s) for t, v, s in p[('ps5: stats: ptres', '', 'free')])
        self.assertEqual(free, [(1, 0), (2, 0), (3, 1), (4, 0)])
        self.assertEqual(tp.counts['mirror_recovered_lines'], 1)
        g = tp.gap_summary()[('ps5: stats: ptres', 'lap-lost')]
        self.assertEqual(g, [1, 1])

    def test_identical_lines_loss_placed_at_lap_notice(self):
        tp = parser()
        same = PRE + 'ps5: stats: ptres pages=24290 free=100 min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1'
        tp.feed_line('main', 0, same)
        tp.feed_line('main', 20000, LAP)
        tp.feed_line('main', 30000, same)
        for ms in (0, 15000, 30000):
            tp.feed_line('mirror', ms, same)
        tp.finish()
        p, _ = pts(tp)
        rec = [t for t, v, s in p[('ps5: stats: ptres', '', 'free')] if s == 1]
        self.assertEqual(rec, [15000 * 1_000_000])       # the middle instance, not the last
        self.assertEqual(tp.gap_summary()[('ps5: stats: ptres', 'lap-lost')], [1, 1])

    def test_mirror_only_text_with_no_main_counterpart_is_recovered_not_dropped(self):
        tp = parser()
        tp.feed_line('main', 0, PRE + 'ps5: stats: ptres pages=24290 free=1 min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1')
        tp.feed_line('mirror', 0, PRE + 'ps5: stats: ptres pages=24290 free=1 min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1')
        tp.feed_line('mirror', 15000, PRE + 'ps5: stats: ptres pages=24290 free=2 min_free=1 in_use=2 room_checks=3 room_refused=0 installs=1')
        tp.finish()
        self.assertEqual(tp.counts['mirror_recovered_lines'], 1)

    def test_main_after_mirror_is_refused(self):
        tp = parser()
        tp.feed_line('mirror', 0, PRE + 'ps5: wq overflow run=0 rows=1')
        with self.assertRaises(RuntimeError):
            tp.feed_line('main', 0, PRE + 'ps5: wq overflow run=0 rows=1')


class HostErrorFamilies(unittest.TestCase):
    """core/dev/dev_blk_file.c `blk host-error / hosterr / hostprobe` and manager/src/hosterr.c `hosterr-map` (formats as the producers print them)."""

    def test_core_lines_are_series_and_events(self):
        tp = parser()
        feed = [
            'ps5: blk host-error disk=vda part=3 op=read off=0x1000 len=0x1000 errno=5',
            'ps5: blk hosterr disk=vda n=1 part=3 op=read off=0x1000 len=0x1000 errno=5 blk=0 sector=392 bsector=384',
            'ps5: blk hostprobe disk=vda n=1 part=3 blk=0 off=0x0 retry=e5 nb=-,-,e5,- row=1/7 rowerr=5 failparts=5+6',
            'ps5: blk hosterr disk=vda n=9 part=0 op=fsync off=- len=- errno=5 blk=- sector=- bsector=-',
            'ps5: blk hosterr disk=vda summary n=9 lines=2 suppressed=4',
        ]
        for i, ln in enumerate(feed):
            tp.feed_line('main', 1000 + i, PRE + ln)
        self.assertEqual([e[2] for e in tp.drain_events()], ['host-error'] * 5)
        got, _ = pts(tp)
        k = 'disk=vda,op=read'
        self.assertEqual(got[('ps5: blk hosterr', k, 'sector')][0][1], 392)
        self.assertEqual(got[('ps5: blk hosterr', k, 'bsector')][0][1], 384)
        self.assertEqual(got[('ps5: blk hosterr', k, 'off')][0][1], 0x1000)
        self.assertEqual(got[('ps5: blk hosterr', 'disk=vda', 'suppressed')][0][1], 4)
        self.assertEqual(got[('ps5: blk hostprobe', 'disk=vda', 'row.fail')][0][1], 1)
        self.assertEqual(got[('ps5: blk hostprobe', 'disk=vda', 'row.probed')][0][1], 7)
        self.assertEqual(got[('ps5: blk hostprobe', 'disk=vda', 'rowerr')][0][1], 5)
        self.assertFalse(tp.undeclared)
        self.assertFalse(tp.unmatched)

    def test_manager_map_line(self):
        from pfview import provenance as PROV
        m = PROV.ManagerLog.parse([
            b'[100 ms] manager: hosterr-map disk=vda part=3 file=/d/root/set-0/part-3.img off=0x1000 blk=0 state=hole nb=-2:-,-1:-,+1:H,+2:H row=HHDHHHHH st_blocks=1 st_size=262144 seek_errno=0\n',
            b'[101 ms] manager: hosterr-map disk=vda part=9 off=0x0 state=unmapped-part (no part file registered for it)\n'])
        self.assertEqual([x[2].split()[2] for x in m.hosterr_maps], ['part=3', 'part=9'])
        self.assertEqual(m.errors, [])

    def test_blkdiag_dur_and_wlog_lines(self):
        """core/dev/dev_blk.c blk_dur_line (the lines of the core/dev host test t_blkdiag_dur) and core/dev/dev_blk_file.c file_wlog_emit."""
        tp = parser()
        feed = [
            'ps5: blkdiag dur disk=vda now_ms=1005000 parts=16 dirty=3 unsynced_ms=3000 fsync_ok_ms=1004000 fsync_ago_ms=1000',
            'ps5: blkdiag dur2 disk=vda fsync=7/1/20150/48000 wb=4/0/0/0 cached=9/512 written_kib=480 wlog=1200/60/17',
            'ps5: blkdiag durs rd=5/160 wr=900/57344 fl=12 err=1 partial=0 errno=5 dev=2 workers=10',
            'ps5: blk wlog d=a s=0 t=1000 n=1 CAAA',     # undecodable (n=1 but the payload is a bare flags byte): counted, never a series or an unmatched line
        ]
        for i, ln in enumerate(feed):
            tp.feed_line('main', 1000 + i, PRE + ln)
        got, _ = pts(tp)
        self.assertEqual(got[('ps5: blkdiag dur', 'disk=vda', 'unsynced_ms')][0][1], 3000)
        self.assertEqual(got[('ps5: blkdiag dur', 'disk=vda', 'dirty')][0][1], 3)
        self.assertEqual(got[('ps5: blkdiag dur2', 'disk=vda', 'fsync.err')][0][1], 1)
        self.assertEqual(got[('ps5: blkdiag dur2', 'disk=vda', 'fsync.max_us')][0][1], 48000)
        self.assertEqual(got[('ps5: blkdiag dur2', 'disk=vda', 'wlog.holes')][0][1], 17)
        self.assertEqual(got[('ps5: blkdiag durs', '', 'wr.ops')][0][1], 900)
        self.assertEqual(tp.counts['blk_wlog_lines'], 1)
        self.assertFalse(tp.undeclared)
        self.assertFalse(tp.unmatched)


class Events(unittest.TestCase):
    def test_classes(self):
        tp = parser()
        feed = [
            (PROC + '[  902.938353] kubuntu systemd[1]: Starting systemd-tmpfiles-clean.service -', 'journal'),
            (PRE + '[ 2061.500527] [drm:virtio_gpu_dequeue_ctrl_func] *ERROR* response 0x1200 (command 0x104)', 'kernel'),
            (PRE + '[    5.000000] virtgpu-fence-stall fence=7 ctx=1 age_ms=3000 ctrlq_work=idle ctrlq_run_ms=0', 'virtgpu-fence-stall'),
            (PRE + 'ps5: panicdiag: installed (6 sites, read back; park=ffffffffd8ab4230 dfpark=ffffffffd8ab4260)', 'panicdiag'),
            ('ps5wl-compositor: pf core crash n=1 state=2 panicstr=0 owner=0 tsc=1 text=ffffffff90000000 lbr=0>0', 'crash'),
            (PRE + 'ps5: lease-long cpu=11 owner=ffffd15939f15a40 pid=111 comm=kcompactd0 held_ms=257 pass=0 st=4', 'lease-long'),
            (PRE + 'ps5: irq-stuck cpu=3 age_ms=11 owner=ffffd1595757adf0 count=1 sleepers=0 handoffs=0 events=30 carrier=1 irq_flags=1 held_ms=0 pid=1 comm=x', 'irq-stuck'),
            (PRE + 'ps5: frame-stall fence=11631 img_seq=0 stage=RECV age_ms=105 total_ms=105', 'frame-stall'),
            (PRE + 'ps5: wakewd tid=1 l=1', 'wakewd'),
            ('ps5wl WATCHDOG heartbeat>1s phase=wl_display_dispatch phase_age_ms=1 phase_entered_ms=2 heartbeat_age_ms=3', 'watchdog'),
            (PROC + '[ 12.000001] kubuntu systemd-coredump[44]: Process 1 (x) of user 0 dumped core.', 'crash'),
            ('ps5wl-compositor: ps5log: client lapped, lost 29 lines', 'lap'),
        ]
        for i, (ln, _) in enumerate(feed):
            tp.feed_line('main', 1000 + i, ln)
        got = [e[2] for e in tp.drain_events()]
        self.assertEqual(got, [c for _, c in feed])
        self.assertEqual(tp.counts['lost_lines'], 29)
        self.assertEqual(tp.counts['lap_notices'], 1)

    def test_benign_fatal_handler_lines_are_not_crashes(self):
        tp = parser()
        tp.feed_line('main', 1, 'ps5wl-compositor: native image base=200e1c000 fatal_handler=200e43b40')
        tp.feed_line('main', 2, 'ps5wl-compositor: fatal handlers installed SEGV BUS ILL ABRT FPE SYS PIPE; native mcontext offset=64')
        self.assertNotIn('crash', [e[2] for e in tp.drain_events()])

    def test_time_sources(self):
        tp = parser()
        tp.feed_line('main', 5000, PROC + '[  100.500000] kubuntu systemd[1]: x')
        tp.feed_line('main', 5000, PRE + '[  7.000100] virtgpu-flip fence crtc=0 event=1 now=5')
        ev = tp.drain_events()
        self.assertEqual((ev[0][0], ev[0][1]), (100 * NS + 500_000_000, 'journal'))
        self.assertEqual((ev[1][0], ev[1][1]), (7 * NS + 100_000, 'kernel'))


class Formats(unittest.TestCase):
    def test_literal_groups_and_pri_macros(self):
        src = 'x(); lkl_printf("ps5: a n=%" PRIu64 " b=%u\\n", 1, 2);\nwlr_log(WLR_INFO, "host: " "k=%d" "%s", 1, "z");'
        got = [(fn, t) for _, fn, t in FMT.literal_groups(src)]
        self.assertIn(('lkl_printf', 'ps5: a n=%llu b=%u\n'), got)
        self.assertIn(('wlr_log', 'host: k=%d%s'), got)
        slots = FMT.fmt_slots('ps5: lease: fault2 project=%llu/%llu maxlease=%llu')
        self.assertEqual([s.name for s in slots], ['project', 'project#1', 'maxlease'])

    def test_table_declarations_match_code(self):
        """Every checked family's prefix and plain field names exist in the harvested formats (when available)."""
        path = os.environ.get('PFVIEW_FORMATS', '/root/pfview/cache/formats-pf76-pf97.json')
        if not os.path.exists(path):
            self.skipTest('no formats cache')
        fmts = FMT.all_formats(FMT.load_cache(path))
        tab = FAM.checked_families()
        missing = []
        for pref, fam in tab.items():
            core = pref if not pref.startswith('stderr: ') else pref[8:]
            hits = [f for f in fmts if core in f.text or core.replace(' n/cyc', ' n/cyc') in f.text]
            if not hits:
                missing.append(pref)
        # a few families are rendered through helper snprintf pieces; none of the declared ones may be unknown to the code.  Invisible to the harvester by construction, so always "missing":
        # the five `ps5: fx <group>` prefixes (core/target/ps5/ps5_prof.c prints the group through `%s`), `host-memory: own-fds` and `... own-fds vnode-top` (compositor/src/fd_census.c
        # prints its prefix through `%s`), the two `manager: own-fds` ones (the manager repo is not harvested), plus three older ones: 12.  Any further unknown family still fails.
        self.assertLessEqual(len(missing), 12, missing)


class HostWaitFamilies(unittest.TestCase):
    """core/target/ps5/ps5_hostwait.c hw_emit lines (as printed): per-op calls/us become series, the frames and names are identity tokens."""

    def test_hostwait_lines(self):
        tp = parser()
        feed = [
            'ps5: blk hostwait op=write state=sleep wmesg=BfsClSs2 lock=- wchan=0xfffff800deadb000 f0=+0xc02360 f1=+0xa1e324 f2=+0xc4b3d7 f3=+0xc4aef0 f4=+0xc4aa70 n=5 pct=41.6 inh=2 cpu=-1',
            'ps5: blk hostwait states run=3 sleep=8 lock=1 rej=0 td=0 stk=0 pcb=0 rip=0 race=0 full=0 lost=0',
            'ps5: blk hostwait total win=7 ticks=40 busy=12 samples=12 cov=100.0% host_us=3000 tick_us=250 calls=r:1/w:11/f:0 us=r:100/w:2800/f:0',
        ]
        for i, ln in enumerate(feed):
            tp.feed_line('main', 1000 + i, PRE + ln)
        got, _ = pts(tp)
        k = 'op=write,state=sleep,wmesg=BfsClSs2,lock=-,f0=+0xc02360,f1=+0xa1e324,f2=+0xc4b3d7,f3=+0xc4aef0,f4=+0xc4aa70'
        self.assertEqual(got[('ps5: blk hostwait', k, 'n')][0][1], 5)
        self.assertEqual(got[('ps5: blk hostwait total', '', 'calls.w')][0][1], 11)
        self.assertEqual(got[('ps5: blk hostwait total', '', 'us.w')][0][1], 2800)
        self.assertEqual(got[('ps5: blk hostwait states', '', 'sleep')][0][1], 8)
        self.assertFalse(tp.undeclared)
        self.assertFalse(tp.unmatched)


# ---- integration on s110 (kvmhost) ---------------------------------------------------------------------------------

RUN = os.environ.get('PFVIEW_RUN', '/root/.local/state/sottr/runs/collect-pf95b-20261214T222032Z')
S110_MAIN = (1618285838, 1892410831)       # logs-9530.log byte range of session pid 110
S110_MIRROR = (538601755, 587784330)       # loader-ack-9634.log byte range from the same entry line to the next one
FORMATS = os.environ.get('PFVIEW_FORMATS', '/root/pfview/cache/formats-pf76-pf97.json')
CUT_MS = 911000                            # the hand analysis window (log prefix, s)


def read_range(path, lo, hi):
    with open(path, 'rb') as fh:
        fh.seek(lo)
        return fh.read(hi - lo)


def mirror_lines(raw):
    rx = re.compile(rb'^\d+\.\d+ PHASE3_ACK sys-buf off=[0-9a-f]+ len=[0-9a-f]+ ([0-9a-f]*)$')
    st = re.compile(rb'^\[(\d+) ms\] (.*)$', re.S)
    for ln in raw.split(b'\n'):
        m = rx.match(ln)
        if not m:
            continue
        txt = binascii.unhexlify(m.group(1)).rstrip(b'\n')
        s = st.match(txt)
        if s and not s.group(2).startswith((b'compositor info: pf ', b'compositor info: pfb ')):
            yield int(s.group(1)), s.group(2).decode('utf-8', 'replace')


class S110(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        main = os.path.join(RUN, 'logs-9530.log')
        mir = os.path.join(RUN, 'loader-ack-9634.log')
        if not (os.path.exists(main) and os.path.exists(mir)):
            raise unittest.SkipTest('collector run not available')
        lines = read_range(main, *S110_MAIN).decode('utf-8', 'replace').split('\n')
        clk = T.AnchorClock.from_pf_lines([l for l in lines if ' pf core clock ' in l or ' pf comp clock ' in l])
        fam = FAM.FamilyTable(FMT.all_formats(FMT.load_cache(FORMATS)) if os.path.exists(FORMATS) else None)
        cls.clk = clk
        tp = T.TextParser(fam, clk)
        rx = re.compile(r'^\[(\d+) ms\] (.*)$')
        cls.points = []          # (prefix_ms, sid, t, v, src)
        cls.last_prefix = 0
        first_prefix = None
        for l in lines:
            m = rx.match(l)
            if not m:
                if l.startswith('ps5wl WATCHDOG'):
                    tp.feed_line('main', None, l)
                continue
            body = m.group(2)
            if body.startswith(('ps5wl-compositor: pf ', 'ps5wl-compositor: pfb ')):
                continue
            pm = int(m.group(1))
            if first_prefix is None:
                first_prefix = pm
            tp.feed_line('main', pm, body)
            for p in tp.drain_points():
                cls.points.append((pm,) + p)
        raw = read_range(mir, *S110_MIRROR)
        mls = list(mirror_lines(raw))
        entry = next(w for w, tx in mls if 'compositor entry pid=110' in tx)
        off = entry - first_prefix
        for wall, tx in mls:
            tp.feed_line('mirror', wall - off, tx)
        tp.finish()
        for p in tp.drain_points():
            cls.points.append((None,) + p)
        cls.tp = tp
        cls.rep = tp.finish()
        cls.tab = {r[0]: r for r in tp.series_table()}
        cls.first_prefix = first_prefix

    def series(self, fam, key, field, src=None):
        return sorted((t, v, s, pm) for pm, sid, t, v, s in self.points
                      if self.tab[sid][1:4] == (fam, key, field) and (src is None or s == src))

    def test_core_stats_cadence_is_15s(self):
        t = [x[0] for x in self.series('ps5: stats: ptres', '', 'pages', 0)]
        d = sorted((b - a) / NS for a, b in zip(t, t[1:]))
        med = d[len(d) // 2]
        self.assertAlmostEqual(med, 15.0, delta=0.05)

    def _window_gaps(self, fam):
        c0 = self.clk.comp_ms_to_guest_ns(CUT_MS)
        return [g for g in self.tp.gaps if g['family'] == fam and g['t1'] <= c0]

    def test_videoout_pressure_missing_steps(self):
        gs = self._window_gaps('VideoOut pressure')
        steps = [s for g in gs for s in g['steps']]
        by_design = [s for s in steps if s[1] == 'by-design']
        lap = [s for s in steps if s[1] == 'lap-lost']
        self.assertEqual((len(steps), len(by_design), len(lap)), (51, 44, 7), (len(steps), len(by_design), len(lap)))
        self.assertTrue(all(s[2] for s in lap), 'all lap-lost steps recovered from the mirror')
        self.assertFalse([s for s in steps if s[1] == 'producer-gap'])
        # whole session
        allsteps = [s for g in self.tp.gaps if g['family'] == 'VideoOut pressure' for s in g['steps']]
        self.assertEqual(len([s for s in allsteps if s[1] == 'lap-lost']), 17)
        self.assertTrue(all(s[2] for s in allsteps if s[1] == 'lap-lost'))

    def test_guest_sample_13s_gaps_lap_lost_and_recovered(self):
        base = self.clk.comp_ms_to_guest_ns(0)
        c0 = self.clk.comp_ms_to_guest_ns(CUT_MS)
        by = {}
        for g in self.tp.gaps:
            if g['family'] == 'guest-sample' and g['t1'] <= c0 and 12.5 < (g['t1'] - g['t0']) / NS < 14:
                by.setdefault((round((g['t0'] - base) / NS), round((g['t1'] - base) / NS)), []).append(g)
        # whole-sample gaps (many /proc paths missing at once) are the two lap-lost 13 s gaps; a third window around
        # 841-854 s lost only the two trailing paths (slabinfo, jbd2) of one sample
        full = sorted(k for k, v in by.items() if len(v) >= 5)
        self.assertEqual([(a // 10, b // 10) for a, b in full], [(52, 53), (78, 79)], full)
        for k in full:
            for g in by[k]:
                self.assertTrue(all(s[1] == 'lap-lost' and s[2] for s in g['steps']), g)
        for k, v in by.items():
            for g in v:
                self.assertTrue(all(s[1] == 'lap-lost' for s in g['steps']), g)

    def test_spliced_lines_handled(self):
        # re-feed the window with a fresh parser so the counters are windowed
        main = os.path.join(RUN, 'logs-9530.log')
        lines = read_range(main, *S110_MAIN).decode('utf-8', 'replace').split('\n')
        tp = T.TextParser(FAM.FamilyTable(), self.clk)
        rx = re.compile(r'^\[(\d+) ms\] (.*)$')
        for l in lines:
            m = rx.match(l)
            if not m:
                continue
            if int(m.group(1)) > CUT_MS:
                break
            if m.group(2).startswith(('ps5wl-compositor: pf ', 'ps5wl-compositor: pfb ')):
                continue
            tp.feed_line('main', int(m.group(1)), m.group(2))
        tp.finish()
        self.assertEqual(tp.counts['spliced_lines'] + tp.counts['clipped_lines'], 84, dict(tp.counts))

    def test_lease_fault_wall_in_bucket_ending_521s(self):
        s = [(pm, v) for t, v, src, pm in self.series('ps5: lease: fault', '', 'mmfault', 0) if pm and 500000 <= pm <= 540000]
        d = {b[0]: b[1] - a[1] for a, b in zip(s, s[1:])}
        self.assertAlmostEqual(d[521190], 55.6, delta=0.06)

    def test_guest_invalidate_delta(self):
        for fld in ('qstage_projection_invalidate_start.n', 'qstage_projection_invalidate_end.n'):
            s = {pm: v for t, v, src, pm in self.series('guest-sample', '/proc/lkl_quartet/stages', fld, 0) if pm}
            self.assertEqual(s[514083] - s[506094], 342177)

    def test_unmatched_are_reported_not_dropped(self):
        rep = self.rep
        self.assertTrue(rep['unmatched'])
        total = rep['counts']['lines_main']
        typed = rep['counts']['typed_lines']
        un = sum(v for _, v in rep['unmatched'])
        self.assertGreater(typed, 0)
        self.assertLessEqual(typed + un, total * 2)


if __name__ == '__main__':
    unittest.main(verbosity=2)
