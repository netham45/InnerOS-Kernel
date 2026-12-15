"""Native helpers for pfview, with pure-Python twins.

`pfdecode.c` is compiled with the system `cc -O2 -shared -fPIC` into
`~/.cache/pfview/<sha256 of source>.so` on the host that runs the code and loaded
with ctypes. When no compiler is available (or PFVIEW_NO_NATIVE=1) every entry
point falls back to a Python implementation that decodes through
pf_analyze.decode_packed and reproduces the C results exactly.

Row layout of decoded chunks: seven parallel arrays
    t (Q, start), end (Q), kind (I), tid (I), a (Q), b (Q), c (Q)
exactly as pf_analyze.decode_packed returns them (Record.t/.end/.kind/.tid/.a/.b/.c).
"""
import ctypes
import hashlib
import os
import subprocess
import sys
from array import array
from bisect import bisect_right
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / 'pfdecode.c'

U64 = (1 << 64) - 1
IDENT_EXACT, IDENT_INFERRED, IDENT_AMBIGUOUS, IDENT_NONE, IDENT_UNRESOLVED = 0, 1, 2, 3, 4

# Kind tid spaces for identity (see records.py for the per-kind assignment).
MODE_GUEST_TID, MODE_BSD_TID, MODE_GUEST_TGID, MODE_NONE, MODE_EITHER = 0, 1, 2, 3, 4

_lib = None
_lib_error = None


def zeros(code, n):
    return array(code, [0]) * n


def _addr(arr):
    return arr.buffer_info()[0] if len(arr) else 0


class _Stage(ctypes.Structure):
    _fields_ = [('src', ctypes.c_void_p), ('dst', ctypes.c_void_p), ('m', ctypes.c_int64),
                ('num', ctypes.c_int64), ('den', ctypes.c_int64)]


class _IdMap(ctypes.Structure):
    _fields_ = [('key', ctypes.c_void_p), ('tgid', ctypes.c_void_p), ('comm', ctypes.c_void_p),
                ('ident', ctypes.c_void_p), ('n', ctypes.c_int64)]


def _compile():
    cache = Path(os.environ.get('PFVIEW_CACHE', Path.home() / '.cache' / 'pfview'))
    source = SOURCE.read_bytes()
    digest = hashlib.sha256(source).hexdigest()[:16]
    so = cache / f'{digest}.so'
    if not so.exists():
        cache.mkdir(parents=True, exist_ok=True)
        tmp = cache / f'{digest}.{os.getpid()}.tmp'
        cc = os.environ.get('CC', 'cc')
        subprocess.run([cc, '-O2', '-shared', '-fPIC', '-o', str(tmp), str(SOURCE)],
                       check=True, capture_output=True)
        os.replace(tmp, so)
    return ctypes.CDLL(str(so))


def _bind(lib):
    vp, sz = ctypes.c_void_p, ctypes.c_size_t
    lib.pf_decode.restype = ctypes.c_int64
    lib.pf_decode.argtypes = [vp, vp, sz] + [vp] * 8
    lib.pf_convert.restype = None
    lib.pf_convert.argtypes = [vp, sz, vp, ctypes.c_int]
    lib.pf_payload.restype = None
    lib.pf_payload.argtypes = [vp, vp, vp, vp, vp, vp, sz, vp, sz, vp, ctypes.c_int]
    lib.pf_argsort.restype = ctypes.c_int
    lib.pf_argsort.argtypes = [vp, vp, sz, vp, vp]
    lib.pf_gather.restype = None
    lib.pf_gather.argtypes = [vp, vp, vp, sz, sz]
    lib.pf_ident.restype = None
    lib.pf_ident.argtypes = [vp, vp, sz, vp, sz, vp, vp, vp, vp, vp]
    lib.pf_select.restype = ctypes.c_size_t
    lib.pf_select.argtypes = [vp, sz, vp, sz, vp]
    lib.pf_sub.restype = None
    lib.pf_sub.argtypes = [vp, vp, vp, sz]
    lib.pf_kind16.restype = ctypes.c_size_t
    lib.pf_kind16.argtypes = [vp, vp, sz]


def load():
    """The compiled library, or None (reason in `error()`)."""
    global _lib, _lib_error
    if _lib is None and _lib_error is None:
        if os.environ.get('PFVIEW_NO_NATIVE'):
            _lib_error = 'disabled by PFVIEW_NO_NATIVE'
        else:
            try:
                lib = _compile()
                _bind(lib)
                _lib = lib
            except (OSError, subprocess.CalledProcessError, FileNotFoundError) as exc:
                detail = getattr(exc, 'stderr', b'') or b''
                _lib_error = f'{exc} {detail.decode(errors="replace")[:300]}'
    return _lib


def error():
    load()
    return _lib_error


def available():
    return load() is not None


# ---------------------------------------------------------------- decode ----

