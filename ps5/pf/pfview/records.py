"""Streaming pf record assembly: headers + chunks -> decoded, clock-normalised,
identity-annotated windows.

Entry point: WindowAssembler(kinds, clock).

    asm = WindowAssembler(kinds, clock)            # kinds = pf_analyze.read_kinds(...)
    asm.feed_line(source, prefix_ms, line)         # 'main' | 'mirror'; any log line
    for win_key, layer_rows, window_rows, identity_rows in asm.completed(): ...
    asm.flush(session_end_prefix_ms)               # then drain completed() once more

Feeding contract
    * One assembler (and one ClockModel) per session; `asm.boot` is the boot
      index used in win_key = (boot, wid).
    * Lines of both copies must be fed merged in prefix_ms order (mirror lines
      mapped into the main log's prefix space). Timeouts, lap proximity and the
      resolve grace are all measured on max(prefix_ms) seen so far.
    * Non-pf lines are ignored cheaply, except `ps5log: client lapped, lost N lines`
      which is recorded as a lap notice (note_lap() does the same explicitly).
    * pfb chunks are taken from the main copy only (the mirror carries none).

Output per window (in ascending window id; one window at a time, memory is
bounded by the few windows being held for clocks / neighbours):
    layer_rows   dict of `array` columns (store contract): win I, layer B
                 (0 core, 1 gpud, 2 comp), kind H, t q (guest mono ns), dur q,
                 tid I, a Q, b Q, c Q, tgid I, comm I (index into asm.strings),
                 ident B; rows of all layers merged, sorted by (t, dur, layer,
                 arrival).
    window_rows  list of tuples, one per layer present:
                 (win, layer_name, t0_guest_ns, t1_guest_ns, declared, received,
                  dropped, orphans, sampled, thinned, stretched, sampler_overruns,
                  state); declared = -1 when no header copy was ever seen.
    identity_rows list of tuples (btid, gtid, tgid, comm, win_from, win_to, source)
                 for intervals that closed at this window. The final item after
                 flush() has win_key None, empty layer_rows/window_rows and the
                 remaining open intervals.
"""
import re
import sys
from array import array
from collections import Counter, defaultdict, deque
from pathlib import Path

try:
    import pf_analyze as pa
except ImportError:  # run from the repo checkout without ps5/pf on sys.path
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    import pf_analyze as pa

from . import native
from .native import (IDENT_AMBIGUOUS, IDENT_EXACT, IDENT_INFERRED, MODE_BSD_TID, MODE_EITHER,
                     MODE_GUEST_TGID, MODE_GUEST_TID, MODE_NONE, zeros)

LAYERS = pa.LAYERS  # ('core', 'gpud', 'comp'); layer.u8 = index
LAYER_ID = {name: i for i, name in enumerate(LAYERS)}
NS_S = pa.NS_S
U32 = pa.U32
U64 = pa.U64

TIMEOUT_MS = 10_000        # a window's pieces may arrive until start + 10 s
RESOLVE_GRACE_MS = 50      # let trailing text (thr lines) of a counted window land
LAP_SPAN_MS = 3_600        # lap notice within [start, start + 3.6 s] => partial-lap
MAX_OPEN = 32              # hard cap on windows held at once
CLOCK_WAIT_MS = 60_000     # extrapolate instead of waiting longer for a later anchor
ABSENT_STREAK = 3          # windows without a layer before it stops being awaited

SRC_LINE, SRC_THR_RECORD, SRC_CARRIED = 0, 1, 2
SRC_NAMES = ('line', 'thr_record', 'carried')

STATE_COMPLETE, STATE_LAP, STATE_LIVE, STATE_UNEXPLAINED = (
    'complete', 'partial-lap', 'partial-live', 'partial-unexplained')

_ENV = re.compile(rb'(?:^|\s)(pfb?) (core|gpud|comp)(?:[ \t]+|$)')
_PFB_HEAD = re.compile(rb'w=(\d+) n=(\d+) (?:(abs) )?')
_LAP = re.compile(rb'client lapped, lost (\d+) lines')
_NOT_THREAD_DOC = re.compile(r'\btid=(?:count|acquisitions|source|BSD pid)')

# --------------------------------------------------------------- kind modes --

