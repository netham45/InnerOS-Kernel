"""Console deaths and factory resets per release, from the collector's manager and compositor streams.

Data (nothing here scans the big logs; everything comes from the status files, the small manager
log and a head/tail read of each stream segment, so a refresh costs seconds and appends are picked
up incrementally):

  boot      one manager start (`main entered` in logs-<mgr>); carries the launcher/kernel/frontend
            bundle tags and whether the boot wrote default settings (`Writing default settings` /
            `First run:` = a PS5 factory reset happened before it).
  segment   one TCP connection of the compositor stream (status-<main>.jsonl connected ..
            disconnected, data_bytes = byte offsets into logs-<main>).  It is a session, or the
            continuation of one when the collector reconnected mid-session.

Death rule (pfview's own end class is not trusted here): the last stream segment of a boot ended
without a clean marker (last line `EXIT 0`) and the boot is followed by another boot (manager
start); for the final boot of the data a manager disconnect paired with the stream disconnect
stands in for the next boot.  Segments that end in `EXIT 0`, or that a later segment of the same
boot outlives (watchdog kill, collector reconnect), are not deaths.  Runtime hours are the
compositor's own `[N ms]` prefix span inside each segment.

Reset attribution: the reset is booted into by the next boot, but its cause ran in the boot before,
so a reset is counted under the release of the preceding boot (the booted-into release is kept).
"""

import glob
import json
import math
import os
import re
import time
from bisect import bisect_left

from . import sessions

VERSION = 1
DEFAULT_RUNS = os.environ.get('PFVIEW_RUNS') or '/root/.local/state/sottr/runs'
RUN_GLOB = 'collect-*'
HEAD_BYTES = 1 << 18
TAIL_BYTES = 1 << 16
OPEN_WINDOW_S = 180          # a last segment whose status file moved this recently is still open
PAIR_S = 10.0                # manager disconnect within this of the stream disconnect = console went away
BOOT_SLACK_S = 5.0           # a segment starting this far before its boot's connect still belongs to it
REBOOT_SLACK_S = 120.0      # a manager start this far behind the previous start's uptime clock is a console reboot
CONF = 0.95
MGR_LINE = re.compile(rb'^\[(\d+) ms\] ([^:]+): (.*)$')
BUILD_RE = re.compile(r'Bundle: build (\w+) tag=(\S+)')
RESET_RE = re.compile(r'Writing default settings|First run:')
ENTRY_RE = re.compile(rb'(?m)^\[(\d+) ms\] [^:\n]*: compositor entry pid=(\d+)')
PREFIX_RE = re.compile(rb'(?m)^\[(\d+) ms\]')
EXIT_RE = re.compile(r'EXIT (-?\d+)')


# ------------------------------------------------------------------ statistics

def _cdf(k, lam):
    """P(X <= k) for X ~ Poisson(lam)."""
    if lam <= 0:
        return 1.0
    term = math.exp(-lam)
    total = term
    for i in range(1, k + 1):
        term *= lam / i
        total += term
    return min(1.0, total)


def _solve(f, lo, hi, increasing):
    for _ in range(100):
        mid = (lo + hi) / 2
        if (f(mid) < 0) == increasing:
            lo = mid
        else:
            hi = mid
    return (lo + hi) / 2


def poisson_ci(k, conf=CONF):
    """Exact (Garwood) two-sided interval for the Poisson mean given k events."""
    a = (1 - conf) / 2
    lo = 0.0 if k == 0 else _solve(lambda lam: (1 - _cdf(k - 1, lam)) - a, 0.0, float(k) + 1, True)
    hi = _solve(lambda lam: _cdf(k, lam) - a, float(k), k + 10 * math.sqrt(k + 1) + 30, False)
    return lo, hi


def rate(k, hours):
    """Events per 100 h of runtime with the exact Poisson interval."""
    out = {'n': k, 'hours': hours, 'rate': None, 'lo': None, 'hi': None}
    if hours > 0:
        lo, hi = poisson_ci(k)
        out.update(rate=100.0 * k / hours, lo=100.0 * lo / hours, hi=100.0 * hi / hours)
    return out


def tag_label(tag):
    m = re.search(r'pf\w+$', tag or '')
    return m.group(0) if m else (tag or '?')


# ------------------------------------------------------------------ status clock

