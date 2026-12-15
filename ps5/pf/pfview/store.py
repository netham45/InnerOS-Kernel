"""Per-session store: streaming writer and lazy reader (schema 1).

Layout under <root>/<run>/<session_id>/ (see the phase-1 store contract):
  meta.json windows.tsv kinds.json strings.json identity.tsv events.tsv
  rec/seg-NNNNN/{win.u32,layer.u8,kind.u16,t.i64,dur.i64,tid.u32,a.u64,b.u64,c.u64,
                 tgid.u32,comm.u32,ident.u8,seg.json}
  series/{series.tsv,points.i32,points_t.i64,points_v.f64,points_src.u8}

Every column file is a zlib stream of a little-endian `array` of that type.
The writer builds <session_id>.tmp and renames it into place on finalize, so a
reader never sees a half-written store.

ident.u8: 0 exact, 1 inferred, 2 ambiguous, 3 not-thread-attributable, 4 unresolved.
"""

import json
import operator
import os
import shutil
import sys
import zlib
from array import array
from itertools import islice

from . import SCHEMA

# (name, array typecode, file extension)
REC_COLUMNS = (
    ('win', 'I', 'u32'), ('layer', 'B', 'u8'), ('kind', 'H', 'u16'),
    ('t', 'q', 'i64'), ('dur', 'q', 'i64'), ('tid', 'I', 'u32'),
    ('a', 'Q', 'u64'), ('b', 'Q', 'u64'), ('c', 'Q', 'u64'),
    ('tgid', 'I', 'u32'), ('comm', 'I', 'u32'), ('ident', 'B', 'u8'),
)
REC_TYPES = {name: code for name, code, _ in REC_COLUMNS}
REC_EXT = {name: ext for name, _, ext in REC_COLUMNS}
SERIES_COLUMNS = (('id', 'i', 'i32', 'points.i32'), ('t', 'q', 'i64', 'points_t.i64'),
                  ('v', 'd', 'f64', 'points_v.f64'), ('src', 'B', 'u8', 'points_src.u8'))
WINDOW_COLUMNS = ('win', 'layer', 't0_guest_ns', 't1_guest_ns', 'declared', 'received',
                  'dropped', 'orphans', 'sampled', 'thinned', 'stretched',
                  'sampler_overruns', 'state')
IDENTITY_COLUMNS = ('btid', 'gtid', 'tgid', 'comm', 'win_from', 'win_to', 'source')
SERIES_TABLE_COLUMNS = ('series_id', 'family', 'key', 'field', 'kind', 'unit', 'emission_rule')
EVENT_COLUMNS = ('t_guest_ns', 't_source', 'class', 'source', 'text')
LAYER_NAMES = ('core', 'gpud', 'comp')
WINDOWS_PER_SEGMENT = 64
SEGMENT_SLACK = 16
ZLEVEL = 6

_ITEMSIZE = {'I': 4, 'B': 1, 'H': 2, 'q': 8, 'Q': 8, 'i': 4, 'd': 8}
for _c, _n in _ITEMSIZE.items():
    assert array(_c).itemsize == _n, f'array typecode {_c} is not {_n} bytes here'
_BIG = sys.byteorder == 'big'


def tsv_escape(value):
    text = value if isinstance(value, str) else str(value)
    if '\\' in text or '\t' in text or '\n' in text or '\r' in text:
        text = (text.replace('\\', '\\\\').replace('\t', '\\t')
                .replace('\n', '\\n').replace('\r', '\\r'))
    return text


def tsv_unescape(text):
    if '\\' not in text:
        return text
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == '\\' and i + 1 < n:
            nxt = text[i + 1]
            out.append({'t': '\t', 'n': '\n', 'r': '\r', '\\': '\\'}.get(nxt, '\\' + nxt))
            i += 2
        else:
            out.append(ch)
            i += 1
    return ''.join(out)


def _tsv_line(values):
    return '\t'.join(tsv_escape(v) for v in values) + '\n'


def dump_array(path, arr, level=ZLEVEL):
    if _BIG:
        arr = array(arr.typecode, arr)
        arr.byteswap()
    with open(path, 'wb') as f:
        f.write(zlib.compress(arr.tobytes(), level))


