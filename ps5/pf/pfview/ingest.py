"""Stream one session's compositor text and its mirror through the decoders into a store.

Per session:
  1. pre-pass: collect the `pf core|comp clock` lines (main range + mirror range) and build the
     anchor clock the text parser needs from the first line on;
  2. main stream, in file order: `pf`/`pfb` lines -> records.WindowAssembler, every other line ->
     text.TextParser; mirror records are merged in by prefix and their pf lines go to the assembler
     (headers, base=, lap notices the main copy lost);
  3. mirror pass for the text parser (it needs every main line before the first mirror line);
  4. finalize: flush, meta, atomic rename.
"""

import binascii
import json
import os
import re
import resource
import sys
import time

from . import provenance, sessions, store

CHUNK = 1 << 23
DRAIN_EVERY = 5000          # lines between decoder drains
LEGACY_TAGS = ('compositor', 'guest-process', 'guest-console', 'guest-gpu')
LAP_RE = re.compile(r'client lapped, lost (\d+) lines')
HCPU_FIRST_SET = re.compile(r'^pf hcpu first set\b')
HCPU_START_RC = re.compile(r'^pf hcpu start\b.*\brc=(-?\d+)')
HCPU_STOPPED = re.compile(r'^pf hcpu stopped errno=(-?\d+)')
MIRROR_BODY = re.compile(rb'^\[(\d+) ms\] ([\w-]+) (\w+): (.*)$', re.S)
CLOCK_NEEDLE = b' clock w='
CLOCK_LINE = re.compile(r'pf (?:core|comp) clock w=\d+ ')


class LineReader:
    """Chunked line iterator over a byte range; `consumed` is the end of the last whole line."""

    def __init__(self, path, lo, hi, drop_partial_tail=False):
        self.path, self.lo, self.hi = path, lo, hi
        self.drop_partial_tail = drop_partial_tail
        self.consumed = lo

    def __iter__(self):
        pos = self.lo
        carry = b''
        with open(self.path, 'rb') as f:
            f.seek(pos)
            while pos < self.hi:
                data = f.read(min(CHUNK, self.hi - pos))
                if not data:
                    break
                pos += len(data)
                if carry:
                    data = carry + data
                parts = data.split(b'\n')
                carry = parts.pop()
                self.consumed = pos - len(carry)
                yield from parts
        if carry:
            if self.drop_partial_tail:
                self.consumed = pos - len(carry)
            else:
                self.consumed = pos
                yield carry


def mirror_items(path, lo, hi, wall_offset_ms, drop_partial_tail, reader_out=None):
    """Yield (prefix_ms, tag, level, body) for each decoded mirror text record."""
    reader = LineReader(path, lo, hi, drop_partial_tail)
    if reader_out is not None:
        reader_out.append(reader)
    decode = sessions.decode_mirror_line
    for line in reader:
        if b'sys-buf' not in line:
            continue
        dec = decode(line)
        if not dec:
            continue
        m = MIRROR_BODY.match(dec[2])
        if not m:
            continue
        yield (int(m.group(1)) - wall_offset_ms, m.group(2).decode('ascii', 'replace'),
               m.group(3).decode('ascii', 'replace'),
               m.group(4).decode('utf-8', 'replace').rstrip('\n'))


def find_lines(path, needle, lo, hi, decode):
    """All lines of [lo, hi) containing `needle` (bytes), passed through decode(line) -> str|None."""
    out = []
    last_start = -1
    with open(path, 'rb') as f:
        for hit in sessions.iter_hits(path, needle, lo, hi):
            start, end, line = sessions.line_at(f, hit, lo)
            if start == last_start:
                continue
            last_start = start
            text = decode(line)
            if text is not None:
                out.append(text)
    return out


def _plain_clock_line(line):
    text = line.decode('latin-1')
    return text if CLOCK_LINE.search(text) else None


def _mirror_clock_line(line):
    dec = sessions.decode_mirror_line(line)
    if not dec:
        return None
    text = dec[2].decode('latin-1')
    return text if CLOCK_LINE.search(text) else None