class ByteClock:
    """Log byte offset -> collector utc from a status file (receiving/connected/disconnected samples)."""

    def __init__(self, events):
        self.b = []
        self.t = []
        for e in events:
            b, u = e.get('data_bytes'), e.get('utc')
            if e.get('state') in ('receiving', 'connected', 'disconnected') and b is not None and u is not None:
                if self.b and b < self.b[-1]:
                    continue
                self.b.append(b)
                self.t.append(u)

    def at(self, off):
        if not self.b:
            return None
        i = bisect_left(self.b, off)
        if i >= len(self.b):
            return self.t[-1]
        if i > 0 and self.b[i - 1] < off and self.t[i] - self.t[i - 1] <= 30:
            frac = (off - self.b[i - 1]) / (self.b[i] - self.b[i - 1])
            return self.t[i - 1] + frac * (self.t[i] - self.t[i - 1])
        return self.t[i]


# ------------------------------------------------------------------ manager boots

def scan_manager(path, state):
    """Parse manager boots; only the last (possibly still growing) boot is re-read on a refresh."""
    size = os.path.getsize(path)
    boots = state.get('boots') or []
    resume = boots[-1]['offset'] if boots else 0
    if size < resume:
        boots, resume = [], 0
    with open(path, 'rb') as f:
        f.seek(resume)
        data = f.read(size - resume)
    data = data[:data.rfind(b'\n') + 1]
    fresh = []
    cur = None
    pos = resume
    for raw in data.splitlines(keepends=True):
        start, pos = pos, pos + len(raw)
        m = MGR_LINE.match(raw.rstrip(b'\r\n'))
        if not m:
            continue
        text = m.group(3).decode('utf-8', 'replace')
        if text == 'main entered':
            cur = {'offset': start, 'end': pos, 'prefix_ms': int(m.group(1)), 'launcher': None,
                   'kernel': None, 'frontend': None, 'reset': False, 'reset_prefix_ms': None}
            fresh.append(cur)
        elif cur is not None:
            b = BUILD_RE.search(text)
            if b and b.group(1) in ('launcher', 'kernel', 'frontend'):
                cur[b.group(1)] = b.group(2)
            elif RESET_RE.search(text) and not cur['reset']:
                cur['reset'] = True
                cur['reset_prefix_ms'] = int(m.group(1))
    if boots and (not fresh or fresh[0]['offset'] != resume):
        state['boots'] = []
        return scan_manager(path, state)
    state['boots'] = boots[:-1] + fresh if boots else fresh
    return state['boots']


# ------------------------------------------------------------------ stream segments

def build_segments(events, main_size):
    """Connections of the compositor stream from its status events: dicts lo/hi/start_utc/end_utc/closed."""
    segs = []
    cur = None
    prev_hi = 0
    for e in events:
        st, u, b = e.get('state'), e.get('utc'), e.get('data_bytes')
        if u is None:
            continue
        if st == 'connected':
            if cur is not None:                         # collector restarted without a disconnect record
                cur.update(hi=cur['last_b'], end_utc=cur['last_u'], closed=True, restart=True)
                segs.append(cur)
                prev_hi = cur['hi']
            cur = {'lo': b or 0, 'start_utc': u, 'last_b': b or 0, 'last_u': u}
        elif st in ('receiving', 'connected-idle') and b is not None:
            if cur is None:
                cur = {'lo': prev_hi, 'start_utc': u, 'last_b': prev_hi, 'last_u': u}
            cur['last_b'] = b
            if st == 'receiving':
                cur['last_u'] = u
        elif st == 'disconnected' and cur is not None:
            cur.update(hi=b if b is not None else cur['last_b'], end_utc=u, closed=True)
            segs.append(cur)
            prev_hi = cur['hi']
            cur = None
    if cur is not None:
        cur.update(hi=max(main_size, cur['last_b']), end_utc=cur['last_u'], closed=False)
        segs.append(cur)
    out = []
    for s in segs:
        s['hi'] = min(s['hi'], main_size)
        if s['hi'] > s['lo']:
            out.append({k: s[k] for k in ('lo', 'hi', 'start_utc', 'end_utc', 'closed') if k in s})
    return out