def load_array(path, typecode):
    with open(path, 'rb') as f:
        raw = zlib.decompress(f.read())
    arr = array(typecode)
    arr.frombytes(raw)
    if _BIG:
        arr.byteswap()
    return arr


class _ZStream:
    """Append-only zlib stream for one column file."""

    def __init__(self, path, typecode, level=ZLEVEL):
        self.f = open(path, 'wb')
        self.z = zlib.compressobj(level)
        self.typecode = typecode
        self.raw = 0

    def write(self, arr):
        if not len(arr):
            return
        if _BIG:
            arr = array(arr.typecode, arr)
            arr.byteswap()
        data = arr.tobytes()
        self.raw += len(data)
        self.f.write(self.z.compress(data))

    def close(self):
        self.f.write(self.z.flush())
        self.f.close()


def _sorted_by(col_t):
    """Permutation sorting rows by t, or None when already sorted."""
    if not any(map(operator.gt, col_t, islice(col_t, 1, None))):
        return None
    return sorted(range(len(col_t)), key=col_t.__getitem__)


class StoreWriter:
    """Streams one session into <root>/<run>/<session_id>.tmp, then renames it."""

    def __init__(self, root, run, session_id):
        self.root = root
        self.run = run
        self.session_id = session_id
        self.final = os.path.join(root, run, session_id)
        self.tmp = self.final + '.tmp'
        if os.path.exists(self.tmp):
            shutil.rmtree(self.tmp)
        os.makedirs(os.path.join(self.tmp, 'rec'))
        os.makedirs(os.path.join(self.tmp, 'series'))
        self._stage = []                 # [(wid, layer_rows)]
        self._segments = 0
        self._records = 0
        self._windows = []               # window rows, written sorted at finalize
        self._window_ids = set()
        self._identity = {}              # key -> [win_from, win_to]
        self._events = []                # (t, line)
        self._series_rows = []
        self._points = 0
        self._streams = {}
        self._closed = False

    # -- records ---------------------------------------------------------
    def add_window(self, win_key, layer_rows, window_rows):
        wid = win_key[1] if isinstance(win_key, tuple) else win_key
        self._windows.extend(tuple(r) for r in window_rows)
        self._window_ids.add(wid)
        if len(layer_rows['win']):
            self._stage.append((wid, layer_rows))
        if len(self._stage) >= WINDOWS_PER_SEGMENT + SEGMENT_SLACK:
            self._flush_segments(final=False)

    def _flush_segments(self, final):
        self._stage.sort(key=lambda item: item[0])
        while len(self._stage) >= WINDOWS_PER_SEGMENT or (final and self._stage):
            batch = self._stage[:WINDOWS_PER_SEGMENT]
            del self._stage[:WINDOWS_PER_SEGMENT]
            self._write_segment(batch)

    def _write_segment(self, batch):
        cols = {name: array(code) for name, code, _ in REC_COLUMNS}
        for _, rows in batch:
            for name in cols:
                cols[name].extend(rows[name])
        n = len(cols['win'])
        perm = _sorted_by(cols['t'])
        if perm is not None:
            getter = operator.itemgetter(*perm) if n > 1 else None
            for name, code, _ in REC_COLUMNS:
                cols[name] = array(code, getter(cols[name]))
        seg = os.path.join(self.tmp, 'rec', 'seg-%05d' % self._segments)
        os.makedirs(seg)
        for name, code, ext in REC_COLUMNS:
            dump_array(os.path.join(seg, f'{name}.{ext}'), cols[name])
        wins = [wid for wid, _ in batch]
        with open(os.path.join(seg, 'seg.json'), 'w') as f:
            json.dump({'win_lo': min(wins), 'win_hi': max(wins), 'rows': n}, f)
        self._segments += 1
        self._records += n

    # -- identity --------------------------------------------------------
    def add_identity(self, rows):
        """rows: (btid, gtid, tgid, comm, win_from, win_to, source); merges adjacent windows."""
        for btid, gtid, tgid, comm, lo, hi, source in rows:
            key = (btid, gtid, tgid, comm, source)
            cur = self._identity.get(key)
            if cur is None:
                self._identity[key] = [[lo, hi]]
                continue
            last = cur[-1]
            if lo <= last[1] + 1:
                if hi > last[1]:
                    last[1] = hi
                if lo < last[0]:
                    last[0] = lo
            else:
                cur.append([lo, hi])

    # -- events ----------------------------------------------------------
    def add_events(self, rows):
        for row in rows:
            self._events.append((row[0], _tsv_line(row)))

    # -- series ----------------------------------------------------------
    def set_series_table(self, rows):
        self._series_rows = [tuple(r) for r in rows]

    def add_points(self, rows):
        """rows: iterable of (series_id, t_guest_ns, value, src)."""
        ids, ts, vs, srcs = array('i'), array('q'), array('d'), array('B')
        for sid, t, v, src in rows:
            ids.append(sid)
            ts.append(t)
            vs.append(v)
            srcs.append(src)
        if not ids:
            return
        if not self._streams:
            for key, code, ext, fname in SERIES_COLUMNS:
                self._streams[key] = _ZStream(os.path.join(self.tmp, 'series', fname), code)
        self._streams['id'].write(ids)
        self._streams['t'].write(ts)
        self._streams['v'].write(vs)
        self._streams['src'].write(srcs)
        self._points += len(ids)

    # -- finalize --------------------------------------------------------
    @property
    def records(self):
        return self._records + sum(len(r['win']) for _, r in self._stage)

    def finalize(self, meta, kinds, strings):
        self._flush_segments(final=True)
        for key, code, ext, fname in SERIES_COLUMNS:
            if key not in self._streams:
                self._streams[key] = _ZStream(os.path.join(self.tmp, 'series', fname), code)
            self._streams[key].close()
        tmp = self.tmp
        with open(os.path.join(tmp, 'windows.tsv'), 'w') as f:
            f.write(_tsv_line(WINDOW_COLUMNS))
            for row in sorted(self._windows, key=lambda r: (int(r[0]), str(r[1]))):
                f.write(_tsv_line(row))
        with open(os.path.join(tmp, 'identity.tsv'), 'w') as f:
            f.write(_tsv_line(IDENTITY_COLUMNS))
            rows = []
            for (btid, gtid, tgid, comm, source), spans in self._identity.items():
                for lo, hi in spans:
                    rows.append((lo, btid, gtid, tgid, comm, hi, source))
            rows.sort(key=lambda r: (r[0], r[1], r[2]))
            for lo, btid, gtid, tgid, comm, hi, source in rows:
                f.write(_tsv_line((btid, gtid, tgid, comm, lo, hi, source)))
        with open(os.path.join(tmp, 'events.tsv'), 'w') as f:
            f.write(_tsv_line(EVENT_COLUMNS))
            for _, line in sorted(self._events, key=operator.itemgetter(0)):
                f.write(line)
        with open(os.path.join(tmp, 'series', 'series.tsv'), 'w') as f:
            f.write(_tsv_line(SERIES_TABLE_COLUMNS))
            for row in self._series_rows:
                f.write(_tsv_line(row))
        with open(os.path.join(tmp, 'kinds.json'), 'w') as f:
            json.dump(kinds, f, sort_keys=True)
        with open(os.path.join(tmp, 'strings.json'), 'w') as f:
            json.dump(list(strings), f)
        meta = dict(meta)
        meta['schema'] = SCHEMA
        counts = dict(meta.get('counts') or {})
        counts['records'] = self._records
        counts['windows'] = len({int(r[0]) for r in self._windows})
        counts['points'] = self._points
        meta['counts'] = counts
        with open(os.path.join(tmp, 'meta.json'), 'w') as f:
            json.dump(meta, f, indent=1, sort_keys=True)
        self._closed = True
        old = None
        if os.path.exists(self.final):
            old = self.final + '.old'
            if os.path.exists(old):
                shutil.rmtree(old)
            os.rename(self.final, old)
        os.rename(tmp, self.final)
        if old:
            shutil.rmtree(old)
        return self.final

    def abort(self):
        if not self._closed:
            for s in self._streams.values():
                try:
                    s.f.close()
                except Exception:
                    pass
            shutil.rmtree(self.tmp, ignore_errors=True)
            self._closed = True


