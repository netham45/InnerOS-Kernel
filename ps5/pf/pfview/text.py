"""Typed text series and events from the non-pf lines of a compositor log.

Interface (PfvIngest):
    tp = TextParser(families=None, clock=None)
    tp.feed_line(source, prefix_ms, line)   source 'main' | 'mirror'
    tp.drain_points()  -> [(series_id, t_guest_ns, value, src)]   src 0 main, 1 mirror-recovered
    tp.drain_events()  -> [(t_guest_ns, t_source, class, source, text)]
    tp.series_table()  -> [(series_id, family, key, field, kind, unit, emission_rule)]
    tp.facts / tp.counts / tp.finish() -> report dict

``line`` is the log line without its ``[N ms] `` stamp; a leading ``ps5wl-compositor: `` (main) or
``<src> info: `` (mirror) is stripped here.  Mirror lines carry ``prefix_ms`` mapped from wall time by the caller.
All main lines of the session are fed before the first mirror line: the mirror pass recovers exactly the lines
whose content is missing from the main stream (multiset of 64-bit text hashes, never by time) and emits their
points with src=1.
"""
import array
import bisect
import re
import zlib
from collections import Counter, defaultdict

from . import blkwlog
from . import families as FAM

NS = 1_000_000_000

# --------------------------------------------------------------------------------------------------------------------
# clock