def analyze_segment(path, seg):
    """Head/tail read of one segment: entry, prefix span and how the stream ended."""
    lo, hi = seg['lo'], seg['hi']
    with open(path, 'rb') as f:
        f.seek(lo)
        head = f.read(min(hi - lo, HEAD_BYTES))
        tlo = max(lo, hi - TAIL_BYTES)
        f.seek(tlo)
        tail = f.read(hi - tlo)
    first = PREFIX_RE.search(head)
    first_prefix = int(first.group(1)) if first else None
    last_prefix = sessions.last_prefix(path, lo, hi)
    if last_prefix is None:
        last_prefix = first_prefix
    entry = ENTRY_RE.search(head)
    midline = not tail.endswith(b'\n')
    text = tail.decode('utf-8', 'replace')
    ev = []
    lines = text.split('\n')
    if midline:
        lines = lines[:-1]
        ev.append('stream cut mid-line')
    lines = [l.rstrip('\r') for l in lines]
    while lines and not lines[-1].strip():
        lines.pop()
    exit_m = EXIT_RE.fullmatch(lines[-1].strip()) if lines else None
    wd = list(re.finditer(r'(?m)^ps5wl WATCHDOG (.*)$', text))
    last_wd = wd[-1] if wd else None
    watchdog = bool(last_wd and len(text) - last_wd.start() < 32768
                    and re.match(r'(interrupted main thread|heartbeat>1s)', last_wd.group(1)))
    sig = None
    for line in lines[-400:]:
        if len(line) > 600 or line.startswith(('pfb ', 'pf ')):
            continue
        if sessions.SIGNAL_RE.search(line) and not sessions.SIGNAL_IGNORE_RE.search(line):
            sig = line[:160]
    if exit_m:
        kind = 'clean' if exit_m.group(1) == '0' else 'exit-%s' % exit_m.group(1)
        ev.append('EXIT %s' % exit_m.group(1))
    elif watchdog:
        kind = 'watchdog-kill'
        ev.append('ps5wl WATCHDOG ' + last_wd.group(1)[:60])
    elif sig:
        kind = 'signal-kill'
        ev.append('log: ' + sig)
    else:
        kind = 'cut'
    runtime_s = 0.0
    if first_prefix is not None and last_prefix is not None and last_prefix >= first_prefix:
        runtime_s = (last_prefix - first_prefix) / 1000.0
    out = dict(seg)
    out.update(entry_pid=int(entry.group(2)) if entry else None,
               entry_prefix_ms=int(entry.group(1)) if entry else None,
               first_prefix_ms=first_prefix, last_prefix_ms=last_prefix, runtime_s=runtime_s,
               end_kind=kind, midline=midline, evidence=ev)
    return out


# ------------------------------------------------------------------ one run

def _state_path(cache_dir, name):
    return os.path.join(cache_dir, 'reliability', name + '.json') if cache_dir else None


def _load_state(path):
    try:
        with open(path) as f:
            st = json.load(f)
        if st.get('v') == VERSION:
            return st
    except (OSError, ValueError, TypeError):
        pass
    return {'v': VERSION, 'segs': {}, 'boots': []}


def _save_state(path, state):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = '%s.%d.tmp' % (path, os.getpid())
    with open(tmp, 'w') as f:
        json.dump(state, f)
    os.replace(tmp, path)