# Core kinds whose `tid` is not a thread. Decided from the kind docs and from
# the data (tid vs the window's thread tables, pf95b s110/s6837):
#   NET_*            socket handle keyed; the tid is a pool/shard, not in any table
#   IRQ_DEFER        CPU / IRQ-source keyed
#   MEM_COUNTERS     counters sample
#   THR_CPU_COVERAGE tid is always 0
#   INFRA_UNKNOWN    unspecified
#   INFRA_GAUGE      state gauges at window open/close, tid is always 0
CORE_NOT_THREAD = frozenset(('IRQ_DEFER', 'MEM_COUNTERS', 'THR_CPU_COVERAGE', 'INFRA_UNKNOWN', 'INFRA_GAUGE'))
# Core kinds whose tid is a native BSD TID (resolved through thr lines, THR
# records and the THR_CPU role table): THR_CPU, SEM_GRANT ("tid=recipient BSD
# TID"), IRQ_PUMP and every GPU_* kind (core GPU worker/bell/readback threads,
# 100% of tids are role threads in the data).
CORE_BSD = frozenset(('THR_CPU', 'SEM_GRANT', 'IRQ_PUMP'))
# tid is the guest TGID (VMA, VMA_PATH); WAKE_STUCK says "guest-or-BSD TID".
CORE_TGID = frozenset(('VMA', 'VMA_PATH'))
CORE_EITHER = frozenset(('WAKE_STUCK',))
# Every other core kind: guest TID.
# gpud/comp kinds: tid is a native BSD TID unless the doc says tid=count /
# acquisitions / source / BSD pid, or the kind is a *_SUMMARY.


def kind_mode_names(layer, name, doc=''):
    """Identity mode of one kind (a native.MODE_* constant)."""
    if layer == 'core':
        if name.startswith('NET_') or name in CORE_NOT_THREAD:
            return MODE_NONE
        if name in CORE_TGID:
            return MODE_GUEST_TGID
        if name in CORE_EITHER:
            return MODE_EITHER
        if name in CORE_BSD or name.startswith('GPU_'):
            return MODE_BSD_TID
        return MODE_GUEST_TID
    if name.endswith('_SUMMARY') or _NOT_THREAD_DOC.search(doc):
        return MODE_NONE
    return MODE_BSD_TID


def kind_modes(kinds):
    """{layer: array('B') indexed by kind number}."""
    names, numbers = kinds
    tabs = {}
    for layer in LAYERS:
        default = MODE_GUEST_TID if layer == 'core' else MODE_BSD_TID
        tab = array('B', [default]) * 65536
        for number, name in numbers[layer].items():
            if number < 65536:
                tab[number] = kind_mode_names(layer, name, names[layer].get(name, ''))
        tabs[layer] = tab
    return tabs


def kinds_json(kinds):
    """kinds.json content: {layer: {kind_number: {name, doc}}}."""
    names, numbers = kinds
    return {layer: {str(number): {'name': name, 'doc': names[layer].get(name, '')}
                    for number, name in sorted(numbers[layer].items())} for layer in LAYERS}


# Frontend kinds whose payload words are absolute MONOTONIC stamps
# (pf_analyze.FRONTEND_NS_FIELDS) or packed tick offsets (HCPU_TICKS).
def payload_flags(kinds):
    _, numbers = kinds
    flags = {}
    for layer in LAYERS[1:]:
        tab = array('B', [0]) * 65536
        by_name = {name: number for number, name in numbers[layer].items()}
        for name, fields in pa.FRONTEND_NS_FIELDS.items():
            if name in by_name and by_name[name] < 65536:
                tab[by_name[name]] = sum(1 << 'abc'.index(f) for f in fields)
        if 'HCPU_TICKS' in by_name and by_name['HCPU_TICKS'] < 65536:
            tab[by_name['HCPU_TICKS']] = 8
        flags[layer] = tab
    return flags


def identity_selectors(kinds):
    """{layer: array('B')}: 1 THR, 2 THR_CPU, 3 HCPU_NAME, 4 HCPU_NAME_TAIL."""
    _, numbers = kinds
    tabs = {}
    for layer in LAYERS:
        tab = array('B', [0]) * 65536
        for number, name in numbers[layer].items():
            code = {'THR': 1, 'THR_CPU': 2, 'HCPU_NAME': 3, 'HCPU_NAME_TAIL': 4}.get(name)
            if code and number < 65536:
                tab[number] = code
        tabs[layer] = tab
    return tabs


# ------------------------------------------------------------------- clocks --

class ClockStage:
    """Incremental pf_analyze.clock_transform: keeps the same anchors (ascending
    source, strictly ascending target, zero stamps dropped) as arrays."""
    __slots__ = ('raw', 'src', 'dst', 'num', 'den')

    def __init__(self, num, den):
        self.raw = {}
        self.src = array('q')
        self.dst = array('q')
        self.num, self.den = num, den

    def add(self, source, target):
        if source <= 0 or target <= 0:
            return
        if self.raw.get(source) == target:
            return
        self.raw[source] = target
        src = self.src
        if not src or source > src[-1]:
            if not src or target > self.dst[-1]:
                src.append(source)
                self.dst.append(target)
            return
        # Out of order or replaced: rebuild exactly as clock_transform does.
        anchors = []
        for s, t in sorted(self.raw.items()):
            if not anchors or t > anchors[-1][1]:
                anchors.append((s, t))
        self.src = array('q', (s for s, _ in anchors))
        self.dst = array('q', (t for _, t in anchors))

    @property
    def last(self):
        return self.src[-1] if self.src else None

    def __len__(self):
        return len(self.src)

    def __call__(self, value):
        return native._py_convert(self, value)