def clock_lines(sess):
    """Raw `pf core clock` / `pf comp clock` lines of the session (main and mirror copies)."""
    lines = find_lines(sess.main_path, CLOCK_NEEDLE, sess.main_lo, sess.main_hi, _plain_clock_line)
    if sess.kind != 'legacy' and sess.mirror_path:
        lines += find_lines(sess.mirror_path, binascii.hexlify(CLOCK_NEEDLE), sess.mirror_lo,
                            sess.mirror_hi, _mirror_clock_line)
    return lines


class Hcpu:
    def __init__(self):
        self.first_set = False
        self.start_rc = None
        self.stopped_errno = None

    def note(self, rest):
        if HCPU_FIRST_SET.match(rest):
            self.first_set = True
            return
        m = HCPU_START_RC.match(rest)
        if m:
            self.start_rc = int(m.group(1))
            return
        m = HCPU_STOPPED.match(rest)
        if m:
            self.stopped_errno = int(m.group(1))

    def as_dict(self):
        return {'first_set': self.first_set, 'start_rc': self.start_rc,
                'stopped_errno': self.stopped_errno}


class Pump:
    """Routes lines to the window assembler and the text parser and drains them into a writer."""

    def __init__(self, asm, tp, writer, kinds):
        self.asm, self.tp, self.writer = asm, tp, writer
        self.kind_names = {layer: dict(by) for layer, by in kinds[1].items()}
        self.hcpu = Hcpu()
        self.layers_seen = set()
        self.families = set()
        self.windows = 0
        self.lines = 0
        self.lap_lines = 0
        self.last_prefix = 0
        self.layer_names = store.LAYER_NAMES

    # -- main copy -------------------------------------------------------
    def main_pf(self, prefix, rest):
        """rest: bytes of a pf/pfb line (tag stripped)."""
        if rest[:8] == b'pf hcpu ':
            self.hcpu.note(rest.decode('latin-1'))
        self.asm.feed_line('main', prefix, rest)

    def main_text(self, prefix, rest):
        if prefix is not None:
            self.last_prefix = prefix
        if 'client lapped' in rest:
            m = LAP_RE.search(rest)
            if m:
                self.asm.note_lap(self.last_prefix, int(m.group(1)))
                self.lap_lines += 1
        self.tp.feed_line('main', prefix, rest)

    # -- mirror copy -----------------------------------------------------
    def mirror_for_records(self, item):
        prefix, tag, level, body = item
        if body.startswith(('pf ', 'pfb ')):
            if body.startswith('pf hcpu '):
                self.hcpu.note(body)
            self.asm.feed_line('mirror', prefix, body)
        elif 'client lapped' in body:
            m = LAP_RE.search(body)
            if m:
                self.asm.note_lap(prefix, int(m.group(1)))

    def mirror_for_text(self, item):
        prefix, tag, level, body = item
        if not body.startswith(('pf ', 'pfb ')):
            self.tp.feed_line('mirror', prefix, f'{tag} {level}: {body}')

    # -- output ----------------------------------------------------------
    def drain(self):
        writer = self.writer
        for win_key, layer_rows, window_rows, identity_rows in self.asm.completed():
            if win_key is not None:
                writer.add_window(win_key, layer_rows, window_rows)
                self.windows += 1
                self._note_layers(layer_rows)
            if identity_rows:
                writer.add_identity(identity_rows)
        writer.add_points(self.tp.drain_points())
        writer.add_events((t, ts, cls, src, store.tsv_unescape(text))
                          for t, ts, cls, src, text in self.tp.drain_events())

    def _note_layers(self, rows):
        layers = rows['layer']
        if not len(layers):
            return
        for layer, kind in set(zip(layers, rows['kind'])):
            if layer >= len(self.layer_names):
                continue
            name = self.layer_names[layer]
            self.layers_seen.add(name)
            kname = self.kind_names.get(name, {}).get(kind)
            if kname:
                fam = provenance.kind_family(kname)
                if fam:
                    self.families.add(fam)