def collect_run(run_dir, cache_dir=None, now=None, stats=None):
    """-> run record {name, first_utc, last_utc, boots, segments, notes}; raises ValueError if not a run."""
    now = time.time() if now is None else now
    found = sessions.discover(run_dir)
    if found['kind'] != 'collect':
        raise ValueError('%s: legacy run, no stream status to segment' % run_dir)
    name = os.path.basename(found['run_dir'].rstrip('/'))
    main = found['main']
    main_size = os.path.getsize(main)
    spath = _state_path(cache_dir, name)
    state = _load_state(spath) if spath else {'v': VERSION, 'segs': {}, 'boots': []}
    status_main = os.path.join(found['run_dir'], 'status-%s.jsonl' % sessions.port_of(main))
    ev_main = sessions.read_status(status_main)
    ev_mgr = []
    if found['manager']:
        ev_mgr = sessions.read_status(os.path.join(found['run_dir'], 'status-%s.jsonl'
                                                   % sessions.port_of(found['manager'])))
    notes = []
    # segments
    segs = []
    for seg in build_segments(ev_main, main_size):
        key = '%d-%d' % (seg['lo'], seg['hi'])
        if seg['closed'] and key in state['segs']:
            done = dict(state['segs'][key])
            done.update(start_utc=seg['start_utc'], end_utc=seg['end_utc'])
        else:
            done = analyze_segment(main, seg)
            if stats is not None:
                stats['segments_read'] = stats.get('segments_read', 0) + 1
            if seg['closed']:
                state['segs'][key] = done
        segs.append(dict(done))
    # open / truncated last segment
    try:
        fresh = now - os.path.getmtime(status_main) < OPEN_WINDOW_S
    except OSError:
        fresh = False
    for s in segs:
        if not s['closed'] and s['end_kind'] not in ('clean',) and not s['end_kind'].startswith('exit-'):
            s['end_kind'] = 'open' if fresh else 'truncated'
    mgr_dis = [e['utc'] for e in ev_mgr if e.get('state') == 'disconnected' and 'utc' in e]
    for s in segs:
        s['paired'] = s['closed'] and any(abs(u - s['end_utc']) <= PAIR_S for u in mgr_dis)
    # boots
    boots = []
    if found['manager']:
        mstate = {'boots': state.get('boots') or []}
        raw = scan_manager(found['manager'], mstate)
        state['boots'] = mstate['boots']
        conns = [(e['data_bytes'], e['utc']) for e in ev_mgr
                 if e.get('state') == 'connected' and e.get('data_bytes') is not None]
        clock = ByteClock(ev_mgr)
        for i, b in enumerate(raw):
            utc = None
            for cb, cu in conns:
                if cb == b['offset']:
                    utc = cu
            if utc is None:
                utc = clock.at(b['end'])
            boots.append(dict(b, n=i, utc=utc))
    if spath:
        try:
            _save_state(spath, state)
        except OSError as e:
            notes.append('state not saved: %s' % e)
    stamps = [x['utc'] for x in ev_main + ev_mgr if 'utc' in x]
    return {'name': name, 'dir': found['run_dir'], 'main_bytes': main_size,
            'first_utc': min(stamps) if stamps else None, 'last_utc': max(stamps) if stamps else None,
            'boots': boots, 'segments': segs, 'notes': notes}


def list_runs(runs_root=None, pattern=RUN_GLOB):
    return sorted(d for d in glob.glob(os.path.join(runs_root or DEFAULT_RUNS, pattern)) if os.path.isdir(d))


def collect_all(runs_root=None, cache_dir=None, pattern=RUN_GLOB, now=None, progress=None, stats=None):
    """-> (run records, [(run dir, error)]) over every collector run under runs_root."""
    runs, errors = [], []
    dirs = list_runs(runs_root, pattern)
    for i, d in enumerate(dirs):
        if progress:
            progress('%s (%d/%d)' % (os.path.basename(d), i + 1, len(dirs)))
        try:
            runs.append(collect_run(d, cache_dir, now, stats))
        except (ValueError, OSError) as e:
            errors.append((d, str(e)))
    return runs, errors


# ------------------------------------------------------------------ model

PALETTE = ('#4e79a7', '#f28e2b', '#59a14f', '#b07aa1', '#76b7b2', '#edc948', '#e15759', '#9c755f',
           '#af7aa1', '#86bcb6', '#d37295', '#8cd17d')