class AnchorClock:
    """comp mono ms -> guest mono ns and guest real ns -> guest mono ns from meta anchors
    [comp_mono_ns, core_host_ns, guest_mono_ns, guest_real_ns, tsc]."""

    def __init__(self, anchors, tsc_hz=0):
        a = sorted(anchors)
        self.comp = [x[0] for x in a]
        self.mono = [x[2] for x in a]
        self.real = [x[3] for x in a]
        self.tsc_hz = tsc_hz
        # real-mono offset segments: a new segment starts where the offset steps (NTP sync)
        self.seg_start, self.seg_off = [], []
        prev = None
        for m, r in zip(self.mono, self.real):
            off = r - m
            if prev is None or abs(off - prev) > 50_000_000:
                self.seg_start.append(m if prev is not None else float('-inf'))
                self.seg_off.append(off)
            prev = off

    @classmethod
    def from_pf_lines(cls, lines):
        """Build from raw ``pf core clock`` / ``pf comp clock`` log lines (tests, tooling)."""
        core, comp = {}, {}
        rx = re.compile(r'pf (core|comp) clock w=(\d+) (.*)')
        for ln in lines:
            m = rx.search(ln)
            if not m:
                continue
            kv = dict(re.findall(r'(\w+)=(\d+)', m.group(3)))
            (core if m.group(1) == 'core' else comp)[int(m.group(2))] = {k: int(v) for k, v in kv.items()}
        ws = sorted(set(core) & set(comp))
        rates = []
        cs = [core[w] for w in sorted(core)]
        for p, q in zip(cs, cs[1:]):
            dt = q['host_ns'] - p['host_ns']
            if dt > 0:
                rates.append((q['tsc'] - p['tsc']) * NS / dt)
        rates.sort()
        hz = rates[len(rates) // 2] if rates else 0
        anchors = []
        for w in ws:
            c, p = core[w], comp[w]
            d = (p['tsc'] - c['tsc']) * NS / hz if hz else 0
            anchors.append([p['mono_ns'], int(c['host_ns'] + d), int(c['guest_mono_ns'] + d), int(c['guest_real_ns'] + d), p['tsc']])
        return cls(anchors, int(hz))

    def comp_ms_to_guest_ns(self, ms):
        x = ms * 1_000_000
        c = self.comp
        if not c:
            return int(x)
        i = bisect.bisect_right(c, x)
        if i == 0:
            return int(self.mono[0] + (x - c[0]))
        if i == len(c):
            return int(self.mono[-1] + (x - c[-1]))
        c0, c1, m0, m1 = c[i - 1], c[i], self.mono[i - 1], self.mono[i]
        return int(m0 + (x - c0) * (m1 - m0) / (c1 - c0))

    def real_to_guest_ns(self, real_ns, hint_guest_ns=None):
        cands = []
        n = len(self.seg_off)
        for k in range(n):
            m = real_ns - self.seg_off[k]
            hi = self.seg_start[k + 1] if k + 1 < n else float('inf')
            if self.seg_start[k] <= m < hi:
                cands.append(m)
        if not cands:
            cands = [real_ns - o for o in self.seg_off] or [real_ns]
        if hint_guest_ns is None:
            return int(cands[0])
        return int(min(cands, key=lambda m: abs(m - hint_guest_ns)))


class _PrefixClock:
    tsc_hz = 0

    def comp_ms_to_guest_ns(self, ms):
        return int(ms * 1_000_000)

    def real_to_guest_ns(self, real_ns, hint_guest_ns=None):
        return int(real_ns)


# --------------------------------------------------------------------------------------------------------------------
# tokenizing

RX_TRANSPORT = re.compile(r'^(?:\[\d+ ms\] )?(?:ps5wl-compositor|[\w-]+ info): ')
RX_SITE = re.compile(r'^\[[^\]\s]*\.(?:c|h|cc|cpp):\d+\] ')
RX_KSTAMP = re.compile(r'^\[\s*(\d+)\.(\d{6})\] ')
RX_JOURNAL = re.compile(r'^\[\s*(\d+)\.(\d{6})\] (\S+) ([^\s\[:]+)(?:\[(\d+)\])?: ?(.*)$', re.S)
RX_STEAM = re.compile(r'\[(\d{4})-(\d\d)-(\d\d) (\d\d):(\d\d):(\d\d)\]')
RX_CHROMIUM = re.compile(r'\[(\d\d)(\d\d)/(\d\d)(\d\d)(\d\d)\.(\d{6}):')
RX_NUM = re.compile(r'^(-?\d+(?:\.\d+)?)(?:%|[kKMG]|s|ms|us|Hz|MiB|KiB|kB|MB|KB)?$')
RX_HEX = re.compile(r'^0x[0-9a-fA-F]+$')
RX_SPLICE_CORE = re.compile(r'(?<=\S)ps5: (?=[a-z])')
RX_SPLICE_PROC = re.compile(r'(?<=\S)(?=guest-sample /|guest-file /|\[\s*\d+\.\d{6}\] [A-Za-z0-9_.-]+ [^\s\[:]+(?:\[\d+\])?: )|(?<=login: )(?=guest-sample /)')
CLIP_LEN = 199        # lkl_printf formats into a 200 byte buffer (core host_log.c): a longer line loses its tail
LAPH = 1 << 62        # main_hashes sentinel for a lap notice


def num(v):
    if '<=' in v:
        v = v.rsplit('<=', 1)[1]
    m = RX_NUM.match(v)
    if m:
        s = m.group(1)
        return float(s) if '.' in s else int(s)
    if RX_HEX.match(v):
        return int(v, 16)
    return None


def split_splices(text, rx, clip=None):
    """Pieces of a spliced line.  A piece that is not the last one is a clipped tail.  With ``clip`` a marker also
    counts when it starts exactly at that offset (the clip happened right after a space)."""
    pos = [m.start() for m in rx.finditer(text)]
    if clip is not None and text.startswith('ps5: ', clip) and clip not in pos and clip > 0:
        pos.append(clip)
        pos.sort()
    if not pos:
        return [text]
    out, last = [], 0
    for p in pos:
        out.append(text[last:p])
        last = p
    out.append(text[last:])
    return out


def tsv_escape(s):
    return s.replace('\\', '\\\\').replace('\t', '\\t').replace('\n', '\\n').replace('\r', '\\r')


# --------------------------------------------------------------------------------------------------------------------
# events

EVENT_RULES = [   # (compiled regex on the normalized text, class)
    (re.compile(r'^ps5wl WATCHDOG'), 'watchdog'),
    (re.compile(r'^ps5: wakewd(?!( ok| rq)\b)'), 'wakewd'),
    (re.compile(r'^ps5: lease-long'), 'lease-long'),
    (re.compile(r'^ps5: frame-stall|^frame-stall'), 'frame-stall'),
    (re.compile(r'^ps5: irq-stuck'), 'irq-stuck'),
    (re.compile(r'^ps5: panicdiag: installed'), 'panicdiag'),
    (re.compile(r'^ps5: panicdiag|PANIC'), 'crash'),
    (re.compile(r'^pf core crash '),                                 'crash'),     # ps5_panicdiag_crash_report via the pf heartbeat thread: registers, panic text, Sony's record
    (re.compile(r'^ps5: gpuhang'), 'gpuhang'),
    (re.compile(r'^fatal:|FATAL:|\bPANIC\b|segfault at'), 'crash'),
    (re.compile(r'^gpud transfer \w+ failed|^stderr: MESA: error|^gpud Venus producer admission failed|^vtest sync-trace .*(rejected|refuse)'), 'renderer-error'),
    (re.compile(r'^ps5: blk host-error '), 'host-error'),       # core/dev/dev_blk_file.c file_host_error: the first host file error of a disk
]
HOSTERR_FAMILIES = ('ps5: blk hosterr', 'ps5: blk hostprobe')   # core/dev/dev_blk_file.c file_error_report / file_probe
RX_CRASH_JOURNAL = re.compile(r'coredump|drkonqi|dumped core|segfault|Kernel panic|general protection|Oops:|BUG:', re.I)
RX_LAPPED = re.compile(r'^ps5log: client lapped, lost (\d+) lines')


class TextParser:
    def __init__(self, families=None, clock=None, session_info=None):
        self.fams = families if families is not None else FAM.FamilyTable()
        self.clock = clock if clock is not None else _PrefixClock()
        self.session_info = session_info or {}
        self.sid = {}                # (family, key, field) -> id
        self.rows = []               # series table rows
        self.points = []
        self.events = []
        self.facts = {}
        self.counts = Counter()
        self.counts.update(lap_notices=0, lost_lines=0)
        self.unmatched = Counter()
        self.text_only = Counter()
        self.undeclared = Counter()
        self.heur_fields = Counter()
        self.main_hashes = array.array('q')
        self._j = 0
        self._pend = []
        self.laps = []               # guest ns of lap notices (main pass)
        self.trackers = {}           # (family, key) -> [last_t, last_count]
        self.gaps = []               # gap records
        self.gap_index = defaultdict(list)
        self.sib_last = {}
        self.tsc_hz = getattr(self.clock, 'tsc_hz', 0) or 0
        self._pending_cyc = []       # [(sid, t, raw, src)] until the TSC rate is known
        self.t_last_prefix = 0.0
        self.mirror = False
        self.wlog = blkwlog.BlkWriteLog()   # `ps5: blk wlog` lines and the host-error blocks they are joined to (summary() lands in the store meta)
        self._sib_prefixes = {r.sibling for r in FAM.RULES.values() if r.sibling}
        self._skel_cap = 4000

    # ---- series ids ----------------------------------------------------------------------------------------------

    def _series(self, family, key, field, spec, rule, interval=''):
        k = (family, key, field)
        i = self.sid.get(k)
        if i is None:
            i = len(self.rows)
            self.sid[k] = i
            r = FAM.RULES.get(rule) or FAM.RULES['unknown']
            txt = r.text
            if interval:
                txt += (f'; this field is the window length' if field == interval
                        else f"; per-window value, window length is field '{interval}'")
            self.rows.append((i, family, key, field, spec.kind, spec.unit, txt))
        return i

    def series_table(self):
        return list(self.rows)

    # ---- time ----------------------------------------------------------------------------------------------------

    def _t_prefix(self, prefix_ms):
        if prefix_ms is None:
            prefix_ms = self.t_last_prefix
        else:
            self.t_last_prefix = prefix_ms
        return self.clock.comp_ms_to_guest_ns(prefix_ms)

    # ---- output --------------------------------------------------------------------------------------------------

    def drain_points(self):
        self._resolve_cyc()
        out, self.points = self.points, []
        return out

    def drain_events(self):
        out, self.events = self.events, []
        return out

    def _resolve_cyc(self):
        hz = self.tsc_hz or getattr(self.clock, 'tsc_hz', 0)
        if not hz:
            return
        self.tsc_hz = hz
        if self._pending_cyc:
            for i, t, raw, src in self._pending_cyc:
                self.points.append((i, t, raw / hz, src))
            self._pending_cyc = []

    def _emit_event(self, t, tsrc, cls, source, text):
        self.events.append((t, tsrc, cls, source, tsv_escape(text)))
        self.counts['ev_' + cls] += 1

    # ---- entry ---------------------------------------------------------------------------------------------------

    ALIGN_W = 512        # forward search window when main and mirror differ
    LOOK = 4             # lines of agreement required to accept a main-only skip
    CHUNK = 4096

    def feed_line(self, source, prefix_ms, line):
        line = line.rstrip('\r\n')
        m = RX_TRANSPORT.match(line)
        text = line[m.end():] if m else line
        h = hash(text)
        if source == 'main':
            if self.mirror:
                raise RuntimeError('main line after the mirror pass started')
            self.main_hashes.append(LAPH if RX_LAPPED.match(text) else h)
            self.counts['lines_main'] += 1
            self._line(text, self._t_prefix(prefix_ms), 'prefix', 0)
            return
        if RX_LAPPED.match(text):          # the mirror's own lap notices are not the session's
            self.counts['mirror_lap_notices_ignored'] += 1
            return
        self.mirror = True
        self._pend.append((h, text, self._t_prefix(prefix_ms)))
        if len(self._pend) >= self.CHUNK + self.LOOK + 64:
            self._align(False)

    # ---- mirror alignment ----------------------------------------------------------------------------------------
    # Both streams are the same text in the same order.  A mirror line absent from main is recovered.  Matching is
    # by content and sequence only (never by time).  On a mismatch a main-only skip is accepted only when the next
    # LOOK lines agree again; otherwise the mirror line is the lost one.  A lap notice in main marks where lines
    # were lost: among identical mirror lines the surplus instances are assigned to the notice, not to the end.

    def _recover_line(self, item):
        self.counts['mirror_recovered_lines'] += 1
        self.counts['lines_mirror_new'] += 1
        self._line(item[1], item[2], 'mirror', 1)

    def _align(self, final):
        mh, M = self._pend, self.main_hashes
        n, L = len(M), self.LOOK
        i, j, end = 0, self._j, len(mh)
        limit = end if final else end - L - 64
        while i < limit:
            h = mh[i][0]
            if j >= n:
                self._recover_line(mh[i])
                i += 1
                continue
            if M[j] == LAPH:
                jj = j
                while jj < n and M[jj] == LAPH:
                    jj += 1
                if jj < n and M[jj] == h:
                    rm = 1
                    while i + rm < end and mh[i + rm][0] == h:
                        rm += 1
                    if not final and i + rm >= end:
                        break
                    rM, k = 0, jj
                    while k < n and M[k] == h:
                        rM += 1
                        k += 1
                    extras = max(0, rm - rM)
                    for e in range(extras):
                        self._recover_line(mh[i + e])
                    i += extras
                    j = jj
                else:
                    self._recover_line(mh[i])
                    i += 1
                continue
            if M[j] == h:
                i += 1
                j += 1
                continue
            skip = None
            for k in range(j + 1, min(n, j + self.ALIGN_W)):
                if M[k] != h:
                    continue
                ok = True
                for q in range(1, L):
                    if i + q >= end:
                        break
                    if k + q >= n or (M[k + q] != mh[i + q][0] and M[k + q] != LAPH):
                        ok = False
                        break
                if ok:
                    skip = k
                    break
            if skip is not None:
                j = skip
            else:
                self._recover_line(mh[i])
                i += 1
        self._j = j
        del mh[:i]

    # ---- one logical line ----------------------------------------------------------------------------------------

    def _line(self, text, t, tsrc, src):
        text = RX_SITE.sub('', text, count=1)
        if text.startswith('guest-console: '):
            self._console(text[15:], t, tsrc, src)
        elif text.startswith('guest-process: '):
            self._process(text[15:], t, tsrc, src)
        else:
            self._plain(text, t, tsrc, src, 'compositor')

    def _console(self, text, t, tsrc, src):
        m = RX_KSTAMP.match(text)
        if m:
            tk = int(m.group(1)) * NS + int(m.group(2)) * 1000
            self._kernel(text[m.end():], tk, src)
            return
        if text.startswith('ps5: '):
            pieces = split_splices(text, RX_SPLICE_CORE, CLIP_LEN)
            for i, p in enumerate(pieces):
                clipped = i < len(pieces) - 1 or len(p) >= CLIP_LEN
                if i < len(pieces) - 1:
                    self.counts['spliced_lines'] += 1
                elif clipped:
                    self.counts['clipped_lines'] += 1
                self._plain(p, t, 'prefix' if src == 0 else 'mirror', src, 'core', clipped)
            return
        self._plain(text, t, tsrc, src, 'guest-console')

    # ---- kernel printk --------------------------------------------------------------------------------------------

    def _kernel(self, text, t, src):
        tsrc = 'kernel'
        if text.startswith('virtgpu-fence-stall'):
            self._emit_event(t, tsrc, 'virtgpu-fence-stall', 'guest-console', text)
            return
        fam = self.fams.lookup(text)
        if fam is not None and text.startswith('virtgpu-'):
            self._family_line(fam, text, t, src, 'guest-console', False)
            return
        if '*ERROR*' in text:
            self._emit_event(t, tsrc, 'kernel', 'guest-console', text)
            self.counts['virtio_gpu_errors'] += 1 if 'virtio_gpu' in text else 0
            return
        self._emit_event(t, tsrc, 'kernel', 'guest-console', text)

    # ---- guest-process --------------------------------------------------------------------------------------------

    def _process(self, text, t, tsrc, src):
        pieces = split_splices(text, RX_SPLICE_PROC)
        if len(pieces) > 1:
            self.counts['spliced_lines'] += len(pieces) - 1
        for p in pieces:
            self._process_piece(p, t, tsrc, src)

    def _process_piece(self, text, t, tsrc, src):
        if text.startswith('guest-sample '):
            self._sample(text, t, src)
            return
        if text.startswith('guest-file '):
            self._guest_file(text, t, src)
            return
        m = RX_JOURNAL.match(text)
        if m:
            tj = int(m.group(1)) * NS + int(m.group(2)) * 1000
            cls = 'crash' if RX_CRASH_JOURNAL.search(text) else 'journal'
            self._emit_event(tj, 'journal', cls, 'guest-process', text)
            return
        mm = RX_LAPPED.match(text)
        if mm:
            self._lap(int(mm.group(1)), t, src)
            return
        if RX_CRASH_JOURNAL.search(text):
            self._emit_event(t, tsrc, 'crash', 'guest-process', text)
            return
        m = re.match(r'\[\s*(\d+)\.(\d{6})\] (.*)', text, re.S)
        if m:   # kernel ring line relayed by the journal follower
            self._emit_event(int(m.group(1)) * NS + int(m.group(2)) * 1000, 'journal', 'journal', 'guest-process', text)
            return
        if text.startswith('[') and ' log lines dropped by the rate limit]' in text:
            self._emit_event(t, tsrc, 'journal', 'guest-process', text)
            return
        self._plain(text, t, tsrc, src, 'guest-process')

    def _guest_file(self, text, t, src):
        m = RX_STEAM.search(text)
        if m:
            import calendar
            y, mo, d, hh, mi, ss = map(int, m.groups())
            real = calendar.timegm((y, mo, d, hh, mi, ss)) * NS
            tg = self.clock.real_to_guest_ns(real, t)
            body = text[text.index(':', 11) + 1:].strip() if ':' in text[11:] else text
            self._emit_event(tg, 'prefix', 'journal', 'guest-file', text)
            self.counts['steam_stamped'] += 1
            return
        m = RX_CHROMIUM.search(text)
        if m:
            self.counts['chromium_stamped'] += 1
        self._emit_event(t, 'prefix', 'journal', 'guest-file', text)

    # ---- plain text (compositor, core ps5:, console misc) ---------------------------------------------------------

    def _plain(self, text, t, tsrc, src, source, clipped=False):
        for sib in self._sib_prefixes:
            if text.startswith(sib):
                self.sib_last[sib] = t
        mm = RX_LAPPED.match(text)
        if mm:
            self._lap(int(mm.group(1)), t, src)
            return
        if text.startswith('ps5: blk wlog '):
            self.counts['blk_wlog_lines'] += 1
            if not self.wlog.feed(text, t):
                self.counts['blk_wlog_undecodable'] += 1
            return
        for rx, cls in EVENT_RULES:
            if rx.search(text):
                self._emit_event(t, tsrc, cls, source, text)
                self._learn_facts(text)
                return
        fam = self.fams.lookup(text)
        if fam is not None:
            if fam.prefix in HOSTERR_FAMILIES:        # the detail and probe lines are series and also events (their text carries the part/offset/probe words)
                self._emit_event(t, tsrc, 'host-error', source, text)
                self.wlog.note_line(text, t)
            self._family_line(fam, text, t, src, source, clipped)
            return
        self._learn_facts(text)
        self._unmatched(text, source)

    def _unmatched(self, text, source):
        words = []
        for w in text.split(' ')[:5]:
            if '=' in w or re.match(r'^[0-9(#<\-:\[]|^0x', w):
                break
            words.append(w)
        k = f'{source}| ' + ' '.join(words)
        if k in self.unmatched or len(self.unmatched) < self._skel_cap:
            self.unmatched[k] += 1
        else:
            self.unmatched['<other>'] += 1

    def _lap(self, lost, t, src):
        self.counts['lap_notices'] += 1
        self.counts['lost_lines'] += lost
        if src == 0:
            self.laps.append(t)
        self._emit_event(t, 'prefix' if src == 0 else 'mirror', 'lap', 'compositor',
                         f'ps5log: client lapped, lost {lost} lines')

    def _learn_facts(self, text):
        f = self.facts
        if text.startswith('ps5: panicdiag: installed'):
            f['panicdiag_installed'] = True
        elif text.startswith('ps5: gpuhang: installed'):
            f['gpuhang_installed'] = True
        elif text.startswith('ps5: pf ') and ' priority=' in text:
            f.setdefault('pf_threads', []).append(text.split(' ')[2])
        elif 'compositor entry pid=' in text:
            f['entry_pid'] = int(re.search(r'pid=(\d+)', text).group(1))
        elif ' pf=' in text and ' lkl_vcpus=' in text:
            m = re.search(r' pf=(\S+)', text)
            f['cmdline_pf'] = m.group(1) if m else ''
            m = re.search(r' pf_targets=(\S*)', text)
            f['pf_targets'] = m.group(1) if m else ''
        elif 'Linux version ' in text and 'kernel_version' not in f:
            f['kernel_version'] = text[text.index('Linux version '):][:120]
        elif text.startswith('session: guest clock origin='):
            f['guest_clock_origin_ns'] = int(re.search(r'origin=(\d+)', text).group(1))

    # ---- families -------------------------------------------------------------------------------------------------

    def _tokens(self, rest, fam, clipped):
        """Yield (name, scope, raw_value) per token of the family body."""
        toks = [x for x in rest.split(' ') if x]
        if fam.label and toks:
            toks = toks[1:]
        if clipped and toks:
            toks = toks[:-1]
            self.counts['clipped_tail_dropped'] += 1
        scope = ''
        bare_i = 0
        for tok in toks:
            tok = tok.strip('(),;')
            if not tok:
                continue
            mb = re.fullmatch(r'(\w+)\[(\w+)=(\w+)\]', tok)
            ml = re.fullmatch(r'([^=\s]*<)=(\d+)', tok)
            if mb:
                scope = mb.group(1)
                yield mb.group(2), scope if fam.scoped else '', mb.group(3)
            elif ml:
                yield ml.group(1) + '=', scope if fam.scoped else '', ml.group(2)
            elif '=' in tok and not tok.startswith('='):
                name, _, val = tok.partition('=')
                yield name, scope if fam.scoped else '', val
            elif ':' in tok and RX_NUM.match(tok.rsplit(':', 1)[1].split('/')[0] or 'x'):
                name, _, val = tok.rpartition(':')
                yield name, scope if fam.scoped else '', val
            elif fam.bare and RX_NUM.match(tok) and bare_i < len(fam.bare):
                yield fam.bare[bare_i].name, '', tok
                bare_i += 1
            elif not RX_NUM.match(tok) and re.search(r'\w', tok):
                scope = tok
        return

    def _family_line(self, fam, text, t, src, source, clipped):
        rest = text[len(fam.prefix):].strip()
        keyparts = []
        seen = set()
        fields = []
        toks = list(self._tokens(rest, fam, clipped))
        if fam.label:
            lab = rest.split(' ', 1)[0] if rest else ''
            if lab and '=' not in lab.replace('<=', ''):
                keyparts.append(lab)
        for name, scope, val in toks:
            if name in fam.keys:
                keyparts.append(f'{name}={val}')
                continue
            fields.append((name, scope, val))
        key = ','.join(keyparts)
        n = 0
        izero = bool(fam.interval) and any(nm == fam.interval and num(v) == 0 for nm, _, v in fields)
        for name, scope, val in fields:
            spec = fam.fields.get(name)
            if spec is not None and izero and spec.unit == '%':
                self.counts['percent_fields_skipped_interval_zero'] += 1
                continue
            if spec is None:
                spec = fam.wildcard
            if spec is None:
                self.undeclared[(fam.prefix, name)] += 1
                spec = FAM.heuristic_field(name)
            elif spec.kind == '?':
                spec = FAM.heuristic_field(name)
                self.heur_fields[(fam.prefix, name)] += 1
            out_name = f'{scope}.{name}' if scope else name
            if out_name in seen:
                out_name = f'{out_name}#2'
            seen.add(out_name)
            if '/' in val:
                parts = val.split('/')
                if all(':' in p for p in parts):       # labelled pack 2d:139/blob:0
                    for pv in parts:
                        lab, _, vv = pv.partition(':')
                        v = num(vv)
                        cs = next((c for c in spec.packed if c.name == lab), None) or FAM.heuristic_field(lab)
                        if v is not None:
                            n += self._point(fam, key, f'{out_name}.{lab}', cs, v, t, src)
                    continue
                if spec.packed and len(parts) == len(spec.packed):
                    for cs, pv in zip(spec.packed, parts):
                        v = num(pv)
                        if v is not None:
                            n += self._point(fam, key, f'{out_name}.{cs.name}', cs, v, t, src)
                    continue
                for i, pv in enumerate(parts):
                    v = num(pv)
                    if v is not None:
                        n += self._point(fam, key, f'{out_name}.{i}', FAM.FieldSpec(str(i), spec.kind, spec.unit, spec.cyc), v, t, src)
                continue
            if ',' in val and re.fullmatch(r'-?\d+(,-?\d+)+', val):
                for i, pv in enumerate(val.split(',')):
                    n += self._point(fam, key, f'{out_name}.{i}', spec if not spec.packed else FAM.FieldSpec(str(i), 'histogram_bucket'), int(pv), t, src)
                continue
            v = num(val)
            if v is None:
                continue
            if spec.packed:     # scalar where a packed value is declared (e.g. lease: irq=<flags>)
                spec = FAM.FieldSpec(name, 'gauge', '', False)
            n += self._point(fam, key, out_name, spec, v, t, src)
        if n == 0 and not fields:
            self.text_only[fam.prefix] += 1
        self.counts['family_lines'] += 1
        self.counts['typed_lines'] += 1
        self._track(fam, key, text, t, src, dict((f[0], f[2]) for f in fields))
        if fam.prefix == 'ps5: gpipe cmd-clock':
            for name, scope, val in toks:
                if name == 'tsc_khz' and val.isdigit() and not self.tsc_hz:
                    self.tsc_hz = int(val) * 1000
                    self.facts['tsc_hz_text'] = self.tsc_hz

    def _point(self, fam, key, field, spec, v, t, src):
        i = self._series(fam.prefix, key, field, spec, fam.rule, fam.interval)
        if spec.cyc:
            hz = self.tsc_hz or getattr(self.clock, 'tsc_hz', 0)
            if hz:
                self._resolve_cyc()
                self.points.append((i, t, v / hz, src))
            else:
                self._pending_cyc.append((i, t, v, src))
        else:
            self.points.append((i, t, v, src))
        return 1

    # ---- guest-sample -----------------------------------------------------------------------------------------------

    _VM_GAUGE = re.compile(r'^nr_')

    def _sample(self, text, t, src):
        body = text[len('guest-sample '):]
        path, _, content = body.partition(' ')
        content = content.strip()
        fam = _SAMPLE_FAMILY
        key = path
        self.counts['records'] += 1
        n = 0
        if content == 'unreadable':
            self.counts['sample_unreadable'] += 1
        elif path.endswith('/loadavg'):
            p = content.split('=')
            if len(p) >= 5:
                for nm, v in zip(('load1', 'load5', 'load15'), p[:3]):
                    n += self._pt(fam, key, nm, 'gauge', '', float(v), t, src)
                run, _, tot = p[3].partition('/')
                n += self._pt(fam, key, 'runnable', 'gauge', '', int(run), t, src)
                n += self._pt(fam, key, 'tasks', 'gauge', '', int(tot), t, src)
                n += self._pt(fam, key, 'last_pid', 'gauge', '', int(p[4]), t, src)
        elif '/pressure/' in path:
            for tok in content.split(' '):
                p = tok.split('=')
                if len(p) < 3:
                    continue
                kind = p[0]
                for k, v in zip(p[1::2], p[2::2]):
                    nv = num(v)
                    if nv is None:
                        continue
                    if k == 'total':
                        n += self._pt(fam, key, f'{kind}.total', 'counter', 'us', nv, t, src)
                    else:
                        n += self._pt(fam, key, f'{kind}.{k}', 'gauge', '%', nv, t, src)
        elif path == '/proc/stat':
            p = content.split('=')
            names = ('user', 'nice', 'system', 'idle', 'iowait', 'irq', 'softirq', 'steal', 'guest', 'guest_nice')
            if p and p[0] == 'cpu':
                for nm, v in zip(names, p[1:]):
                    if v.isdigit():
                        n += self._pt(fam, key, nm, 'counter', 'jiffies', int(v), t, src)
        elif path.endswith('/buddyinfo'):
            for tok in content.split(' '):
                zone, _, vals = tok.rpartition('=')
                for o, v in enumerate(vals.split(',')):
                    if v.isdigit():
                        n += self._pt(fam, f'{key},{zone}', f'order{o}', 'histogram_bucket', 'blocks', int(v), t, src, gap_key=key)
        elif '/jbd2/' in path:
            n += self._jbd2(fam, key, content, t, src)
        else:
            n += self._sample_kv(fam, key, path, content, t, src)
        self._track(fam, key, text, t, src, {})
        if n == 0 and content != 'unreadable':
            self.unmatched['guest-sample| ' + path] += 1

    def _pt(self, fam, key, field, kind, unit, v, t, src, gap_key=None):
        spec = FAM.FieldSpec(field, kind, unit)
        i = self._series('guest-sample', key, field, spec, 'guestsample')
        self.points.append((i, t, v, src))
        return 1

    def _sample_kv(self, fam, key, path, content, t, src):
        n = 0
        toks = content.split(' ')
        group = ''
        for tok in toks:
            if '=' not in tok:
                continue
            name, _, val = tok.partition('=')
            if path.endswith('/pq') or path.endswith('/stages'):
                if val.startswith('n='):       # pq_anon_w=n=65520
                    group = name
                    nv = num(val[2:])
                    if nv is not None:
                        n += self._sp(key, f'{group}.n', 'counter', '', nv, t, src, False)
                    continue
                nv = num(val)
                if nv is not None and group:
                    n += self._sp(key, f'{group}.{name}', 'counter', 's', nv, t, src, True)   # cycles (inferred)
                continue
            if '=last=' in tok or (path.endswith('lkl_shmem') and '=' in val):
                head, _, rest = tok.partition('=')
                nv = num(rest.split('=')[0])
                if nv is not None:
                    n += self._sp(key, head, 'counter', '', nv, t, src, False)
                continue
            if val.endswith('k') and path.endswith('/meminfo'):
                nv = num(val[:-1])
                if nv is not None:
                    n += self._sp(key, name, 'gauge', 'KiB', nv, t, src, False)
                continue
            nv = num(val)
            if nv is None:
                continue
            if path.endswith('/vmstat'):
                kind = 'gauge' if name.startswith('nr_') else 'counter'
                unit = 'pages' if name.startswith('nr_') else ''
            elif path.endswith('/meminfo'):
                kind, unit = 'gauge', 'KiB'
            else:
                kind, unit = 'counter', ''
            n += self._sp(key, name, kind, unit, nv, t, src, False)
        return n

    def _sp(self, key, field, kind, unit, v, t, src, cyc):
        spec = FAM.FieldSpec(field, kind, unit, False)
        i = self._series('guest-sample', key, field, spec, 'guestsample')
        if cyc:
            hz = self.tsc_hz or getattr(self.clock, 'tsc_hz', 0)
            if hz:
                self._resolve_cyc()
                self.points.append((i, t, v / hz, src))
            else:
                self._pending_cyc.append((i, t, v, src))
        else:
            self.points.append((i, t, v, src))
        return 1

    _JBD = [(re.compile(r'^(\d+)=transactions=\((\d+)=requested\)'), None),
            (re.compile(r'^=?(\d+)(ms|us)=(.*)$'), None)]

    def _jbd2(self, fam, key, content, t, src):
        n = 0
        m = re.match(r'^(\d+)=transactions=\((\d+)=requested\)', content)
        if m:
            n += self._pt(fam, key, 'transactions', 'counter', '', int(m.group(1)), t, src)
            n += self._pt(fam, key, 'requested', 'counter', '', int(m.group(2)), t, src)
            return n
        m = re.match(r'^=?(\d+)(ms|us)=(.*)$', content)
        if m:
            nm = m.group(3).replace('=', '_')
            n += self._pt(fam, key, nm, 'gauge', m.group(2), int(m.group(1)), t, src)
            return n
        m = re.match(r'^=?(\d+)=(.*)$', content)
        if m:
            n += self._pt(fam, key, m.group(2).replace('=', '_'), 'gauge', '', int(m.group(1)), t, src)
        return n

    # ---- gap tracking -----------------------------------------------------------------------------------------------

    def _track(self, fam, key, text, t, src, rawfields):
        if fam is _SAMPLE_FAMILY:
            rule = FAM.RULES['guestsample']
            fid = 'guest-sample'
        else:
            rule = FAM.RULES.get(fam.rule)
            fid = fam.prefix
        if rule is None or rule.kind == 'none':
            return
        tk = (fid, key)
        if src == 1:
            self._recover(tk, rule, rawfields, t)
            return
        st = self.trackers.get(tk)
        if rule.kind in ('periodic', 'gated'):
            if st is not None:
                d = (t - st[0]) / NS
                if d > rule.jitter * rule.period_s:
                    missing = max(1, round(d / rule.period_s) - 1)
                    self._new_gap(tk, rule, st[0], t, [(None, None)] * missing)
            if st is None or t >= st[0]:
                self.trackers[tk] = [t, 0]
        elif rule.kind == 'every_n':
            c = rawfields.get('count')
            c = int(c) if c is not None and c.isdigit() else None
            if c is None:
                return
            if st is not None and c > st[1]:
                steps = []
                s = st[1] + rule.n - (st[1] % rule.n) if st[1] % rule.n else st[1] + rule.n
                while s < c:
                    if rule.except_multiple and s % rule.except_multiple == 0:
                        steps.append((s, 'by-design'))
                    elif rule.first and s == 1:
                        pass
                    else:
                        steps.append((s, None))
                    s += rule.n
                if steps:
                    self._new_gap(tk, rule, st[0], t, steps)
            if st is None or c > st[1]:
                self.trackers[tk] = [t, c]

    def _new_gap(self, tk, rule, t0, t1, steps):
        lap = self._lap_between(t0, t1)
        sib = None
        if rule.kind == 'gated' and rule.sibling:
            sl = self.sib_last.get(rule.sibling)
            sib = sl is not None and t0 < sl < t1
        out = []
        for c, cls in steps:
            if cls is None:
                cls = 'lap-lost' if lap else ('by-design' if sib else 'producer-gap')
            out.append([c, cls, False])
        g = dict(family=tk[0], key=tk[1], t0=t0, t1=t1, steps=out, rule=rule.id, lap=lap)
        self.gaps.append(g)
        self.gap_index[tk].append(g)

    def _lap_between(self, t0, t1):
        i = bisect.bisect_left(self.laps, t0)
        return i < len(self.laps) and self.laps[i] <= t1

    def _recover(self, tk, rule, rawfields, t):
        gl = self.gap_index.get(tk)
        if not gl:
            return
        if rule.kind == 'every_n':
            c = rawfields.get('count')
            if c is None or not c.isdigit():
                return
            c = int(c)
            for g in gl:
                for s in g['steps']:
                    if s[0] == c and not s[2]:
                        s[2] = True
                        return
        else:
            for g in gl:
                if g['t0'] < t < g['t1']:
                    for s in g['steps']:
                        if not s[2]:
                            s[2] = True
                            return

    # ---- finish -----------------------------------------------------------------------------------------------------

    def gap_summary(self):
        """{(family, class): [missing, recovered]} over all gaps."""
        out = defaultdict(lambda: [0, 0])
        for g in self.gaps:
            for _, cls, rec in g['steps']:
                o = out[(g['family'], cls)]
                o[0] += 1
                o[1] += 1 if rec else 0
        return dict(out)

    def finish(self):
        self._align(True)
        self.counts['clip_artifact_lines'] = self.counts['spliced_lines'] + self.counts['clipped_lines']
        self._resolve_cyc()
        pending = len(self._pending_cyc)
        if pending:
            self.counts['cycles_points_without_tsc_rate'] = pending
        cov = self.fams.coverage()
        return dict(
            counts=dict(self.counts),
            series=len(self.rows),
            gaps=[(k, v) for k, v in sorted(self.gap_summary().items())],
            unmatched=self.unmatched.most_common(),
            text_only=dict(self.text_only),
            undeclared_fields=dict(self.undeclared),
            heuristic_fields=dict(self.heur_fields),
            families=cov,
            tsc_hz=self.tsc_hz,
        )


_SAMPLE_FAMILY = FAM.Family(prefix='guest-sample', rule='guestsample', origin='checked',
                            src='compositor/src/session_ps5.c guest_sample awk (guest_log_polls % 10)')


def manager_event(line):
    """Classify a manager (logs-9645) line: returns (class, text) or None.  Used by ingest for launch/session-end/errors."""
    m = re.search(r'BigApp child=(\d+) (parent=\d+; attaching before exec)', line)
    if m:
        return 'launch', line
    if re.search(r'BigApp child=\d+ (injecting ELF|stopped at exec)', line):
        return None
    if re.search(r'(?i)\b(error|failed|failure|refused|abort|timeout|exception)\b', line):
        return 'manager-error', line
    if re.search(r'BigApp child=\d+ (exited|exit|killed|signal|terminated)|child .* (exited|killed)', line):
        return 'session-end', line
    return None