class ClockModel:
    """Session clock: core host ns -> guest mono ns, tsc <-> core host ns, and
    compositor mono ns <-> tsc per layer, interpolated over all anchors seen."""

    def __init__(self):
        self.h2g = ClockStage(1, 1)
        self.t2h = ClockStage(NS_S, pa.TSC_HZ)
        self.m2t = {layer: ClockStage(pa.TSC_HZ, NS_S) for layer in LAYERS[1:]}
        self.t2m = {layer: ClockStage(NS_S, pa.TSC_HZ) for layer in LAYERS[1:]}
        self.core_clocks = {}   # tsc -> (host_ns, guest_mono_ns, guest_real_ns)
        self.rate = {}          # layer -> (cycles, ns) from the first header with tsc

    def set_rate(self, layer, cycles, ns):
        if layer in self.rate or cycles <= 0 or ns <= 0:
            return
        self.rate[layer] = (cycles, ns)
        if layer == 'core':
            self.t2h.num, self.t2h.den = ns, cycles
        else:
            self.m2t[layer].num, self.m2t[layer].den = cycles, ns
            self.t2m[layer].num, self.t2m[layer].den = ns, cycles

    def add_core(self, host_ns, tsc, guest_mono_ns, guest_real_ns):
        self.t2h.add(tsc, host_ns)
        self.h2g.add(host_ns, guest_mono_ns)
        self.core_clocks[tsc] = (host_ns, guest_mono_ns, guest_real_ns)

    def add_layer(self, layer, mono_ns, tsc):
        self.m2t[layer].add(mono_ns, tsc)
        self.t2m[layer].add(tsc, mono_ns)

    def chain(self, layer):
        """Stages taking this layer's raw times to guest mono ns, or None."""
        if layer == 'core':
            return [self.h2g] if len(self.h2g) else None
        if len(self.m2t[layer]) and len(self.t2h) and len(self.h2g):
            return [self.m2t[layer], self.t2h, self.h2g]
        return None

    def ready(self, layer, t1, tsc1, core_t1):
        """True once anchors exist past the window end at every stage."""
        def past(stage, need):
            return need is None or (stage.last is not None and stage.last >= need)
        if layer == 'core':
            return past(self.h2g, core_t1)
        return (past(self.m2t[layer], t1) and past(self.t2h, tsc1) and past(self.h2g, core_t1))

    @property
    def tsc_hz(self):
        cycles, ns = self.rate.get('core', (pa.TSC_HZ, NS_S))
        return round(cycles * NS_S / ns)

    @property
    def anchors(self):
        """[[comp_mono_ns, core_host_ns, guest_mono_ns, guest_real_ns, tsc], ...]."""
        out = []
        comp = self.t2m['comp']
        for tsc in sorted(self.core_clocks):
            host, gm, gr = self.core_clocks[tsc]
            out.append([comp(tsc) if len(comp) else 0, host, gm, gr, tsc])
        return out


# ------------------------------------------------------------- window state --

class _Layer:
    __slots__ = ('header', 'hsrc', 'chunks', 'nrec', 'hist', 'drop_src', 'drop_lines',
                 'cols', 'received', 'orphans', 'bad')

    def __init__(self):
        self.header = None
        self.hsrc = None
        self.chunks = []        # (n, absolute, payload bytes)
        self.nrec = 0
        self.hist = 0           # sum of the header's drop= histogram
        self.drop_src = None
        self.drop_lines = 0     # sum of separate `pf <layer> drop` lines
        self.cols = None
        self.received = 0
        self.orphans = 0
        self.bad = 0


class _Win:
    __slots__ = ('wid', 'first', 'last', 'layers', 'thr', 'prepared', 'obs', 'forced')

    def __init__(self, wid, prefix):
        self.wid = wid
        self.first = self.last = prefix
        self.layers = {}
        self.thr = set()        # (gtid, btid, tgid, comm bytes)
        self.prepared = False
        self.obs = None
        self.forced = False

    def layer(self, name):
        ls = self.layers.get(name)
        if ls is None:
            ls = self.layers[name] = _Layer()
        return ls

    @property
    def start_ms(self):
        starts = [ls.header['t0'] // 1_000_000 for name, ls in self.layers.items()
                  if name != 'core' and ls.header]
        return min(starts) if starts else self.first