class Store:
    """Lazy reader. Nothing is decompressed until a column is asked for."""

    def __init__(self, path):
        self.path = path
        with open(os.path.join(path, 'meta.json')) as f:
            self.meta = json.load(f)
        if self.meta.get('schema') != SCHEMA:
            raise ValueError(f'{path}: unsupported store schema {self.meta.get("schema")}')

    def _json(self, name):
        with open(os.path.join(self.path, name)) as f:
            return json.load(f)

    def kinds(self):
        return self._json('kinds.json')

    def strings(self):
        return self._json('strings.json')

    def _tsv(self, name, int_columns=()):
        with open(os.path.join(self.path, name)) as f:
            header = f.readline().rstrip('\n').split('\t')
            for line in f:
                cells = [tsv_unescape(c) for c in line.rstrip('\n').split('\t')]
                row = dict(zip(header, cells))
                for c in int_columns:
                    if c in row:
                        try:
                            row[c] = int(row[c])
                        except ValueError:
                            pass
                yield row

    def windows(self):
        ints = ('win', 't0_guest_ns', 't1_guest_ns', 'declared', 'received', 'dropped',
                'orphans', 'sampled', 'thinned', 'stretched', 'sampler_overruns')
        return list(self._tsv('windows.tsv', ints))

    def identity(self):
        return list(self._tsv('identity.tsv', ('btid', 'gtid', 'tgid', 'win_from', 'win_to')))

    def events(self):
        return self._tsv('events.tsv', ('t_guest_ns',))

    def series_table(self):
        return list(self._tsv('series/series.tsv', ('series_id',)))

    def segments(self):
        """Segment descriptors [{name, win_lo, win_hi, rows}] in file order."""
        out = []
        base = os.path.join(self.path, 'rec')
        for name in sorted(os.listdir(base)):
            with open(os.path.join(base, name, 'seg.json')) as f:
                info = json.load(f)
            info['name'] = name
            out.append(info)
        return out

    def segment_column(self, segment, column):
        name = segment['name'] if isinstance(segment, dict) else segment
        return load_array(os.path.join(self.path, 'rec', name,
                                       f'{column}.{REC_EXT[column]}'), REC_TYPES[column])

    def iter_segments(self, columns=None, win_lo=None, win_hi=None):
        """Yield (segment_info, {column: array}) for segments overlapping [win_lo, win_hi]."""
        columns = columns or [c[0] for c in REC_COLUMNS]
        for seg in self.segments():
            if win_lo is not None and seg['win_hi'] < win_lo:
                continue
            if win_hi is not None and seg['win_lo'] > win_hi:
                continue
            yield seg, {c: self.segment_column(seg, c) for c in columns}

    def points(self, chunk_points=1 << 20):
        """Yield (ids, t, v, src) array chunks without holding all points in memory."""
        base = os.path.join(self.path, 'series')
        files = []
        decs = []
        for key, code, ext, fname in SERIES_COLUMNS:
            files.append(open(os.path.join(base, fname), 'rb'))
            decs.append(zlib.decompressobj())
        try:
            bufs = [bytearray() for _ in SERIES_COLUMNS]
            done = [False] * 4
            sizes = [_ITEMSIZE[c[1]] for c in SERIES_COLUMNS]
            while True:
                for i, f in enumerate(files):
                    while not done[i] and len(bufs[i]) < chunk_points * sizes[i]:
                        data = f.read(1 << 20)
                        if not data:
                            bufs[i] += decs[i].flush()
                            done[i] = True
                        else:
                            bufs[i] += decs[i].decompress(data)
                n = min(chunk_points, *(len(b) // s for b, s in zip(bufs, sizes)))
                if n == 0:
                    break
                out = []
                for i, (key, code, ext, fname) in enumerate(SERIES_COLUMNS):
                    arr = array(code)
                    arr.frombytes(bytes(bufs[i][:n * sizes[i]]))
                    del bufs[i][:n * sizes[i]]
                    if _BIG:
                        arr.byteswap()
                    out.append(arr)
                yield tuple(out)
        finally:
            for f in files:
                f.close()

    def disk_bytes(self):
        total = 0
        for dirpath, _, files in os.walk(self.path):
            for name in files:
                total += os.path.getsize(os.path.join(dirpath, name))
        return total