class _IntKinds:
    """decode_packed's `kinds` argument that keeps the numeric kind."""
    @staticmethod
    def get(key, default=None):
        return key


def decode_chunks(blob, meta, nchunks, capacity):
    """Decode packed chunks.

    blob: bytes holding every chunk's base64 payload back to back.
    meta: array('Q'), 5 per chunk: payload offset, payload length, n,
          absolute (0/1), base. Callers guarantee n <= len * 3 // 28.
    capacity: sum of n.
    Returns (cols, status): cols = (t, end, kind, tid, a, b, c) trimmed to the
    rows of the good chunks, in chunk order; status = array('i'), 0 per good
    chunk (non-zero = decode_packed would raise ValueError).
    """
    lib = load()
    t, end, a, b, c = (zeros('Q', capacity) for _ in range(5))
    kind, tid = zeros('I', capacity), zeros('I', capacity)
    status = zeros('i', nchunks)
    if lib is not None:
        rows = lib.pf_decode(blob, _addr(meta), nchunks, _addr(t), _addr(end), _addr(kind),
                             _addr(tid), _addr(a), _addr(b), _addr(c), _addr(status))
    else:
        from pf_analyze import decode_packed
        rows = 0
        for i in range(nchunks):
            off, length, n, absolute, base = meta[5 * i:5 * i + 5]
            try:
                recs = decode_packed('', 0, n, bytes(blob[off:off + length]), base, _IntKinds, bool(absolute))
            except ValueError:
                status[i] = 1
                continue
            for r in recs:
                t[rows], end[rows], kind[rows], tid[rows] = r.t, r.end, r.kind, r.tid
                a[rows], b[rows], c[rows] = r.a, r.b, r.c
                rows += 1
    for arr in (t, end, kind, tid, a, b, c):
        del arr[rows:]
    return (t, end, kind, tid, a, b, c), status


# ----------------------------------------------------------- clock chain ----

class Stage:
    """One clock_transform: parallel ascending anchor arrays plus extrapolation rate."""
    __slots__ = ('src', 'dst', 'num', 'den')

    def __init__(self, src, dst, num, den):
        self.src, self.dst, self.num, self.den = src, dst, num, den


def _py_convert(stage, v):
    src, dst = stage.src, stage.dst
    i = bisect_right(src, v)
    ai = max(0, i - 1)
    a, b = src[ai], dst[ai]
    if i == 0 or i == len(src):
        return b + ((v - a) * stage.num) // stage.den
    return b + ((v - a) * (dst[i] - b)) // (src[i] - a)


def chain_value(stages, v):
    for stage in stages:
        v = _py_convert(stage, v)
    return v


def _stage_array(stages):
    arr = (_Stage * len(stages))()
    for i, s in enumerate(stages):
        arr[i].src, arr[i].dst, arr[i].m = _addr(s.src), _addr(s.dst), len(s.src)
        arr[i].num, arr[i].den = s.num, s.den
    return arr


def convert(values, stages):
    """In place: values (array 'q') through the chain of Stages."""
    if not stages or not len(values):
        return
    lib = load()
    if lib is not None:
        lib.pf_convert(_addr(values), len(values), ctypes.addressof(sa := _stage_array(stages)), len(stages))
        del sa
        return
    for i, v in enumerate(values):
        values[i] = chain_value(stages, v)


def payload(kind, t0, t, a, b, c, flags, stages):
    """pf_analyze.normalize_record payload conversion; flags: array('B') by kind
    (bit0/1/2: convert a/b/c unless 0 or U64; bit3: HCPU_TICKS packed deltas).
    t0 = original start times, t = converted starts (both array 'q')."""
    if not stages or not len(kind):
        return
    lib = load()
    if lib is not None:
        sa = _stage_array(stages)
        lib.pf_payload(_addr(kind), _addr(t0), _addr(t), _addr(a), _addr(b), _addr(c), len(kind),
                       _addr(flags), len(flags), ctypes.addressof(sa), len(stages))
        return
    nflags = len(flags)
    for i, k in enumerate(kind):
        f = flags[k] if k < nflags else 0
        if not f:
            continue
        cols = (a, b, c)
        if f & 8:
            for col in cols:
                word = col[i]
                lo, hi = word & 0xffffffff, word >> 32
                lo = (chain_value(stages, t0[i] + lo) - t[i]) if lo else 0
                hi = (chain_value(stages, t0[i] + hi) - t[i]) if hi else 0
                col[i] = (lo & 0xffffffff) | ((hi & 0xffffffff) << 32)
        for j, col in enumerate(cols):
            if f & (1 << j) and col[i] not in (0, U64):
                col[i] = chain_value(stages, col[i]) & U64


# ------------------------------------------------------------ sort/gather ---