def _number(text):
    try:
        return int(text)
    except ValueError:
        return pa.number(text)


def _hist_sum(text):
    if text in ('-', ''):
        return 0
    total = 0
    for item in text.split(','):
        _, sep, count = item.partition(':')
        if not sep:
            raise ValueError('invalid drop histogram')
        count = pa.number(count)
        if count < 0:
            raise ValueError('negative drop count')
        total += count
    return total


def _parse_header(kv):
    header = {k: pa.number(kv[k]) for k in ('t0', 't1', 'recs', 'dropped')}
    if not 0 <= header['t0'] < header['t1'] or min(header.values()) < 0:
        raise ValueError('invalid window bounds/counters')
    header['base'] = pa.number(kv.get('base', str(header['t0'])))
    for key, default in (('skipped', 0), ('sampled', 1), ('sampled_at', 0), ('thinned', 0),
                         ('sampler_overruns', 0), ('stream', 0), ('stretched', 0)):
        header[key] = pa.number(kv.get(key, str(default)))
    if header['sampled'] not in (1, 4) or header['stream'] not in (0, 1) or any(
            header[k] < 0 for k in ('sampled_at', 'thinned', 'sampler_overruns', 'stretched')):
        raise ValueError('invalid sampling metadata')
    if not 0 <= header['base'] <= U64 or header['skipped'] < 0:
        raise ValueError('invalid window base/skip count')
    if 'tsc0' in kv or 'tsc1' in kv:
        header.update({k: pa.number(kv[k]) for k in ('tsc0', 'tsc1')})
        if not 0 <= header['tsc0'] < header['tsc1'] <= U64:
            raise ValueError('invalid TSC window bounds')
    return header