def run_main_stream(pump, reader, mirror_iter):
    """Main lines in file order; mirror records interleaved by prefix for the assembler."""
    last = 0
    pending = next(mirror_iter, None)
    n = 0
    main_pf, main_text, mirror_rec = pump.main_pf, pump.main_text, pump.mirror_for_records
    for line in reader:
        stamped = line[:1] == b'['
        if stamped:
            e = line.find(b' ms] ', 1, 24)
            if e > 0:
                last = int(line[1:e])
                rest = line[e + 5:]
            else:
                stamped = False
                rest = line
        else:
            rest = line
        if rest.startswith(b'ps5wl-compositor: '):
            rest = rest[18:]
        while pending is not None and pending[0] <= last:
            mirror_rec(pending)
            pending = next(mirror_iter, None)
        if rest[:3] == b'pf ' or rest[:4] == b'pfb ':
            main_pf(last, rest)
        elif rest:
            main_text(last if stamped else None, rest.decode('utf-8', 'replace'))
        n += 1
        if n % DRAIN_EVERY == 0:
            pump.drain()
    while pending is not None:
        mirror_rec(pending)
        pending = next(mirror_iter, None)
    pump.lines += n
    return last


def run_legacy_stream(pump, pf_path, mgr_path, wall_offset_ms):
    """Legacy: pf.log carries pf lines (no prefix); manager-ws.log carries JSON log records.

    Text prefixes are the record's wall ms minus the wall-minus-mono offset, i.e. compositor ms.
    """
    reader = LineReader(pf_path, 0, os.path.getsize(pf_path))
    clock_ms = 0
    n = 0
    for line in reader:
        rest = line
        if rest[:3] == b'pf ' and rest[3:7] in (b'comp', b'gpud') and b' win ' in rest[:16]:
            m = re.search(rb' t0=(\d+)', rest)
            if m:
                clock_ms = max(clock_ms, int(m.group(1)) // 1_000_000)
        if rest[:3] == b'pf ' or rest[:4] == b'pfb ':
            pump.main_pf(clock_ms, rest)
        n += 1
        if n % DRAIN_EVERY == 0:
            pump.drain()
    if mgr_path and os.path.isfile(mgr_path):
        for line in LineReader(mgr_path, 0, os.path.getsize(mgr_path)):
            if not line.startswith(b'{'):
                continue
            try:
                d = json.loads(line)
            except ValueError:
                continue
            text = d.get('text', '')
            if text.startswith(('pf ', 'pfb ')):
                continue
            prefix = d['ms'] - wall_offset_ms
            source = d.get('source', '')
            if source in LEGACY_TAGS:
                pump.main_text(prefix, text)
            else:
                pump.main_text(prefix, f'{source} {d.get("level", "info")}: {text}')
            n += 1
            if n % DRAIN_EVERY == 0:
                pump.drain()
    pump.lines += n


def comp_ms_to_guest_ns(clock, ms):
    return int(clock.comp_ms_to_guest_ns(ms))


def session_events(info, sess, clock):
    """Manager-side and session-boundary events, in guest ns."""
    out = []

    def conv(ms):
        return comp_ms_to_guest_ns(clock, ms)

    if sess.launch:
        b = sess.bundle or {}
        out.append((conv(sess.launch['prefix_ms']), 'prefix', 'launch', 'manager',
                    'BigApp child=%d launched; bundle launcher=%s kernel=%s frontend=%s verified=%s' % (
                        sess.entry_pid, b.get('launcher'), b.get('kernel'), b.get('frontend'),
                        b.get('verified'))))
        mlog = info.manager
        nxt = [l['order'] for l in mlog.launches if l['order'] > sess.launch['order']]
        hi = min(nxt) if nxt else 1 << 60
        for prefix, order, text, _ in mlog.errors:
            if sess.launch['order'] < order < hi:
                out.append((conv(prefix), 'prefix', 'manager-error', 'manager', text))
        for prefix, order, text, _ in mlog.hosterr_maps:
            if sess.launch['order'] < order < hi:
                out.append((conv(prefix), 'prefix', 'hosterr-map', 'manager', text))
    out.append((conv(sess.end_prefix_ms_lo), 'prefix', 'session-end', 'ingest',
                '%s; %s' % (sess.end_class, '; '.join(sess.end_evidence) or 'no end evidence')))
    return out


def session_hosterr_maps(info, sess):
    """The manager's `hosterr-map` lines of one session: [(prefix_ms, text)]."""
    if not sess.launch:
        return []
    mlog = info.manager
    nxt = [l['order'] for l in mlog.launches if l['order'] > sess.launch['order']]
    hi = min(nxt) if nxt else 1 << 60
    return [(prefix, text) for prefix, order, text, _ in mlog.hosterr_maps if sess.launch['order'] < order < hi]


def load_kinds(bundle, cache_dir):
    if not bundle or not bundle.get('kernel') or not bundle.get('frontend'):
        raise LookupError('session has no bound bundle; cannot choose the kind headers')
    snap = provenance.load_snapshot(bundle['kernel'], bundle['frontend'], cache_dir)
    return snap, provenance.read_kinds_from_snapshot(snap)


def store_is_current(path, sess):
    try:
        st = store.Store(path)
    except (OSError, ValueError):
        return False
    m = st.meta
    marks = m.get('watermarks', {})
    return (m.get('end_class') != 'open' and sess.end_class != 'open'
            and marks.get('logs9530') == sess.main_hi and marks.get('mirror') == sess.mirror_hi)


def peak_rss_mb():
    return resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024.0


def ingest_session(info, sess, out_root, cache_dir, force=False, log=print):
    from . import records, text
    final = os.path.join(out_root, info.run_name, sess.session_id)
    if not force and store_is_current(final, sess):
        log(f'{sess.session_id}: store is current, skipped')
        return final, None
    t_start = time.time()
    snap, kinds = load_kinds(sess.bundle, cache_dir)
    anchor_clock = text.AnchorClock.from_pf_lines(clock_lines(sess))
    asm = records.WindowAssembler(kinds, None)
    asm.boot = sess.boot_index
    tp = text.TextParser(clock=anchor_clock)
    writer = store.StoreWriter(out_root, info.run_name, sess.session_id)
    pump = Pump(asm, tp, writer, kinds)
    mirror_readers = []
    try:
        if sess.kind == 'legacy':
            run_legacy_stream(pump, sess.main_path, sess.mirror_path,
                              (sess.legacy or {}).get('wall_offset_ms') or 0)
            last_prefix = sess.end_prefix_ms_hi or 0
            main_consumed = sess.main_hi
            mirror_consumed = sess.mirror_hi
        else:
            is_last = sess.index == len(info.sessions) - 1
            has_mirror = bool(sess.mirror_path) and sess.wall_offset_ms is not None
            reader = LineReader(sess.main_path, sess.main_lo, sess.main_hi, drop_partial_tail=is_last)
            mirror_iter = (mirror_items(sess.mirror_path, sess.mirror_lo, sess.mirror_hi,
                                        sess.wall_offset_ms, is_last, mirror_readers)
                           if has_mirror else iter(()))
            last_prefix = run_main_stream(pump, reader, mirror_iter)
            main_consumed = reader.consumed
            mirror_consumed = mirror_readers[0].consumed if mirror_readers else sess.mirror_hi
            pump.drain()
            if has_mirror:           # text parser: all main lines are in, now the mirror copy
                n = 0
                for item in mirror_items(sess.mirror_path, sess.mirror_lo, sess.mirror_hi,
                                         sess.wall_offset_ms, is_last):
                    pump.mirror_for_text(item)
                    n += 1
                    if n % DRAIN_EVERY == 0:
                        pump.drain()
        pump.drain()
        asm.flush(max(last_prefix, sess.end_prefix_ms_hi or 0))
        pump.drain()
        report = tp.finish()
        pump.drain()
        writer.add_events(session_events(info, sess, anchor_clock))
        for prefix, text in session_hosterr_maps(info, sess):      # the host part file's hole/mapped state joins the same block's write history
            tp.wlog.note_line(text, comp_ms_to_guest_ns(anchor_clock, prefix), 'hosterr-map')
        blk_wlog = tp.wlog.summary()
        writer.set_series_table(tp.series_table())
        facts = dict(tp.facts)
        counts = dict(tp.counts)
        capability = provenance.capability(facts, pump.layers_seen, pump.families,
                                           pump.hcpu.as_dict(), sess.venus_profile)
        bundle = dict(sess.bundle or {})
        bundle['kernel_commit'] = snap.get('kernel_commit')
        bundle['frontend_commit'] = snap.get('frontend_commit')
        bundle.pop('launch_prefix_ms', None)
        for key in ('launcher', 'kernel', 'loader', 'frontend', 'images', 'blob_sha',
                    'compositor_sha', 'verified'):
            bundle.setdefault(key, None)
        clock = asm.clock
        meta = {
            'run': info.run_name, 'session_id': sess.session_id, 'boot_index': sess.boot_index,
            'entry_pid': sess.entry_pid, 'entry_prefix_ms': sess.entry_prefix_ms,
            'end_prefix_ms_lo': sess.end_prefix_ms_lo, 'end_prefix_ms_hi': sess.end_prefix_ms_hi,
            'end_class': sess.end_class,
            'bundle': bundle, 'capability': capability,
            'clock': {'anchors': [list(a) for a in clock.anchors], 'tsc_hz': clock.tsc_hz},
            'sources': {
                'kind': sess.kind,
                'main': {'path': sess.main_path, 'lo': sess.main_lo, 'hi': sess.main_hi,
                         'consumed': main_consumed},
                'mirror': {'path': sess.mirror_path, 'lo': sess.mirror_lo, 'hi': sess.mirror_hi,
                           'consumed': mirror_consumed, 'wall_offset_ms': sess.wall_offset_ms},
                'manager': info.manager_path,
                'end_evidence': sess.end_evidence, 'notes': sess.notes,
                'text_report': {k: report.get(k) for k in ('counts', 'series', 'gaps', 'tsc_hz')},
                'records_stats': dict(asm.stats),
                'lap_lines': pump.lap_lines, 'lines': pump.lines,
                'ingest': {'seconds': round(time.time() - t_start, 1),
                           'peak_rss_mb': round(peak_rss_mb(), 1)},
            },
            'counts': {'lap_notices': counts.get('lap_notices', 0) or pump.lap_lines,
                       'lost_lines': counts.get('lost_lines', 0)},
            'blk_wlog': blk_wlog,
            'watermarks': {'logs9530': main_consumed, 'mirror': mirror_consumed},
        }
        records_written = writer.records
        path = writer.finalize(meta, provenance.kinds_json(kinds), asm.strings)
    except BaseException:
        writer.abort()
        raise
    stats = {'records': records_written, 'seconds': time.time() - t_start,
             'peak_rss_mb': peak_rss_mb(), 'windows': pump.windows,
             'bytes': store.Store(path).disk_bytes()}
    return path, stats


def select_sessions(info, wanted):
    if not wanted:
        return list(info.sessions)
    out = []
    for w in wanted:
        hits = [s for s in info.sessions if s.session_id == w]
        if not hits and w.isdigit():
            hits = [s for s in info.sessions if s.entry_pid == int(w)]
            if len(hits) > 1:
                raise SystemExit(f'pid {w} matches {len(hits)} sessions: '
                                 + ', '.join(s.session_id for s in hits) + '; use the session id')
        if not hits:
            raise SystemExit(f'no session {w!r}; have: ' + ', '.join(s.session_id for s in info.sessions))
        out.extend(h for h in hits if h not in out)
    return out


def run(args):
    cache = args.cache or os.environ.get('PFVIEW_CACHE') or os.path.join(
        os.path.dirname(os.path.abspath(args.out)), 'cache')
    info = sessions.analyze_run(args.run_dir, cache)
    status = 0
    for sess in select_sessions(info, args.session):
        try:
            path, stats = ingest_session(info, sess, args.out, cache, args.force)
        except LookupError as e:
            print(f'{sess.session_id}: {e}', file=sys.stderr)
            status = 1
            continue
        if stats:
            rec = max(stats['records'], 1)
            print(f'{sess.session_id}: {stats["records"]} records, {stats["windows"]} windows, '
                  f'{stats["bytes"]} bytes ({stats["bytes"] / rec:.2f} B/record), '
                  f'{stats["seconds"]:.1f} s, peak RSS {stats["peak_rss_mb"]:.0f} MB -> {path}')
    return status
