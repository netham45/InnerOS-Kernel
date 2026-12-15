"""Split a collector run into boot epochs and sessions without loading whole files.

Collect runs: logs-<port>.log (compositor stream, bytes), logs-<port>.log (manager
stream), loader-ack-<port>.log (mirror of the compositor text), status-<port>.jsonl.
Legacy runs: pf.log (pf lines, no prefix) + manager-ws.log (JSON per log line) + result.json.
"""

import binascii
import glob
import json
import mmap
import os
import re
from dataclasses import dataclass, field

from . import provenance

ENTRY_NEEDLE = b'compositor entry pid='
ENTRY_HEX = binascii.hexlify(ENTRY_NEEDLE)
ENTRY_RE = re.compile(rb'^\[(\d+) ms\] [^:\n]*: compositor entry pid=(\d+)')
PREFIX_RE = re.compile(rb'\[(\d+) ms\]')
MIRROR_RE = re.compile(rb'^(\d+\.\d+) PHASE3_ACK sys-buf off=([0-9a-f]+) len=([0-9a-f]+) ([0-9a-f]*)\s*$')
MIRROR_TEXT_RE = re.compile(rb'^\[(\d+) ms\] ([\w-]+) (\w+): (.*)$', re.S)
BOOT_PREFIX_DROP_MS = 1000
BOOT_WALL_OFFSET_MS = 30000
PAIR_WINDOW_S = 5.0
TAIL_BYTES = 1 << 19
SIGNAL_RE = re.compile(
    r'(?:caught|received|fatal|terminated by|killed by)\s+(?:fatal\s+)?signal'
    r'|\bSIG(?:SEGV|BUS|ILL|ABRT|FPE|KILL|TERM|SYS)\b')
SIGNAL_IGNORE_RE = re.compile(
    r'fatal handlers installed|signal=SIGUSR|fatal_handler=|guest-process:|guest-console:')
END_CLASSES = ('clean', 'watchdog-kill', 'signal-kill', 'abrupt-or-limit', 'open',
               'collector-truncated')


@dataclass
class Session:
    index: int
    kind: str                       # 'collect' | 'legacy'
    entry_pid: int
    entry_prefix_ms: int
    entry_line_end: int = 0
    boot_index: int = 0
    main_path: str = ''
    main_lo: int = 0
    main_hi: int = 0
    mirror_path: str = ''
    mirror_lo: int = 0
    mirror_hi: int = 0
    mirror_entry: int = -1          # byte offset of the mirror's entry record
    wall_offset_ms: int = None      # wall - mono for this boot (from the mirror entry)
    end_prefix_ms_lo: int = None
    end_prefix_ms_hi: int = None
    end_class: str = 'abrupt-or-limit'
    end_evidence: list = field(default_factory=list)
    bundle: dict = None
    launch: dict = None
    venus_profile: str = None
    legacy: dict = None
    notes: list = field(default_factory=list)

    @property
    def session_id(self):
        return f'b{self.boot_index}-p{self.entry_pid}-{self.entry_prefix_ms}'


@dataclass
class RunInfo:
    run_dir: str
    run_name: str
    kind: str
    sessions: list
    manager: object = None
    manager_path: str = ''
    status: dict = field(default_factory=dict)
    notes: list = field(default_factory=list)


# ------------------------------------------------------------- discovery

def _read_head(path, n=1 << 16):
    with open(path, 'rb') as f:
        return f.read(n)


def discover(run_dir):
    """-> dict(kind, main, manager, mirror, ports) for a run directory."""
    run_dir = os.path.abspath(run_dir)
    logs = sorted(glob.glob(os.path.join(run_dir, 'logs-*.log')))
    mirrors = sorted(glob.glob(os.path.join(run_dir, 'loader-ack-*.log')))
    found = {'kind': None, 'run_dir': run_dir, 'main': None, 'manager': None,
             'mirror': mirrors[0] if mirrors else None}
    for path in logs:
        if os.path.getsize(path) == 0:
            continue
        head = _read_head(path)
        if b'inneros-manager-startup' in head or b'inneros-manager' in head and b'compositor entry' not in head:
            found['manager'] = found['manager'] or path
        else:
            found['main'] = found['main'] or path
    if found['main']:
        found['kind'] = 'collect'
        return found
    pf = os.path.join(run_dir, 'pf.log')
    if os.path.isfile(pf) and os.path.getsize(pf) > 0:
        found.update(kind='legacy', main=pf,
                     manager=os.path.join(run_dir, 'manager-ws.log'))
        return found
    raise ValueError(f'{run_dir}: not a collector run (no non-empty logs-*.log or pf.log)')