class WindowAssembler:
    def __init__(self, kinds, clock=None, boot=0):
        self.kinds = kinds
        self.clock = clock if clock is not None else ClockModel()
        self.boot = boot
        self.strings = ['']
        self._sidx = {'': 0}
        self.stats = Counter()
        self.open = {}
        self.now = 0
        self.laps = deque()
        self.flushing = False
        self.session_end = None
        self._out = deque()
        self._latest = {}           # layer -> last window id with a header (hthr w/o w=)

        self._absent_streak = {layer: 0 for layer in LAYERS}
        self._emitted = -1          # highest window id emitted
        self._thr_chain = pa.ThrChain()   # packed `thrb` tables, chained by base=
        self._thr_warned = {}
        self._prev_obs = None       # (wid, entries) of the previous emitted window
        self._intervals = {}
        self._kmode = kind_modes(kinds)
        self._payload = payload_flags(kinds)
        self._sel = identity_selectors(kinds)
        self._roles = pa.THREAD_ROLES

    # ------------------------------------------------------------ strings --

    def comm_index(self, text):
        idx = self._sidx.get(text)
        if idx is None:
            idx = self._sidx[text] = len(self.strings)
            self.strings.append(text)
        return idx

    # --------------------------------------------------------------- feed --

    def note_lap(self, prefix_ms, lost=0):
        self.laps.append(prefix_ms)
        self.stats['lap_notices'] += 1
        self.stats['lost_lines'] += lost

    def feed_line(self, source, prefix_ms, line):
        if isinstance(line, str):
            line = line.encode('utf-8', 'replace')
        if prefix_ms > self.now:
            self.now = prefix_ms
        m = _ENV.search(line) if b'pf' in line else None
        if m is None:
            lap = _LAP.search(line) if b'lapped' in line else None
            if lap:
                self.stats[f'lap_notices_{source}'] += 1
                self.note_lap(prefix_ms, int(lap[1]))
            return
        layer = m[2].decode()
        if m[1] == b'pfb':
            if source != 'main':
                self.stats['mirror pfb ignored'] += 1
                return
            head = _PFB_HEAD.match(line, m.end())
            if head is None:
                self.stats['invalid pfb line'] += 1
                return
            end = len(line)
            while end > head.end() and line[end - 1] in b'\r\n \t':
                end -= 1
            ws = self._window(int(head[1]), prefix_ms)
            if ws is None:
                return
            ls = ws.layer(layer)
            n = int(head[2])
            ls.chunks.append((n, head[3] is not None, line[head.end():end]))
            ls.nrec += n
            return
        body = line[m.end():].rstrip(b'\r\n')
        kind, _, payload = body.partition(b' ')
        if not payload and kind not in (b'init',):
            self.stats[f'invalid {layer} pf text line'] += 1
            return
        if kind == b'thrb':
            if layer == 'core':
                try:
                    m = pa.THRB_BODY.fullmatch(payload.decode('ascii').strip())
                    wid = int(m[1]) if m else -1
                    if wid < 0:
                        raise ValueError
                    if self._window(wid, prefix_ms) is not None:
                        self._thr_chain.add_line(m[0])
                except (ValueError, UnicodeDecodeError):
                    self.stats['invalid core thrb record'] += 1
            return
        if kind == b'thr':
            if layer == 'core':
                self._thr(prefix_ms, payload)
            return
        text = payload.decode('utf-8', 'replace')
        try:
            self._text(source, prefix_ms, layer, kind.decode('ascii', 'replace'), text)
        except (ValueError, KeyError) as exc:
            if kind == b'win':
                self.stats[f'invalid {layer} win header'] += 1
            else:
                self.stats[f'invalid {layer} {kind.decode("ascii", "replace")} record'] += 1

    def _window(self, wid, prefix):
        if wid <= self._emitted:
            self.stats['lines for emitted windows'] += 1
            return None
        ws = self.open.get(wid)
        if ws is None:
            ws = self.open[wid] = _Win(wid, prefix)
        if prefix > ws.last:
            ws.last = prefix
        elif prefix < ws.first:
            ws.first = prefix
        return ws

    def _thr(self, prefix, payload):
        p = payload.split(None, 4)
        try:
            if len(p) == 5 and p[0][:2] == b'w=' and p[1][:5] == b'gtid=' and p[2][:5] == b'btid=' \
                    and p[3][:5] == b'tgid=' and p[4][:5] == b'comm=':
                wid, gtid, btid, tgid, comm = (int(p[0][2:]), int(p[1][5:]), int(p[2][5:]),
                                               int(p[3][5:]), p[4][5:])
            else:
                kv = pa.fields(payload.decode('utf-8', 'replace'))
                wid = pa.number(kv['w'])
                gtid, btid, tgid = (pa.number(kv[k]) for k in ('gtid', 'btid', 'tgid'))
                comm = kv['comm'].encode('utf-8', 'replace')
        except (ValueError, KeyError):
            self.stats['invalid core thr record'] += 1
            return
        ws = self._window(wid, prefix)
        if ws is not None and (gtid or btid):
            if max(gtid, btid, tgid) > U32:
                self.stats['invalid core thr record'] += 1
                return
            ws.thr.add((gtid, btid, tgid, comm))

    def _text(self, source, prefix, layer, kind, text):
        kv = pa.fields(text)
        if kind == 'hthr' and 'w' not in kv:
            if layer not in self._latest:
                raise ValueError('hthr without window')
            wid = self._latest[layer]
        elif kind in ('win', 'drop', 'clock', 'path', 'hthr'):
            wid = pa.number(kv['w'])
        else:
            self.stats[f'ignored {layer} {kind}'] += 1   # init/legacy text records
            return
        if kind == 'clock':
            if layer == 'core':
                self.clock.add_core(*(pa.number(kv[k]) for k in
                                      ('host_ns', 'tsc', 'guest_mono_ns', 'guest_real_ns')))
            else:
                self.clock.add_layer(layer, pa.number(kv['mono_ns']), pa.number(kv['tsc']))
            return
        ws = self._window(wid, prefix)
        if ws is None:
            return
        if kind == 'win':
            ls = ws.layer(layer)
            if ls.header is not None:
                if ls.header['recs'] != pa.number(kv.get('recs', '-1')):
                    self.stats['header copies disagree'] += 1
                return
            header = _parse_header(kv)
            ls.header, ls.hsrc = header, source
            ls.hist += _hist_sum(kv.get('drop', '-'))
            self._latest[layer] = wid
            if 'tsc0' in header:
                self.clock.set_rate(layer, header['tsc1'] - header['tsc0'],
                                    header['t1'] - header['t0'])
        elif kind == 'drop':
            ls = ws.layer(layer)
            if ls.drop_src in (None, source):
                ls.drop_src = source
                ls.drop_lines += _hist_sum(kv['drop'])
        elif kind == 'hthr':
            pid = pa.number(kv['pid'])
            if not 0 <= pid <= U32:
                raise ValueError('pid out of range')
            ws.thr.add((0, pa.number(kv['tid']) & U32, pid, kv['name'].encode('utf-8', 'replace')))
        # path lines: VMA_PATH resolves through hashes outside this slice.

    # ------------------------------------------------------------ pipeline --

    def completed(self):
        self._advance()
        while self._out:
            yield self._out.popleft()

    def flush(self, session_end=None):
        """Finalise everything pending. session_end: prefix ms at which the
        session ended (None: the last line seen)."""
        self.flushing = True
        if session_end is not None and session_end > self.now:
            self.now = session_end
        self._advance()
        rows = self._close_intervals(lambda iv: True)
        if rows:
            self._out.append((None, {}, [], rows))

    def _expected(self, ws):
        return {layer for layer in LAYERS if self._absent_streak[layer] < ABSENT_STREAK} | set(ws.layers)

    def _resolved(self, ws):
        if self.flushing or self.now > ws.start_ms + TIMEOUT_MS:
            return True
        for layer in self._expected(ws):
            ls = ws.layers.get(layer)
            if ls is None or ls.header is None or ls.nrec < ls.header['recs']:
                return False
        return self.now >= ws.last + RESOLVE_GRACE_MS

    def _advance(self):
        while self.open:
            for ws in self.open.values():
                if not ws.prepared and self._resolved(ws):
                    self._prepare(ws)
            wid = min(self.open)
            ws = self.open[wid]
            if not ws.prepared:
                if len(self.open) <= MAX_OPEN:
                    break
                ws.forced = True
                self._prepare(ws)
            nxt = self.open.get(wid + 1)
            later = any(w > wid + 1 and self.open[w].prepared for w in self.open)
            known = self.flushing or ws.forced or later or (nxt is not None and nxt.prepared)
            if not known and len(self.open) <= MAX_OPEN:
                break
            if not (self.flushing or ws.forced or len(self.open) > MAX_OPEN
                    or self.now > ws.start_ms + CLOCK_WAIT_MS or self._clock_ready(ws)):
                break
            self._emit(ws, nxt if nxt is not None and nxt.prepared else None)
            del self.open[wid]
            self._emitted = wid
            self._thr_chain.drop_before(wid - 4 * pa.THR_REFRESH)
        self._laps_trim()

    def _laps_trim(self):
        while self.laps and self.laps[0] < self.now - 300_000:
            self.laps.popleft()

    def _clock_ready(self, ws):
        core = ws.layers.get('core')
        core_t1 = core.header['t1'] if core and core.header else None
        tsc1 = next((ls.header['tsc1'] for ls in ws.layers.values()
                     if ls.header and 'tsc1' in ls.header), None)
        for layer, ls in ws.layers.items():
            t1 = ls.header['t1'] if ls.header else None
            if not self.clock.ready(layer, t1, tsc1, core_t1):
                return False
        return True

    # -------------------------------------------------------------- decode --

    def _prepare(self, ws):
        ws.prepared = True
        for layer in LAYERS:
            if layer in ws.layers:
                self._decode_layer(ws.layers[layer])
        for layer in LAYERS:
            if layer in ws.layers:
                self._absent_streak[layer] = 0
            else:
                self._absent_streak[layer] += 1
        table = self._thr_chain.state(ws.wid)
        if table:
            ws.thr.update((g, b, t, c.encode('utf-8', 'replace')) for g, b, t, c in table.values())
        for key, count in self._thr_chain.warnings.items():
            self.stats[key] += count - self._thr_warned.get(key, 0)
            self._thr_warned[key] = count
        ws.obs = self._observed(ws)

    def _decode_layer(self, ls):
        header = ls.header
        meta = array('Q')
        payloads = []
        off = capacity = 0
        for n, absolute, payload in ls.chunks:
            if header is None:
                ls.orphans += n
                if not absolute:
                    continue        # relative chunks cannot be placed without a base
            if n <= 0 or n > len(payload) // 4 * 3 // 7:
                ls.bad += 1
                continue
            meta.extend((off, len(payload), n, 1 if absolute else 0, 0 if absolute else header['base']))
            payloads.append(payload)
            off += len(payload)
            capacity += n
        ls.chunks = []
        cols, status = native.decode_chunks(b''.join(payloads), meta, len(payloads), capacity)
        ls.bad += sum(1 for s in status if s)
        ls.cols = cols
        ls.received = len(cols[0])
        self.stats['bad chunks'] += ls.bad

    def _observed(self, ws):
        """Identity entries {(gtid, btid, tgid, comm_idx): source} this window shows."""
        obs = {}
        idx = self.comm_index
        for gtid, btid, tgid, comm in ws.thr:
            obs[(gtid, btid, tgid, idx(comm.decode('utf-8', 'replace')))] = SRC_LINE
        for layer, ls in ws.layers.items():
            if ls.cols is None or not ls.received:
                continue
            _, _, kind, tid, a, b, c = ls.cols
            sel = native.select(kind, self._sel[layer])
            if not len(sel):
                continue
            tab = self._sel[layer]
            names, tails = {}, {}
            for i in sel:
                code = tab[kind[i]]
                if code == 1:       # THR: tid=guest tid; a=tgid | btid<<32; b,c comm
                    key = (tid[i], a[i] >> 32, a[i] & U32, idx(pa.thread_name(b[i], c[i])))
                    obs.setdefault(key, SRC_THR_RECORD)
                elif code == 2:     # THR_CPU: tid=btid; a=role
                    role = a[i]
                    if layer == 'core' and role < 257:
                        continue
                    comm = self._roles.get(role, f'role-{role}')
                    obs.setdefault((0, tid[i], 0, idx(comm)), SRC_THR_RECORD)
                elif code == 3:     # HCPU_NAME: tid=btid; a=pid; b,c name bytes 0-15
                    names[tid[i]] = (a[i] & U32, b[i], c[i])
                else:               # HCPU_NAME_TAIL: b = bytes 16-19
                    tails[tid[i]] = b[i]
            for btid, (pid, lo, hi) in names.items():
                tail = (tails[btid] & U32).to_bytes(4, 'little') if btid in tails else b''
                obs.setdefault((0, btid, pid, idx(pa.thread_name(lo, hi, tail))), SRC_THR_RECORD)
        return obs

    # ---------------------------------------------------------------- emit --

    def _timed_out(self, ws):
        return self.now > ws.start_ms + TIMEOUT_MS

    def _emit(self, ws, nxt):
        wid = ws.wid
        prev = self._prev_obs[1] if self._prev_obs and self._prev_obs[0] == wid - 1 else None
        entries = dict(ws.obs)
        if prev is not None and nxt is not None:
            og = {k[0] for k in ws.obs if k[0]}
            ob = {k[1] for k in ws.obs if k[1]}
            for key in prev.keys() & nxt.obs.keys():
                if key in ws.obs or (key[0] and key[0] in og) or (key[1] and key[1] in ob):
                    continue
                entries[key] = SRC_CARRIED
        gmap, bmap = self._maps(entries)
        id_rows = self._intervals_step(wid, entries, prev is not None)
        self._prev_obs = (wid, ws.obs)

        chains = {layer: self.clock.chain(layer) for layer in ws.layers}
        parts = []
        wrows = []
        core_hdr = ws.layers['core'].header if 'core' in ws.layers else None
        bounds = {}
        for layer in LAYERS:
            ls = ws.layers.get(layer)
            if ls is None:
                continue
            chain = chains[layer]
            h = ls.header
            if h is not None:
                if layer != 'core' and core_hdr is not None and 'tsc0' in h and \
                        (h['tsc0'], h['tsc1']) == (core_hdr.get('tsc0'), core_hdr.get('tsc1')):
                    # Same TSC grid as core: take its bounds, as normalize_windows does.
                    t0, t1 = core_hdr['t0'], core_hdr['t1']
                    cchain = chains['core']
                    bounds[layer] = (native.chain_value(cchain, t0), native.chain_value(cchain, t1)) \
                        if cchain else (t0, t1)
                else:
                    bounds[layer] = (native.chain_value(chain, h['t0']), native.chain_value(chain, h['t1'])) \
                        if chain else (h['t0'], h['t1'])
            parts.append(self._layer_rows(layer, ls, chain, gmap, bmap))
        # Headerless layers share the geometry of the layers that have headers.
        fallback = next(iter(bounds.values()), (0, 0))
        for layer in LAYERS:
            ls = ws.layers.get(layer)
            if ls is None:
                continue
            t0, t1 = bounds.get(layer, fallback)
            wrows.append(self._window_row(ws, layer, ls, t0, t1))

        rows = self._merge(wid, parts)
        self.stats['records'] += len(rows['t'])
        self.stats['windows'] += 1
        for layer in ws.layers:
            ls = ws.layers[layer]
            ls.cols = None
        self._out.append(((self.boot, wid), rows, wrows, id_rows))

    def _layer_rows(self, layer, ls, chain, gmap, bmap):
        t0, end, kind, tid, a, b, c = ls.cols
        n = len(t0)
        t = native.as_signed(t0)
        e = native.as_signed(end)
        if chain:
            orig = array('q', t) if layer != 'core' else None
            native.convert(t, chain)
            native.convert(e, chain)
            if orig is not None:
                native.payload(kind, orig, t, a, b, c, self._payload[layer], chain)
        else:
            self.stats['unanchored layer-windows'] += 1
        dur = native.subtract(e, t)
        tgid, comm, ident = native.identify(tid, kind, self._kmode[layer], gmap, bmap)
        kind16, clamped = native.kind16(kind)
        if clamped:
            self.stats['kinds clamped to 0xffff'] += clamped
        return dict(layer=layer, n=n, t=t, dur=dur, kind=kind16, tid=tid, a=a, b=b, c=c,
                    tgid=tgid, comm=comm, ident=ident)

    def _merge(self, wid, parts):
        cols = {}
        names = ('t', 'dur', 'kind', 'tid', 'a', 'b', 'c', 'tgid', 'comm', 'ident')
        for name in names:
            first = parts[0][name] if parts else array({'t': 'q', 'dur': 'q', 'kind': 'H',
                                                         'tid': 'I', 'a': 'Q', 'b': 'Q', 'c': 'Q',
                                                         'tgid': 'I', 'comm': 'I', 'ident': 'B'}[name])
            col = array(first.typecode, first)
            for part in parts[1:]:
                col.extend(part[name])
            cols[name] = col
        layer = array('B')
        for part in parts:
            layer.extend(array('B', [LAYER_ID[part['layer']]]) * part['n'])
        cols['layer'] = layer
        idx = native.argsort(cols['t'], cols['dur']) if len(layer) else None
        if idx is not None:
            for name in list(cols):
                cols[name] = native.gather(cols[name], idx)
        total = len(layer)
        cols['win'] = array('I', [wid]) * total
        return {k: cols[k] for k in ('win', 'layer', 'kind', 't', 'dur', 'tid', 'a', 'b', 'c',
                                     'tgid', 'comm', 'ident')}

    def _window_row(self, ws, layer, ls, t0, t1):
        h = ls.header
        declared = h['recs'] if h else -1
        dropped = ls.hist + ls.drop_lines
        if h is not None and h['dropped'] != dropped:
            self.stats['dropped field != histogram sum'] += 1
        if h is not None and ls.received == declared:
            state = STATE_COMPLETE
        elif self._lap_near(ws):
            state = STATE_LAP
        elif not self._timed_out(ws):
            state = STATE_LIVE
        else:
            state = STATE_UNEXPLAINED
        return (ws.wid, layer, t0, t1, declared, ls.received, dropped, ls.orphans,
                h.get('sampled', 1) if h else 1, h.get('thinned', 0) if h else 0,
                h.get('stretched', 0) if h else 0, h.get('sampler_overruns', 0) if h else 0, state)

    def _lap_near(self, ws):
        start = ws.start_ms
        return any(start <= lap <= start + LAP_SPAN_MS for lap in self.laps)

    # ------------------------------------------------------------ identity --

    def _maps(self, entries):
        by_g, by_b = defaultdict(list), defaultdict(list)
        for (g, b, tg, c), src in entries.items():
            if g:
                by_g[g].append((tg, c, src))
            if b:
                by_b[b].append((g, tg, c, src))
        gm = []
        for g, lst in by_g.items():
            sigs = {(tg, c) for tg, c, _ in lst}
            tg, c, src = lst[-1]
            ident = IDENT_AMBIGUOUS if len(sigs) > 1 else (
                IDENT_INFERRED if all(s == SRC_CARRIED for _, _, s in lst) else IDENT_EXACT)
            if ident == IDENT_AMBIGUOUS:
                tg, c = 0, 0              # never an arbitrary candidate: the row stays unresolved
            gm.append((g, tg, c, ident))
        bm = []
        for b, lst in by_b.items():
            cand = [x for x in lst if x[0]] or lst
            sigs = {(g, tg, c) for g, tg, c, _ in cand}
            _, tg, c, src = cand[-1]
            ident = IDENT_AMBIGUOUS if len(sigs) > 1 else (
                IDENT_INFERRED if all(s == SRC_CARRIED for *_, s in cand) else IDENT_EXACT)
            if ident == IDENT_AMBIGUOUS:
                # no arbitrary guest tgid: keep the role comm when the thread has exactly one, else unresolved
                roles = {x[2] for x in lst if not x[0] and not x[1]}
                tg, c = 0, (roles.pop() if len(roles) == 1 else 0)
            bm.append((b, tg, c, ident))
        return native.IdMap(gm), native.IdMap(bm)

    def _intervals_step(self, wid, entries, contiguous):
        cur = self._intervals
        rows = [] if contiguous else self._close_intervals(lambda iv: True)
        for key, src in entries.items():
            kk = (key, src == SRC_CARRIED)
            iv = cur.get(kk)
            if iv is None:
                cur[kk] = [wid, wid, src]
            else:
                iv[1] = wid
                if src == SRC_LINE:
                    iv[2] = SRC_LINE
        rows.extend(self._close_intervals(lambda iv: iv[1] != wid))
        return rows

    def _close_intervals(self, closing):
        rows = []
        for kk in list(self._intervals):
            iv = self._intervals[kk]
            if closing(iv):
                (g, b, tg, c), _ = kk
                rows.append((b, g, tg, self.strings[c], iv[0], iv[1], SRC_NAMES[iv[2]]))
                del self._intervals[kk]
        return rows