def build_model(runs, now=None, errors=()):
    """Join the runs chronologically and compute deaths, resets, per-release rates and reset gaps."""
    now = time.time() if now is None else now
    boots, segs = [], []
    for r in runs:
        first = r['first_utc']
        rb = [dict(b, run=r['name']) for b in r['boots']]
        for b in rb:
            if b['utc'] is None:
                b['utc'] = first
        boots.extend(b for b in rb if b['utc'] is not None)
        segs.extend(dict(s, run=r['name']) for s in r['segments'] if s.get('start_utc') is not None)
    boots.sort(key=lambda b: (b['utc'], b['run'], b['n']))
    segs.sort(key=lambda s: (s['start_utc'], s['run']))
    by_run = {}
    prev_in_run = {}
    group = -1
    for i, b in enumerate(boots):
        b.update(i=i, tag=b['launcher'] or '?', segments=[], death=None, hours=0.0)
        by_run.setdefault(b['run'], []).append(b)
        # a manager start whose uptime clock continues the previous start's is an app restart, not a reboot
        p = prev_in_run.get(b['run'])
        if p is None or p['prefix_ms'] is None or b['prefix_ms'] is None:
            b['reboot'] = True
        else:
            expected = p['prefix_ms'] / 1000.0 + (b['utc'] - p['utc'])
            b['reboot'] = b['prefix_ms'] / 1000.0 < expected - REBOOT_SLACK_S
        group += b['reboot']
        b['group'] = group
        prev_in_run[b['run']] = b
    groups = {}
    for si, s in enumerate(segs):
        s.update(i=si, boot=None, group=None, death=False, hours=s['runtime_s'] / 3600.0, tag='?')
        cand = [b for b in by_run.get(s['run'], []) if b['utc'] <= s['start_utc'] + BOOT_SLACK_S]
        if cand:
            b = cand[-1]
            s.update(boot=b['i'], group=b['group'], tag=b['tag'])
            b['segments'].append(si)
            b['hours'] += s['hours']
            groups.setdefault(b['group'], []).append(si)
    first_boot = {}
    for b in boots:
        first_boot.setdefault(b['group'], b)
    # death: the last stream of a console boot ended without a clean marker and a new console boot follows
    for g, idx in groups.items():
        last = segs[idx[-1]]
        if last['end_kind'] in ('clean', 'open', 'truncated'):
            continue
        nxt = first_boot.get(g + 1)
        if nxt is not None and nxt['utc'] >= last['end_utc'] - 30:
            why = 'followed by the reboot at %s' % _iso(nxt['utc'])
        elif last['paired']:
            why = 'manager disconnected with it; next boot not seen yet'
        else:
            continue
        last['death'] = True
        last['evidence'] = list(last['evidence']) + [why] + (['manager disconnect paired'] if last['paired'] else [])
        boots[last['boot']]['death'] = last['i']
    # resets: counted under the release whose session ran before the reset
    resets = []
    for b in boots:
        b['attributed_tag'] = b['tag']
        b['prev_seg'] = None
        if not b['reset']:
            continue
        pg = b['group'] - (1 if b['reboot'] else 0)
        cand = [i for i in groups.get(pg, []) if segs[i]['start_utc'] < b['utc']]
        if cand:
            b['prev_seg'] = cand[-1]
            b['attributed_tag'] = segs[cand[-1]]['tag']
        elif b['i'] > 0:
            b['attributed_tag'] = boots[b['i'] - 1]['tag']
        resets.append(b['i'])
    # per release (launcher tag), in order of first boot
    tags = {}

    def entry(tag, kernel, frontend, utc):
        return tags.setdefault(tag, {'tag': tag, 'label': tag_label(tag), 'kernel': kernel, 'frontend': frontend,
                                     'first_utc': utc, 'last_utc': utc, 'boots': 0, 'reboots': 0, 'sessions': 0,
                                     'hours': 0.0, 'deaths': 0, 'deaths_paired': 0, 'resets': 0,
                                     'resets_booted_into': 0})
    for b in boots:
        t = entry(b['tag'], b['kernel'], b['frontend'], b['utc'])
        t['boots'] += 1
        t['reboots'] += b['reboot']
        t['last_utc'] = b['utc']
    for s in segs:
        t = entry(s['tag'], None, None, s['start_utc'])
        t['hours'] += s['hours']
        t['sessions'] += 1
        if s['death']:
            t['deaths'] += 1
            t['deaths_paired'] += s['paired']
    for i in resets:
        tags[boots[i]['attributed_tag']]['resets'] += 1
        tags[boots[i]['tag']]['resets_booted_into'] += 1
    taglist = sorted(tags.values(), key=lambda t: t['first_utc'])
    for n, t in enumerate(taglist):
        t['color'] = PALETTE[n % len(PALETTE)]
        t['death_rate'] = rate(t['deaths'], t['hours'])
        t['reset_rate'] = rate(t['resets'], t['hours'])
    total_h = sum(s['hours'] for s in segs)
    death_list = [{'segment': s['i'], 'boot': s['boot'], 'run': s['run'], 'tag': s['tag'], 'utc': s['end_utc'],
                   'runtime_s': s['runtime_s'], 'end_kind': s['end_kind'], 'paired': s['paired'],
                   'evidence': s['evidence']} for s in segs if s['death']]
    overall = {'hours': total_h, 'boots': len(boots), 'reboots': sum(b['reboot'] for b in boots),
               'sessions': len(segs), 'deaths': len(death_list),
               'deaths_paired': sum(d['paired'] for d in death_list), 'resets': len(resets),
               'death_rate': rate(len(death_list), total_h), 'reset_rate': rate(len(resets), total_h)}
    # time between resets
    reset_list = []
    prev = None
    for i in resets:
        b = boots[i]
        ps = segs[b['prev_seg']] if b['prev_seg'] is not None else None
        rec = {'boot': i, 'run': b['run'], 'utc': b['utc'], 'tag': b['tag'], 'attributed_tag': b['attributed_tag'],
               'tag_changed': b['attributed_tag'] != b['tag'], 'after_death': bool(ps and ps['death']),
               'prev_end_kind': ps['end_kind'] if ps else None, 'prev_runtime_s': ps['runtime_s'] if ps else None,
               'death_to_boot_s': b['utc'] - ps['end_utc'] if ps and ps['death'] else None,
               'since_prev_reset_h': None, 'runtime_since_prev_reset_h': None, 'deaths_since_prev_reset': None}
        if prev is not None:
            rec['since_prev_reset_h'] = (b['utc'] - prev['utc']) / 3600.0
            rec['runtime_since_prev_reset_h'] = sum(s['hours'] for s in segs
                                                    if prev['utc'] < s['start_utc'] <= b['utc'])
            rec['deaths_since_prev_reset'] = sum(1 for d in death_list if prev['utc'] < d['utc'] <= b['utc'])
        reset_list.append(rec)
        prev = b
    last_obs = max([r['last_utc'] for r in runs if r['last_utc']] or [now])
    since = None
    if reset_list:
        lb = boots[reset_list[-1]['boot']]
        since = {'utc': lb['utc'], 'wall_h': (last_obs - lb['utc']) / 3600.0,
                 'runtime_h': sum(s['hours'] for s in segs if s['start_utc'] > lb['utc'] - 1),
                 'deaths': sum(1 for d in death_list if d['utc'] > lb['utc'])}
    gaps = [r['runtime_since_prev_reset_h'] for r in reset_list if r['runtime_since_prev_reset_h'] is not None]
    return {'generated_utc': now, 'first_utc': min([r['first_utc'] for r in runs if r['first_utc']] or [now]),
            'last_utc': last_obs, 'runs': [{k: r[k] for k in ('name', 'first_utc', 'last_utc', 'main_bytes', 'notes')}
                                           | {'boots': len(r['boots']), 'sessions': len(r['segments'])} for r in runs],
            'errors': [{'run': os.path.basename(d), 'error': e} for d, e in errors],
            'boots': boots, 'segments': segs, 'tags': taglist, 'overall': overall, 'deaths': death_list,
            'resets': reset_list, 'since_last_reset': since,
            'reset_gap_runtime_mean_h': sum(gaps) / len(gaps) if gaps else None, 'conf': CONF}