def port_of(path):
    m = re.search(r'-(\d+)\.(?:log|jsonl)$', path or '')
    return m.group(1) if m else None


def read_status(path):
    out = []
    if path and os.path.isfile(path):
        with open(path, 'rb') as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    pass
    return out


# ---------------------------------------------------------- main stream

def _open_map(path):
    f = open(path, 'rb')
    size = os.fstat(f.fileno()).st_size
    if size == 0:
        f.close()
        return None, None, 0
    return f, mmap.mmap(f.fileno(), size, access=mmap.ACCESS_READ), size


def iter_hits(path, needle, lo=0, hi=None, chunk=1 << 24):
    """Absolute offsets of `needle` in [lo, hi) read in chunks (no mmap: resident memory stays flat)."""
    keep = len(needle) - 1
    with open(path, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        hi = size if hi is None else min(hi, size)
        pos = lo
        tail = b''
        while pos < hi:
            f.seek(pos)
            data = f.read(min(chunk, hi - pos))
            if not data:
                break
            base = pos - len(tail)
            pos += len(data)
            buf = tail + data
            i = 0
            while True:
                j = buf.find(needle, i)
                if j < 0:
                    break
                yield base + j
                i = j + 1
            tail = buf[-keep:] if keep else b''


def line_at(f, hit, lo, before=1 << 12, after=1 << 16):
    """(start, end, line) of the line holding offset `hit`; end is past the newline."""
    s = max(lo, hit - before)
    f.seek(s)
    data = f.read(hit - s + after)
    a = data.rfind(b'\n', 0, hit - s) + 1
    b = data.find(b'\n', hit - s)
    if b < 0:
        return s + a, s + len(data), data[a:]
    return s + a, s + b + 1, data[a:b]


def scan_main_entries(path):
    """-> (entries, size); entries = [{offset, end, prefix, pid}] in file order."""
    entries = []
    with open(path, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        for hit in iter_hits(path, ENTRY_NEEDLE):
            start, end, line = line_at(f, hit, 0)
            m = ENTRY_RE.match(line)
            if m and not (entries and entries[-1]['offset'] == start):
                entries.append({'offset': start, 'end': end, 'prefix': int(m.group(1)),
                                'pid': int(m.group(2))})
    return entries, size


def last_prefix(path, lo, hi):
    """Prefix of the last `[N ms]` line starting in [lo, hi), or None."""
    f, mm, size = _open_map(path)
    if mm is None:
        return None
    try:
        hi = min(hi, size)
        pos = hi
        for _ in range(4000):
            at = mm.rfind(b'\n[', lo, pos)
            if at < 0:
                if lo == 0 and mm[0:1] == b'[':
                    m = PREFIX_RE.match(mm[0:40])
                    return int(m.group(1)) if m else None
                return None
            m = PREFIX_RE.match(mm[at + 1:at + 41])
            if m:
                return int(m.group(1))
            pos = at
        return None
    finally:
        mm.close()
        f.close()


def read_tail(path, lo, hi, n=TAIL_BYTES):
    start = max(lo, hi - n)
    with open(path, 'rb') as f:
        f.seek(start)
        data = f.read(hi - start)
    return data.decode('utf-8', 'replace')


# --------------------------------------------------------------- mirror

def decode_mirror_line(line):
    """-> (pc_utc, seq, text_bytes) for a sys-buf record, else None."""
    m = MIRROR_RE.match(line)
    if not m:
        return None
    try:
        return float(m.group(1)), int(m.group(2), 16), binascii.unhexlify(m.group(4))
    except (ValueError, binascii.Error):
        return None


def scan_mirror_entries(path):
    """-> (entries, size); entries = [{offset, end, seq, wall_ms, pid, pc_utc}]."""
    entries = []
    with open(path, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        for hit in iter_hits(path, ENTRY_HEX):
            start, end, line = line_at(f, hit, 0)
            dec = decode_mirror_line(line)
            if not dec:
                continue
            pc, seq, text = dec
            t = MIRROR_TEXT_RE.match(text)
            if not t:
                continue
            e = re.match(rb'compositor entry pid=(\d+)', t.group(4))
            if not e:
                continue
            if entries and entries[-1]['offset'] == start:
                continue
            entries.append({'offset': start, 'end': end, 'seq': seq, 'wall_ms': int(t.group(1)),
                            'pid': int(e.group(1)), 'pc_utc': pc})
    return entries, size


def mirror_session_start(path, entry):
    """Start of the loader/manager preamble that precedes a compositor entry record.

    The mirror holds the loader PHASE3_ACK sequence (beginning `kernel-bases`) and the
    manager's `venus-profile:` line right before each entry; they belong to the new session.
    """
    f, mm, size = _open_map(path)
    try:
        lo = max(0, entry['offset'] - (1 << 22))
        at = mm.rfind(b' PHASE3_ACK kernel-bases ', lo, entry['offset'])
        if at < 0:
            return entry['offset']
        start = mm.rfind(b'\n', 0, at) + 1
        for _ in range(3):
            if start == 0:
                break
            prev = mm.rfind(b'\n', 0, start - 1) + 1
            line = mm[prev:start]
            if b' CONNECTED' in line or b'sys-buf off=0000000000000000' in line:
                start = prev
            else:
                break
        return start
    finally:
        mm.close()
        f.close()


def mirror_venus_profile(path, lo, hi):
    """Text of the first mirror `venus-profile:` line in [lo, hi), or None."""
    needle = binascii.hexlify(b'venus-profile:')
    with open(path, 'rb') as f:
        for hit in iter_hits(path, needle, lo, hi):
            start, end, line = line_at(f, hit, lo)
            dec = decode_mirror_line(line)
            if dec:
                t = MIRROR_TEXT_RE.match(dec[2])
                return (t.group(4) if t else dec[2]).decode('utf-8', 'replace').strip()
    return None


# ------------------------------------------------------------ end class

def _disconnects(events, lo, hi):
    return [e for e in events if e.get('state') == 'disconnected'
            and lo <= e.get('data_bytes', -1) <= hi]


def classify_end(sess, main_status, mgr_status, mgr_log, is_last, next_lo, tail_text):
    ev = []
    exit_m = re.findall(r'(?m)^EXIT (-?\d+)\s*$', tail_text)
    wd = [m for m in re.finditer(r'(?m)^ps5wl WATCHDOG (.*)$', tail_text)]
    last_wd = wd[-1] if wd else None
    sig = None
    for line in tail_text.splitlines()[-400:]:
        if len(line) > 600 or line.startswith(('pfb ', 'pf ')):
            continue
        if SIGNAL_RE.search(line) and not SIGNAL_IGNORE_RE.search(line):
            sig = line[:200]
    mgr_sig = None
    if mgr_log is not None and sess.launch:
        lo_order = sess.launch['order']
        nxt = [l['order'] for l in mgr_log.launches if l['order'] > lo_order]
        hi_order = min(nxt) if nxt else 1 << 60
        for prefix, order, text, _ in mgr_log.errors:
            if lo_order < order < hi_order and re.search(r'signal|killed|terminated|crash', text, re.I):
                mgr_sig = text[:200]
    dis = _disconnects(main_status, sess.main_hi, next_lo if next_lo is not None else sess.main_hi)
    dis = [d for d in dis if d['data_bytes'] >= sess.main_hi]
    main_dis = max(dis, key=lambda e: e['utc']) if dis else None
    paired = None
    if main_dis:
        for d in mgr_status:
            if d.get('state') == 'disconnected' and abs(d['utc'] - main_dis['utc']) <= PAIR_WINDOW_S:
                paired = d
        ev.append('main-disconnect utc=%.1f' % main_dis['utc'])
    if paired:
        ev.append('manager-disconnect utc=%.1f (paired)' % paired['utc'])
    elif main_dis:
        ev.append('main-disconnect-alone')
    if exit_m:
        ev.append('EXIT %s' % exit_m[-1])
    if mgr_sig:
        ev.append('manager: ' + mgr_sig)
    if sig:
        ev.append('log: ' + sig)
    tail_gap = len(tail_text) - (last_wd.start() if last_wd else 0)
    watchdog = bool(last_wd and tail_gap < 32768
                    and re.match(r'(interrupted main thread|heartbeat>1s)', last_wd.group(1)))
    if watchdog:
        ev.append('ps5wl WATCHDOG ' + last_wd.group(1)[:80])
    live = bool(main_status) and main_status[-1].get('state') in ('connected', 'receiving', 'connected-idle')
    if is_last and not main_dis and live:
        cls = 'open'
    elif exit_m and exit_m[-1] == '0':
        cls = 'clean'
    elif watchdog:
        cls = 'watchdog-kill'
    elif mgr_sig or sig:
        cls = 'signal-kill'
    elif is_last and not main_dis:
        cls = 'collector-truncated'
    else:
        cls = 'abrupt-or-limit'
    return cls, ev


# --------------------------------------------------------------- analysis

def analyze_run(run_dir, cache_dir=None):
    found = discover(run_dir)
    if found['kind'] == 'legacy':
        return _analyze_legacy(found, cache_dir)
    run_dir = found['run_dir']
    run_name = os.path.basename(run_dir.rstrip('/'))
    main_path = found['main']
    entries, size = scan_main_entries(main_path)
    info = RunInfo(run_dir, run_name, 'collect', [])
    main_status = read_status(os.path.join(run_dir, f'status-{port_of(main_path)}.jsonl'))
    mgr_status = read_status(os.path.join(run_dir, f'status-{port_of(found["manager"])}.jsonl')) \
        if found['manager'] else []
    info.status = {'main': main_status, 'manager': mgr_status}
    mlog = None
    if found['manager']:
        with open(found['manager'], 'rb') as f:
            mlog = provenance.ManagerLog.parse(f)
        info.manager = mlog
        info.manager_path = found['manager']
    mirror_entries = []
    mirror_size = 0
    if found['mirror']:
        mirror_entries, mirror_size = scan_mirror_entries(found['mirror'])
    # ordered alignment of sessions with mirror entries by pid
    mi = 0
    sessions = []
    for i, e in enumerate(entries):
        s = Session(i, 'collect', e['pid'], e['prefix'], entry_line_end=e['end'],
                    main_path=main_path, main_lo=e['offset'],
                    main_hi=entries[i + 1]['offset'] if i + 1 < len(entries) else size)
        if i == 0 and e['offset'] > 0:
            s.notes.append('range starts at entry; %d earlier bytes belong to no session' % e['offset'])
        sessions.append(s)
        for j in range(mi, len(mirror_entries)):
            if mirror_entries[j]['pid'] == e['pid']:
                s.mirror_entry = j
                mi = j + 1
                break
    if found['mirror']:
        for s in sessions:
            if s.mirror_entry >= 0:
                me = mirror_entries[s.mirror_entry]
                s.mirror_path = found['mirror']
                s.mirror_lo = mirror_session_start(found['mirror'], me)
                s.wall_offset_ms = me['wall_ms'] - s.entry_prefix_ms
        placed = [s for s in sessions if s.mirror_entry >= 0]
        for a, b in zip(placed, placed[1:]):
            a.mirror_hi = b.mirror_lo
        if placed:
            placed[-1].mirror_hi = mirror_size
    # end prefix and boot epochs
    prev = None
    boot = -1
    for s in sessions:
        s.end_prefix_ms_lo = last_prefix(main_path, s.entry_line_end, s.main_hi)
        if s.end_prefix_ms_lo is None:
            s.end_prefix_ms_lo = s.entry_prefix_ms
        s.end_prefix_ms_hi = s.end_prefix_ms_lo
        new_boot = prev is None
        if prev is not None:
            if s.entry_prefix_ms < prev.end_prefix_ms_lo - BOOT_PREFIX_DROP_MS:
                new_boot = True
                s.notes.append('boot: prefix decreased %d -> %d' % (prev.end_prefix_ms_lo, s.entry_prefix_ms))
            elif (s.wall_offset_ms is not None and prev.wall_offset_ms is not None
                  and abs(s.wall_offset_ms - prev.wall_offset_ms) > BOOT_WALL_OFFSET_MS):
                new_boot = True
                s.notes.append('boot: mirror wall-minus-mono offset changed %d ms'
                               % (s.wall_offset_ms - prev.wall_offset_ms))
        if new_boot:
            boot += 1
        s.boot_index = boot
        prev = s
    # the mirror may show later lines of the session than the main stream captured
    for s in sessions:
        if s.mirror_path and s.wall_offset_ms is not None and s.mirror_hi > s.mirror_lo:
            tail = _last_mirror_wall(s.mirror_path, s.mirror_lo, s.mirror_hi)
            if tail is not None:
                hi = tail - s.wall_offset_ms
                if hi > s.end_prefix_ms_hi:
                    s.end_prefix_ms_hi = hi
    # bundle binding, venus profile and end classes
    for s in sessions:
        if mlog is not None:
            bound = provenance.bind_launch(mlog, s.entry_pid, s.entry_prefix_ms)
            if bound:
                s.launch = bound['launch']
                s.bundle = bound['bundle']
        if s.mirror_path:
            s.venus_profile = mirror_venus_profile(s.mirror_path, s.mirror_lo, s.mirror_hi)
    for i, s in enumerate(sessions):
        nxt = sessions[i + 1] if i + 1 < len(sessions) else None
        tail = read_tail(main_path, s.main_lo, s.main_hi)
        s.end_class, s.end_evidence = classify_end(
            s, main_status, mgr_status, mlog, nxt is None, nxt.main_lo if nxt else None, tail)
    # coarse prefix-regression check inside sessions (entry line lost)
    for s in sessions:
        note = _coarse_regression(main_path, s.main_lo, s.main_hi)
        if note:
            s.notes.append(note)
    info.sessions = sessions
    return info


def _last_mirror_wall(path, lo, hi):
    f, mm, size = _open_map(path)
    try:
        pos = min(hi, size)
        for _ in range(64):
            at = mm.rfind(b'\n', lo, pos - 1)
            line = mm[at + 1:pos] if at >= 0 else mm[lo:pos]
            dec = decode_mirror_line(line)
            if dec:
                m = MIRROR_TEXT_RE.match(dec[2])
                if m:
                    return int(m.group(1))
            if at < 0:
                break
            pos = at + 1
        return None
    finally:
        mm.close()
        f.close()


def _coarse_regression(path, lo, hi, stride=1 << 24):
    prev = None
    with open(path, 'rb') as f:
        pos = lo
        while pos < hi:
            f.seek(pos)
            chunk = f.read(65536)
            at = chunk.find(b'\n[')
            m = PREFIX_RE.match(chunk[at + 1:at + 41]) if at >= 0 else None
            if m:
                value = int(m.group(1))
                if prev is not None and value < prev[1] - 30000:
                    return ('prefix regressed %d -> %d between byte %d and %d without an entry line'
                            % (prev[1], value, prev[0], pos))
                prev = (pos, value)
            pos += stride
    return None


# ----------------------------------------------------------------- legacy

def _analyze_legacy(found, cache_dir):
    run_dir = found['run_dir']
    run_name = os.path.basename(run_dir.rstrip('/'))
    pf_path = found['main']
    mgr_path = found['manager'] if os.path.isfile(found['manager']) else None
    info = RunInfo(run_dir, run_name, 'legacy', [], manager_path=mgr_path or '')
    wall0 = None
    pid = 0
    wall_last = None
    tail = ''
    offsets = []
    if mgr_path and os.path.getsize(mgr_path):
        size = os.path.getsize(mgr_path)
        with open(mgr_path, 'rb') as f:
            for hit in iter_hits(mgr_path, ENTRY_NEEDLE):
                start, end, line = line_at(f, hit, 0)
                try:
                    d = json.loads(line)
                    wall0 = d['ms']
                    pid = int(re.search(r'pid=(\d+)', d['text']).group(1))
                except (ValueError, KeyError, AttributeError):
                    continue
                break
            f.seek(max(0, size - TAIL_BYTES))
            tail = f.read().decode('utf-8', 'replace')
            for hit in iter_hits(mgr_path, b'pf comp clock w='):
                start, end, line = line_at(f, hit, 0)
                try:
                    d = json.loads(line)
                    mono = re.search(r'mono_ns=(\d+)', d['text'])
                except (ValueError, KeyError):
                    continue
                if mono:
                    offsets.append(d['ms'] - int(mono.group(1)) // 1_000_000)
                if len(offsets) >= 400:
                    break
        for l in reversed([l for l in tail.splitlines() if l.startswith('{')]):
            try:
                wall_last = json.loads(l)['ms']
                break
            except ValueError:
                continue
    result = {}
    rp = os.path.join(run_dir, 'result.json')
    if os.path.isfile(rp):
        with open(rp) as f:
            result = json.load(f)
    terminal = None
    tp = os.path.join(run_dir, 'native-terminal.json')
    if os.path.isfile(tp):
        with open(tp) as f:
            terminal = json.load(f)
    # wall ms - compositor mono ms; legacy streams carry no prefix, so the median over the
    # embedded `pf comp clock` records stands in, else the prefix is relative to the entry
    if offsets:
        offsets.sort()
        wall_offset = offsets[len(offsets) // 2]
    else:
        wall_offset = wall0 or 0
    entry_prefix = 0 if wall0 is None else wall0 - wall_offset
    s = Session(0, 'legacy', pid, entry_prefix, main_path=pf_path, main_lo=0,
                main_hi=os.path.getsize(pf_path), mirror_path=mgr_path or '', mirror_lo=0,
                mirror_hi=os.path.getsize(mgr_path) if mgr_path else 0)
    s.wall_offset_ms = wall_offset
    s.legacy = {'entry_wall_ms': wall0, 'wall_offset_ms': wall_offset, 'clock_samples': len(offsets),
                'result': result, 'terminal': terminal}
    s.end_prefix_ms_lo = 0 if wall_last is None or wall0 is None else wall_last - wall_offset
    s.end_prefix_ms_hi = s.end_prefix_ms_lo
    s.bundle = provenance.bind_legacy(run_dir, cache_dir)
    ev = []
    cls = 'abrupt-or-limit'
    sig = re.findall(r'terminated by signal (\d+)', tail)
    exited = re.findall(r'(?:exited|exit) (?:with )?(?:status|code)[= ]+(\d+)', tail)
    if terminal:
        ev.append('native-terminal.json: ' + json.dumps(terminal, sort_keys=True)[:160])
    if sig:
        cls = 'signal-kill'
        ev.append('manager: compositor terminated by signal %s' % sig[-1])
    elif terminal and terminal.get('exit_code') == 0 or exited and exited[-1] == '0':
        cls = 'clean'
        ev.append('exit 0')
    elif terminal and (terminal.get('signal') or terminal.get('terminated_by_signal')):
        cls = 'signal-kill'
    if result:
        ev.append('result.json outcome=%s' % result.get('outcome'))
    s.end_class = cls
    s.end_evidence = ev
    info.sessions = [s]
    return info


def format_table(info):
    rows = [('id', 'prefix_ms', 'end_ms(lo..hi)', 'pid', 'launcher', 'kernel', 'frontend', 'verified',
             'end_class', 'main_bytes')]
    for s in info.sessions:
        b = s.bundle or {}
        rows.append((s.session_id, str(s.entry_prefix_ms),
                     '%s..%s' % (s.end_prefix_ms_lo, s.end_prefix_ms_hi), str(s.entry_pid),
                     str(b.get('launcher') or '-'), str(b.get('kernel') or '-'),
                     str(b.get('frontend') or '-'),
                     'true' if b.get('verified') else 'false', s.end_class,
                     '%d' % (s.main_hi - s.main_lo)))
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    return '\n'.join('  '.join(c.ljust(w) for c, w in zip(r, widths)).rstrip() for r in rows)