def argsort(t, end):
    """Stable permutation sorting rows by (t, end), or None when already sorted."""
    n = len(t)
    lib = load()
    idx = array('I', range(n))
    if lib is not None:
        tmp = zeros('I', n)
        if lib.pf_argsort(_addr(t), _addr(end), n, _addr(idx), _addr(tmp)):
            return None
        return idx
    order = sorted(idx, key=lambda i: (t[i], end[i]))
    if order == list(idx):
        return None
    return array('I', order)


def gather(column, idx):
    n = len(idx)
    out = zeros(column.typecode, n)
    lib = load()
    if lib is not None:
        lib.pf_gather(_addr(column), _addr(out), _addr(idx), n, column.itemsize)
    else:
        for i, j in enumerate(idx):
            out[i] = column[j]
    return out


# -------------------------------------------------------------- identity ----

class IdMap:
    """Sorted key -> (tgid, comm index, ident) tables for pf_ident."""
    __slots__ = ('key', 'tgid', 'comm', 'ident')

    def __init__(self, entries=()):
        items = sorted(entries)  # (key, tgid, comm, ident)
        self.key = array('I', (e[0] for e in items))
        self.tgid = array('I', (e[1] for e in items))
        self.comm = array('I', (e[2] for e in items))
        self.ident = array('B', (e[3] for e in items))

    def find(self, key):
        i = bisect_right(self.key, key) - 1
        return i if i >= 0 and self.key[i] == key else -1


def _ident_struct(m):
    s = _IdMap()
    s.key, s.tgid, s.comm, s.ident, s.n = _addr(m.key), _addr(m.tgid), _addr(m.comm), _addr(m.ident), len(m.key)
    return s


def identify(tid, kind, kmode, gmap, bmap):
    """Per-row (tgid array 'I', comm array 'I', ident array 'B')."""
    n = len(tid)
    tgid, comm, ident = zeros('I', n), zeros('I', n), zeros('B', n)
    lib = load()
    if lib is not None:
        gs, bs = _ident_struct(gmap), _ident_struct(bmap)
        lib.pf_ident(_addr(tid), _addr(kind), n, _addr(kmode), len(kmode),
                     ctypes.addressof(gs), ctypes.addressof(bs), _addr(tgid), _addr(comm), _addr(ident))
        return tgid, comm, ident
    nk = len(kmode)
    for i in range(n):
        k, ident_id = kind[i], tid[i]
        mode = kmode[k] if k < nk else MODE_GUEST_TID
        if mode == MODE_NONE or ident_id == 0:
            ident[i] = IDENT_NONE
            continue
        g = gmap.find(ident_id) if mode in (MODE_GUEST_TID, MODE_GUEST_TGID, MODE_EITHER) else -1
        b = bmap.find(ident_id) if mode in (MODE_BSD_TID, MODE_EITHER) else -1
        if mode == MODE_GUEST_TGID:
            tgid[i] = ident_id
            comm[i] = gmap.comm[g] if g >= 0 else 0
            ident[i] = IDENT_EXACT
        elif mode == MODE_EITHER and g >= 0 and b >= 0:
            tgid[i], comm[i], ident[i] = gmap.tgid[g], gmap.comm[g], IDENT_AMBIGUOUS
        elif g >= 0:
            tgid[i], comm[i], ident[i] = gmap.tgid[g], gmap.comm[g], gmap.ident[g]
        elif b >= 0:
            tgid[i], comm[i], ident[i] = bmap.tgid[b], bmap.comm[b], bmap.ident[b]
        else:
            ident[i] = IDENT_UNRESOLVED
    return tgid, comm, ident


# ---------------------------------------------------------- column helpers ---

def select(kind, tab):
    """Row indices whose kind has tab[kind] != 0 (tab: array 'B')."""
    n = len(kind)
    out = zeros('I', n)
    lib = load()
    if lib is not None:
        k = lib.pf_select(_addr(kind), n, _addr(tab), len(tab), _addr(out))
    else:
        ntab = len(tab)
        k = 0
        for i, v in enumerate(kind):
            if v < ntab and tab[v]:
                out[k] = i
                k += 1
    del out[k:]
    return out


def subtract(x, y):
    """x - y elementwise (arrays 'q')."""
    n = len(x)
    out = zeros('q', n)
    lib = load()
    if lib is not None:
        lib.pf_sub(_addr(x), _addr(y), _addr(out), n)
    else:
        for i in range(n):
            out[i] = x[i] - y[i]
    return out


def kind16(kind):
    """kind (array 'I') -> array 'H', clamped at 0xffff; also the clamp count."""
    n = len(kind)
    out = zeros('H', n)
    lib = load()
    if lib is not None:
        clamped = lib.pf_kind16(_addr(kind), _addr(out), n)
    else:
        clamped = 0
        for i, k in enumerate(kind):
            if k > 0xffff:
                k = 0xffff
                clamped += 1
            out[i] = k
    return out, clamped


def as_signed(arr):
    """Reinterpret an array 'Q' as 'q' (copy)."""
    out = array('q')
    out.frombytes(arr.tobytes())
    return out