def _iso(utc):
    return time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime(utc)) if utc else '-'


def compute(runs_root=None, cache_dir=None, pattern=RUN_GLOB, now=None, progress=None, stats=None):
    runs, errors = collect_all(runs_root, cache_dir, pattern, now, progress, stats)
    return build_model(runs, now, errors)


# ------------------------------------------------------------------ text report

def fmt_rate(r):
    if r['rate'] is None:
        return '-'
    return '%.1f [%.1f-%.1f]' % (r['rate'], r['lo'], r['hi'])


def _table(rows):
    widths = [max(len(str(r[i])) for r in rows) for i in range(len(rows[0]))]
    return '\n'.join('  '.join(str(c).ljust(w) for c, w in zip(r, widths)).rstrip() for r in rows)


def format_text(model):
    o = model['overall']
    out = ['Reliability: console deaths and factory resets per release',
           'generated %s UTC; observed %s .. %s; %.1f h compositor runtime, %d manager starts (%d console '
           'reboots), %d sessions'
           % (_iso(model['generated_utc']), _iso(model['first_utc']), _iso(model['last_utc']), o['hours'],
              o['boots'], o['reboots'], o['sessions']),
           'rates are events per 100 h of runtime with %d%% exact Poisson intervals' % round(100 * model['conf']),
           '']
    rows = [('release', 'kernel', 'frontend', 'boots', 'sess', 'hours', 'deaths', 'paired', 'deaths/100h [CI]',
             'resets', 'resets/100h [CI]', 'h/reset')]
    for t in model['tags']:
        rows.append((t['label'], tag_label(t['kernel']), tag_label(t['frontend']), t['boots'], t['sessions'],
                     '%.2f' % t['hours'], t['deaths'], t['deaths_paired'], fmt_rate(t['death_rate']), t['resets'],
                     fmt_rate(t['reset_rate']), '%.1f' % (t['hours'] / t['resets']) if t['resets'] else '-'))
    rows.append(('ALL', '', '', o['boots'], o['sessions'], '%.2f' % o['hours'], o['deaths'], o['deaths_paired'],
                 fmt_rate(o['death_rate']), o['resets'], fmt_rate(o['reset_rate']),
                 '%.1f' % (o['hours'] / o['resets']) if o['resets'] else '-'))
    out += ['Per release (launcher tag; resets are counted under the release that ran before the reset):',
            _table(rows), '']
    rows = [('reset boot (UTC)', 'run', 'booted into', 'counted under', 'after', 'prev session end',
             'death->boot', 'wall h since prev', 'runtime h since prev', 'deaths since prev')]
    for r in model['resets']:
        rows.append((_iso(r['utc']), r['run'], tag_label(r['tag']), tag_label(r['attributed_tag']),
                     'death' if r['after_death'] else 'no death', r['prev_end_kind'] or '-',
                     '%.0f s' % r['death_to_boot_s'] if r['death_to_boot_s'] is not None else '-',
                     '%.1f' % r['since_prev_reset_h'] if r['since_prev_reset_h'] is not None else '-',
                     '%.2f' % r['runtime_since_prev_reset_h'] if r['runtime_since_prev_reset_h'] is not None else '-',
                     r['deaths_since_prev_reset'] if r['deaths_since_prev_reset'] is not None else '-'))
    out += ['Factory resets (boots that wrote default settings):', _table(rows) if len(rows) > 1 else '  none', '']
    sl = model['since_last_reset']
    if sl:
        out += ['Since the last reset (%s): %.1f h wall, %.2f h runtime, %d deaths.'
                % (_iso(sl['utc']), sl['wall_h'], sl['runtime_h'], sl['deaths']), '']
    rows = [('death (UTC)', 'run', 'release', 'final session ran', 'ended', 'manager paired', 'evidence')]
    for d in model['deaths']:
        rows.append((_iso(d['utc']), d['run'], tag_label(d['tag']), '%.0f s' % d['runtime_s'], d['end_kind'],
                     'yes' if d['paired'] else 'no', '; '.join(d['evidence'])[:90]))
    out += ['Console deaths (last stream of a console boot ended without a clean marker, then a reboot):',
            _table(rows) if len(rows) > 1 else '  none', '']
    rows = [('run', 'first', 'last', 'boots', 'sessions', 'log bytes')]
    for r in model['runs']:
        rows.append((r['name'], _iso(r['first_utc']), _iso(r['last_utc']), r['boots'], r['sessions'],
                     r['main_bytes']))
    out += ['Runs:', _table(rows)]
    for e in model['errors']:
        out.append('skipped %s: %s' % (e['run'], e['error']))
    return '\n'.join(out) + '\n'


# ------------------------------------------------------------------ cli

def add_cli_args(sp, default_root):
    sp.add_argument('--runs-root', default=DEFAULT_RUNS)
    sp.add_argument('--root', default=default_root, help='pfview root; state is kept in <root>/cache/reliability')
    sp.add_argument('--cache', help='cache directory (default <root>/cache)')
    sp.add_argument('--no-cache', action='store_true', help='do not read or write the incremental state')
    sp.add_argument('--glob', default=RUN_GLOB, help='run directory pattern (default %(default)s)')
    sp.add_argument('--json', action='store_true', help='print the model as JSON')


def cli(args):
    cache = None if args.no_cache else (args.cache or os.path.join(args.root, 'cache'))
    model = compute(args.runs_root, cache, args.glob)
    if args.json:
        print(json.dumps(model, indent=1, sort_keys=True))
    else:
        print(format_text(model), end='')
    return 0
