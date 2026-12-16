#!/usr/bin/env python3
"""Turn InnerOS pf records and SotTR frametimes into a sampled frame budget.

Run with Python 3.10+: python3 ps5/pf/pf_analyze.py RUN.log frametimes.txt
Frontend kinds are read from the sibling InnerOS-Frontend checkout by default.
The 125 ms shared-TSC windows are reported on the core MONOTONIC ns timeline;
older logs can be read without game timing, but independently phased windows
are not paired across layers.
All interval arithmetic stays in integer ns until output. Missing observations
are never interpreted as zero, and event spans are not presumed to be CPU time.
After core bank changeover, short thinned event counts and packed stage sums
are statistical fourfold estimates; retained long/error spans remain exact.
"""

import argparse
import base64
import binascii
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass, field, replace
from decimal import Decimal, InvalidOperation
import json
from math import ceil, inf, isfinite
from pathlib import Path
import re
import statistics
import struct
import sys
from urllib.parse import unquote


NS_MS = 1_000_000
NS_US = 1_000
NS_S = 1_000_000_000
U32 = (1 << 32) - 1
U64 = (1 << 64) - 1
LAYERS = ('core', 'gpud', 'comp')
WINDOW_GEOMETRY_TOLERANCE_NS = NS_US
TSC_HZ = 1_596_300_000
# The core admits complete short bundles one in four only after half the bank.
# Never extrapolate long/error spans, lossless CPU samples, faults or GPU work.
THINNED_KINDS = frozenset(('SYS_CALL', 'SYS_ARGS', 'SYS_STAGES', 'SYS_USER',
                           'TOKEN_SPAN', 'WAIT_OUT', 'WAIT_PATH'))
THIN_LONG_NS = NS_MS
PF_ENVELOPE = re.compile(r'(?:^|\s)(pfb?) (core|gpud|comp)(?:[ \t]+|$)')
PFB_BODY = re.compile(r'w=(\d+) n=(\d+) (?:(abs) )?([A-Za-z0-9+/=]+)')
PF_FIELD = re.compile(r'(?:^|\s)([a-z][a-z_0-9]*)=')
KIND_LINE = re.compile(
    r'\bPF_KIND\s*\(\s*(\w+)\s*,\s*(0x[\da-fA-F]+|\d+)\s*,\s*"([^"\n]*)"\s*\)')
THREAD_ROLES = {
    1: 'comp-main', 2: 'videoout', 3: 'render-wait', 4: 'flip',
    5: 'vtest-client', 6: 'vtest-worker', 7: 'context-worker',
    8: 'ring-worker', 9: 'fence-watcher', 10: 'radv-kick',
    11: 'ring-monitor', 12: 'queue-sync', 13: 'gpud-accept',
    14: 'gpud-watchdog', 15: 'gpud-scanout', 16: 'gpud-proof',
    18: 'gpud-render-server', 19: 'pf-printer',
    256: 'guest-endpoint',
}
THREAD_ROLES.update({257: 'core-gpu-worker', 258: 'core-gpu-bell',
                     259: 'core-gpu-readback', 260: 'core-irq-pump',
                     261: 'core-pf-coordinator', 262: 'core-pf-printer',
                     263: 'shared-softclock'})
THREAD_ROLES.update({20: 'comp-sampler', 21: 'comp-input',
                     22: 'comp-watchdog'})


def read_kinds(kernel, frontend):
    names = {layer: {} for layer in LAYERS}
    numbers = {layer: {} for layer in LAYERS}
    for folder, glob, layers in ((kernel / 'core/include', 'lkl_pf_kinds_*.h', ('core',)),
                                  (frontend / 'common/ps5log', 'pf_kinds_*.h', LAYERS[1:])):
        files = sorted(folder.glob(glob))
        if not files:
            raise ValueError(f'no kinds headers matching {folder / glob}')
        for path in files:
            for name, number, meaning in KIND_LINE.findall(path.read_text(encoding='utf-8')):
                number = int(number, 0)
                for layer in layers:
                    if name in names[layer] or number in numbers[layer]:
                        raise ValueError(f'{path}: duplicate {layer} kind {name} / {number:#x}')
                    names[layer][name] = meaning
                    numbers[layer][number] = name
    return names, numbers


def fields(text):
    matches = list(PF_FIELD.finditer(text))
    out = {}
    for i, match in enumerate(matches):
        key = match[1]
        # Metadata puts name/comm/path last. Spaces and '=' are legal in the value.
        if key in ('comm', 'name', 'path'):
            out[key] = text[match.end():].rstrip('\r\n')
            break
        out[key] = text[match.end():matches[i + 1].start() if i + 1 < len(matches)
                        else len(text)].strip()
    return out


def number(value):
    return int(value, 16 if value.lower().startswith('0x') else 10)


@dataclass(frozen=True, slots=True)
class Record:
    layer: str
    kind: str
    win: int
    t: int
    end: int
    tid: int
    a: int
    b: int
    c: int

    def json(self):
        return dict(layer=self.layer, kind=self.kind, t=self.t, d=self.end - self.t,
                    tid=self.tid, a=self.a, b=self.b, c=self.c)

def sample_weight(record, header, calls=None):
    """Statistical expansion of a short event after core bank changeover."""
    if record.layer != 'core' or record.kind not in THINNED_KINDS:
        return 1
    if record.kind in ('SYS_ARGS', 'SYS_STAGES') and calls is not None:
        return calls.get((record.tid, record.t), 1)
    if (not header or not header.get('sampled_at') or
            record.end < header['sampled_at'] or record.end - record.t >= THIN_LONG_NS):
        return 1
    if record.kind == 'SYS_CALL' and (
            (record.b & U64) >= (1 << 63) or ((record.a >> 32) & 2)):
        return 1  # Errors and no-return syscalls are lossless.
    return header['sampled']


def expanded_counts(records, header):
    records = list(records)
    calls = {(r.tid, r.t): sample_weight(r, header)
             for r in records if r.layer == 'core' and r.kind == 'SYS_CALL'}
    counts = Counter()
    for record in records:
        counts[record.kind] += sample_weight(record, header, calls)
    return dict(counts)

def virgl_window_summaries(records):
    """Window totals are not intervals and must never be attributed to frames."""
    locks = defaultdict(lambda: dict(acquisitions=0, wait_ns=0, hold_ns=0))
    gpud_locks = defaultdict(lambda: dict(acquisitions=0, wait_ns=0, hold_ns=0))
    commands = defaultdict(lambda: dict(commands=0, duration_ns=0))
    nested = defaultdict(lambda: dict(commands=0, duration_ns=0, inclusive_of_parent=True))
    for r in records:
        if r.kind == 'VIRGL_LOCK_SUMMARY':
            key = f'{r.a >> 32}:{r.a & U32}'
            locks[key]['acquisitions'] += r.tid
            locks[key]['wait_ns'] += r.b
            locks[key]['hold_ns'] += r.c
        elif r.kind == 'VIRGL_RING_CMD_SUMMARY':
            key = f'{r.a:#x}'
            commands[key]['commands'] += r.b
            commands[key]['duration_ns'] += r.c
        elif r.kind == 'GPUD_LOCK_SUMMARY':
            key = f'{r.a >> 32}:{r.a & U32}'  # lock class : connection
            gpud_locks[key]['acquisitions'] += r.tid
            gpud_locks[key]['wait_ns'] += r.b
            gpud_locks[key]['hold_ns'] += r.c
        elif r.kind == 'VIRGL_RING_NESTED_CMD_SUMMARY':
            key = f'{r.a:#x}'
            nested[key]['commands'] += r.b
            nested[key]['duration_ns'] += r.c
    return dict(locks=dict(locks), gpud_locks=dict(gpud_locks), ring_commands=dict(commands),
                nested_ring_commands=dict(nested))


@dataclass
class Window:
    id: int
    records: list = field(default_factory=list)
    layer_headers: dict = field(default_factory=dict)
    threads: dict = field(default_factory=dict)
    host_threads: dict = field(default_factory=dict)
    paths: dict = field(default_factory=dict)
    clocks: list = field(default_factory=list)
    host_clocks: dict = field(default_factory=lambda: defaultdict(list))
    drops: dict = field(default_factory=lambda: defaultdict(Counter))
    orphans: dict = field(default_factory=dict)
    unanchored: bool = False

    @property
    def core_bounds(self):
        header = self.layer_headers.get('core')
        return (header['t0'], header['t1']) if header is not None else None

    @property
    def budget_end(self):
        return min((h['retained_t1'] for h in self.layer_headers.values()), default=0)

    def quality(self):
        counts = Counter(r.layer for r in self.records)
        return {layer: dict(declared=h['recs'], received=counts[layer], dropped=h['dropped'],
                            mismatch=h['recs'] != counts[layer], t0=h['t0'], t1=h['t1'],
                            tsc0=h.get('tsc0'), tsc1=h.get('tsc1'),
                            aligned_t0=h['aligned_t0'], aligned_t1=h['aligned_t1'],
                            retained_t1=h['retained_t1'], skipped=h['skipped'],
                            stream=h.get('stream', 0),
                            sampled=h.get('sampled', 1), sampled_at=h.get('sampled_at', 0),
                            thinned=h.get('thinned', 0),
                            sampler_overruns=h.get('sampler_overruns', 0),
                            stretched=h.get('stretched', 0),
                            estimated_kind_counts=expanded_counts(
                                (r for r in self.records if r.layer == layer), h),
                            drops_by_kind=dict(self.drops[layer]),
                            virgl_summaries=virgl_window_summaries(
                                r for r in self.records if r.layer == layer) if layer == 'gpud' else None)
                for layer, h in sorted(self.layer_headers.items())}

    @property
    def packed_core(self):
        return 'tsc0' in self.layer_headers.get('core', {})


def unpack_varint(data, pos):
    value = 0
    for shift in range(0, 70, 7):
        if pos >= len(data):
            raise ValueError('truncated ULEB128')
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7f) << shift
        if byte < 128:
            if value > U64:
                raise ValueError('ULEB128 overflow')
            return value, pos
    raise ValueError('unterminated ULEB128')


def decode_packed(layer, wid, n, payload, base, kinds, absolute=False):
    try:
        data = base64.b64decode(payload, validate=True)
    except binascii.Error as exc:
        raise ValueError('invalid base64') from exc
    if n <= 0 or len(data) < 7 * n:
        raise ValueError('invalid packed record count')
    pos, last = 0, base
    rows = []
    for _ in range(n):
        vals = []
        for _ in range(7):
            value, pos = unpack_varint(data, pos)
            vals.append(value)
        delta, duration, kind_id, tid, a, b, c = vals
        last = delta if absolute else last + delta
        if kind_id > U32 or tid > U32 or last + duration > U64:
            raise ValueError('record outside unsigned wire range')
        kind = kinds.get(kind_id, f'UNKNOWN_{kind_id:#x}')
        rows.append(Record(layer, kind, wid, last, last + duration, tid, a, b, c))
    if pos != len(data):
        raise ValueError('trailing packed data')
    return rows


THRB_BODY = re.compile(r'w=(\d+) (?:full=(1)|base=(\d+)) p=(\d+)/(\d+) (-|[A-Za-z0-9+/=]+)')
THR_REFRESH = 16  # core: full table every 16 windows (PF_THR_REFRESH)


def escape_comm(raw):
    """Text-format comm for raw bytes (core pf_escape_byte): printable ASCII except '%', else %xx."""
    return ''.join(chr(c) if 32 <= c < 127 and c != 37 else f'%{c:02x}' for c in raw)


def thr_key(gtid, btid):
    return gtid if gtid else (1 << 32) | btid


def decode_thr_entries(payload):
    """`pf core thrb` payload -> [(delete, gtid, btid, tgid, comm text)]."""
    if payload == '-':
        return []
    try:
        data = base64.b64decode(payload, validate=True)
    except binascii.Error as exc:
        raise ValueError('invalid base64') from exc
    pos, out = 0, []
    while pos < len(data):
        head, pos = unpack_varint(data, pos)
        btid, pos = unpack_varint(data, pos)
        tgid, pos = unpack_varint(data, pos)
        size, pos = unpack_varint(data, pos)
        if pos + size > len(data) or max(head >> 1, btid, tgid) > U32:
            raise ValueError('invalid thr entry')
        out.append((head & 1, head >> 1, btid, tgid, escape_comm(data[pos:pos + size])))
        pos += size
    return out


class ThrChain:
    """Rebuild each window's thread table {key: (gtid, btid, tgid, comm)} from
    `pf core thrb` lines (full tables and deltas chained by base=).

    add() takes any number of copies of a line (mirror + main). state(w) is
    None when the window sent no thrb line. A window whose base is unknown or
    whose parts are incomplete is applied as far as it goes and counted in
    `warnings` until the next full table."""

    def __init__(self):
        self.parts = {}      # wid -> [full, base, count, {part: payload}]
        self.states = {}     # wid -> table (shared between windows; never mutate)
        self.warnings = Counter()

    def add(self, wid, full, base, part, count, payload):
        if not (1 <= part <= count <= 4096) or (not full and base >= wid):
            raise ValueError('invalid thrb part')
        info = self.parts.setdefault(wid, [full, base, count, {}])
        if info[:3] != [full, base, count]:
            self.warnings['thrb copies disagree'] += 1
            return
        info[3].setdefault(part, payload)
        self.states.pop(wid, None)       # a late part changes the result

    def add_line(self, body):
        m = THRB_BODY.fullmatch(body.strip())
        if not m:
            raise ValueError('invalid thrb line')
        w, full, base, part, count, payload = m.groups()
        wid = int(w)
        self.add(wid, bool(full), int(base or 0), int(part), int(count), payload)
        return wid

    def state(self, wid):
        chain = []
        cur = wid
        while cur not in self.states:
            info = self.parts.get(cur)
            if info is None:
                if cur == wid:
                    return None
                break
            chain.append(cur)
            if info[0] or len(chain) > 4 * THR_REFRESH:
                break
            cur = info[1]
        table = self.states.get(cur) if cur not in chain else None
        for w in reversed(chain):
            full, base, count, parts = self.parts[w]
            if full:
                table = {}
            elif table is None or base != cur:
                self.warnings['thrb delta without base'] += 1
                table = {}
            if len(parts) != count:
                self.warnings['thrb window incomplete'] += 1
            new = None
            for part in sorted(parts):
                try:
                    entries = decode_thr_entries(parts[part])
                except ValueError:
                    self.warnings['invalid thrb record'] += 1
                    continue
                for delete, gtid, btid, tgid, comm in entries:
                    if new is None:
                        new = dict(table)
                    key = thr_key(gtid, btid)
                    if delete:
                        new.pop(key, None)
                    else:
                        new[key] = (gtid, btid, tgid, comm)
            table = table if new is None else new
            self.states[w] = table
            cur = w
        return self.states.get(wid)

    def drop_before(self, wid):
        for store in (self.parts, self.states):
            for w in [w for w in store if w < wid]:
                del store[w]


def drop_counts(text, kinds):
    counts = Counter()
    if text in ('-', ''):
        return counts
    for item in text.split(','):
        kind, sep, count = item.partition(':')
        if not sep:
            raise ValueError('invalid drop histogram')
        if kind[:1].isdigit():
            kind_id = number(kind)
            kind = kinds.get(kind_id, f'UNKNOWN_{kind_id:#x}')
        count = number(count)
        if count < 0:
            raise ValueError('negative drop count')
        counts[kind] += count
    return counts


def thread_name(lo, hi, tail=b''):
    return (lo.to_bytes(8, 'little') + hi.to_bytes(8, 'little') + tail).split(
        b'\0', 1)[0].decode(errors='replace')


GAUGE_SETS = (('pt_free', 'pt_min', 'pt_refused', 'mm_shortage'),
              ('gpu_ctx_live', 'gpu_fences_pending', 'net_live', 'blk_workers'))


def decode_gauge(a, b, c):
    """INFRA_GAUGE a/b/c (core/include/lkl_pf_kinds_infra.h; encoder ps5_gauge_pack in core/target/ps5/ps5_vitals_fmt.c) ->
    (phase, window_low32, {name: value}); phase 'open' or 'close'.  None for a set this decoder does not know."""
    gset = a & 0xff
    if gset >= len(GAUGE_SETS):
        return None
    vals = (b & U32, b >> 32, c & U32, c >> 32)
    return ('close' if (a >> 8) & 1 else 'open', a >> 32, dict(zip(GAUGE_SETS[gset], vals)))


def gauge_rows(records):
    """Merge the INFRA_GAUGE records of one window: {'open': {...}, 'close': {...}} holding every gauge of both sets."""
    out = {}
    for r in records:
        if r.kind == 'INFRA_GAUGE' and (d := decode_gauge(r.a, r.b, r.c)):
            out.setdefault(d[0], {}).update(d[2])
    return out

# Round-one captures predate the shared TSC grid. These IDs have been retired
# or reassigned by the packed core record revision.
CORE_LEGACY_KINDS = {
    **dict(enumerate(('WAIT_OUT', 'WAIT_SYSCALL', 'WAIT_ARGS', 'WAIT_WAKE',
                     'WAIT_HANDOFF', 'WAIT_SEM', 'WAIT_TOKEN', 'WAIT_CONTINUE',
                     'FUTEX_CALL', 'FUTEX_FAST', 'SEM_POST', 'SEM_GRANT',
                     'SEM_RETURN', 'FUTEX_KEY', 'SEM_WAIT', 'WAIT_BIND'), 0x200)),
    **dict(enumerate(('SYS_ENTER', 'SYS_ARGS', 'SYS_CALL', 'SYS_USER', 'SYS_STAGE',
                     'SYS_SECCOMP_SPAN', 'SYS_NATIVE', 'TOKEN_REQUEST', 'TOKEN_ENQUEUE',
                     'TOKEN_GRANT', 'TOKEN_ACQUIRE', 'TOKEN_RELEASE', 'TOKEN_HANDOFF'), 0x300)),
    **dict(enumerate(('MEM_FAULT', 'MEM_FAULT_GUEST', 'MEM_FAULT_TOKEN', 'MEM_FAULT_BIND',
                     'MEM_FAULT_MMAP', 'MEM_FAULT_PROJ_LOCK', 'MEM_FAULT_MM',
                     'MEM_FAULT_PROJECT', 'MEM_FAULT_BACKOFF', 'MEM_FAULT_INVALIDATE',
                     'MEM_FAULT_PREFAULT', 'MEM_FAULT_TAIL'), 0x600)),
}


def read_run(path, kinds, numbers):
    windows = {}
    warnings = Counter()
    latest = {}
    packed = []
    path_parts = defaultdict(dict)
    legacy_core = numbers['core'] | CORE_LEGACY_KINDS
    legacy_names = set(CORE_LEGACY_KINDS.values())
    thr_chain = ThrChain()
    with path.open(encoding='utf-8', errors='replace') as src:
        for lineno, line in enumerate(src, 1):
            # One search finds the first envelope even in a prefixed log.
            # Never interpret literal " pf " or " pfb " inside its payload.
            match = PF_ENVELOPE.search(line)
            if not match:
                continue
            wire, layer = match.groups()
            body = line[match.end():].rstrip('\r\n')
            if wire == 'pfb':
                pfb = PFB_BODY.fullmatch(body.rstrip())
                if pfb:
                    w, n, absolute, data = pfb.groups()
                    packed.append((layer, int(w), int(n), data, bool(absolute)))
                else:
                    warnings['invalid pfb line'] += 1
                continue
            text = body.split(maxsplit=1)
            if len(text) != 2:
                warnings[f'invalid {layer} pf text line'] += 1
                continue
            kind, payload = text
            if kind == 'thrb':
                try:
                    if layer == 'core':
                        wid = thr_chain.add_line(payload)
                        windows.setdefault(wid, Window(wid))
                except ValueError:
                    warnings['invalid core thrb record'] += 1
                continue
            kv = fields(payload)
            if kind == 'init' and payload.startswith('failed '):
                warnings[f'{layer} profiling initialization failed (rc={kv.get("rc", "?")})'] += 1
                continue
            try:
                if kind == 'hthr' and 'w' not in kv:
                    # Accept maps logged immediately after that layer's window header.
                    if layer not in latest:
                        raise ValueError('hthr without window')
                    wid = latest[layer]
                else:
                    wid = number(kv['w'])
                win = windows.setdefault(wid, Window(wid))
                if kind == 'win':
                    if layer in win.layer_headers:
                        raise ValueError(f'duplicate {layer} window {wid}; give one run per input')
                    header = {k: number(kv[k]) for k in ('t0', 't1', 'recs', 'dropped')}
                    if not 0 <= header['t0'] < header['t1'] or min(header.values()) < 0:
                        raise ValueError('invalid window bounds/counters')
                    header['base'] = number(kv.get('base', str(header['t0'])))
                    header['skipped'] = number(kv.get('skipped', '0'))
                    header['sampled'] = number(kv.get('sampled', '1'))
                    header['sampled_at'] = number(kv.get('sampled_at', '0'))
                    header['thinned'] = number(kv.get('thinned', '0'))
                    header['sampler_overruns'] = number(kv.get('sampler_overruns', '0'))
                    header['stream'] = number(kv.get('stream', '0'))
                    header['stretched'] = number(kv.get('stretched', '0'))
                    if header['sampled'] not in (1, 4) or header['stream'] not in (0, 1) or any(
                            header[k] < 0 for k in ('sampled_at', 'thinned', 'sampler_overruns', 'stretched')):
                        raise ValueError('invalid sampling metadata')
                    if not 0 <= header['base'] <= U64 or header['skipped'] < 0:
                        raise ValueError('invalid window base/skip count')
                    if 'tsc0' in kv or 'tsc1' in kv:
                        header.update({k: number(kv[k]) for k in ('tsc0', 'tsc1')})
                        if not 0 <= header['tsc0'] < header['tsc1'] <= U64:
                            raise ValueError('invalid TSC window bounds')
                    schema = legacy_core if layer == 'core' and 'tsc0' not in header else numbers[layer]
                    win.drops[layer].update(drop_counts(kv.get('drop', '-'), schema))
                    win.layer_headers[layer] = header
                    latest[layer] = wid
                elif kind == 'drop':
                    schema = legacy_core if layer == 'core' and not win.packed_core else numbers[layer]
                    win.drops[layer].update(drop_counts(kv['drop'], schema))
                elif layer == 'core' and kind == 'thr':
                    guest, host, process = (number(kv[k]) for k in ('gtid', 'btid', 'tgid'))
                    if guest:
                        win.threads[guest] = dict(btid=host, tgid=process, comm=kv['comm'])
                    elif host:
                        win.host_threads.setdefault(host, dict(name=kv['comm']))
                elif layer == 'core' and kind == 'clock':
                    win.clocks.append({k: number(kv[k]) for k in
                                       ('host_ns', 'tsc', 'guest_mono_ns', 'guest_real_ns')})
                elif kind == 'clock':
                    win.host_clocks[layer].append({k: number(kv[k]) for k in ('mono_ns', 'tsc')})
                elif layer == 'core' and kind == 'path':
                    key = number(kv['hash'])
                    if 'part' in kv:
                        part, count = (number(x) for x in kv['part'].split('/'))
                        if not 1 <= part <= count <= 4096:
                            raise ValueError('invalid path continuation index')
                        path_parts[wid, key, count][part] = kv['path']
                    else:
                        win.paths[key] = unquote(kv['path'])
                elif kind == 'hthr':
                    win.host_threads[number(kv['tid'])] = dict(pid=number(kv['pid']), name=kv['name'])
                else:
                    if kind[0].isdigit():
                        val = number(kind)
                        schema = legacy_core if layer == 'core' and not win.packed_core else numbers[layer]
                        kind = schema.get(val, f'UNKNOWN_{val:#x}')
                    t, d, tid, a, b, c = (number(kv[k]) for k in ('t', 'd', 'tid', 'a', 'b', 'c'))
                    if min(t, d, tid, a, b, c) < 0 or tid > U32 or max(a, b, c, t + d) > U64:
                        raise ValueError('record outside unsigned wire range')
                    win.records.append(Record(layer, kind, wid, t, t + d, tid, a, b, c))
            except (ValueError, KeyError) as exc:
                if kind == 'win':
                    raise ValueError(f'{path}:{lineno}: {exc}') from exc
                warnings[f'invalid {layer} {kind} record'] += 1
    for wid in sorted(thr_chain.parts):
        table = thr_chain.state(wid)
        win = windows[wid]
        for guest, host, process, comm in table.values():
            if guest:
                win.threads[guest] = dict(btid=host, tgid=process, comm=comm)
            elif host:
                win.host_threads.setdefault(host, dict(name=comm))
        thr_chain.drop_before(wid - 4 * THR_REFRESH)
    warnings.update(thr_chain.warnings)
    for (wid, key, count), chunks in path_parts.items():
        if len(chunks) == count:
            windows[wid].paths[key] = unquote(''.join(chunks[i] for i in range(1, count + 1)))
        else:
            warnings['incomplete path metadata'] += 1
    for layer, wid, n, payload, absolute in packed:
        win = windows.get(wid)
        header = win.layer_headers.get(layer) if win else None
        if header is None:
            # A crash can land after a window's streamed chunks but before its
            # header. Absolute chunks need no base, so keep them as orphans
            # for crash forensics; they never enter the frame-budget path.
            if absolute:
                if win is None:
                    win = windows.setdefault(wid, Window(wid))
                try:
                    schema = numbers[layer]
                    win.orphans.setdefault(layer, []).extend(
                        decode_packed(layer, wid, n, payload, 0, schema, True))
                except ValueError as exc:
                    warnings[f'invalid {layer} pfb: {exc}'] += 1
            warnings[f'{layer} pfb without matching window header'] += 1
            continue
        try:
            schema = legacy_core if layer == 'core' and not win.packed_core else numbers[layer]
            win.records.extend(decode_packed(layer, wid, n, payload,
                                             header['base'], schema, absolute))
        except ValueError as exc:
            warnings[f'invalid {layer} pfb: {exc}'] += 1
    for win in windows.values():
        win.records.sort(key=lambda r: (r.t, r.end))
        for r in win.records:
            if r.kind not in kinds[r.layer] and not (
                    r.layer == 'core' and not win.packed_core and r.kind in legacy_names):
                warnings[f'unknown {r.layer} kind {r.kind} (use matching source checkouts)'] += 1
            if r.layer == 'core' and r.kind == 'THR' and r.tid:
                win.threads[r.tid] = dict(tgid=r.a & U32, btid=r.a >> 32, comm=thread_name(r.b, r.c))
    if not any(win.records for win in windows.values()):
        raise ValueError(f'{path}: no frame profiler records found')
    return windows, warnings


def clock_transform(pairs, from_key, to_key, numerator, denominator):
    """Interpolate synchronized anchors; extrapolate at the declared rate."""
    by_source = {pair[from_key]: pair[to_key] for pair in pairs
                 if pair[from_key] > 0 and pair[to_key] > 0}
    anchors = []
    for source, target in sorted(by_source.items()):
        if not anchors or target > anchors[-1][1]:
            anchors.append((source, target))
    if not anchors:
        return None
    sources = [source for source, _ in anchors]

    def convert(value):
        i = bisect_right(sources, value)
        a, b = anchors[max(0, i - 1)]
        if i == 0 or i == len(anchors):
            return b + ((value - a) * numerator) // denominator
        c, d = anchors[i]
        return b + ((value - a) * (d - b)) // (c - a)

    return convert


# Preserve IDs, counters and thread CPU clocks. Only explicitly absolute
# frontend MONOTONIC payload fields follow the envelope timestamps.
FRONTEND_NS_FIELDS = {
    'GPUD_LOCK': ('c',), 'GPUD_VTEST_READ': ('b',), 'RADV_GPU_LATE': ('b', 'c'),
    'RADV_KICK': ('b',), 'RADV_CALIBRATE': ('b',),
}


def normalize_record(record, convert):
    start, end = convert(record.t), convert(record.end)
    payload = {k: convert(getattr(record, k)) for k in FRONTEND_NS_FIELDS.get(record.kind, ())
               if getattr(record, k) not in (0, U64)}
    if record.kind == 'HCPU_TICKS':
        # Preserve exact equality with individual HCPU_PACK/RUN timestamps.
        for key in ('a', 'b', 'c'):
            word = getattr(record, key)
            lo, hi = word & U32, word >> 32
            lo = convert(record.t + lo) - start if lo else 0
            hi = convert(record.t + hi) - start if hi else 0
            payload[key] = lo | (hi << 32)
    return replace(record, t=start, end=end, **payload)


def normalize_windows(windows, warnings):
    """Normalize all event times to core MONOTONIC through the shared TSC."""
    def rate(layer):
        for window in windows:
            header = window.layer_headers.get(layer, {})
            if 'tsc0' in header:
                return header['tsc1'] - header['tsc0'], header['t1'] - header['t0']
        return TSC_HZ, NS_S

    core_clocks = [c for window in windows for c in window.clocks]
    cycles, ns = rate('core')
    to_core = clock_transform(core_clocks, 'tsc', 'host_ns', ns, cycles)
    transforms = {}
    for layer in LAYERS[1:]:
        clocks = [c for window in windows for c in window.host_clocks.get(layer, ())]
        cycles, ns = rate(layer)
        to_tsc = clock_transform(clocks, 'mono_ns', 'tsc', cycles, ns)
        if to_core and to_tsc:
            transforms[layer] = lambda t, lift=to_tsc: to_core(lift(t))
    for window in windows:
        headers = window.layer_headers
        core = headers.get('core', {})
        for layer, h in headers.items():
            convert = transforms.get(layer)
            if layer != 'core' and core and 'tsc0' in h and not convert:
                warnings[f'{layer} missing shared TSC clock anchors'] += 1
                window.unanchored = True
            if layer != 'core' and 'tsc0' in h and (h['tsc0'], h['tsc1']) == (
                    core.get('tsc0'), core.get('tsc1')):
                bounds = core['t0'], core['t1']
            else:
                bounds = (convert(h['t0']), convert(h['t1'])) if convert else (h['t0'], h['t1'])
            h['aligned_t0'], h['aligned_t1'] = bounds
        window.records = [normalize_record(r, transforms[r.layer]) if r.layer in transforms else r
                          for r in window.records]
        window.records.sort(key=lambda r: (r.t, r.end))
        frontier = {r.layer: r.t for r in window.records}
        for layer, h in headers.items():
            start, end = h['aligned_t0'], h['aligned_t1']
            h['retained_t1'] = min(end, max(start, frontier.get(layer, start))) if h['dropped'] else end

def reanchor_radv_calibration(windows, warnings):
    """Recover pre-start-anchor RADV captures whose GPU clock used CPU bracket midpoints."""
    for window in windows:
        half_bracket = {r.layer: r.c // 2 for r in window.records if r.kind == 'RADV_CALIBRATE'}
        corrected = []
        for r in window.records:
            if r.kind not in ('RADV_GPU', 'RADV_GPU_LATE'):
                corrected.append(r)
                continue
            shift = half_bracket.get(r.layer)
            if shift is None:
                warnings[f'{r.layer} RADV GPU interval lacks calibration for midpoint correction'] += 1
                corrected.append(r)
            elif r.kind == 'RADV_GPU':
                corrected.append(replace(r, t=r.t + shift, end=r.end + shift))
                warnings['RADV GPU intervals re-anchored to calibration bracket start'] += 1
            else:
                corrected.append(replace(r, b=r.b + shift, c=r.c + shift))
                warnings['RADV GPU intervals re-anchored to calibration bracket start'] += 1
        window.records = sorted(corrected, key=lambda r: (r.t, r.end))


def geometry_mismatch(quality):
    if len(quality) < 2:
        return False
    if any(layer['tsc0'] is not None for layer in quality.values()):
        pairs = {(layer['tsc0'], layer['tsc1']) for layer in quality.values()}
        return len(pairs) != 1
    for key in ('aligned_t0', 'aligned_t1'):
        values = [layer[key] for layer in quality.values()]
        if max(values) - min(values) > WINDOW_GEOMETRY_TOLERANCE_NS:
            return True
    return False


@dataclass(frozen=True)
class GameFrame:
    id: int
    end: int
    duration: int


def duration_scale(header, default):
    words = re.sub(r'[^a-z]+', ' ', header.casefold()).split()
    for key, scale in (('ns', 1), ('us', NS_US), ('ms', NS_MS), ('s', NS_S),
                       ('seconds', NS_S)):
        if key in words:
            return scale
    return default


def read_frametimes(path, input_unit):
    """Read a duration per line, or a table with FrameTime and optional Frame/Time columns.

    Time is a frame-end timestamp. Without Time, accumulate durations from zero.
    Headers may give units, e.g. Frame,Time (s),FrameTime (ms). Bare durations
    default to ms, so never infer units from game performance.
    A zero-duration row at timestamp zero is the capture origin, not a frame.
    Trailing NUL padding in benchmark exports is ignored.
    """
    default = dict(ns=1, us=NS_US, ms=NS_MS, s=NS_S)[input_unit]
    frames = []
    delim = None
    time_col = id_col = None
    duration_col = 0
    dscale = tscale = default
    pending = None

    def read_row(line):
        return next(csv.reader([line], delimiter=delim)) if delim else line.split()

    with path.open(encoding='utf-8-sig') as src:
        for lineno, line in enumerate(src, 1):
            line = line.strip(' \t\r\n\x00')
            if not line or line.startswith(('#', '//')):
                continue
            if not frames and pending is None:
                delim = next((sep for sep in ('\t', ';', ',') if sep in line), None)
            row = [s.strip() for s in read_row(line)]
            if not frames and pending is None:
                normalized = [re.sub(r'[^a-z]', '', s.casefold()) for s in row]
                found = [i for i, s in enumerate(normalized) if s.startswith(
                    ('frametime', 'msbetweenpresents', 'duration', 'delta'))]
                if found:
                    duration_col = found[0]
                    dscale = duration_scale(row[duration_col], default)
                    for i, s in enumerate(normalized):
                        if s in ('frame', 'frameid', 'framenumber', 'frameindex'):
                            id_col = i
                        elif i != duration_col and (s.startswith(('time', 'hostns', 'guestmono',
                                                                  'guestreal')) or s == 'seconds'):
                            time_col = i
                            tscale = duration_scale(row[i], default)
                    pending = 'header'
                    continue
                if len(row) != 1:
                    raise ValueError(f'{path}:{lineno}: expected one duration or a named header')
            try:
                d = int(Decimal(row[duration_col]) * dscale)
                end = (int(Decimal(row[time_col]) * tscale) if time_col is not None else
                       (frames[-1].end if frames else 0) + d)
                idx = int(row[id_col]) if id_col is not None else len(frames) + 1
                # Benchmark CSVs may include frame #1 as the zero-time origin.
                # It is not an elapsed frame and must not enter alignment.
                if not frames and time_col is not None and d == 0 and end == 0:
                    continue
                if d <= 0 or (frames and (end <= frames[-1].end or idx <= frames[-1].id)):
                    raise ValueError('non-positive duration or non-increasing timestamp/frame')
            except (IndexError, ValueError, InvalidOperation, OverflowError) as exc:
                raise ValueError(f'{path}:{lineno}: invalid frame timing ({exc})') from exc
            frames.append(GameFrame(idx, end, d))
    if not frames:
        raise ValueError(f'{path}: no frame timings found')
    return frames, time_col is not None


def clock_map(clocks, clock):
    """Interpolate host-minus-guest offset; use nearest offset outside the pairs."""
    key = f'guest_{clock}_ns'
    pairs = sorted((c[key], c['host_ns'] - c[key]) for c in clocks if c[key] > 0)
    stamps = [guest for guest, _ in pairs]
    if not pairs:
        return None

    def convert(guest):
        i = bisect_right(stamps, guest)
        if i == 0:
            return guest + pairs[0][1]
        if i == len(stamps):
            return guest + pairs[-1][1]
        left, left_off = pairs[i - 1]
        right, right_off = pairs[i]
        return guest + left_off + (guest - left) * (right_off - left_off) // (right - left)

    return convert

@dataclass(frozen=True)
class Frame:
    window: int
    id: int
    start: int
    end: int
    boundary: Record
    source: str = 'core_scanout_callback'


def interval_error(display_ns, game_ns, tolerance):
    # Absolute ns, with a soft penalty past tolerance; allow quantized scanout.
    distance = abs(display_ns - game_ns)
    return distance / tolerance + max(0, distance - tolerance) / tolerance


def align_window(frames, game, ends, expected, limit, tolerance, start_index):
    """Order-preserving interval match with bounded skip/merge transitions.

    Compare elapsed times across matched endpoints, not just instantaneous
    timestamps. The per-window display delay is a nuisance offset, so it must
    remain approximately constant across matches. A second near-optimal path
    means the game/display correspondence isn't unique.
    """
    options = {}
    if not frames:
        return {}, inf, False
    n = len(frames)
    for i, frame in enumerate(frames):
        stop = expected(frame.end)
        lo = bisect_left(ends, stop - limit, lo=start_index)
        hi = bisect_right(ends, stop + limit, lo=lo)
        for j in range(lo, hi):
            # Two distinct histories suffice: report ties/near ties, do not
            # accept an arbitrary phase of a constant-refresh sequence.
            paths = []
            if i <= 2:
                paths.append((2.5 * i + interval_error(frame.end - frame.start,
                                                        game[j].duration, tolerance), ((i, j),)))
            for pi in range(max(0, i - 3), i):
                for pj in range(max(0, j - 3), j):
                    for cost, history in options.get((pi, pj), ()):
                        display_delta = frame.end - frames[pi].end
                        game_delta = ends[j] - ends[pj]
                        paths.append((cost + interval_error(display_delta, game_delta, tolerance)
                                      + 1.8 * (i - pi + j - pj - 2), history + ((i, j),)))
            if paths:
                options[i, j] = sorted(paths)[:2]
    if not options:
        return {}, inf, False
    finished = []
    for (i, _), paths in options.items():
        for cost, history in paths:
            if len(history) < min(n, 3):
                continue
            # Prefer consistent phase without assuming present→scanout delay
            # is zero. The time bound alone does not distinguish paced frames.
            errors = [expected(frames[fi].end) - ends[gi] for fi, gi in history]
            delay = statistics.median(errors)
            cost += (abs(delay) + statistics.median(abs(e - delay) for e in errors)) / max(
                tolerance, limit / 4)
            finished.append((cost + 2.5 * (n - i - 1), history))
    if not finished:
        return {}, inf, False
    finished.sort()
    cost, path = finished[0]
    ambiguous = any(other != path and k - cost < 0.45 for k, other in finished[1:])
    return dict(path), cost / n, ambiguous


def align_mode(frame_windows, game, ends, mode, offset, limit, tolerance):
    lo = 0
    matches = {}
    evidence = []
    score = 0
    for frames in frame_windows:
        if not frames:
            continue
        path, cost, ambiguous = align_window(frames, game, ends, lambda t: t - offset,
                                             limit, tolerance, lo)
        evidence.append(dict(window=frames[0].window, matched=len(path), frames=len(frames),
                             score=cost if isfinite(cost) else None, ambiguous=ambiguous))
        if cost > 2.5 or ambiguous or (mode == 'relative' and len(path) < 3):
            continue
        for i, j in path.items():
            matches[frames[i].window, frames[i].id] = game[j]
        if path:
            lo = max(path.values()) + 1
            score += cost * len(path)
    return -len(matches), score, mode, matches, evidence


def relative_alignment(frame_windows, game, ends, limit, tolerance):
    # Relative-only input does not know its absolute time origin. Propose each
    # plausible phase at one sampled window, then score the same origin across
    # all windows (including the multi-second gaps where nothing was sampled).
    eligible = [frames for frames in frame_windows if len(frames) >= 3]
    if not eligible or len(game) < 3:
        return [(0, 0, 'relative', {}, [])]
    anchor = max(eligible, key=len)
    reference = anchor[len(anchor) // 2]
    reference_ns = reference.end - reference.start
    limit = min(limit, max(tolerance * 2, int(statistics.median(g.duration for g in game) * .45)))
    offsets = {reference.end - g.end for g in game if abs(g.duration - reference_ns) <= limit}
    if not offsets:
        return [(0, 0, 'relative', {}, [])]
    best = None
    consensus = None
    for offset in sorted(offsets):
        result = align_mode(frame_windows, game, ends, 'relative', offset, limit, tolerance)
        if best is None or result[0] < best[0] or (result[0] == best[0] and
                                                 result[1] < best[1] - .45):
            best, consensus = result, dict(result[3])
        elif result[0] == best[0] and abs(result[1] - best[1]) < .45:
            consensus = {k: g for k, g in consensus.items() if result[3].get(k) == g}
    count, cost, mode, _, evidence = best
    if len(consensus) != -count:
        evidence = [dict(e, ambiguous=True) if any(key[0] == e['window'] and key not in consensus
                    for key in best[3]) else e for e in evidence]
    return [(-len(consensus), cost, mode, consensus, evidence)]


def align_frames(frame_windows, game, timestamps, clocks, requested, limit, tolerance):
    converters = {key: clock_map(clocks, key) for key in ('mono', 'real')}
    modes = [requested] if requested != 'auto' else (
        ['host', 'mono', 'real', 'relative'] if timestamps else ['relative'])
    results = []
    for mode in modes:
        convert = converters.get(mode) if mode in ('mono', 'real') else None
        if mode in ('mono', 'real') and convert is None:
            continue
        ends = [convert(g.end) if convert else g.end for g in game]
        if any(left >= right for left, right in zip(ends, ends[1:])):
            continue
        if mode == 'relative':
            results.extend(relative_alignment(frame_windows, game, ends, limit, tolerance))
        else:
            results.append(align_mode(frame_windows, game, ends, mode, 0, limit, tolerance))
    if not results:
        raise ValueError(f'no usable {requested} clock pairs for frametimes')
    results.sort(key=lambda item: item[:2])
    best = results[0]
    # Auto must not assign a frame when two equally supported clock domains
    # disagree. An explicit --game-clock can resolve a known clock domain.
    tied = [item for item in results if item[0] == best[0] and item[1] - best[1] < 0.45]
    matches = {k: g for k, g in best[3].items()
               if all(item[3].get(k) == g for item in tied)}
    return matches, dict(clock=best[2], candidates=[item[2] for item in tied], windows=best[4],
                         matched=len(matches))


def clipped(start, end, frame):
    return max(start, frame.start), min(end, frame.end)


def union_ns(intervals):
    total = 0
    end = None
    for a, b in sorted(intervals):
        if b <= a:
            continue
        total += b - (a if end is None else max(a, min(b, end)))
        end = b if end is None else max(b, end)
    return total


def milliseconds(ns):
    return None if ns is None else round(ns / NS_MS, 4)


@dataclass
class Symbols:
    ranges: list
    entries: list
    addresses: list = field(init=False)

    def __post_init__(self):
        self.entries.sort()
        self.addresses = [entry[0] for entry in self.entries]

    def resolve(self, offset, file_offset=True):
        address = offset
        if file_offset and self.ranges:
            for start, size, virtual in self.ranges:
                if start <= offset < start + size:
                    address = virtual + offset - start
                    break
            else:
                return None
        i = bisect_right(self.addresses, address) - 1
        if i >= 0:
            start, size, name = self.entries[i]
            if size == 0 or address < start + size:
                return name, address - start
        return None


def text_symbols(path):
    """Read nm -n/-S or kallsyms text. A .sym uses file offsets; a .nm
    alongside an image uses that image's linked addresses.
    """
    entries = []
    with path.open(encoding='utf-8', errors='replace') as source:
        for line in source:
            row = line.split()
            try:
                address = int(row[0], 16)
                if len(row) > 2 and row[1] in ('t', 'T', 'w', 'W', 'i', 'I'):
                    entries.append((address, 0, row[2]))
                elif len(row) > 3 and row[2] in ('t', 'T', 'w', 'W', 'i', 'I'):
                    entries.append((address, int(row[1], 16), row[3]))
                elif len(row) == 2:
                    entries.append((address, 0, row[1]))
            except (IndexError, ValueError):
                continue
    return Symbols([], entries)


def image_symbols(path):
    data = path.read_bytes()
    if data[:2] == b'MZ' and len(data) >= 0x40:
        pe, = struct.unpack_from('<I', data, 0x3c)
        if pe + 24 > len(data) or data[pe:pe + 4] != b'PE\0\0':
            return Symbols([], [])
        machine, count, _, _, _, opts, _ = struct.unpack_from('<HHIIIHH', data, pe + 4)
        optional = pe + 24
        if optional + opts > len(data) or opts < 120 or count > (len(data) - optional - opts) // 40:
            return Symbols([], [])
        magic, = struct.unpack_from('<H', data, optional)
        if magic not in (0x10b, 0x20b):
            return Symbols([], [])
        directories = optional + (112 if magic == 0x20b else 96)
        if directories + 32 > optional + opts:
            return Symbols([], [])
        export_rva, export_size = struct.unpack_from('<II', data, directories)
        pdata_rva, pdata_size = struct.unpack_from('<II', data, directories + 3 * 8)
        sections = []
        for i in range(count):
            _, virtual_size, rva, raw_size, offset = struct.unpack_from(
                '<8s4I', data, optional + opts + 40 * i)
            if raw_size:
                sections.append((offset, raw_size, rva))

        def raw(rva, size):
            for offset, length, start in sections:
                if start <= rva and rva + size <= start + length:
                    pos = offset + rva - start
                    if pos + size <= len(data):
                        return pos
            return None

        def name_at(rva):
            pos = raw(rva, 1)
            if pos is None:
                return None
            end = data.find(b'\0', pos, min(len(data), pos + 4096))
            return data[pos:end].decode(errors='replace') if end > pos else None

        exports = {}
        pos = raw(export_rva, 40) if export_rva and export_size else None
        if pos is not None:
            (_, _, _, _, _, base, nfuncs, nnames, functions, names, ordinals) = struct.unpack_from(
                '<IIHHIIIIIII', data, pos)
            funcs = raw(functions, 4 * nfuncs) if nfuncs < 1_000_000 else None
            refs = raw(names, 4 * nnames) if nnames < 1_000_000 else None
            ords = raw(ordinals, 2 * nnames) if nnames < 1_000_000 else None
            if funcs is not None and refs is not None and ords is not None:
                for i in range(nnames):
                    ordinal, = struct.unpack_from('<H', data, ords + 2 * i)
                    if ordinal >= nfuncs:
                        continue
                    address, = struct.unpack_from('<I', data, funcs + 4 * ordinal)
                    name_rva, = struct.unpack_from('<I', data, refs + 4 * i)
                    if address and not export_rva <= address < export_rva + export_size:
                        label = name_at(name_rva)
                        if label:
                            exports[address] = label
        entries = []
        # x64 IMAGE_RUNTIME_FUNCTION_ENTRY: begin/end RVA and unwind RVA.
        pos = raw(pdata_rva, pdata_size) if machine == 0x8664 and pdata_size else None
        if pos is not None:
            for i in range(pdata_size // 12):
                start, end, _ = struct.unpack_from('<III', data, pos + i * 12)
                if start < end and raw(start, 1) is not None:
                    entries.append((start, end - start, exports.pop(start, f'sub_{start:x}')))
        entries.extend((address, 0, name) for address, name in exports.items())
        return Symbols(sections, entries)
    if data[:4] != b'\x7fELF' or len(data) < 16 or data[4] not in (1, 2) or data[5] not in (1, 2):
        return Symbols([], [])
    wide = data[4] == 2
    endian = '<' if data[5] == 1 else '>'
    header = struct.unpack_from(endian + ('HHIQQQIHHHHHH' if wide else 'HHIIIIIHHHHHH'), data, 16)
    phoff, shoff = header[4:6]
    phsize, phnum, shsize, shnum = header[8:12]
    ranges = []
    for i in range(phnum):
        ph = struct.unpack_from(endian + ('IIQQQQQQ' if wide else 'IIIIIIII'), data,
                                phoff + i * phsize)
        if ph[0] == 1:  # PT_LOAD
            offset, va, _, fsize = ph[2:6] if wide else ph[1:5]
            ranges.append((offset, fsize, va))
    sections = [struct.unpack_from(endian + ('IIQQQQIIQQ' if wide else 'IIIIIIIIII'),
                                   data, shoff + i * shsize) for i in range(shnum)]
    entries = []
    for section in sections:
        _, typ, _, _, offset, size, link, _, _, entsize = section
        if typ not in (2, 11) or not entsize or link >= len(sections):
            continue
        strings, strsize = sections[link][4:6]
        for pos in range(offset, offset + size, entsize):
            symbol = struct.unpack_from(endian + ('IBBHQQ' if wide else 'IIIBBH'), data, pos)
            if wide:
                name, info, _, shndx, value, size = symbol
            else:
                name, value, size, info, _, shndx = symbol
            if info & 15 not in (2, 10) or not shndx or not 0 < name < strsize:
                continue
            stop = data.find(b'\0', strings + name, strings + strsize)
            if stop != -1:
                entries.append((value, size, data[strings + name:stop].decode(errors='replace')))
    return Symbols(ranges, list(set(entries)))


class Symbolizer:
    def __init__(self, roots, kernel_path, warnings):
        self.roots = roots
        self.warnings = warnings
        self.images = {}
        self.kernel = None
        self.get_link = None
        if kernel_path:
            try:
                with kernel_path.open('rb') as f:
                    binary = f.read(4).startswith(b'\x7fELF')
                self.kernel = image_symbols(kernel_path) if binary else text_symbols(kernel_path)
                self.get_link = next((value for value, _, name in self.kernel.entries
                                      if name == 'lkl_cpu_get'), None)
            except (OSError, ValueError, struct.error) as exc:
                raise ValueError(f'{kernel_path}: {exc}') from exc

    def load(self, path):
        if path in self.images:
            return self.images[path]
        normalized = Path(path.removesuffix(' (deleted)').lstrip('/'))
        names = (normalized, Path(normalized.name)) if '..' not in normalized.parts else ()
        for root in self.roots:
            for name in names:
                binary = root / name
                sidecars = [binary.with_name(binary.name + ext) for ext in ('.sym', '.nm')]
                try:
                    img = image_symbols(binary) if binary.is_file() else Symbols([], [])
                    for sidecar in sidecars:
                        if sidecar.is_file():
                            text = text_symbols(sidecar)
                            if sidecar.suffix == '.nm':
                                text.ranges = img.ranges
                            img = text
                            break
                    if img.entries:
                        self.images[path] = img
                        return img
                except (OSError, ValueError, struct.error):
                    self.warnings[f'cannot read symbols for {path}'] += 1
        self.images[path] = None
        return None

    def user_label(self, path, offset):
        img = self.load(path)
        sym = img.resolve(offset) if img else None
        return f'{path}!{sym[0]}' if sym else f'{path}+0x{offset:x}'

    def kernel_label(self, pc, anchor=None, offset=True):
        value = pc
        if anchor and self.get_link is not None:
            value -= anchor - self.get_link
        sym = self.kernel.resolve(value, file_offset=False) if self.kernel else None
        if sym:
            return f'[guest kernel]!{sym[0]}' + (f'+0x{sym[1]:x}' if offset else '')
        return f'[guest kernel]@0x{pc:x}'


class WindowIndex:
    def __init__(self, win):
        self.win = win
        self.kind = defaultdict(list)
        self.maps = defaultdict(list)
        self.jobs = defaultdict(list)
        self.scanouts = defaultdict(list)
        self.arrivals = {}
        self.stages = defaultdict(list)
        self.tid_by_host = {thread['btid']: tid for tid, thread in win.threads.items()
                            if thread['btid'] > 0}
        self.tid_by_host.update((r.b, r.tid) for r in win.records
                                if r.kind == 'SYS_ENTER' and r.b and r.tid)
        self.tid_by_host.update((r.c >> 32, r.tid) for r in win.records if
                                r.kind in ('PC', 'PC_ENTRY', 'PC_TRAP') and r.c >> 32 and r.tid)
        self.tid_by_host.update((r.a, r.tid) for r in win.records
                                if r.kind == 'SYS_USER' and r.a and r.tid)
        if win.packed_core:
            self.tid_by_host.update((r.a >> 32, r.tid) for r in win.records
                                    if r.kind == 'TOKEN_SPAN' and r.a >> 32 and r.tid)
            self.tid_by_host.update((r.c >> 32, r.tid) for r in win.records
                                    if r.kind == 'MEM_FAULT' and r.c >> 32 and r.tid)
        maps = {}
        paths = {}
        for r in win.records:
            self.kind[r.kind].append(r)
            if r.kind in ('VMA', 'VMA_PATH'):
                key = (r.t, r.tid, r.a, r.b)
                (maps if r.kind == 'VMA' else paths)[key] = r.c
            if (r.kind.startswith(('GPU_JOB_', 'GPU_VENUS_')) or
                    r.kind in ('GPU_RETIRE_HELD', 'GPU_BELL_WAIT', 'GPU_BELL_FD',
                               'GPU_BELL_REWAIT_BEGIN', 'GPU_BELL_REWAIT')):
                self.jobs[r.a].append(r)
            if r.kind == 'GPU_FRAME_ARRIVE':
                self.arrivals[r.a] = r
            elif r.kind in ('GPU_FRAME_STAGE', 'GPU_FRAME_MEMBER', 'GPU_FRAME_LAUNCH',
                            'GPU_FRAME_WL', 'GPU_FRAME_IMAGE', 'GPU_FRAME_ROUTE'):
                self.scanouts[r.a].append(r)
            if r.tid:
                self.stages[r.tid].append(r)
        for key, offset in maps.items():
            when, tgid, start, end = key
            path_id = paths.get(key)
            label = win.paths.get(path_id, f'[path {path_id:#x}]' if path_id is not None
                                  else '[anonymous/unreported mapping]')
            if start < end:
                self.maps[tgid].append((when, start, end, offset, label))

    def user_mapping(self, r):
        choices = [(t, start, offset, path) for t, start, end, offset, path in self.maps[r.c & U32]
                   if start <= r.a < end]
        # VMA walking may be deferred. Prefer the last known mapping at the
        # sample time, otherwise use the first observed compatible mapping.
        before = [m for m in choices if m[0] <= r.t]
        if before or choices:
            _, start, offset, path = (max(before) if before else min(choices))
            return path, offset + r.a - start
        return '[unmapped]', r.a


BOUNDARY_SOURCES = {
    'flush': 'core_virtio_flush',
    'atomic': 'core_drm_atomic',
    'callback': 'core_scanout_callback',
}


def boundary_points(index, source, lo, hi, retained):
    """(time, frame id, identity, record) for one explicit present-boundary source.

    callback: GPU_FRAME_STAGE callback (stage 7) of a core scanout.
    flush:    guest virtio-gpu RESOURCE_FLUSH; identity is (resource, control
              queue sequence). The local scanout ID is linked only through the
              wire fence shared with GPU_FRAME_MEMBER; otherwise it is negative.
    atomic:   guest DRM atomic commit that installs a non-zero framebuffer on
              at least one plane; identity is the commit cookie.
    Sources are never substituted for one another's stages."""
    def inside(r):
        return lo <= r.t < hi and r.t <= retained
    if source == 'callback':
        return [(r.t, r.a, r.a, r) for r in index.kind['GPU_FRAME_STAGE']
                if r.b == 7 and inside(r)]
    if source == 'flush':
        linked = {m.c: m.a for m in index.kind['GPU_FRAME_MEMBER'] if m.c}
        return [(r.t, linked.get(r.c) or -(r.b + 1), (r.a, r.b), r)
                for r in index.kind['DRM_RESOURCE_FLUSH'] if inside(r)]
    if source == 'atomic':
        installs = {r.a for r in index.kind['DRM_ATOMIC_PLANE'] if r.c & U32}
        return [(r.t, -((r.a & 0x7fffffff) + 1), r.a, r)
                for r in index.kind['DRM_ATOMIC'] if r.a in installs and inside(r)]
    raise ValueError(f'unknown frame boundary source {source}')


def sampled_frames(index, source):
    """Frames between consecutive unique present events of ONE explicit source."""
    bounds = index.win.core_bounds
    if bounds is None:
        return []
    lo, hi = bounds
    headers = index.win.layer_headers.values()
    lo = max(lo, max(h['aligned_t0'] for h in headers))
    hi = min(hi, min(h['aligned_t1'] for h in headers))
    # Boundary events come from core; another layer's loss only lowers that
    # layer's per-frame coverage (reported), it does not delete core's frames.
    retained = index.win.layer_headers['core']['retained_t1']
    # A present event can complete a frame that started before the active window.
    # It is a usable left boundary, but not a full measured interval itself.
    points = boundary_points(index, source, lo, hi, retained)
    keys = Counter(p[2] for p in points)
    return [Frame(index.win.id, right[1], left[0], right[0], right[3], BOUNDARY_SOURCES[source])
            for left, right in zip(points, points[1:])
            if left[0] < right[0] and keys[left[2]] == 1 and keys[right[2]] == 1]


def choose_boundary(indexes, requested):
    """One boundary family for the whole capture; frames of different lifecycles
    (flush, atomic commit, scanout callback) are never mixed or substituted."""
    live = [index for index in indexes if index is not None]
    counts = {source: sum(len(sampled_frames(index, source)) for index in live)
              for source in BOUNDARY_SOURCES}
    if requested != 'auto':
        return requested, counts
    # Guest present first (flush, then atomic commit); the scanout callback is
    # the compositor-side completion and is chosen only when no guest present
    # event yields a frame interval.
    for source in BOUNDARY_SOURCES:
        if counts[source]:
            return source, counts
    return None, counts


def overlaps(r, frame):
    return (r.t < frame.end and r.end > frame.start if r.t < r.end
            else frame.start < r.t <= frame.end)


@dataclass(frozen=True)
class Span:
    label: str
    start: int
    end: int
    source: str
    rank: int = 0


def add_span(spans, label, start, end, source, rank=0):
    if start is not None and end is not None and end > start:
        spans.append(Span(label, start, end, source, rank))


def span_ms(spans, frame):
    totals = defaultdict(list)
    for span in spans:
        lo, hi = clipped(span.start, span.end, frame)
        if lo < hi:
            totals[span.label].append((lo, hi))
    return {label: milliseconds(union_ns(parts)) for label, parts in sorted(totals.items())}


def signed64(x):
    return x - (1 << 64) if x & (1 << 63) else x


def first_kind(records, name):
    return next((r for r in records if r.kind == name), None)


def stamp(record):
    return record.t if record is not None else None


WAIT_NATIVE = {
    0: 'read', 1: 'write', 7: 'poll', 16: 'ioctl', 19: 'readv', 20: 'writev',
    23: 'select', 35: 'nanosleep', 42: 'connect', 43: 'accept', 44: 'sendto',
    45: 'recvfrom', 46: 'sendmsg', 47: 'recvmsg', 61: 'wait4', 202: 'futex',
    230: 'clock_nanosleep', 232: 'epoll_wait', 270: 'pselect', 271: 'ppoll',
    281: 'epoll_pwait', 288: 'accept4', 299: 'recvmmsg', 307: 'sendmmsg',
    441: 'epoll_pwait2', 449: 'futex_waitv', 454: 'futex_wake', 455: 'futex_wait',
    456: 'futex_requeue',
}
WAIT_COMPAT = {
    3: 'read', 4: 'write', 54: 'ioctl', 82: 'select', 102: 'socketcall',
    145: 'readv', 146: 'writev', 162: 'nanosleep', 168: 'poll', 240: 'futex',
    256: 'epoll_wait', 267: 'clock_nanosleep', 308: 'pselect', 309: 'ppoll',
    319: 'epoll_pwait', 407: 'clock_nanosleep', 413: 'pselect', 414: 'ppoll',
    422: 'futex', 441: 'epoll_pwait2', 449: 'futex_waitv', 454: 'futex_wake',
    455: 'futex_wait', 456: 'futex_requeue',
}
FD_TYPES = {0o010000: 'pipe', 0o020000: 'character', 0o040000: 'directory',
            0o060000: 'block', 0o100000: 'file', 0o140000: 'socket'}
SYS_STAGES = ('unknown', 'wait', 'bind', 'import', 'prebody', 'handler', 'export',
              'unbind', 'release', 'vec_pre', 'vec_post')
HOST_STATES = ('unknown', 'idle', 'runnable', 'sleep', 'stop', 'zombie', 'wait', 'lock')
FUTEX_OPS = {
    0: 'wait', 1: 'wake', 2: 'fd', 3: 'requeue', 4: 'cmp_requeue', 5: 'wake_op',
    6: 'lock_pi', 7: 'unlock_pi', 8: 'trylock_pi', 9: 'wait_bitset',
    10: 'wake_bitset', 11: 'wait_requeue_pi', 12: 'cmp_requeue_pi', 13: 'lock_pi2',
}
FUTEX_FAST_OUTCOMES = ('hit', 'policy', 'nonempty', 'accounting', 'arguments',
                       'native_gate', 'host_unwind')


def enum(labels, code):
    return labels[code] if code < len(labels) else str(code)


def in_range(value, lo, hi):
    if lo <= value <= hi:
        return value
    return None


def duration_fields(words, specs):
    values, saturated = {}, []
    for (label, bits, scale), code in zip(specs, words):
        missing = (1 << bits) - 1
        values[label] = None if code == missing else code * scale
        if code == missing - 1:
            saturated.append(label)
    return values, saturated


def futex_details(name, params, flags, retval):
    if name not in ('futex', 'futex_waitv', 'futex_wait', 'futex_wake', 'futex_requeue'):
        return None
    operation = name.removeprefix('futex_') if name != 'futex' else 'unknown'
    attempted = bool(flags & (1 << 9))
    code = (flags >> 10) & 7
    result = dict(fast_attempted=attempted, fast_hit=code == 0 if attempted else None,
                  disposition=enum(FUTEX_FAST_OUTCOMES, code) if attempted else None,
                  result=retval, eagain=retval == -11)
    if params is not None:
        arg0, arg1, arg2 = params
        if name == 'futex':
            raw_op = arg1 & U32
            op = raw_op & ~(128 | 256)
            operation = FUTEX_OPS.get(op, f'op_{op}')
            result.update(uaddr=arg0, raw_op=raw_op, op=op, val=arg2 & U32,
                          private=bool(raw_op & 128), clock_realtime=bool(raw_op & 256))
        elif name == 'futex_waitv':
            result.update(waiters=arg0, waiter_count=arg1 & U32, flags=arg2 & U32)
        elif name == 'futex_wait':
            result.update(uaddr=arg0, val=arg1, mask=arg2)
        elif name == 'futex_wake':
            result.update(uaddr=arg0, mask=arg1, requested_wakes=arg2 & U32)
        else:  # futex_requeue's first argument also points to a futex_waitv array.
            result.update(waiters=arg0, flags=arg1 & U32, requested_wakes=arg2 & U32)
    if retval is not None and retval >= 0:
        if operation in ('wake', 'wake_bitset', 'wake_op'):
            result['wake_count'] = retval
        elif operation in ('requeue', 'cmp_requeue', 'cmp_requeue_pi'):
            result['affected_count'] = retval
        elif operation == 'waitv':
            result['waiter_index'] = retval
    result['operation'] = operation
    return result


def sys_call_details(r, stages, args):
    flags, nr = r.a >> 32, r.a & U32
    bits = (('fast_or_attempted', 1), ('no_return', 2), ('ia32', 16), ('unsampled_entry', 32),
            ('native_pre_valid', 64), ('native_post_valid', 128), ('seccomp_refused', 256),
            ('fast_futex_valid', 512), ('duration_saturated', 1 << 13))
    name = (WAIT_COMPAT if flags & 16 else WAIT_NATIVE).get(nr, f'syscall_{nr}')
    timings, saturated = duration_fields((r.c & U32, r.c >> 32),
                                         [('native_pre', 32, 1), ('native_post', 32, 1)])
    params = [args.a, args.b, args.c] if args else None
    result = dict(t=r.t, end=r.end, nr=nr, name=name, flags=[key for key, bit in bits if flags & bit],
                  result=None if flags & 2 else signed64(r.b), args=params)
    futex = futex_details(name, params, flags, result['result'])
    if futex is not None:
        result['futex'] = futex
    if stages:
        words = [(word >> shift) & 0xffff for word in (stages.a, stages.b, stages.c)
                 for shift in range(0, 64, 16)]
        specs = [(key, 16, 128 if key in ('wait', 'handler', 'handler_running') else 32)
                 for key in SYS_STAGES[1:] + ('seccomp', 'handler_running')]
        packed_timings, clipped_ = duration_fields(words, specs)
        timings.update(packed_timings)
        saturated.extend(clipped_)
    result.update(timings_ns=timings, saturated=saturated)
    return result


FAULT_STAGES = ('token', 'bind', 'mmap', 'proj_lock', 'mm', 'project', 'backoff',
                'invalidate', 'prefault', 'tail')


def mem_fault_details(r, stages):
    result = dict(t=r.t, end=r.end, address=r.a, error=r.b & U32,
                  vma_class=(r.b >> 32) & 0xff, vm_fault=(r.b >> 40) & 0x7fffff,
                  map_shortage=bool(r.b >> 63), result=(r.c & U32) - (r.c & (1 << 31)) * 2,
                  btid=r.c >> 32, timings_ns={}, saturated=[])
    if stages:
        bits = stages.a | (stages.b << 64) | (stages.c << 128)
        fields_ = [(bits >> (19*i)) & 0x7ffff for i in range(len(FAULT_STAGES))]
        result['timings_ns'] = {name: units * 64 for name, units in zip(FAULT_STAGES, fields_)}
        if bits >> 191:
            result['saturated'] = [name for name, units in zip(FAULT_STAGES, fields_) if units == 0x7ffff]
    return result


def collect_packed_waits(index):
    waits = defaultdict(list)
    paths = {(r.tid, r.t, r.end): r for r in index.kind['WAIT_PATH']}
    args = {(r.tid, r.t): r for r in index.kind['SYS_ARGS']}
    epoll_by_tid = defaultdict(list)
    for r in index.kind['SYS_EPOLL_WAKE']:
        epoll_by_tid[r.tid].append(r)
    for tid, rows in index.stages.items():
        if not any(r.kind == 'WAIT_OUT' for r in rows):
            continue
        calls = [r for r in rows if r.kind == 'SYS_CALL']
        starts = [r.t for r in calls]
        fds = defaultdict(list)
        for r in rows:
            if r.kind == 'SYS_FD':
                fds[r.a & U32].append(r)
        epoll_wakes = epoll_by_tid.get(tid, ())
        epoll_times = [r.t for r in epoll_wakes]
        for r in rows:
            if r.kind != 'WAIT_OUT':
                continue
            nr, ia32 = r.a >> 49, bool(r.a & (1 << 48))
            path_code = (r.a >> 32) & 0xff
            nr = None if nr == 0x7fff else nr
            name = (WAIT_COMPAT if ia32 else WAIT_NATIVE).get(nr, f'syscall_{nr}')
            klass = ('guest_runnable' if path_code == 2 else 'bind' if path_code == 3
                     else name if nr is not None else 'kernel_sleep')
            pos = bisect_right(starts, r.t) - 1
            call = calls[pos] if pos >= 0 and r.end <= calls[pos].end and calls[pos].a & U32 == nr else None
            params = args.get((tid, call.t)) if call else None
            obj = dict(arg0=r.c, args=[params.a, params.b, params.c] if params else None)
            if name == 'futex':
                obj.update(arg0=r.c & ((1 << 48) - 1), futex_op=r.c >> 48)
            elif name not in ('futex_waitv', 'futex_wait', 'futex_requeue', 'poll', 'ppoll',
                              'select', 'pselect') and nr is not None:
                fd = next((f for f in reversed(fds[r.c & U32]) if call and call.t <= f.t <= r.t),
                          None)
                if name == 'ioctl':
                    obj.update(ioctl_request=r.c >> 32, fd=r.c & U32)
                if fd:
                    fd_class = {1: 'pipe', 2: 'socket', 3: 'eventfd', 4: 'drm', 5: 'epoll'}.get(
                        fd.a >> 48, FD_TYPES.get((fd.a >> 32) & 0xffff))
                    if fd_class:
                        klass += f':{fd_class}'
                    obj.update(fd=fd.a & U32, inode=fd.b, file_object=fd.c)
            wait = dict(start=r.t, state=r.a & U32, path=path_code, pc=r.b,
                        cpu=(r.a >> 40) & 0xff, klass=klass, syscall=nr, obj=obj)
            if r.end > r.t:
                wait['continue'] = r.end
            if (p := paths.get((tid, r.t, r.end))) is not None:
                spans, saturated = duration_fields((p.a & U32, p.b & U32, p.b >> 32, p.c >> 40),
                                                   [('wake',32,1), ('post',32,1), ('sem_return',32,1),
                                                    ('token',24,16)])
                # Saturated values are lower bounds, not exact endpoints.
                usable = {k: v for k, v in spans.items() if v is not None and k not in saturated}
                wait.update(wake_path=(p.c >> 36) & 0xf, wake_flags=(p.c >> 24) & 0xfff,
                            sem_low24=p.c & 0xffffff, durations_ns=spans, saturated=saturated)
                if 'wake' in usable and r.t + usable['wake'] <= r.end:
                    wait.update(wake=r.t + usable['wake'], waker=p.a >> 32)
                end = r.end
                for key in ('token', 'sem_return', 'post'):
                    if key not in usable or end - usable[key] < r.t:
                        break
                    end -= usable[key]
                    wait[key] = end
            if epoll_wakes and r.end > r.t:
                lo = bisect_left(epoll_times, r.t)
                hi = bisect_right(epoll_times, r.end)
                instance = obj.get('file_object') if klass.endswith(':epoll') else None
                matches = [dict(t=w.t, instance=w.a, gtid=w.b, btid=w.c)
                           for w in epoll_wakes[lo:hi] if not instance or w.a == instance]
                if matches:
                    # This is the callback's exact target, not necessarily
                    # the actor or instant that performed the scheduler wake.
                    wait['epoll_wakes'] = matches
            waits[tid].append(wait)
    return waits


def collect_waits(index):
    if index.win.packed_core:
        return collect_packed_waits(index)
    metadata = {(r.kind, r.tid, r.t): r for kind in ('WAIT_SYSCALL', 'WAIT_ARGS')
                for r in index.kind[kind]}
    posts = defaultdict(list)
    for r in index.kind['SEM_POST']:
        posts[r.a].append(r)
    waits = defaultdict(list)
    for tid in {r.tid for r in index.kind['WAIT_OUT']}:
        active = None
        sys_entry = None
        fd_table = {}
        for r in index.stages[tid]:
            if r.layer != 'core':
                continue
            if r.kind == 'SYS_ENTER':
                sys_entry = r
                fd_table.clear()
            elif r.kind == 'SYS_FD' and sys_entry:
                fd_table[r.a & U32] = r
            elif r.kind == 'WAIT_OUT':
                if active:
                    waits[tid].append(active)
                syscall = metadata.get(('WAIT_SYSCALL', tid, r.t))
                args = metadata.get(('WAIT_ARGS', tid, r.t))
                fd = fd_table.get(args.a & U32) if args and syscall and sys_entry and (
                    sys_entry.a == syscall.a) else None
                nr = signed64(syscall.a) if syscall else None
                table = WAIT_COMPAT if syscall and syscall.b else WAIT_NATIVE
                klass = ('guest_runnable' if r.a >> 32 == 2 else
                         table.get(nr, f'syscall_{nr}') if nr is not None and nr >= 0 else
                         'kernel_sleep')
                fd_class = None
                if fd and not klass.startswith(('futex', 'poll', 'ppoll', 'select', 'pselect')):
                    fd_class = {1: 'pipe', 2: 'socket', 3: 'eventfd', 4: 'drm', 5: 'epoll'}.get(
                        fd.a >> 48, FD_TYPES.get((fd.a >> 32) & 0xffff))
                if fd_class:
                    klass += f':{fd_class}'
                active = dict(start=r.t, state=r.a & U32, path=r.a >> 32, pc=r.b,
                              cpu=r.c, klass=klass, syscall=nr,
                              obj=dict(args=[args.a, args.b, args.c] if args else None,
                                       fd=fd.a & U32 if fd_class else None,
                                       inode=fd.b if fd_class else None,
                                       file_object=fd.c if fd_class else None,
                                       futex_op=(args.b & 0x7f if args and klass == 'futex' else None)))
            elif active is not None and r.kind == 'WAIT_WAKE':
                if 'wake' not in active:
                    active.update(wake=r.t, waker=r.a, wake_path=r.b >> 32)
            elif active is not None and r.kind == 'SYS_EPOLL_WAKE':
                active.setdefault('epoll_wakes', []).append(dict(t=r.t, instance=r.a, gtid=r.b, btid=r.c))
            elif active is not None and r.kind in ('WAIT_HANDOFF', 'WAIT_SEM', 'WAIT_TOKEN',
                                                   'WAIT_CONTINUE'):
                key = {'WAIT_HANDOFF': 'handoff', 'WAIT_SEM': 'sem_return',
                       'WAIT_TOKEN': 'token', 'WAIT_CONTINUE': 'continue'}[r.kind]
                if active.setdefault('sem', r.a) != r.a:
                    continue
                active.setdefault(key, r.t)
                if key == 'continue':
                    waits[tid].append(active)
                    active = None
        if active:
            waits[tid].append(active)
    grants = defaultdict(list)
    for r in index.kind['SEM_GRANT']:
        grants[index.tid_by_host.get(r.tid, 0), r.a].append(r)
    for tid, rows in waits.items():
        for wait in rows:
            sem = wait.get('sem')
            wake = wait.get('wake')
            end = wait.get('sem_return')
            if sem and end is not None:
                paired = [g for g in grants.get((tid, sem), ()) if wait['start'] <= g.t <= end]
                if len(paired) == 1:
                    wait['sem_grant'] = paired[0].t
                candidates = [r for r in posts.get(sem, ()) if
                              (wake if wake is not None else wait['start']) <= r.t <=
                              wait.get('sem_grant', end)]
                if len(candidates) == 1:
                    wait.update(post=candidates[0].t, posting_btid=candidates[0].tid)
    return waits


def collect_tokens(index):
    tracks = defaultdict(list)
    native_grants = defaultdict(list)
    token_offers = defaultdict(list)
    for r in index.kind['SEM_GRANT']:
        native_grants[r.tid, r.a].append(r)
    if index.win.packed_core:
        result = {}
        for r in index.kind['TOKEN_SPAN']:
            if not r.tid:
                continue
            waits, owned = result.setdefault(r.tid, ([], []))
            durations, saturated = duration_fields((r.b & U32, r.b >> 32),
                                                   [('grant',32,1), ('acquire',32,1)])
            acq = durations['acquire']
            acquire = (r.t + acq if acq is not None and 'acquire' not in saturated and
                       acq <= r.end - r.t else None)
            granted = durations['grant']
            stop = r.end if acquire is None else acquire
            grant = (r.t + granted if granted is not None and 'grant' not in saturated and
                     r.t + granted <= stop else None)
            if grant is None and r.c and acquire is not None:
                candidates = [g.t for g in native_grants[r.a >> 32, r.c] if r.t <= g.t <= acquire]
                if len(candidates) == 1:
                    grant = candidates[0]
            waits.append(dict(start=r.t, end=acquire, origin=(r.a >> 16) & 0xf,
                              queue=(r.a >> 20) & 0xf, token=r.a & 0xffff,
                              reason=(r.a >> 24) & 0xf, btid=r.a >> 32,
                              enqueue=None, grant=grant, release=r.end, sem=r.c,
                              durations_ns=durations, saturated=saturated,
                              wait_saturated=bool(r.a & (1 << 28))))
            if acquire is not None and acquire < r.end:
                owned.append((acquire, r.end))
        return result
    for r in index.kind['TOKEN_GRANT']:
        token_offers[r.c].append(r)
    for label in ('TOKEN_REQUEST', 'TOKEN_ENQUEUE', 'TOKEN_ACQUIRE', 'TOKEN_RELEASE'):
        for r in index.kind[label]:
            if r.tid:
                tracks[r.tid].append(r)
    result = {}
    for tid, records in tracks.items():
        req = enq = None
        holds = {}
        waits, owned = [], []
        for r in sorted(records, key=lambda r: r.t):
            if r.kind == 'TOKEN_REQUEST':
                req, enq = r, None
            elif r.kind == 'TOKEN_ENQUEUE':
                enq = r
            elif r.kind == 'TOKEN_ACQUIRE':
                holds.setdefault(r.a, r)
                if req:
                    grant = None
                    if enq and enq.c:
                        native = [g for g in native_grants.get((r.c, enq.c), ())
                                  if enq.t <= g.t <= r.t]
                        if len(native) == 1:
                            offers = [g for g in token_offers.get(enq.c, ()) if
                                      g.a == r.a and enq.t <= g.t <= native[0].t]
                            grant = stamp(offers[-1]) if offers else native[0].t
                    waits.append(dict(start=req.t, end=r.t, origin=r.b & 0xff,
                                      queue=(r.b >> 8) & 0xff, token=r.a,
                                      enqueue=stamp(enq), grant=grant))
                req = enq = None
            elif r.kind == 'TOKEN_RELEASE' and r.b != 3 and r.a in holds:
                start = holds.pop(r.a)
                if start.t < r.t:
                    owned.append((start.t, r.t))
        result[tid] = (waits, owned)
    return result


def unpack_words(r):
    return (r.a & U32, r.a >> 32, r.b & U32, r.b >> 32, r.c & U32, r.c >> 32)


def collect_host(index):
    ticks = set()
    for r in index.kind['HCPU_TICKS']:
        ticks.add(r.t)
        ticks.update(r.t + ns for ns in unpack_words(r) if ns)
    ticks = sorted(ticks)
    rows = defaultdict(dict)
    names = dict(index.win.host_threads)
    tails = {(r.tid, r.t, r.a): (r.b & U32).to_bytes(4, 'little')
             for r in index.kind['HCPU_NAME_TAIL']}
    for r in index.kind['HCPU_NAME']:
        names[r.tid] = dict(pid=r.a, name=thread_name(r.b, r.c, tails.get((r.tid, r.t, r.a), b'')))
    process_names = {r.tid: thread_name(r.a, r.b)
                     for r in index.kind['HCPU_PROCESS_NAME'] if r.tid}
    processes = defaultdict(list)
    for r in index.kind['HCPU_PROCESS']:
        if r.tid:
            processes[r.tid].append((r.t, r.a, r.b, r.c))
    for track in processes.values():
        track.sort()
    for kind in ('HCPU_PACK', 'HCPU_RUN', 'HCPU_WIDE'):
        for r in index.kind[kind]:
            if kind == 'HCPU_WIDE':
                rows[r.tid][r.t] = (r.a, r.b)
                continue
            lo, hi = bisect_left(ticks, r.t), bisect_right(ticks, r.end)
            if not lo < hi or ticks[lo] != r.t or ticks[hi - 1] != r.end:
                continue  # Missing tick packet: packed samples no longer align.
            words = unpack_words(r)
            if kind == 'HCPU_PACK' and hi - lo > len(words):
                continue
            for i in range(lo, hi):
                data = words[i - lo] if kind == 'HCPU_PACK' else r.a
                runtime = data >> 21
                if kind == 'HCPU_RUN' and i == lo and r.b:
                    runtime = 2047
                rows[r.tid][ticks[i]] = (data, None if runtime == 2047 else runtime)
    # Runtime deltas are measured between adjacent samples for this TID. The
    # last/observed CPU is not a proof that the thread stayed there.
    samples = defaultdict(list)
    for tid, track in rows.items():
        times = sorted(track)
        for before, t in zip(times, times[1:]):
            data, runtime_us = track[t]
            if runtime_us is not None and runtime_us != U64:
                lastcpu, oncpu = (data >> 3) & 31, (data >> 8) & 31
                samples[tid].append((before, t, data & 7, lastcpu, oncpu,
                                     (data >> 13) & 255, runtime_us * NS_US))
    return samples, names, processes, process_names


def host_frame(frame, index, host, tokens):
    samples, names, processes, process_names = host
    rows = {}
    cpus = defaultdict(lambda: defaultdict(int))
    for btid, track in samples.items():
        guest = index.tid_by_host.get(btid)
        holds = tokens.get(guest, ((), ()))[1]
        on = rq = blocked = observed = with_token = with_known_token = 0
        priority = Counter()
        states = Counter()
        for start, end, state, lastcpu, oncpu, pri, runtime in track:
            lo, hi = clipped(start, end, frame)
            if lo >= hi:
                continue
            observed += hi - lo
            on_ns = min(runtime, end - start) * (hi - lo) // (end - start)
            on += on_ns
            states[enum(HOST_STATES, state)] += 1
            priority[pri] += 1
            # The residual is a state-at-sample estimate, not dispatch timing.
            if oncpu == 31:
                if state == 2:
                    rq += hi - lo - on_ns
                elif state in (3, 4, 6, 7):
                    blocked += hi - lo - on_ns
            cpu = lastcpu if oncpu == 31 else oncpu
            if cpu != 31:
                cpus[cpu][btid] += on_ns
            overlap = union_ns((max(a, lo), min(b, hi)) for a, b in holds)
            if overlap:
                with_known_token += overlap
                with_token += on_ns * overlap // (hi - lo)
        if observed:
            rows[btid] = dict(gtid=guest, **names.get(btid, {}),
                              observed_ms=milliseconds(observed), on_cpu_ms=milliseconds(on),
                              sampled_runqueue_ms=milliseconds(rq), sampled_blocked_ms=milliseconds(blocked),
                              known_token_overlap_ms=milliseconds(with_known_token),
                              on_cpu_in_known_token_overlap_ms=milliseconds(with_token),
                              state_samples=dict(states), priority_samples=dict(priority))
    cpu_rows = {cpu: {tid: milliseconds(ns) for tid, ns in sorted(work.items())}
                for cpu, work in sorted(cpus.items())}
    process_rows = {}
    for pid, track in processes.items():
        runtime_ns = 0
        for (before, start_us, _, _), (end, end_us, _, _) in zip(track, track[1:]):
            lo, hi = clipped(before, end, frame)
            if lo < hi and end > before and end_us >= start_us:
                runtime_ns += (end_us - start_us) * NS_US * (hi - lo) // (end - before)
        if runtime_ns:
            process_rows[pid] = dict(name=process_names.get(pid), runtime_ms=milliseconds(runtime_ns),
                                     basis='process ki_runtime; not additive with per-thread on_cpu_ms')
    # Unlike HCPU_PROCESS, these clocks belong to individual BSD threads.
    # Their deltas cover only adjacent calls within a PF window; prorate
    # intervals crossing a scanout boundary, never extrapolate missing ticks.
    reported = defaultdict(lambda: dict(cpu_ns=0, observed_ns=0, samples=0, role=None))
    for r in index.kind['THR_CPU']:
        lo, hi = clipped(r.t, r.end, frame)
        if not r.tid or hi <= lo or r.end <= r.t or r.b == U64:
            continue
        row = reported[f'{r.layer}:{r.tid}']
        row['cpu_ns'] += r.b * (hi - lo) // (r.end - r.t)
        row['observed_ns'] += hi - lo
        row['samples'] += 1
        row['role'] = THREAD_ROLES.get(r.a, f'role-{r.a}')
    reported_rows = {key: dict(role=row['role'], cpu_ms=milliseconds(row['cpu_ns']),
                               observed_ms=milliseconds(row['observed_ns']),
                               samples=row['samples'],
                               basis='CPU delta exact per sample; frame-edge prorating estimated')
                     for key, row in sorted(reported.items())}
    return dict(threads=rows, processes=process_rows, reported_threads=reported_rows,
                runtime_by_last_or_observed_cpu_ms=cpu_rows,
                note='Runtime deltas prorated at frame boundaries. THR_CPU is native '
                     'per-thread CPU sampled inside PF windows; intervals are not '
                     'extrapolated and guest endpoints can overlap HCPU thread samples; '
                     'the shared softclock thread can run unrelated callouts. '
                     'Process ki_runtime and HCPU are separate, not additive.')


NATIVE_WAIT_KINDS = ('HOST_MUTEX_WAIT', 'HOST_WORD_WAIT', 'HOST_SLEEP', 'HOST_BSD_MUTEX')


def event_group(groups, kind):
    if kind.startswith('DRM_'):
        groups.add('drm')
    if kind.startswith('FUTEX_'):
        groups.add('futex')
    if kind.startswith('MEM_BLK_'):
        groups.add('blk')
    elif kind.startswith('MEM_FAULT'):
        groups.add('fault')
    elif kind.startswith('MEM_'):
        groups.add('memory')
    if kind.startswith('SYS_'):
        groups.add('syscall')


def frame_stage_totals(frame, syscalls, faults):
    totals = defaultdict(int)
    for prefix, groups in (('sys', syscalls), ('mem.fault', faults)):
        for row in groups:
            start, end = row['t'], row['end']
            lo, hi = clipped(start, end, frame)
            for name, duration in row['timings_ns'].items():
                if duration is None:
                    continue
                # Stage positions are not on the wire. At frame boundaries
                # prorate the inclusive duration instead of inventing a span.
                value = duration * (hi - lo) // (end - start) if end > start else duration
                totals[f'{prefix}.{name}'] += value * row.get('sample_weight', 1)
    return {key: milliseconds(value) for key, value in sorted(totals.items())}


def guest_frame(index, frame, waits, tokens, host, symbolizer):
    by_guest = {data['gtid']: data for data in host['threads'].values() if data['gtid']}
    wakes = defaultdict(list)
    for r in index.kind['HOST_WAIT_WAKE']:
        wakes[r.a].append(r)
    threads = {}
    kernel_anchor = next((r.c for r in index.kind['KPC'] if r.c), None)
    seen_frames = set()
    state = {(r.tid, r.t): r for r in index.kind['PC_STATE']}
    entries = defaultdict(list)
    packed = index.win.packed_core
    syscall_stages = {(r.tid, r.t): r for r in index.kind['SYS_STAGES']}
    core_header = index.win.layer_headers.get('core')
    syscall_args = {(r.tid, r.t): r for r in index.kind['SYS_ARGS']} if packed else {}
    fault_stages = {(r.tid, r.t, r.end): r for r in index.kind['MEM_FAULT_STAGES']}
    for r in sorted(index.kind['PC_ENTRY'] + index.kind['PC_TRAP'], key=lambda r: r.t):
        entries[r.tid].append(r.t)
    for tid, records in index.stages.items():
        if not tid:
            continue
        spans = []
        hist_user, hist_kernel, pc_quality, counts = Counter(), Counter(), Counter(), Counter()
        estimated_counts = Counter()
        hist_entry = Counter()
        user_ns = handler_ns = 0
        user_observed = handler_observed = False
        waits_out, token_out = [], []
        native_waits = []
        syscalls, faults = [], []
        futex_calls, futex_keys = Counter(), []
        key_records = [r for r in records if r.layer == 'core' and r.kind == 'FUTEX_KEY'] if packed else []
        key_times = [r.t for r in key_records]
        zero_or_missing = set()
        for r in records:
            if r.layer != 'core' or not overlaps(r, frame):
                continue
            estimated_counts[r.kind] += sample_weight(r, core_header)
            if r.kind == 'PC':
                flags = r.b
                if flags & 33 == 33:
                    # Self-reported at the thread's next entry/trap/signal; PC_STATE.b is
                    # the report age, not a RIP, so no interrupt-frame duplicate key applies.
                    label = symbolizer.user_label(*index.user_mapping(r))
                    hist_user[label] += 1
                    pc_quality['validated_self_report'] += 1
                    continue
                if flags & 0x1f != 0x13:
                    for flag, label in ((1, 'validated'), (4, 'stale_entry'), (8, 'in_entry'),
                                        (16, 'baseline_known'), (32, 'self_report')):
                        if flags & flag:
                            pc_quality[label] += 1
                    pc_quality['excluded'] += 1
                    continue
                extra = state.get((r.tid, r.t))
                epoch = bisect_right(entries[r.tid], r.t)
                # If the sampler returns an unchanged interrupt frame, don't
                # count it repeatedly as if it were fresh execution.
                key = (r.tid, epoch, r.a, extra.a if extra else None,
                       extra.b if extra else None, extra.c if extra else None)
                if extra and key in seen_frames:
                    pc_quality['duplicate_frame'] += 1
                    continue
                seen_frames.add(key)
                label = symbolizer.user_label(*index.user_mapping(r))
                hist_user[label] += 1
                pc_quality['validated_irq_inference'] += 1
            elif r.kind in ('PC_ENTRY', 'PC_TRAP') and r.a:
                hist_entry[symbolizer.user_label(*index.user_mapping(r))] += 1
            elif r.kind == 'KPC' and r.b:
                hist_kernel[symbolizer.kernel_label(r.a, r.c, offset=False)] += 1
            elif r.kind == 'SYS_USER':
                counts[r.kind] += 1
                # Legacy unsigned uticks subtraction wrapped on a counter reset.
                # A statclock tick can exceed a short wall span, but not by >10 ms.
                if r.b != U64 and r.end > r.t and r.b <= r.end - r.t + 10 * NS_MS:
                    lo, hi = clipped(r.t, r.end, frame)
                    user_ns += sample_weight(r, core_header) * r.b * (hi - lo) // (r.end - r.t)
                    user_observed = True
            elif r.kind in NATIVE_WAIT_KINDS:
                counts[r.kind] += 1
                add_span(spans, r.kind.lower(), r.t, r.end, r.kind)
                add_span(spans, 'host_native_wait_union', r.t, r.end, r.kind)
                candidates = [dict(t=w.t, btid=w.b, gtid=w.tid if w.c >> 32 else None)
                              for w in wakes[r.a] if r.t <= w.t <= r.end]
                native_waits.append(dict(record=r.json(), waiter_btid=r.b >> 32,
                                         wake_candidates=candidates))
            elif packed and r.kind == 'SYS_CALL':
                counts[r.kind] += 1
                call = sys_call_details(r, syscall_stages.get((tid, r.t)), syscall_args.get((tid, r.t)))
                call['sample_weight'] = sample_weight(r, core_header)
                syscalls.append(call)
                add_span(spans, 'syscall', r.t, r.end, r.kind)
                if (futex := call.get('futex')) is not None:
                    lo, hi = bisect_left(key_times, r.t), bisect_right(key_times, r.end)
                    futex['keys'] = [key.json() for key in key_records[lo:hi]]
                    add_span(spans, 'futex', r.t, r.end, r.kind)
                    add_span(spans, 'futex.' + futex['operation'], r.t, r.end, r.kind)
                    if frame.start < r.end <= frame.end:
                        futex_calls[f"{call['name']}:{futex['operation']}"] += call['sample_weight']
                        if futex['eagain']:
                            futex_calls['result:EAGAIN'] += 1
                        if futex['disposition'] is not None:
                            futex_calls['fast:' + futex['disposition']] += call['sample_weight']
                        if 'wake_count' in futex:
                            futex_calls['waiters_woken'] += call['sample_weight'] * futex['wake_count']
                running = call['timings_ns'].get('handler_running')
                if running is not None and r.end > r.t:
                    lo, hi = clipped(r.t, r.end, frame)
                    handler_ns += call['sample_weight'] * running * (hi - lo) // (r.end - r.t)
                    handler_observed = True
            elif r.kind == 'FUTEX_KEY':
                counts[r.kind] += 1
                futex_keys.append(r.json())
            elif packed and r.kind == 'MEM_FAULT':
                counts[r.kind] += 1
                faults.append(mem_fault_details(r, fault_stages.get((tid, r.t, r.end))))
                add_span(spans, 'fault', r.t, r.end, r.kind)
            elif packed and r.kind in ('SYS_STAGES', 'SYS_ARGS', 'MEM_FAULT_STAGES'):
                continue
            else:
                groups = set()
                event_group(groups, r.kind)
                for label in groups:
                    counts[r.kind] += 1
                    if label == 'syscall' and r.kind != 'SYS_CALL':
                        label = ('syscall.' + enum(SYS_STAGES, r.a) if r.kind == 'SYS_STAGE'
                                 else r.kind.lower())
                        if r.kind == 'SYS_STAGE' and r.a == 5 and r.c != U64 and r.end > r.t:
                            lo, hi = clipped(r.t, r.end, frame)
                            handler_ns += r.c * (hi - lo) // (r.end - r.t)
                            handler_observed = True
                    elif label == 'fault' and r.kind != 'MEM_FAULT':
                        label = r.kind.removeprefix('MEM_').lower()
                    elif label in ('drm', 'futex', 'memory', 'blk'):
                        label = r.kind.lower()
                    add_span(spans, label, r.t, r.end, r.kind)
                    if r.end == r.t:
                        zero_or_missing.add(label)
        for wait in waits.get(tid, ()):
            end = wait.get('continue', wait.get('wake', wait['start']))
            if end > wait['start']:
                if end <= frame.start or wait['start'] >= frame.end:
                    continue
            elif not frame.start < wait['start'] <= frame.end:
                continue
            keys = [k for k in ('wake', 'post', 'handoff', 'sem_return', 'token', 'continue') if k in wait]
            blocked = wait.get('wake')
            if wait['path'] == 2:
                blocked = wait.get('continue')
            if blocked is not None:
                add_span(spans, f"off_cpu.{wait['klass']}.waker_{wait.get('waker', 'unknown')}",
                         wait['start'], blocked, 'WAIT_OUT')
            wake, post = wait.get('wake'), wait.get('post', wait.get('handoff'))
            add_span(spans, 'wake_to_post', wake, post, 'WAIT_WAKE')
            add_span(spans, 'native_dispatch', post, wait.get('sem_return'), 'SEM_POST')
            add_span(spans, 'resume_token', wait.get('sem_return'), wait.get('token'), 'WAIT_TOKEN')
            add_span(spans, 'guest_continue', wait.get('token'), wait.get('continue'), 'WAIT_CONTINUE')
            site = symbolizer.kernel_label(wait['pc'], kernel_anchor) if wait['pc'] else None
            waits_out.append(dict(**wait, sleep_site=site,
                                  incomplete='continue' not in keys or (wait['path'] != 2 and 'wake' not in keys)))
        for token in tokens.get(tid, ((), ()))[0]:
            end = token.get('release', token['end']) if token['end'] is None else token['end']
            if end > token['start']:
                if token['start'] >= frame.end or end <= frame.start:
                    continue
            elif not frame.start < token['start'] <= frame.end:
                continue
            token_out.append(token)
            label = 'token_resume' if token['origin'] == 1 else 'token_initial'
            add_span(spans, label, token['start'], token['end'], 'TOKEN_ACQUIRE')
            if packed:
                add_span(spans, label + '.request_to_grant', token['start'], token['grant'], 'TOKEN_SPAN')
            else:
                add_span(spans, label + '.occupied_queue_inferred', token['enqueue'], token['grant'],
                         'TOKEN_ENQUEUE')
            add_span(spans, label + '.grant_to_acquire', token['grant'], token['end'], 'TOKEN_GRANT')
        if (not counts and not hist_user and not hist_kernel and not hist_entry
                and not waits_out and not token_out and tid not in by_guest and not pc_quality):
            continue
        if (tid not in index.win.threads and tid not in by_guest and not hist_user and not hist_kernel
                and not hist_entry and not pc_quality and not waits_out and not token_out and
                not any(k.startswith(('SYS_', 'FUTEX_', 'DRM_', 'MEM_FAULT', 'HOST_')) for k in counts)):
            continue
        row = dict(**index.win.threads.get(tid, {}), spans_ms=span_ms(spans, frame),
                   event_counts=dict(counts), estimated_event_counts=dict(estimated_counts),
                   point_observations=sorted(zero_or_missing),
                   waits=waits_out, token_waits=token_out, user_pc=dict(hist_user.most_common()),
                   native_waits=native_waits,
                   futex_completions=dict(futex_calls), futex_keys=futex_keys,
                   syscalls=syscalls, faults=faults, packed_stage_ms=frame_stage_totals(frame, syscalls, faults),
                   kernel_pc=dict(hist_kernel.most_common()), pc_quality=dict(pc_quality),
                   entry_or_trap_pc=dict(hist_entry.most_common()), host_cpu=by_guest.get(tid),
                   user_statclock_ms=milliseconds(user_ns) if user_observed else None,
                   syscall_handler_running_ms=milliseconds(handler_ns) if handler_observed else None)
        threads[tid] = row
    for tid, cpu in by_guest.items():
        if tid not in threads:
            threads[tid] = dict(**index.win.threads.get(tid, {}), host_cpu=cpu)
    return threads


GPU_WAIT_REASONS = (
    'unknown', 'fixed_blob', 'fixed_sync', 'parked_lifetime', 'lifetime_vs_use',
    'flush_writer', 'context_fifo', 'peer_import', 'own_status', 'peer_status',
    'retirement_barrier', 'anchor', 'replay', 'ring_fence', 'ring_response_order',
    'legacy_response_order', 'sync_reply', 'submit_status', 'blob_reply', 'import_reply',
    'retirement_proof', 'scanout_gate', 'scanout_inflight',
    'retire_readback', 'retire_ram_exports', 'context_import_reply', 'context_sync_create',
)
GPU_RETIRE_REASONS = ('unknown', 'stream_lost', 'proof_refused', 'deadline',
                      'context_lost', 'dumb_alias_orphaned', 'blob_owner_lost',
                      'scanout_alias_orphaned')
GPU_FRAME_STAGES = ('unknown', 'readback_begin', 'readback_end', 'pickup', 'copy_done',
                    'present_begin', 'present_return', 'callback', 'drop', 'timeout',
                    'readback_fail', 'copy_begin')
GPU_FRAME_ROUTES = ('unknown', 'copy2d', 'blob', 'readback', 'zero_copy_3d', 'zero_copy_dumb')


def records_json(records):
    return [r.json() for r in sorted(records, key=lambda r: (r.t, r.end))]


def pair(spans, label, start, end, source, rank=0):
    if start and end:
        add_span(spans, label, start.end, end.t, source, rank)


def details(spans):
    return [dict(label=s.label, t=s.start, end=s.end, ms=milliseconds(s.end - s.start),
                 source=s.source) for s in sorted(spans, key=lambda s: (s.start, s.end))]


def wire_guest_key(r):
    # Fence IDs and queue sequences are different namespaces. The guest's
    # virtqueue software sequence is not the core's descriptor/avail index.
    ctx = r.c >> 32 if r.kind == 'DRM_VQ_QUEUED' else r.c
    ring_info = bool(r.a & (1 << 39))
    return ctx, r.a >> 56 if ring_info else None, r.b


def drm_queue_key(r):
    return (r.a >> 32) & 127, r.a & U32


class GpuIndex:
    def __init__(self, index):
        self.index = index
        self.job = {}
        self.writer = defaultdict(list)
        self.queue = defaultdict(list)
        self.wire = defaultdict(list)
        self.signal = defaultdict(list)
        self.waiter = defaultdict(list)
        self.contexts = defaultdict(list)
        self.gpud = defaultdict(list)
        self.render_send = defaultdict(list)
        self.sync_submit = defaultdict(list)
        self.radv = defaultdict(list)
        self.kick = defaultdict(list)
        self.gpu = []
        for kind in ('DRM_VQ_QUEUED', 'DRM_VQ_RESPONSE'):
            for r in index.kind[kind]:
                self.queue[drm_queue_key(r)].append(r)
                if r.b and kind == 'DRM_VQ_QUEUED':
                    self.wire[wire_guest_key(r)].append(r)
        for kind in ('DRM_FENCE_SIGNAL', 'DRM_FENCE_MEMBER', 'DRM_FENCE_WAIT_BEGIN',
                     'DRM_FENCE_WAKE', 'DRM_FENCE_WAIT_END', 'DRM_SYNC_POLL',
                     'DRM_SYNC_POLL_RETURN', 'DRM_SYNC_POLL_WAKE', 'DRM_SYNC_POLL_WAITER',
                     'DRM_SYNC_FILE', 'DRM_SYNCOBJ_ARM', 'DRM_SYNCOBJ_AVAILABLE', 'DRM_SYNCOBJ_WAKE'):
            for r in index.kind[kind]:
                key = (r.a, r.b) if kind == 'DRM_FENCE_MEMBER' else (r.b, r.c)
                self.waiter[key].append(r)
                if kind == 'DRM_FENCE_SIGNAL' and r.a:
                    self.signal[r.a].append(r)
        for k in ('GPU_VTEST_SEND', 'GPU_VTEST_RECV', 'GPU_VTEST_SUBMIT'):
            for r in index.kind[k]:
                self.contexts[r.a].append(r)
        for rows in index.jobs.values():
            header = first_kind(rows, 'GPU_JOB_HEADER')
            result = first_kind(rows, 'GPU_JOB_RESULT')
            byte_info = first_kind(rows, 'GPU_JOB_BYTES')
            if (header and result and result.c and header.b & U32 == 0x0207 and
                    byte_info and byte_info.c & U32 == 0):
                self.writer[header.b >> 32, result.c].append(header.a)
        # Requests and renderer ordinals are independent streams. Only these
        # explicitly request-keyed kinds can be indexed by the vtest ordinal.
        for k, rows in index.kind.items():
            if k.startswith(('GPUD_VTEST_', 'GPUD_BLOB_')) and k != 'GPUD_VTEST_RETIRE':
                for r in rows:
                    self.gpud[r.a].append(r)
            elif k in ('GPUD_LOCK', 'GPUD_SUBMIT_BATCH', 'GPUD_WAIT_SIGNAL', 'GPUD_WAIT_POINT',
                       'GPUD_SYNC_VALUE', 'GPUD_WAIT_FD', 'GPUD_WAIT_LATENCY', 'GPUD_VIRGL_LANE_WAIT'):
                for r in rows:
                    if r.a:
                        self.gpud[r.a].append(r)
            elif k in ('GPUD_CONTEXT_SEND', 'GPUD_CONTEXT_LINK'):
                for r in rows:
                    self.render_send[r.a, r.b if k.endswith('LINK') else r.c].append(r)
                    if k.endswith('LINK') and r.c:
                        self.gpud[r.c].append(r)
            elif k == 'GPUD_SUBMIT_POINT':
                for r in rows:
                    self.sync_submit[r.a].append(r)
            elif k in ('RADV_SUBMIT', 'RADV_SUBMIT_TAG', 'RADV_DEP_WAIT', 'RADV_LOCK_WAIT',
                       'RADV_LOCK_HOLD', 'RADV_RING_CLAIM', 'RADV_RING_WAIT', 'RADV_COPY',
                       'RADV_FLUSH', 'RADV_AGC', 'RADV_GPU_MISSING'):
                for r in rows:
                    self.radv[r.layer, r.a].append(r)
            elif k == 'RADV_KICK':
                for r in rows:
                    self.kick[r.layer, r.a].append(r)
            elif k in ('RADV_GPU', 'RADV_GPU_LATE'):
                for r in rows:
                    if k == 'RADV_GPU':
                        submit, part, begin, end = r.b, r.c, r.t, r.end
                    else:
                        submit, part, begin, end = r.a >> 16, r.a & 0xffff, r.b, r.c
                    if 0 < begin < end:
                        self.gpu.append((r.layer, submit, part, begin, end))
                        self.radv[r.layer, submit].append(r)
        self.gpu.sort(key=lambda row: row[3])

    def guest_command(self, header, byte_info, enqueue, take):
        if not header or not byte_info or not header.c:
            return []
        ctx = header.b >> 32
        ring = (byte_info.c & U32) if byte_info.c >> 32 & 2 else None
        matches = [r for r in self.wire[ctx, ring, header.c] if
                   ((r.a >> 40) & 0xffff) == (header.b & U32)
                   and (not take or r.t <= take.end)
                   and (not enqueue or ((r.a >> 32) & 127) == enqueue.b >> 32)]
        return self.queue[drm_queue_key(matches[0])] if len(matches) == 1 else []

    def fences(self, wire):
        if not wire:
            return []
        signals = self.signal[wire]
        keys = {(r.b, r.c) for r in signals}
        keys.update((r.a, r.b) for r in self.index.kind['DRM_FENCE_MEMBER'] if r.c == wire)
        keys.update((r.b, r.c) for k in ('DRM_FENCE_WAIT_BEGIN', 'DRM_SYNCOBJ_ARM', 'DRM_SYNC_POLL',
                                         'DRM_SYNC_POLL_WAITER')
                    for r in self.index.kind[k] if r.a == wire)
        rows = [r for key in sorted(keys) for r in self.waiter[key]]
        files = {r.a for r in rows if r.kind == 'DRM_SYNC_FILE'}
        return rows + [r for k in ('SYS_EPOLL_CALLBACK', 'SYS_EPOLL_DELIVERY')
                       for r in self.index.kind[k] if r.a in files]

    def command(self, job):
        previous = self.job.get(job)
        if previous is not None:
            return previous
        records = self.index.jobs.get(job, ())
        by_kind = defaultdict(list)
        for r in records:
            by_kind[r.kind].append(r)
        def get(suffix):
            return next(iter(by_kind['GPU_JOB_' + suffix]), None)

        enq, take, hdr, bytes_ = get('ENQUEUE'), get('TAKE'), get('HEADER'), get('BYTES')
        dispatch, result, used, answer = (get(s) for s in ('DISPATCH', 'RESULT', 'USED', 'ANSWER'))
        source = f'core job {job}'
        spans = []
        if take:
            add_span(spans, 'core.inbox', enq.t if enq else take.t, take.end, source, 5)
        for r in by_kind['GPU_JOB_NOTIFY']:
            add_span(spans, 'core.irq_notify', r.t, r.end, source, 14)
        for label, start, end, rank in (
            ('core.defer_dispatch', take, dispatch, 5),
            ('core.execution_observed', dispatch, result, 5), ('core.used_publish', result, used, 5),
            ('core.answer', used, answer, 5), ('core.command_total', enq, answer, -1),
        ):
            pair(spans, label, start, end, source, rank)
        for r in by_kind['GPU_JOB_WAIT']:
            add_span(spans, 'core.wait.' + enum(GPU_WAIT_REASONS, r.b), r.t, r.end, source, 12)
        for r in self.index.kind['GPU_WORKER']:
            if r.a == 1 and r.b == job:
                add_span(spans, 'core.worker_job', r.t, r.end, source, 15)
        for r in self.index.kind['GPU_VQ_LOCK']:
            if r.b == job:
                add_span(spans, 'core.vq_lock', r.t, r.end, source, 14)
        qrows = self.guest_command(hdr, bytes_, enq, take)
        q = first_kind(qrows, 'DRM_VQ_QUEUED')
        response = first_kind(qrows, 'DRM_VQ_RESPONSE')
        fence = hdr.c if hdr else 0
        fences = self.fences(fence)
        pair(spans, 'guest.virtqueue_trip', q, response, f'guest vq seq {q.a & U32}' if q else '', -1)
        pair(spans, 'guest.vq_response_dispatch', used, response, source, 7)
        for signal in (r for r in fences if r.kind == 'DRM_FENCE_SIGNAL'):
            pair(spans, 'guest.fence_signal_after_used', used, signal, source, -1)
        for key, begin, wake, done in (
            ('fence_wait', 'DRM_FENCE_WAIT_BEGIN', 'DRM_FENCE_WAKE', 'DRM_FENCE_WAIT_END'),
            ('sync_poll_check', 'DRM_SYNC_POLL', None, 'DRM_SYNC_POLL_RETURN'),
        ):
            pending = {}
            for r in sorted(fences, key=lambda r: (r.t, r.end)):
                fence_key = r.tid, r.b, r.c
                if r.kind == begin:
                    pending[fence_key] = (r, None)
                elif r.kind == wake and fence_key in pending:
                    pending[fence_key] = pending[fence_key][0], r
                elif r.kind == done and fence_key in pending:
                    start, woke = pending.pop(fence_key)
                    pair(spans, 'guest.' + key, start, r, source, -1)
                    pair(spans, 'guest.fence_wait_to_wake', start, woke, source, -1)
                    pair(spans, 'guest.fence_wake_to_return', woke, r, source, -1)
        if q and q.tid:
            delivery = [r for r in self.index.stages[q.tid]
                        if r.layer == 'core' and r.kind in ('DRM_IOCTL', 'DRM_EXEC') and
                        r.t <= q.t <= r.end and (r.kind != 'DRM_EXEC' or not r.c or r.c == fence)]
            for r in delivery:
                add_span(spans, 'guest.' + r.kind.lower(), r.t, q.t, f'{source}, guest {q.tid}', 7)
                for leg in self.index.stages[q.tid]:
                    if leg.layer == 'core' and leg.kind in ('DRM_EXEC_WAIT', 'DRM_DESC_WAIT',
                                                            'MEM_FAULT') and r.t <= leg.t < q.t:
                        add_span(spans, 'guest.' + leg.kind.lower(), leg.t, min(leg.end, q.t),
                                 f'{source}, guest {q.tid}', 9)
        vtest_ids = [r.b for r in by_kind['GPU_JOB_VTEST']]
        wire_rows = [r for rid in vtest_ids for r in self.contexts.get(rid, ())]
        bell_rows = [r for r in records if r.kind.startswith('GPU_BELL_')]
        for wait in [r for r in bell_rows if r.kind == 'GPU_BELL_WAIT']:
            fd = next((r for r in bell_rows if r.kind == 'GPU_BELL_FD' and
                       (r.b, r.c) == (wait.b, wait.c) and r.t >= wait.t), None)
            pair(spans, 'core.doorbell_wait_to_fd', wait, fd, source, 11)
            arms = [r for r in self.index.kind['GPU_BELL_ARM'] if (r.b, r.c) == (wait.b, wait.c)
                    and r.t >= wait.t]
            if len(arms) == 1:
                bell_rows.extend(arms)
                take_event = next((r for r in self.index.kind['GPU_EVENT_TAKE']
                                   if r.a == arms[0].a and r.end >= arms[0].t), None)
                if take_event:
                    bell_rows.append(take_event)
                    add_span(spans, 'core.doorbell_arm_to_pump', arms[0].end,
                             take_event.end, source, 11)
        for r in wire_rows + bell_rows:
            add_span(spans, r.kind.lower(), r.t, r.end, source, 11)
        ret = dict(job=job, context=hdr.b >> 32 if hdr else None,
                   opcode=hdr.b & U32 if hdr else None, fence=fence or None,
                   queue=enq.b >> 32 if enq else None,
                   avail_index=(enq.b >> 16) & 0xffff if enq else None,
                   descriptor=enq.b & 0xffff if enq else None,
                   bytes=bytes_.b >> 32 if bytes_ else None,
                   flags=bytes_.c >> 32 if bytes_ else None, ring=bytes_.c & U32 if bytes_ else None,
                   stage_ns={key: r.end if key == 'take' else r.t for key, r in (
                       ('enqueue', enq), ('take', take), ('dispatch', dispatch), ('result', result),
                       ('used', used), ('answer', answer)) if r},
                   spans=details(spans), guest_queue=records_json(qrows), fences=records_json(fences),
                   vtest_ids=vtest_ids, vtest=records_json(wire_rows + bell_rows),
                   retire_held=[dict(proof=r.b >> 32, reason=enum(GPU_RETIRE_REASONS, r.b & U32),
                                     resource=r.c or None, t=r.t)
                                for r in by_kind['GPU_RETIRE_HELD']],
                   records=records_json(records))
        self.job[job] = ret, spans
        return ret, spans

    def utilization(self, frame):
        layers = self.index.win.quality()
        intervals = [(max(a, frame.start), min(b, frame.end)) for _, _, _, a, b in self.gpu
                     if a < frame.end and b > frame.start]
        busy = union_ns(intervals)
        first = min((a for _, _, _, a, _ in self.gpu), default=frame.end)
        last = max((b for _, _, _, _, b in self.gpu), default=frame.start)
        observed_parts = {(layer, submit, part) for layer, submit, part, _, _ in self.gpu}
        needed = {(layer, submit, r.b) for (layer, submit), rows in self.radv.items() for r in rows
                  if r.kind == 'RADV_AGC' and r.c}
        missing = self.index.kind['RADV_GPU_MISSING']
        valid = [k for k in ('gpud', 'comp') if k in layers]
        covered = (len(valid) == 2 and all(not layers[k]['mismatch'] and
                                           layers[k]['aligned_t0'] <= frame.start < frame.end <=
                                           layers[k]['retained_t1'] for k in valid)
                   and not missing and not (needed - observed_parts))
        from_, to = clipped(first, last, frame)
        internal_idle = max(0, to - from_ - busy) if covered and to > from_ else None
        return dict(observed_busy_ms=milliseconds(busy)
                    if intervals or (covered and to > from_) else None,
                    internal_idle_ms_inferred=milliseconds(internal_idle),
                    unknown_ms=milliseconds(frame.end - frame.start - busy - (internal_idle or 0)),
                    physical_queue=0, missing_parts=len(needed - observed_parts),
                    missing_reports=len(missing), interval_count=len(intervals),
                    note='Hardware interval union; idle inferred inside the timestamp frontier only, '
                         'when frontend coverage is retained and recorded AGC parts have timestamps.')


def block_frame(index, frame):
    groups = defaultdict(list)
    for key in ('MEM_BLK_QUEUE', 'MEM_BLK_ISSUE', 'MEM_BLK_BACKEND', 'MEM_BLK_COMPLETE',
                'MEM_BLK_HOST_READ', 'MEM_BLK_ABORT', 'MEM_BLK_READ_DST'):
        for r in index.kind[key]:
            if key == 'MEM_BLK_QUEUE':
                disk = (r.c >> 16) & 0xffff
            elif key == 'MEM_BLK_READ_DST':
                disk = r.c >> 32
            else:
                disk = r.b
            groups[disk, r.a].append(r)
    spans, rows = [], []
    file_waits = [r for r in index.kind['MEM_FILE_FAULT_IO'] if overlaps(r, frame) and
                  r.c & 0xff in (2, 3) and not r.c & 0x100]
    swap_wakes = defaultdict(list)
    for k in ('MEM_SWAP_READ_WAKE', 'MEM_SWAP_WRITE_WAKE'):
        for r in index.kind[k]:
            swap_wakes[k, r.a, r.b, r.c >> 32].append(r)
    swap_io = [r for k in ('MEM_SWAP_READ', 'MEM_SWAP_WRITE') for r in index.kind[k]
               if r.b < U64 - 2]
    possible = defaultdict(set)
    for key, records in groups.items():
        enqueue = first_kind(records, 'MEM_BLK_QUEUE')
        done = first_kind(records, 'MEM_BLK_COMPLETE')
        if not done:
            continue
        dma = [r for r in records if r.kind == 'MEM_BLK_READ_DST']
        for fault in file_waits:
            if fault.t <= done.t <= fault.end and any(
                    r.b <= fault.b < r.b + (r.c & U32) for r in dma):
                possible['file_dma_page', fault].add(key)
        if enqueue:
            io_op = enqueue.c & 127
            sectors = (enqueue.c >> 32) // 512
            for io in swap_io:
                if (io_op != (0 if io.kind == 'MEM_SWAP_READ' else 1) or io.t > enqueue.t or
                        not enqueue.b <= io.b < enqueue.b + sectors):
                    continue
                wake = swap_wakes[io.kind + '_WAKE', io.a, io.b, io.c >> 32]
                if any(done.t <= r.t and r.t > frame.start and io.t < frame.end for r in wake):
                    possible['swap_entry_sector_inferred', io].add(key)
    links = defaultdict(list)
    for (method, r), options in possible.items():
        if len(options) == 1:
            links[next(iter(options))].append(dict(method=method, tid=r.tid, request=r.json()))
    for (disk, seq), records in sorted(groups.items()):
        enqueue = first_kind(records, 'MEM_BLK_QUEUE')
        issue = first_kind(records, 'MEM_BLK_ISSUE')
        done = first_kind(records, 'MEM_BLK_COMPLETE')
        if not (any(overlaps(r, frame) for r in records) or
                (enqueue and done and enqueue.t < frame.end and done.end > frame.start)):
            continue
        request = []
        source = f'blk {disk}:{seq}'
        pair(request, 'blk.queue', enqueue, issue, source)
        pair(request, 'blk.issue_to_ack', issue, done, source)
        pair(request, 'blk.total', enqueue, done, source)
        for r in records:
            if r.kind in ('MEM_BLK_BACKEND', 'MEM_BLK_HOST_READ'):
                add_span(request, r.kind.lower(), r.t, r.end, source)
        spans.extend(request)
        rows.append(dict(disk=disk, sequence=seq, swap=bool(enqueue.c & 128) if enqueue else None,
                         op=enqueue.c & 127 if enqueue else None, sector=enqueue.b if enqueue else None,
                         guest_notifier=enqueue.tid if enqueue and enqueue.tid else None,
                         fault_or_swap_joins=links[disk, seq],
                         spans=details(request), records=records_json(records)))
    return rows, spans


def frontend_spans(records, source, base_rank=20):
    spans = []
    for r in records:
        label = r.kind.lower().replace('_', '.', 1)
        if r.kind == 'GPUD_LOCK':
            suffix = str(r.b >> 32)
            acquire = in_range(r.c, r.t, r.end)
            add_span(spans, f'gpud.lock_wait.{suffix}', r.t, acquire, source, base_rank + 2)
            add_span(spans, f'gpud.lock_hold.{suffix}', acquire, r.end, source, base_rank + 1)
        elif r.kind in ('VIRGL_LOCK', 'VIRGL_QUEUE_LOCK'):
            acquire = r.t + min(r.c, r.end - r.t)
            add_span(spans, label + '.wait', r.t, acquire, source, base_rank + 2)
            add_span(spans, label + '.hold', acquire, r.end, source, base_rank + 1)
        elif r.kind == 'GPUD_VTEST_READ':
            add_span(spans, label, min(r.b or r.t, r.t), r.end, source, base_rank)
        elif r.kind == 'RADV_KICK':
            pickup = in_range(r.b, r.t, r.end)
            add_span(spans, 'radv.kick_queue', r.t, pickup, source, base_rank)
            add_span(spans, 'radv.kick_service', pickup, r.end, source, base_rank)
        elif r.kind == 'RADV_GPU_LATE':
            add_span(spans, 'radv.gpu', r.b, r.c, source, base_rank + 4)
        elif r.kind not in ('VIRGL_RING_NESTED_CMD', 'VIRGL_INLINE_NESTED_CMD',
                            'VIRGL_FENCE_WAIT', 'VIRGL_LOCK_SUMMARY', 'VIRGL_LANE_DRAIN',
                            'VIRGL_RING_CMD_SUMMARY', 'VIRGL_RING_NESTED_CMD_SUMMARY'):
            # WaitForFences wall is inclusive of GPU execution; retain it in
            # the timeline, but don't call it CPU service on the path.
            add_span(spans, label, r.t, r.end, source, base_rank)
    return spans


def vtest_bridge(gpu):
    """Find one-to-one connection mappings from shared protocol anchors."""
    by_ordinal = defaultdict(list)
    for req, rows in gpu.gpud.items():
        wire = first_kind(rows, 'GPUD_VTEST_READ')
        batch = first_kind(rows, 'GPUD_SUBMIT_BATCH')
        if wire and batch and batch.c:
            by_ordinal[req & U32].append((req, wire, batch))
    matches = defaultdict(set)
    for rid, rows in gpu.contexts.items():
        submit = first_kind(rows, 'GPU_VTEST_SUBMIT')
        send = first_kind(rows, 'GPU_VTEST_SEND')
        if not submit or not send or not submit.b >> 32 or not submit.c:
            continue
        sync, ring = submit.b >> 32, submit.b & U32
        for req, wire, batch in by_ordinal[rid & U32]:
            if wire.c >> 32 != send.b & U32 or batch.b >> 32 != ring or wire.end < send.t:
                continue
            points = gpu.sync_submit.get(((req >> 32) << 32) | sync, ())
            if any(p.c == submit.c and p.b == batch.c for p in points):
                matches[rid >> 32].add(req >> 32)
    reverse = Counter(conn for group in matches.values() for conn in group)
    return {core: next(iter(group)) for core, group in matches.items()
            if len(group) == 1 and reverse[next(iter(group))] == 1}


def resolve_vtest(gpu, job):
    results = []
    for rec in gpu.index.jobs.get(job, ()):
        if rec.kind != 'GPU_JOB_VTEST':
            continue
        rid = rec.b
        conn = gpu.conn_bridge.get(rid >> 32)
        if conn is None:
            continue
        req = (conn << 32) | (rid & U32)
        read = first_kind(gpu.gpud.get(req, ()), 'GPUD_VTEST_READ')
        send = first_kind(gpu.contexts.get(rid, ()), 'GPU_VTEST_SEND')
        if read and send and read.c >> 32 == send.b & U32 and read.end >= send.t:
            results.append((rid, req))
    return sorted(set(results))


def records_for_request(gpu, req):
    index = gpu.index
    rows = list(gpu.gpud.get(req, ()))
    for r in tuple(rows):
        if r.kind == 'GPUD_CONTEXT_LINK':
            send_rows = gpu.render_send[r.a, r.b]
            rows.extend(send_rows)
            for k in ('VIRGL_CONTEXT_RECV', 'VIRGL_CONTEXT_DISPATCH', 'VIRGL_INLINE_CMD',
                      'VIRGL_INLINE_NESTED_CMD', 'VIRGL_RING_NOTIFY'):
                rows.extend(v for v in index.kind[k] if v.a == r.a and
                            (v.b if 'INLINE' in k else v.c) == r.b)
    batch = first_kind(rows, 'GPUD_SUBMIT_BATCH')
    dispatch = first_kind(rows, 'GPUD_VTEST_DISPATCH')
    if batch and dispatch and batch.c:
        vctx = dispatch.b & U32
        ring = batch.b >> 32
        for k in ('GPUD_FENCE_SEND', 'GPUD_FENCE_RETIRE', 'GPUD_FENCE_LATENCY'):
            for matched in index.kind[k]:
                if matched.a != vctx or matched.c != batch.c or matched.b >> 32 != ring:
                    continue
                rows.append(matched)
                for vk in ('VIRGL_FENCE_MARKER', 'VIRGL_FENCE_WAIT', 'VIRGL_FENCE_COMPLETE',
                           'VIRGL_FENCE_PUBLISH', 'VIRGL_FENCE_WAKE'):
                    rows.extend(v for v in index.kind[vk] if (v.a, v.b, v.c) ==
                                (matched.a, ring, matched.b & U32))
        rows.extend(r for r in index.kind['GPUD_VTEST_RETIRE'] if (r.a, r.b, r.c) ==
                    (dispatch.b, ring, batch.c))
        rows.extend(r for r in index.kind['GPUD_WAIT_SIGNAL']
                    if r.b == batch.c and r.a >> 32 == req >> 32)
    return sorted(set(rows), key=lambda r: (r.t, r.end))


def native_submits(gpu, rows):
    """Correlate native Vulkan calls, then preserve the exact RADV submit IDs."""
    index = gpu.index
    scopes = [r for r in rows if r.kind in ('VIRGL_CONTEXT_DISPATCH', 'VIRGL_RING_CMD',
                                           'VIRGL_FENCE_MARKER')]
    calls = [r for r in index.kind['VIRGL_QUEUE_SUBMIT'] if any(
        s.a == r.a and s.tid == r.tid and s.t <= r.t <= r.end <= s.end for s in scopes)]
    result = set()
    for call in calls:
        queue_ids = {r.a for r in index.kind['RADV_QUEUE_ID'] if
                     r.layer == call.layer and r.b == call.b}
        if len(queue_ids) != 1:
            continue
        submit_ids = {r.a for r in index.kind['RADV_SUBMIT'] if
                      r.layer == call.layer and r.b in queue_ids and r.tid == call.tid and
                      call.t <= r.t <= r.end <= call.end}
        if len(submit_ids) == 1:
            result.add((call.layer, next(iter(submit_ids))))
    return result, calls


def radv_submit_spans(gpu, layer, submit, source, rank):
    rows = list(gpu.radv.get((layer, submit), ()))
    spans = frontend_spans(rows, source, rank)
    kick_rows = []
    for agc in (r for r in rows if r.kind == 'RADV_AGC' and r.c):
        for origin, sid, part, begin, _ in gpu.gpu:
            if (origin, sid, part) == (layer, submit, agc.b):
                add_span(spans, 'radv.agc_to_gpu', agc.end, begin, source, rank - 2)
        kick_rows.extend(gpu.kick.get((layer, agc.c), ()))
    spans.extend(frontend_spans(set(kick_rows), source, rank + 1))
    return rows + kick_rows, spans


def command_frontend(gpu, job):
    spans = []
    trace = []
    for core_req, gpud_req in resolve_vtest(gpu, job):
        src = f'vtest core {core_req:#x} → gpud {gpud_req:#x} (sync ID/value + request signature)'
        rows = records_for_request(gpu, gpud_req)
        index = gpu.index
        seq = next((r for r in index.jobs[job] if r.kind == 'GPU_VENUS_SEQ' and r.b == 190), None)
        venus = next((r for r in index.jobs[job] if r.kind == 'GPU_VENUS_CMD' and r.b >> 32 == 190),
                     None)
        if seq and venus:
            for notify in [r for r in rows if r.kind == 'VIRGL_RING_NOTIFY' and r.b == venus.c]:
                batches = [r for r in index.kind['VIRGL_RING_BATCH'] if
                           (r.a, r.b) == (notify.a, notify.b) and r.end >= notify.t and
                           (((r.c & U32) - (r.c >> 32)) & U32) >=
                           ((seq.c - (r.c >> 32)) & U32) > 0]
                if len(batches) == 1:
                    batch = batches[0]
                    rows.append(batch)
                    for key in ('VIRGL_RING_COPY', 'VIRGL_RING_CMD', 'VIRGL_RING_NESTED_CMD',
                                'VIRGL_RING_HEAD', 'VIRGL_RING_PICKUP'):
                        rows.extend(r for r in index.kind[key] if (r.a, r.b) == (batch.a, batch.b)
                                    and batch.t <= r.t <= r.end <= batch.end)
        submit_ids, native = native_submits(gpu, rows)
        rows.extend(native)
        spans.extend(frontend_spans(rows, src))
        send = first_kind(gpu.contexts[core_req], 'GPU_VTEST_SEND')
        receive = first_kind(rows, 'GPUD_VTEST_READ')
        pair(spans, 'vtest.transport_to_read', send, receive, src, 18)
        pair(spans, 'vtest.read_to_dispatch', receive, first_kind(rows, 'GPUD_VTEST_DISPATCH'),
             src, 18)
        pair(spans, 'virgl.context_transport', first_kind(rows, 'GPUD_CONTEXT_SEND'),
             first_kind(rows, 'VIRGL_CONTEXT_RECV'), src, 25)
        pair(spans, 'virgl.context_pickup', first_kind(rows, 'VIRGL_CONTEXT_RECV'),
             first_kind(rows, 'VIRGL_CONTEXT_DISPATCH'), src, 25)
        pair(spans, 'virgl.completion_to_publish', first_kind(rows, 'VIRGL_FENCE_COMPLETE'),
             first_kind(rows, 'VIRGL_FENCE_PUBLISH'), src, 25)
        pair(spans, 'virgl.publish_to_wake', first_kind(rows, 'VIRGL_FENCE_PUBLISH'),
             first_kind(rows, 'VIRGL_FENCE_WAKE'), src, 25)
        pair(spans, 'gpud.renderer_to_retire', first_kind(rows, 'VIRGL_FENCE_WAKE'),
             first_kind(rows, 'GPUD_FENCE_RETIRE'), src, 22)
        pair(spans, 'gpud.retire_to_doorbell', first_kind(rows, 'GPUD_FENCE_RETIRE'),
             first_kind(rows, 'GPUD_WAIT_SIGNAL'), src, 22)
        for layer, submit in sorted(submit_ids):
            radv, radv_spans = radv_submit_spans(gpu, layer, submit, f'{src}, RADV {submit}', 28)
            rows.extend(radv)
            spans.extend(radv_spans)
        trace.append(dict(core_request=core_req, gpud_request=gpud_req, inference=src,
                          radv_submits=sorted(submit_ids), records=records_json(set(rows))))
    return trace, spans


def compositor(gpu, frame, scan):
    index = gpu.index
    image = first_kind(scan, 'GPU_FRAME_IMAGE')
    wl = first_kind(scan, 'GPU_FRAME_WL')
    launch = first_kind(scan, 'GPU_FRAME_LAUNCH')
    zero_copy = bool(image or (launch and launch.c))
    wire_seq = image.c if image else launch.c if launch else 0
    commit = None
    rows = []
    if zero_copy and wire_seq:
        rows.extend(r for r in index.kind['COMP_ZC_RECV'] if r.a == wire_seq and
                    (not image or r.b == image.b))
        binds = [r for r in index.kind['COMP_ZC_BIND'] if r.b == wire_seq]
        if len({r.a for r in binds if r.c == 1}) == 1:
            commit = next(r.a for r in binds if r.c == 1)
        rows.extend(binds)
        rows.extend(r for r in index.kind['COMP_ZC_DONE'] if r.b == wire_seq)
        if image:
            for key in ('COMP_ZC_ACQUIRE', 'COMP_ZC_MAP', 'COMP_ZC_IMPORT'):
                # Import/mapping is a resource lifetime event; do not charge
                # earlier imports of this cached handle to every use.
                rows.extend(r for r in index.kind[key] if r.a == image.b and
                            (not launch or r.end >= launch.t) and r.t <= frame.end)
    elif wl:
        binds = [r for r in index.kind['COMP_SHM_BIND'] if (r.b, r.c) == (wl.b, wl.c)]
        if len({r.a for r in binds}) == 1:
            commit = binds[0].a
        rows.extend(binds)
        for key in ('COMP_SHM_RECV', 'COMP_SHM_UPLOAD', 'COMP_SHM_DONE', 'COMP_SHM_BUFFER'):
            rows.extend(r for r in index.kind[key] if (r.a, r.b) == (wl.b, wl.c))
        pools = {r.c >> 32 for r in rows if r.kind == 'COMP_SHM_BUFFER'}
        rows.extend(r for r in index.kind['COMP_SHM_MAP'] if r.a in pools and
                    (not launch or r.end >= launch.t) and r.t <= frame.end)
    submit_ids = set()
    if commit:
        for key in ('COMP_FRAME_EVENT', 'COMP_SCENE_BUILD', 'COMP_NATIVE_SUBMIT', 'COMP_GPU_PASS',
                    'COMP_WAIT_QUEUE', 'COMP_RENDER_DONE', 'COMP_RENDER_HANDLED', 'COMP_FLIP_SUBMIT',
                    'COMP_FLIP_RECV', 'COMP_FLIP_HANDLE', 'COMP_VBLANK', 'COMP_CALLBACKS',
                    'COMP_OUTPUT_COMMIT'):
            rows.extend(r for r in index.kind[key] if r.a == commit)
        submit_ids.update(r.a for r in index.kind['RADV_SUBMIT_TAG'] if
                          r.layer == 'comp' and r.b == commit)
    source = f'compositor commit {commit}' if commit else f'compositor receipt of frame {frame.id}'
    spans = frontend_spans(rows, source, 30)
    receive = first_kind(rows, 'COMP_ZC_RECV' if zero_copy else 'COMP_SHM_RECV')
    pair(spans, 'present.core_transport_to_receive', image if zero_copy else wl,
         receive, source, 29)
    event = first_kind(rows, 'COMP_FRAME_EVENT')
    pair(spans, 'present.receive_to_scene', receive, event, source, 29)
    pair(spans, 'present.scene_to_submit', first_kind(rows, 'COMP_SCENE_BUILD'),
         first_kind(rows, 'COMP_NATIVE_SUBMIT'), source, 28)
    pair(spans, 'present.render_completion_dispatch', first_kind(rows, 'COMP_RENDER_DONE'),
         first_kind(rows, 'COMP_RENDER_HANDLED'), source, 29)
    flips = defaultdict(list)
    for r in rows:
        if r.kind.startswith('COMP_FLIP_'):
            flips[r.b].append(r)
    for flip, leg in flips.items():
        submit, received, handled = (first_kind(leg, 'COMP_FLIP_' + name)
                                     for name in ('SUBMIT', 'RECV', 'HANDLE'))
        link = f'{source}, flip {flip}'
        if submit and submit.c & U32 == 0:
            pair(spans, 'present.videoout_wait', submit, received, link, 29)
        pair(spans, 'present.flip_dispatch', received, handled, link, 29)
    for submit in submit_ids:
        radv_rows, radv_spans = radv_submit_spans(gpu, 'comp', submit,
                                                f'{source}, RADV submit {submit}', 33)
        spans.extend(radv_spans)
        rows.extend(radv_rows)
    cpu_observed = {}
    for label, key, attr in (('scene_build', 'COMP_SCENE_BUILD', 'b'),
                             ('native_submit', 'COMP_NATIVE_SUBMIT', 'c')):
        times = [getattr(r, attr) for r in rows if r.kind == key and getattr(r, attr) != U64]
        cpu_observed[label] = milliseconds(sum(times)) if times else None
    return dict(commit=commit, img_seq=wire_seq or None,
                wl_callback=[wl.b, wl.c] if wl else None, radv_submits=sorted(submit_ids),
                cpu_ms=cpu_observed, records=records_json(rows), spans=details(spans)), spans


def present_frame(gpu, frame):
    index = gpu.index
    scan = index.scanouts[frame.id]
    launch = first_kind(scan, 'GPU_FRAME_LAUNCH')
    among = [r for r in scan if r.kind in ('GPU_FRAME_LAUNCH', 'GPU_FRAME_ROUTE')]
    route = enum(GPU_FRAME_ROUTES, among[-1].b & U32) if among else None
    resource = among[-1].b >> 32 if among else None
    local = {r.b: r for r in scan if r.kind == 'GPU_FRAME_STAGE'}
    members = {r.b: r.c for r in scan if r.kind == 'GPU_FRAME_MEMBER'}
    arrivals = [index.arrivals[job] for job in members if job in index.arrivals]
    source = f'core scanout {frame.id}'
    spans = []
    arrivals.sort(key=lambda r: r.t)
    if arrivals:
        pair(spans, 'present.flush_to_launch', arrivals[0], launch, source, 6)
    for label, start, end in (
        ('launch_to_readback', launch, local.get(1)), ('readback', local.get(1), local.get(2)),
        ('readback_pickup', local.get(2), local.get(3)),
        ('copy', local.get(11) or local.get(3), local.get(4)),
        ('before_present', local.get(4) or local.get(3) or launch, local.get(5)),
        ('present_call', local.get(5), local.get(6)),
        ('callback_wait', local.get(6), local.get(7)),
    ):
        pair(spans, 'present.' + label, start, end, source, 8)
    gates = [r for r in index.kind['GPU_FRAME_GATE'] if r.a in members]
    gates_labels = {1: 'readback', 2: 'inflight_frame', 4: 'writer', 8: 'buffer', 16: 'image'}
    for r in gates:
        add_span(spans, 'present.gate.' + gates_labels.get(r.b, str(r.b)), r.t, r.end, source, 12)
    comp, comp_spans = compositor(gpu, frame, scan)
    spans.extend(comp_spans)
    # Explicit links only: the flush member(s) that reached this local scanout
    # and the renderer sync point that gated their image writer.
    dependencies = []
    candidates = []
    for job in members:
        arrival = index.arrivals.get(job)
        if arrival:
            candidates.append((arrival.t, 'flush', job, arrival.t))
        for r in index.kind['GPU_FRAME_WRITER']:
            if r.a != job or not r.c:
                continue
            jobs = gpu.writer[r.b, r.c]
            supported = [(gpu.command(dep)[0]['stage_ns'].get('result'), dep) for dep in jobs
                         if dep != job]
            ready = [(t, dep) for t, dep in supported if t is not None and
                     (not launch or t <= launch.t)]
            if ready:
                t, dep = max(ready)
                candidates.append((t, 'writer_sync', dep, t))
    path_spans = list(spans)
    if candidates:
        _, relation, job, stop = max(candidates)
        seen = set()
        while job not in seen:
            seen.add(job)
            ret, job_spans = gpu.command(job)
            dependencies.append(dict(relation=relation, job=job, resolved_at=stop,
                                     guest_queue=ret['guest_queue']))
            _, host_spans = command_frontend(gpu, job)
            path_spans.extend(Span(s.label, s.start, min(s.end, stop), s.source, s.rank)
                              for s in job_spans + host_spans if s.rank > 0 and s.start < stop)
            prev = []
            for r in index.jobs.get(job, ()):
                if r.kind == 'GPU_JOB_DISPATCH' and r.b and r.b != job:
                    leader = gpu.command(r.b)[0]['stage_ns'].get('result')
                    if leader is not None and leader <= stop:
                        prev.append((leader, 'coalesced_leader', r.b))
                elif r.kind == 'GPU_JOB_WAIT' and r.b in (10, 15) and r.c:
                    answer = gpu.command(r.c)[0]['stage_ns'].get('answer')
                    if answer is not None and r.t <= answer <= min(r.end, stop):
                        prev.append((answer, enum(GPU_WAIT_REASONS, r.b), r.c))
            if not prev:
                break
            stop, relation, job = max(prev)
    return dict(resource=resource, route=route, scanout_members=members,
                stages_ns={enum(GPU_FRAME_STAGES, k): r.t for k, r in sorted(local.items())},
                dependencies=dependencies, spans=details(spans), compositor=comp,
                records=records_json(scan + arrivals + gates)), spans, path_spans


def critical_path(frame, spans):
    """Backtrack the capture's observed dependencies, with exclusive wall time."""
    pieces = []
    candidates = []
    edges = {frame.start, frame.end}
    for s in spans:
        lo, hi = clipped(s.start, s.end, frame)
        if lo < hi and s.rank > 0:
            candidates.append((lo, hi, s))
            edges.update((lo, hi))
    edges = sorted(edges)
    for lo, hi in reversed(list(zip(edges, edges[1:]))):
        choices = [s for a, b, s in candidates if a <= lo and hi <= b]
        if choices:
            s = max(choices, key=lambda item: (item.rank, item.end, item.start, item.label))
            label, source = s.label, s.source
        else:
            label, source = 'unattributed', 'no observed causal edge'
        if pieces and pieces[-1].label == label and pieces[-1].source == source:
            tail = pieces.pop()
            hi = tail.end
        pieces.append(Span(label, lo, hi, source))
    return dict(segments=details(pieces), exclusive_ms=span_ms(pieces, frame),
                note='Backtracked from core scanout callback; ID-linked dependencies and exclusive '
                     'overlap partition are inferred. Unlinked work is not charged to this path.')


def clipped_frontend(gpu, frame):
    index = gpu.index
    rows = [r for k, records in index.kind.items() if k.startswith(('GPUD_', 'VIRGL_', 'RADV_'))
            for r in records if overlaps(r, frame) and k not in
            ('RADV_GPU_LATE', 'VIRGL_LOCK_SUMMARY', 'GPUD_LOCK_SUMMARY', 'VIRGL_RING_CMD_SUMMARY',
             'VIRGL_RING_NESTED_CMD_SUMMARY', 'VIRGL_LANE_DRAIN')]
    for r in index.kind['RADV_GPU_LATE']:
        if r.b < frame.end and r.c > frame.start:
            rows.append(r)
    spans = frontend_spans(rows, 'time overlap only; not necessarily this game frame')
    counts = Counter(f'{r.layer}.{r.kind}' for r in rows)
    opcodes = Counter()
    ring_bytes = Counter()
    cpu = defaultdict(int)
    for r in rows:
        if r.kind in ('VIRGL_RING_CMD', 'VIRGL_INLINE_CMD', 'VIRGL_RING_NESTED_CMD',
                      'VIRGL_INLINE_NESTED_CMD'):
            opcodes[f'{r.kind}:{r.c & U32:#x}'] += 1
        if r.kind == 'VIRGL_RING_BATCH':
            ring_bytes[f'{r.a}:{r.b:#x}'] += ((r.c & U32) - (r.c >> 32)) & U32
        if r.kind in ('GPUD_VTEST_READ_CPU', 'GPUD_VTEST_WORK_CPU') and 0 < r.b <= r.c:
            lo, hi = clipped(r.t, r.end, frame)
            # If the CPU marker is an instant the delta was posted in this
            # frame, not proven to be fully contained by its wall bounds.
            delta = r.c - r.b
            cpu[r.kind] += delta * (hi - lo) // (r.end - r.t) if r.end > r.t else delta
    return dict(counts=counts, venus_opcodes=dict(opcodes), venus_ring_bytes=dict(ring_bytes),
                cpu_ms={k: milliseconds(v) for k, v in cpu.items()}, stages_ms=span_ms(spans, frame),
                note='Timed by overlap with this scanout interval, not application-frame ownership. '
                     'Window-wide VIRGL lock, sampled lane drains and short ring-command summaries '
                     'appear in window quality, not frame counts or stages. '
                     'Stage wall spans overlap and must not be added.'), spans

def sampled_lane_drains(records, gpud_quality):
    """Statistical window total only: never charge sampled drains to a frame."""
    lane = [r for r in records if r.layer == 'gpud' and r.kind == 'VIRGL_LANE_DRAIN']
    reliable = bool(lane) and gpud_quality is not None and gpud_quality['dropped'] == 0
    return dict(samples=len(lane), sampling_stride=64,
                estimated_count=sum(r.c for r in lane) if reliable else None,
                estimated_ms=milliseconds(sum((r.end - r.t) * r.c for r in lane))
                if reliable else None,
                note='statistical window estimate, not frame-owned or additive; '
                     'unavailable when no sample or gpud dropped records')



def guest_queues(gpu, frame):
    rows, spans = [], []
    for (queue, sequence), stamps in sorted(gpu.queue.items()):
        enq = first_kind(stamps, 'DRM_VQ_QUEUED')
        resp = first_kind(stamps, 'DRM_VQ_RESPONSE')
        if not any(overlaps(r, frame) for r in stamps) and not (
                enq and resp and enq.t < frame.end and resp.t > frame.start):
            continue
        source = f'guest vq {queue}:{sequence}'
        pair(spans, 'guest.vq_queue_to_response', enq, resp, source)
        flush = [r for k in ('DRM_RESOURCE_FLUSH', 'DRM_SCANOUT') for r in gpu.index.kind[k]
                 if queue == 0 and sequence == r.b]
        rows.append(dict(queue=queue, sequence=sequence, enqueue=stamp(enq), response=stamp(resp),
                         latency_ms=milliseconds(resp.t - enq.t) if enq and resp and
                         resp.t >= enq.t else None, records=records_json(stamps + flush)))
    return rows, spans


def host_telemetry(records):
    by_kind = {r.kind: r for r in records
               if r.kind in ('HCPU_STATUS', 'HCPU_CLOCK', 'HCPU_THERM')}
    status = by_kind.get('HCPU_STATUS')
    clock = by_kind.get('HCPU_CLOCK')
    therm = by_kind.get('HCPU_THERM')
    report = {}
    if (r := status) is not None:
        report.update(attempted=r.a, accepted=r.b & U32, core_pid=r.b >> 32,
                      errno=r.c & U32, sample_drops=r.c >> 32)
    if (r := clock) is not None:
        report.update(cpu_mhz=[(word >> bit) & 0xffff or None for word in (r.a, r.b)
                               for bit in range(0, 64, 16)], gpu_mhz=r.c or None)
    if (r := therm) is not None:
        report.update(cpu_celsius=signed64(r.a) if r.a != U64 else None,
                      soc_celsius=signed64(r.b) if r.b != U64 else None,
                      cpu_thermal_error=r.c & U32, soc_thermal_error=r.c >> 32)
    if process_records := [r for r in records if r.kind == 'HCPU_PROCESS']:
        process_names = {r.tid: thread_name(r.a, r.b)
                         for r in records if r.kind == 'HCPU_PROCESS_NAME' and r.tid}
        processes = defaultdict(list)
        for r in process_records:
            if r.tid:
                processes[r.tid].append(r)
        report['processes'] = {}
        for pid, track in sorted(processes.items()):
            track.sort(key=lambda r: r.t)
            first, last = track[0], track[-1]
            report['processes'][pid] = dict(
                name=process_names.get(pid), parent_pid=last.c,
                num_threads=last.b, runtime_us=last.a,
                runtime_delta_us=last.a - first.a if len(track) > 1 and last.a >= first.a else None,
                samples=len(track))
    if coverage := next((r for r in records if r.kind == 'THR_CPU_COVERAGE'), None):
        report['endpoint_thread_cpu_coverage'] = dict(
            start_total=coverage.a, end_total=coverage.b,
            start_truncated=coverage.c >> 32, end_truncated=coverage.c & U32,
            missing_start_baseline=sum(r.kind == 'THR_CPU' and r.layer == 'core' and
                                       r.a == 256 and r.b == U64 for r in records))
    return report


# Per-frame layer table. Each layer is the wall-clock UNION of its span classes
# inside the frame (first matching prefix wins), so a layer never double-counts
# its own overlaps; layers overlap each other and must not be added together.
LAYER_SPAN_PREFIXES = (
    ('waits_paging', ('drm.exec_wait', 'core.wait.', 'blk.', 'mem.', 'mem_', 'fault')),
    ('guest_submit', ('drm.exec', 'drm.ioctl', 'drm.atomic')),
    ('transport', ('guest.vq', 'guest.virtqueue', 'core.inbox', 'core.doorbell', 'core.defer',
                   'core.irq', 'core.used_publish', 'core.vq_lock', 'core.answer', 'drm.vq',
                   'gpu_vtest_', 'gpu_bell', 'gpu_event')),
    ('core_device', ('core.command_total', 'core.execution_observed', 'core.worker_job')),
    ('gpu', ('radv.gpu',)),
    ('radv_cpu', ('radv.',)),
    ('gpud', ('gpud.', 'virgl.')),
    ('present', ('present.',)),
)
VKD3D_PC = re.compile(r'vkd3d', re.I)
VENUS_PC = re.compile(r'vulkan_virtio|vulkan_venus|virtio_icd|libvn_|venus', re.I)
# Kinds the core emits only for threads of its pf_targets processes.
TARGET_KINDS = frozenset(('SYS_CALL', 'SYS_USER', 'TOKEN_SPAN', 'WAIT_OUT', 'PC', 'PC_ENTRY'))


def target_tgids(index, game_comm):
    """Guest processes the core profiled (its runtime pf_targets), optionally narrowed."""
    threads = index.win.threads
    tgids = {threads[r.tid]['tgid'] for r in index.win.records
             if r.layer == 'core' and r.kind in TARGET_KINDS and r.tid in threads}
    if game_comm is None:
        return tgids
    return {tgid for tgid in tgids if any(game_comm.search(str(t.get('comm', '')))
                                          for t in threads.values() if t['tgid'] == tgid)}


LAYER_COLUMNS = (
    ('frame', lambda f: f['scanout_ms']),
    ('tgt_cpu', lambda f: (f['layers']['target'] or {}).get('cpu_ms')),
    ('vkd3d', lambda f: (f['layers']['target'] or {}).get('vkd3d_ms')),
    ('venus_enc', lambda f: (f['layers']['target'] or {}).get('venus_encode_ms')),
    ('tgt_offcpu', lambda f: (f['layers']['target'] or {}).get('off_cpu_ms_max_thread')),
    ('submit', lambda f: f['layers']['wall_union_ms']['guest_submit']),
    ('transport', lambda f: f['layers']['wall_union_ms']['transport']),
    ('core_dev', lambda f: f['layers']['wall_union_ms']['core_device']),
    ('gpud', lambda f: f['layers']['wall_union_ms']['gpud']),
    ('radv_cpu', lambda f: f['layers']['wall_union_ms']['radv_cpu']),
    ('gpu', lambda f: f['layers']['wall_union_ms']['gpu']),
    ('gpu_busy', lambda f: f['layers']['wall_union_ms']['gpu_busy_observed']),
    ('wait_paging', lambda f: f['layers']['wall_union_ms']['waits_paging']),
    ('present', lambda f: f['layers']['wall_union_ms']['present']),
)


def layer_summary(frames):
    rows = {}
    for name, get in LAYER_COLUMNS:
        values = sorted(v for v in (get(f) for f in frames) if v is not None)
        if values:
            rows[name] = dict(n=len(values), p50_ms=round(statistics.median(values), 4),
                              p95_ms=values[ceil(.95 * len(values)) - 1], max_ms=values[-1])
    return rows


def print_layer_table(report):
    frames = report['frames']
    b = report['boundary']
    print(f"\nFrame boundary: {b['source'] or 'UNAVAILABLE'}; frames available per family: "
          f"{b['candidates']}")
    if not frames:
        return
    print('Per-frame layer breakdown, ms. Each cell is one layer\'s wall-clock union inside the '
          'frame; layers overlap and are NOT additive. "-" = not observed (never zero). '
          'tgt_* = threads of the core-profiled target processes (on-CPU; vkd3d/venus_enc split '
          'by PC-sample share); tgt_offcpu = worst thread off-CPU wait; cov = share of the frame '
          'covered by retained records core/gpud/comp; PART = a layer\'s window arrived incomplete.')
    names = [n for n, _ in LAYER_COLUMNS]
    print(f"{'window/id':>12} " + ' '.join(f'{n:>11}' for n in names) + '  cov c/g/p  delivery')
    for f in frames:
        cells = []
        for _, get in LAYER_COLUMNS:
            v = get(f)
            cells.append(f'{"-":>11}' if v is None else f'{v:11.3f}')
        cov = f['coverage']
        covtxt = '/'.join(' --' if cov.get(l) is None else f"{cov[l] * 100:3.0f}" for l in LAYERS)
        print(f"{str(f['window']) + '/' + str(f['scanout']):>12} " + ' '.join(cells) +
              f'  {covtxt}  ' + ('PART' if f['partial'] else 'full'))


def print_layer_summary(report):
    stats = layer_summary(report['frames'])
    if not stats:
        return
    print('\nLayer summary over frames (p50/p95/max ms; n = frames where the layer was observed):')
    for name, row in stats.items():
        print(f"  {name:12} n={row['n']:5} p50={row['p50_ms']:9.3f} p95={row['p95_ms']:9.3f} "
              f"max={row['max_ms']:9.3f}")




def layer_spans_ms(spans, frame):
    parts = defaultdict(list)
    for span in spans:
        for layer, prefixes in LAYER_SPAN_PREFIXES:
            if span.label.startswith(prefixes):
                lo, hi = clipped(span.start, span.end, frame)
                if lo < hi:
                    parts[layer].append((lo, hi))
                break
    return {layer: milliseconds(union_ns(parts[layer])) if parts[layer] else None
            for layer, _ in LAYER_SPAN_PREFIXES}


def game_layer(guest, tgids):
    """Target-process threads: on-CPU time split by PC samples (statistical)."""
    if not tgids:
        return None
    cpu = vkd3d = venus = unsplit = 0.0
    pcs = off_cpu_max = 0
    observed = []
    off_seen = False
    for tid, row in guest.items():
        if row.get('tgid') not in tgids:
            continue
        host = row.get('host_cpu') or {}
        ms = host.get('on_cpu_ms')
        if ms is None:
            parts = [row.get(k) for k in ('user_statclock_ms', 'syscall_handler_running_ms')]
            ms = sum(p for p in parts if p is not None) if any(p is not None for p in parts) else None
        off_spans = [v for k, v in row.get('spans_ms', {}).items() if k.startswith('off_cpu.')]
        off_seen = off_seen or bool(off_spans)
        off_cpu_max = max(off_cpu_max, sum(off_spans))
        if ms is None:
            continue
        observed.append(tid)
        cpu += ms
        labels = row.get('user_pc') or {}
        total = sum(labels.values())
        if str(row.get('comm', '')).startswith('vkd3d'):
            vkd3d += ms
        elif total:
            pcs += total
            vkd3d += ms * sum(n for k, n in labels.items() if VKD3D_PC.search(k)) / total
            venus += ms * sum(n for k, n in labels.items() if VENUS_PC.search(k)) / total
        else:
            unsplit += ms
    if not observed and not off_seen:
        return None  # target kinds gated or absent: not recorded, never 0.000
    split = pcs > 0 or vkd3d > 0
    return dict(tgids=sorted(tgids), threads_observed=len(observed),
                cpu_ms=round(cpu, 4) if observed else None,
                vkd3d_ms=round(vkd3d, 4) if split else None,
                venus_encode_ms=round(venus, 4) if split else None,
                other_ms=round(cpu - vkd3d - venus - unsplit, 4) if split else None,
                unsplit_ms=round(unsplit, 4),
                pc_samples=pcs,
                off_cpu_ms_max_thread=round(off_cpu_max, 4) if off_seen else None,
                basis='threads of processes the core profiled (pf_targets); on-CPU = HCPU sampled '
                      'runtime (else statclock+handler); vkd3d/venus split by PC-sample share per '
                      'thread (statistical, needs DSO names in VMA paths or --symbols); '
                      'unsplit = no PC samples')


def layer_breakdown(spans, frame, guest, tgids, utilization, frontend):
    layers = layer_spans_ms(spans, frame)
    layers['gpu_busy_observed'] = utilization.get('observed_busy_ms')
    layers['venus_ring_bytes'] = sum(frontend['venus_ring_bytes'].values()) or None
    return dict(target=game_layer(guest, tgids), wall_union_ms=layers)


def per_frame(index, gpu, host_data, waits, tokens, frame, game, symbolizer, game_comm=None):
    present, present_spans, path = present_frame(gpu, frame)
    host = host_frame(frame, index, host_data, tokens)
    guest = guest_frame(index, frame, waits, tokens, host, symbolizer)
    block, block_spans = block_frame(index, frame)
    guest_vq, guest_vq_spans = guest_queues(gpu, frame)
    frontend, frontend_intervals = clipped_frontend(gpu, frame)
    commands, command_spans = [], []
    related = set(present['scanout_members'])
    related.update(d['job'] for d in present['dependencies'])
    for job, rows in sorted(index.jobs.items()):
        command, spans = gpu.command(job)
        if job not in related and not (any(overlaps(r, frame) for r in rows) or
                                      any(s.start < frame.end and s.end > frame.start for s in spans)):
            continue
        trace, frontend_spans_ = command_frontend(gpu, job)
        commands.append(dict(**command, present_dependency=job in related, frontend=trace,
                             frontend_spans=details(frontend_spans_)))
        command_spans.extend(spans)
    elapsed = frame.end - frame.start
    active = [r for r in index.win.records if overlaps(r, frame)]
    flip_events = [r for r in active if r.kind == 'COMP_FLIP_RECV']
    estimates = [r.c for r in active if r.kind == 'COMP_VBLANK' and r.c != U64]
    present['window_interval_flips'] = dict(
        composed=sum(bool(r.a) for r in flip_events), idle=sum(not r.a for r in flip_events),
        vblank_misses_inferred=sum(estimates) if estimates else None)
    scoped = [r for r in active if r.kind.startswith(('SYS_', 'MEM_', 'DRM_', 'FUTEX_', 'WAIT_',
                                                      'TOKEN_', 'HOST_', 'GPU_IRQ_', 'GPU_WORKER'))]
    scope_spans = []
    for r in scoped:
        if r.kind in ('SYS_ARGS', 'WAIT_ARGS', 'SYS_STAGES', 'MEM_FAULT_STAGES', 'WAIT_PATH'):
            continue
        if r.kind == 'SYS_STAGE':
            label = 'sys.' + enum(SYS_STAGES, r.a)
        elif r.kind == 'GPU_WORKER':
            label = 'core.worker.' + enum(('unknown', 'job', 'event', 'readback', 'tick', 'idle',
                                           'retire', 'deadline', 'release', 'cursor_wait'), r.a)
        else:
            label = r.kind.lower().replace('_', '.', 1)
        add_span(scope_spans, label, r.t, r.end, r.kind)
    # Report device-level coalesced IRQ latency once, not once per job/fence.
    raised = {}
    for r in sorted((r for k in ('GPU_IRQ_RAISE', 'GPU_IRQ_ACK', 'GPU_IRQ_DISPATCH')
                     for r in index.kind[k]),
                    key=lambda r: r.end if r.kind == 'GPU_IRQ_ACK' else r.t):
        if r.kind == 'GPU_IRQ_ACK':
            if r.c or r.b:
                raised.pop(r.a, None)
                add_span(scope_spans, 'core.irq_raise_to_ack', r.t, r.end, f'IRQ {r.a}')
        elif r.kind == 'GPU_IRQ_RAISE':
            if not r.c:
                raised.setdefault(r.a, r)
        elif r.a in raised:
            pair(scope_spans, 'core.irq_raise_to_dispatch', raised[r.a], r, f'IRQ {r.a}')
    metrics = span_ms(scope_spans + command_spans + block_spans + present_spans +
                      guest_vq_spans + frontend_intervals, frame)
    for key in {key for row in guest.values() for key in row.get('packed_stage_ms', {})}:
        metrics['guest.max_thread.packed.' + key] = max(
            row.get('packed_stage_ms', {}).get(key, 0) for row in guest.values())
    metrics['scanout.interval'] = milliseconds(elapsed)
    utilization = gpu.utilization(frame)
    for key in ('observed_busy_ms', 'internal_idle_ms_inferred', 'unknown_ms'):
        if utilization[key] is not None:
            metrics['gpu.' + key.removesuffix('_ms')] = utilization[key]
    if game:
        metrics['game.interval'] = milliseconds(game.duration)
    if host['threads']:
        for k in ('on_cpu_ms', 'sampled_runqueue_ms', 'sampled_blocked_ms'):
            metrics[f'host.max_thread.{k}'] = max(row[k] for row in host['threads'].values())
    if host['reported_threads']:
        metrics['host.max_thread.reported_cpu_ms'] = max(
            row['cpu_ms'] for row in host['reported_threads'].values())
    for key in ('user_statclock_ms', 'syscall_handler_running_ms'):
        values = [row[key] for row in guest.values() if row.get(key) is not None]
        if values:
            metrics['guest.max_thread.' + key] = max(values)
    guest_max = defaultdict(float)
    for row in guest.values():
        for k, v in row.get('spans_ms', {}).items():
            if k.startswith(('off_cpu.', 'token_', 'resume_token', 'native_dispatch')):
                k = k.split('.waker_', 1)[0]
                guest_max[k] = max(guest_max[k], v)
    metrics.update({'guest.max_thread.' + k: v for k, v in guest_max.items()})
    for row in block:
        for link in row['fault_or_swap_joins']:
            if link['tid'] in guest:
                guest[link['tid']].setdefault('linked_storage', []).append(
                    dict(disk=row['disk'], sequence=row['sequence'], method=link['method']))
    layers = layer_breakdown(scope_spans + command_spans + block_spans + present_spans +
                             guest_vq_spans + frontend_intervals, frame, guest,
                             target_tgids(index, game_comm), utilization, frontend)
    return dict(window=frame.window, scanout=frame.id, t0=frame.start, t1=frame.end, layers=layers,
                scanout_ms=milliseconds(elapsed), game_frame=game.id if game else None,
                game_ms=milliseconds(game.duration) if game else None,
                guest_threads=guest, host_cpu=host, commands=commands, guest_virtqueues=guest_vq,
                frontend=frontend,
                blocks=block, present=present, gpu=utilization, stages_ms=metrics,
                critical_path=critical_path(frame, path), event_counts=dict(Counter(r.kind for r in active)),
                estimated_event_counts=expanded_counts(active, index.win.layer_headers.get('core')))


def summary(report_frames, target_ms):
    stage_values = defaultdict(list)
    path_values = defaultdict(list)
    gap_frames = []
    for frame in report_frames:
        for stage, value in frame['stages_ms'].items():
            stage_values[stage].append(value)
        for stage, value in frame['critical_path']['exclusive_ms'].items():
            path_values[stage].append(value)
        # Game durations are a different boundary than scanout intervals.
        # Don't treat unmatched scanouts as the application's benchmark.
        if frame['game_ms'] is not None and frame['game_ms'] > target_ms:
            gap_frames.append(frame)

    def stats(values):
        values.sort()
        return dict(n=len(values), p50_ms=round(statistics.median(values), 4),
                    p95_ms=values[ceil(.95 * len(values)) - 1])

    contributors = []
    if gap_frames:
        excess = [f['game_ms'] - target_ms for f in gap_frames]
        for key in path_values:
            if key == 'unattributed':
                continue
            values = [f['critical_path']['exclusive_ms'].get(key, 0) for f in gap_frames]
            if not any(values):
                continue
            contributors.append(dict(component=key, observed_frames=sum(v > 0 for v in values),
                                     **stats(values),
                                     median_gap_ceiling_ms=round(statistics.median(
                                         min(v, e) for v, e in zip(values, excess)), 4)))
        contributors.sort(key=lambda row: (-row['p50_ms'], -row['p95_ms'], row['component']))
        gap = stats([round(v, 4) for v in excess])
    else:
        gap = None
    return dict(sampled_frames=len(report_frames), aligned_game_frames=sum(
        f['game_frame'] is not None for f in report_frames), target_ms=target_ms,
        components={k: stats(v) for k, v in sorted(stage_values.items())},
        observed_critical_components={k: stats(v) for k, v in sorted(path_values.items())},
        aligned_game_gap=gap, top_gap_contributors=contributors[:10],
        note='p50/p95 are over observed sampled frames per component; n is its denominator. '
             'Gap contributors are ranked by exclusive scanout-path time on aligned over-target '
             'game frames. The gap ceiling is a bound, not achievable savings or proof of causality.')


def ms_text(mapping):
    return ' '.join(f'{key}={value:.3f}' for key, value in sorted(mapping.items()) if value is not None)


def short_hist(hist):
    return ', '.join(f'{label}:{n}' for label, n in list(hist.items())[:8]) or 'unavailable'


def net_report(windows):
    """Socket/IRQ accounting from completed core windows only; never infer missing records."""
    records = [r for w in windows if 'core' in w.layer_headers
               for r in w.records if r.layer == 'core']
    calls = [r for r in records if r.kind == 'NET_CALL']
    tokens = [r for r in records if r.kind == 'TOKEN_SPAN']
    polls = [r for r in records if r.kind == 'NET_POLL']
    queues = [r for r in records if r.kind == 'NET_QUEUE']
    execs = [r for r in records if r.kind == 'NET_EXEC']
    def percentile(rows, percent):
        values = sorted(r.end - r.t for r in rows)
        return values[min(len(values) - 1, ceil(len(values) * percent / 100) - 1)] if values else None
    by_op = defaultdict(list)
    for r in calls:
        by_op[r.b & 255].append(r)
    held = sum(max(0, min(t.end, c.end) - max(t.t, c.t))
               for c in calls for t in tokens if t.tid == c.tid and t.t < c.end and c.t < t.end)
    total = sum(c.end - c.t for c in calls)
    defer = defaultdict(list)
    defer_inside = defaultdict(list)
    defer_outside = defaultdict(list)
    for r in records:
        if r.kind == 'IRQ_DEFER':
            defer[r.a].append(r)
            (defer_inside if any(c.t < r.end and r.t < c.end for c in calls)
             else defer_outside)[r.a].append(r)
    seconds = defaultdict(lambda: dict(socket_bytes=0, blk_requests=0, blk_latency_ns=0))
    blk_start = {r.a: r.t for r in records if r.kind == 'MEM_BLK_QUEUE'}
    for r in records:
        second = seconds[r.t // NS_S]
        if r.kind == 'NET_CALL' and (r.b & 255) in (10, 11) and not (r.c & (1 << 31)):
            second['socket_bytes'] += r.c & U32
        elif r.kind == 'MEM_BLK_COMPLETE' and r.a in blk_start:
            second['blk_requests'] += 1
            second['blk_latency_ns'] += max(0, r.t - blk_start[r.a])
    return dict(calls={op: dict(count=len(rows), p50_ns=percentile(rows, 50),
                                p99_ns=percentile(rows, 99)) for op, rows in sorted(by_op.items())},
                token_held_share=held / total if total else None,
                queue_p99_ns=percentile(queues, 99),
                exec_p99_ns=percentile(execs, 99),
                poll_cache_hit_ratio=sum(bool(r.c & (1 << 32)) for r in polls) / len(polls) if polls else None,
                irq_defer_p99_ns={cpu: percentile(rows, 99) for cpu, rows in defer.items()},
                irq_defer_inside_p99_ns={cpu: percentile(rows, 99)
                                        for cpu, rows in defer_inside.items()},
                irq_defer_outside_p99_ns={cpu: percentile(rows, 99)
                                         for cpu, rows in defer_outside.items()},
                seconds=dict(sorted(seconds.items())))


def print_text(report, table_only=False):
    alignment = report['alignment']
    if report['net']['calls']:
        net = report['net']
        print(f"NET: token held share={net['token_held_share']}; "
              f"queue p99={net['queue_p99_ns']} ns; exec p99={net['exec_p99_ns']} ns; "
              f"poll cache hit={net['poll_cache_hit_ratio']}")
        for op, row in net['calls'].items():
            print(f"  op {op}: n={row['count']} p50={row['p50_ns']} ns p99={row['p99_ns']} ns")
        print(f"  IRQ defer p99 per CPU: {net['irq_defer_p99_ns']}; "
              f"during net: {net['irq_defer_inside_p99_ns']}; "
              f"outside: {net['irq_defer_outside_p99_ns']}")
        for second, row in net['seconds'].items():
            print(f"  second {second}: socket bytes={row['socket_bytes']} "
                  f"blk completions={row['blk_requests']} blk latency ns={row['blk_latency_ns']}")
    print(f"Alignment: {alignment['matched']} game frames; clock={alignment['clock']}; "
          f"candidates={','.join(alignment['candidates'])}")
    for warning, count in sorted(report['warnings'].items()):
        print(f'Warning ({count}): {warning}')
    for window in report['windows']:
        wid = window['window']
        for layer, h in window['quality'].items():
            cycles = f"; TSC [{h['tsc0']},{h['tsc1']})" if h['tsc0'] is not None else ''
            print(f"Window {wid} {layer}: {h['received']}/{h['declared']} records, "
                  f"{h['dropped']} dropped, {h['skipped']} skipped windows; [{h['t0']},{h['t1']}) ns"
                  + cycles
                  + (f"; sampled 1/{h['sampled']} from {h['sampled_at']} ns, "
                     f"{h['thinned']} intentionally omitted, {h['sampler_overruns']} PC overruns"
                     if h['sampled_at'] else '')
                  + (f"; drops by kind {h['drops_by_kind']}" if h['drops_by_kind'] else ''))
            if h['dropped']:
                print(f"  {layer} retained analysis only through {h['retained_t1']} ns (core timeline)")
        counts = window.get('thread_cpu_records', {})
        drops = window.get('thread_cpu_dropped', {})
        print(f"Window {wid} native CPU samples (retained/dropped): " +
              ', '.join(f'{layer}={counts.get(layer, 0)}/{drops.get(layer, 0)}'
                        for layer in LAYERS))
        lane = window['lane_drain']
        if lane['samples']:
            print(f"Window {wid} sampled gpud lane drains: {lane['samples']} / 64, "
                  f"estimated total={lane['estimated_ms']} ms; {lane['note']}")
        if window['delivery_incomplete']:
            print(f'Window {wid}: scored with partial delivery; see per-frame coverage'
                  if window['scored'] else
                  f'Window {wid}: excluded from frame budgets (core window header missing)')
        if window['geometry_mismatch']:
            print(f'Window {wid}: excluded from frame budgets (layer window geometry disagrees)')
        if window['clock_unavailable']:
            print(f'Window {wid}: excluded from frame budgets (missing shared clock anchors)')
    print_layer_table(report)
    for frame in ([] if table_only else report['frames']):
        wid = frame['window']
        game = (f"game #{frame['game_frame']} {frame['game_ms']:.3f} ms"
                if frame['game_ms'] is not None else 'game alignment unavailable')
        print(f"\nFrame {wid}/{frame['scanout']}: {frame['scanout_ms']:.3f} ms "
              f"({frame['boundary_source']}), {game}"
              + ('; PARTIAL DELIVERY ' + str({k: v['received'] / v['declared'] if v['declared'] else 1
                                              for k, v in frame['delivery'].items()})
                 if frame['partial'] else ''))
        for tid, row in sorted(frame['guest_threads'].items()):
            host = row.get('host_cpu') or {}
            print(f"  Guest {tid} {row.get('comm', '?')}: " +
                  ms_text(dict(on_cpu=host.get('on_cpu_ms'), user_statclock=row.get('user_statclock_ms'),
                               syscall_handler_cpu=row.get('syscall_handler_running_ms'),
                               host_runqueue_est=host.get('sampled_runqueue_ms'),
                               host_blocked_est=host.get('sampled_blocked_ms'),
                               on_cpu_in_known_token=host.get('on_cpu_in_known_token_overlap_ms'),
                               **row.get('spans_ms', {}))))
            if row.get('event_counts'):
                print('    Calls/events: ' + ', '.join(f'{k}={v}' for k, v in
                                                      sorted(row['event_counts'].items())))
            if row.get('estimated_event_counts') != row.get('event_counts'):
                print('    Expanded calls/events (statistical): ' + ', '.join(
                    f'{k}={v}' for k, v in sorted(row['estimated_event_counts'].items())))
            if row.get('futex_completions'):
                print('    Futex completions: ' + ', '.join(f'{k}={v}' for k, v in
                                                            sorted(row['futex_completions'].items())))
            if row.get('packed_stage_ms'):
                print('    Packed stages (inclusive; thinned short calls expanded statistically; '
                      'prorated at frame edges; saturated values are lower bounds): '
                      + ms_text(row['packed_stage_ms']))
            if row.get('user_pc') or row.get('kernel_pc') or row.get('pc_quality'):
                print(f"    PCs: {short_hist(row['user_pc'])}; kernel: {short_hist(row['kernel_pc'])}; "
                      f"quality={row['pc_quality']}")
            if row.get('entry_or_trap_pc'):
                print(f"    Entry/trap PCs (biased): {short_hist(row['entry_or_trap_pc'])}")
        cpus = frame['host_cpu']['runtime_by_last_or_observed_cpu_ms']
        for cpu, ids in cpus.items():
            occupied = list(sorted(ids.items(), key=lambda item: -item[1]))
            occupied = [(tid, ms) for tid, ms in occupied if ms > 0]
            if occupied:
                labels = frame['host_cpu']['threads']
                text = ', '.join(f"{labels[tid].get('name', '?')}[{tid}]={ms:.3f}"
                                 for tid, ms in occupied)
                print(f'  Host CPU {cpu} runtime estimate (ms): {text}')
        for tid, row in frame['host_cpu']['reported_threads'].items():
            print(f"  Native thread {tid} {row['role']}: CPU={row['cpu_ms']:.3f} ms "
                  f"over {row['observed_ms']:.3f} ms ({row['samples']} samples)")
        for job in frame['commands']:
            text = ', '.join(f"{d['label']}={d['ms']:.3f}" for d in job['spans'])
            opcode = f"{job['opcode']:#x}" if job['opcode'] is not None else '?'
            print(f"  GPU job {job['job']} ctx={job['context']} op={opcode} fence={job['fence']} "
                  f"q={job['queue']}:{job['avail_index']}:{job['descriptor']}: {text or 'partial'}")
            for held in job['retire_held']:
                print(f"    No answer: {held['reason']} (proof={held['proof']}, resource={held['resource']})")
        for req in frame['guest_virtqueues']:
            if req['latency_ms'] is not None:
                print(f"  Guest vq {req['queue']}:{req['sequence']} queue→response "
                      f"{req['latency_ms']:.3f} ms")
        for req in frame['blocks']:
            text = ', '.join(f"{d['label']}={d['ms']:.3f}" for d in req['spans'])
            print(f"  Block {req['disk']}:{req['sequence']} swap={req['swap']}: {text or 'partial'}")
        present = frame['present']
        print(f"  Present: route={present['route']} resource={present['resource']} "
              f"compositor={present['compositor']['commit']} "
              f"flips={present['window_interval_flips']}; " +
              ms_text({s['label']: s['ms'] for s in present['spans']}))
        print('  gpud/Venus/RADV wall by overlap (not additive): ' + ms_text(frame['frontend']['stages_ms']))
        util = frame['gpu']
        print('  GPU physical gfx (ms): ' + ms_text({k: util[k] for k in
              ('observed_busy_ms', 'internal_idle_ms_inferred', 'unknown_ms')}))
        print('  Critical path (inferred, present backward):')
        for leg in reversed(frame['critical_path']['segments']):
            print(f"    {leg['ms']:8.3f}  {leg['label']} [{leg['source']}]")
    agg = report['summary']
    print_layer_summary(report)
    print(f"\nSummary: {agg['sampled_frames']} sampled scanouts; {agg['aligned_game_frames']} aligned "
          f"game frames; target {agg['target_ms']:.3f} ms")
    for section in ('components', 'observed_critical_components'):
        print(f'  {section.replace("_", " ")}:')
        for component, metric in agg[section].items():
            print(f"    {component:40} n={metric['n']:5} p50={metric['p50_ms']:9.3f} "
                  f"p95={metric['p95_ms']:9.3f} ms")
    if agg['aligned_game_gap']:
        gap = agg['aligned_game_gap']
        print(f"  Aligned, over-target game gap: p50={gap['p50_ms']:.3f} p95={gap['p95_ms']:.3f} ms")
        for row in agg['top_gap_contributors']:
            print(f"    {row['component']}: p50={row['p50_ms']:.3f} p95={row['p95_ms']:.3f} ms "
                  f"exclusive; median gap ceiling {row['median_gap_ceiling_ms']:.3f} ms")
    else:
        print('  No aligned over-target game frames; gap attribution unavailable.')
    print(f"  {agg['note']}")


def complete_layers(quality):
    """Scored scanouts require all three independently delivered PF streams."""
    return all(layer in quality and not quality[layer]['mismatch'] for layer in LAYERS)


SYSCALL_NAMES = {
    0: 'read', 1: 'write', 2: 'open', 3: 'close', 4: 'stat', 5: 'fstat', 7: 'poll',
    8: 'lseek', 9: 'mmap', 10: 'mprotect', 11: 'munmap', 12: 'brk', 16: 'ioctl',
    17: 'pread64', 18: 'pwrite64', 19: 'readv', 20: 'writev', 23: 'select',
    24: 'sched_yield', 25: 'mremap', 28: 'madvise', 35: 'nanosleep', 39: 'getpid',
    41: 'socket', 42: 'connect', 43: 'accept', 44: 'sendto', 45: 'recvfrom',
    46: 'sendmsg', 47: 'recvmsg', 56: 'clone', 59: 'execve', 72: 'fcntl', 74: 'fsync',
    89: 'readlink', 202: 'futex', 217: 'getdents64', 228: 'clock_gettime',
    230: 'clock_nanosleep', 232: 'epoll_wait', 233: 'epoll_ctl', 257: 'openat',
    262: 'newfstatat', 270: 'pselect6', 271: 'ppoll', 281: 'epoll_pwait',
    290: 'eventfd2', 318: 'getrandom', 435: 'clone3', 441: 'epoll_pwait2',
}
# Layers carry these kinds as one-line spans; reported per window by total/max.
CRASH_CORE_SPANS = ('MEM_FAULT', 'MEM_SWAP_FAULT', 'MEM_SWAP_READ', 'MEM_SWAP_WRITE',
                    'MEM_RECLAIM', 'MEM_KSWAPD', 'MEM_BLK_QUEUE', 'GPU_VENUS_CMD',
                    'GPU_JOB_ENQUEUE', 'GPU_RETIRE_HELD', 'GPU_WORKER', 'DRM_IOCTL',
                    'DRM_ATOMIC', 'DRM_EXEC', 'HOST_MUTEX_WAIT', 'IRQ_PUMP', 'NET_CALL')
CRASH_RADV = ('RADV_SUBMIT', 'RADV_GPU', 'RADV_GPU_LATE', 'RADV_GPU_MISSING', 'RADV_LOCK_WAIT',
              'RADV_LOCK_HOLD', 'RADV_QUEUE_BACKLOG', 'RADV_DEP_WAIT', 'RADV_RING_WAIT',
              'RADV_VK_SUBMIT', 'RADV_BO_ALLOC', 'RADV_COPY', 'RADV_FLUSH', 'RADV_KICK',
              'RADV_COMPILE', 'RADV_CACHE')
CRASH_VENUS = ('VIRGL_LOCK', 'VIRGL_RING_CMD', 'VIRGL_QUEUE_SUBMIT', 'VIRGL_VENUS_READ_LEASE',
               'VIRGL_VENUS_GATE_WAIT', 'VIRGL_RING_SEQNO_WAIT', 'VIRGL_VQ_SEQNO_WAIT',
               'VIRGL_FENCE_WAIT', 'VIRGL_LANE_DRAIN', 'GPUD_VTEST_READ', 'GPUD_VTEST_DISPATCH',
               'GPUD_VTEST_REPLY', 'GPUD_LOCK', 'GPUD_SUBMIT_BATCH', 'GPUD_FENCE_WAKE',
               'GPUD_FENCE_RETIRE', 'GPUD_WAIT_LATENCY', 'GPUD_FENCE_LATENCY',
               'GPUD_BLOB_CREATE', 'GPUD_BLOB_MAP', 'GPUD_BLOB_IMPORT')
GPUD_LOCK_CLASSES = '1 client,2 owner,3 idle,4 VirGL,5 blob,6 io,7 registry,8 fence,9 control,10 clients,11 venus metrics'


def crash_window_ids(spec, windows):
    """`last:N` selects the N newest windows; otherwise a comma list of ids."""
    if spec.startswith('last:'):
        count = int(spec[5:])
        if count < 1:
            raise ValueError('--crash last:N needs N >= 1')
        return sorted(windows)[-count:]
    ids = [int(x) for x in spec.split(',') if x]
    missing = [i for i in ids if i not in windows]
    if missing:
        raise ValueError(f'--crash: no such window {missing}')
    return ids


def crash_report(windows, ids, topn=6, out=print):
    """Forensic per-window digest of what was running; one block per window id.

    Headerless core windows (crash before the header) are included through
    Window.orphans. PC samples are ranked only when their valid bit is set.
    """
    guests = {}
    for win in windows.values():
        guests.update(win.threads)
        for r in [*win.records, *(x for v in win.orphans.values() for x in v)]:
            if r.layer == 'core' and r.kind == 'THR' and r.tid:
                guests[r.tid] = dict(tgid=r.a & U32, btid=r.a >> 32, comm=thread_name(r.b, r.c))
    by_btid = {v['btid']: (g, v) for g, v in guests.items()}

    def gname(tid):
        v = guests.get(tid)
        return f'{v["comm"]}[g{tid}/tgid{v["tgid"]}]' if v else f'g{tid}?'

    def bname(btid):
        found = by_btid.get(btid)
        return f'{found[1]["comm"]}[g{found[0]}/b{btid}]' if found else f'b{btid}?'

    def table(title, rows):
        if rows:
            out(f'    {title}')
            for row in rows[:topn]:
                out(f'      {row}')

    def spans(records, kind):
        picked = [r for r in records if r.kind == kind]
        if picked:
            return (f'{kind}: n={len(picked)} total={sum(r.end - r.t for r in picked) / NS_MS:.2f}ms '
                    f'max={max(r.end - r.t for r in picked) / NS_MS:.2f}ms')

    for wid in ids:
        win = windows[wid]
        recs = defaultdict(list)
        for r in win.records:
            recs[r.layer].append(r)
        for layer, rows in win.orphans.items():
            recs[layer].extend(rows)
        headers = win.layer_headers
        out(f'=== window {wid}: headers={sorted(headers) or "none"} '
            f'headerless-core-records={len(win.orphans.get("core", ()))} ===')
        for layer in LAYERS:
            header = headers.get(layer)
            if header:
                out(f'  [{layer}] declared={header["recs"]} received={len(recs[layer])} '
                    f'dropped={header["dropped"]} t0={header["t0"]} '
                    f'drops={dict(win.drops[layer]) or "-"}')
            else:
                out(f'  [{layer}] NO HEADER received={len(recs[layer])}')
        core = recs['core']
        counts = Counter(r.kind for r in core)
        out('  core kinds: ' + ', '.join(f'{k}={v}' for k, v in counts.most_common(14)))
        # core profiler
        samples = [r for r in core if r.kind == 'PC']
        valid = [r for r in samples if r.b & 1]
        vmas = defaultdict(list)
        for r in core:
            if r.kind == 'VMA':
                vmas[r.tid].append([r.a, r.b, r.c, None])
        for r in core:
            if r.kind == 'VMA_PATH':
                for vma in vmas[r.tid]:
                    if vma[0] == r.a and vma[1] == r.b:
                        vma[3] = r.c

        def where(tgid, rip):
            for start, end, offset, path_hash in vmas.get(tgid, ()):
                if start <= rip < end:
                    path = win.paths.get(path_hash, 'anon' if not path_hash else f'hash{path_hash:#x}')
                    return f'{path.rsplit("/", 1)[-1]}+{rip - start + offset:#x}'
            return f'{rip:#x}'

        out(f'  core_prof: PC samples={len(samples)} valid-RIP={len(valid)} '
            f'PC_ENTRY={counts["PC_ENTRY"]} PC_TRAP={counts["PC_TRAP"]} KPC={counts["KPC"]}')
        table('PC samples by thread (valid or not)',
              [f'{n:5d} {bname(b)} tgid={t}' for (b, t), n in
               Counter((r.c >> 32, r.c & U32) for r in samples).most_common()])
        table('PC top RIPs (valid samples only)',
              [f'{n:5d} tgid={t} {where(t, a)}' for (t, a), n in
               Counter((r.c & U32, r.a) for r in valid).most_common()])
        for kind in ('PC_ENTRY', 'PC_TRAP'):
            table(f'{kind} top RIPs',
                  [f'{n:5d} tgid={t} {where(t, a)}' for (t, a), n in
                   Counter((r.c & U32, r.a) for r in core if r.kind == kind).most_common()])
        table('KPC top guest-kernel poll callers',
              [f'{n:5d} {a:#x}' for a, n in Counter(r.a for r in core if r.kind == 'KPC').most_common()])
        # core recorder
        calls = defaultdict(lambda: [0, 0, 0])
        for r in core:
            if r.kind == 'SYS_CALL':
                e = calls[(r.tid, r.a & U32)]
                e[0] += 1
                e[1] += r.end - r.t
                e[2] = max(e[2], r.end - r.t)
        table('SYS_CALL by total time (thread, syscall)',
              [f'{e[1] / NS_MS:8.2f}ms n={e[0]:5d} max={e[2] / NS_MS:7.2f}ms {gname(t)} '
               f'{SYSCALL_NAMES.get(nr, nr)}' for (t, nr), e in sorted(calls.items(), key=lambda x: -x[1][1])])
        blocks = defaultdict(lambda: [0, 0, 0])
        for r in core:
            if r.kind == 'WAIT_OUT':
                e = blocks[(r.tid, (r.a >> 49) & 0x7fff)]
                e[0] += 1
                e[1] += r.end - r.t
                e[2] = max(e[2], r.end - r.t)
        table('WAIT_OUT by total time (thread, syscall)',
              [f'{e[1] / NS_MS:8.2f}ms n={e[0]:5d} max={e[2] / NS_MS:7.2f}ms {gname(t)} '
               f'{SYSCALL_NAMES.get(nr, nr)}' for (t, nr), e in sorted(blocks.items(), key=lambda x: -x[1][1])])
        tokens = defaultdict(lambda: [0, 0, 0])
        for r in core:
            if r.kind == 'TOKEN_SPAN':
                e = tokens[r.a >> 32]
                e[0] += 1
                e[1] += r.end - r.t
                e[2] = max(e[2], r.end - r.t)
        table('TOKEN_SPAN token/lease holders (BSD tid)',
              [f'{e[1] / NS_MS:8.2f}ms n={e[0]:5d} max={e[2] / NS_MS:7.2f}ms {bname(b)}'
               for b, e in sorted(tokens.items(), key=lambda x: -x[1][1])])
        for kind in CRASH_CORE_SPANS:
            line = spans(core, kind)
            if line:
                out(f'    core {line}')
        gauges = gauge_rows(core)
        if gauges:
            out('  core gauges (INFRA_GAUGE): ' + '; '.join(
                f'{ph} ' + ' '.join(f'{k}={v}' for k, v in gauges[ph].items()) for ph in ('open', 'close') if ph in gauges))
        longest = [r for r in core if r.end - r.t >= 50 * NS_MS and r.kind not in (
            'THR_CPU_COVERAGE', 'THR_CPU', 'GPU_WORKER')]
        table('core spans >= 50 ms',
              [f'{(r.end - r.t) / NS_MS:8.1f}ms {r.kind} {gname(r.tid)} a={r.a:#x} b={r.b:#x} c={r.c:#x}'
               for r in sorted(longest, key=lambda r: r.t)])
        # native threads: core coordinator/printer/workers and frontend threads
        for layer in LAYERS:
            cpu = defaultdict(lambda: [0, 0])
            for r in recs[layer]:
                if r.kind == 'THR_CPU':
                    e = cpu[(r.a, r.tid)]
                    if r.b != U64:
                        e[0] += r.b
            names_ = {t: by_btid[t][1]['comm'] for _, t in cpu if t in by_btid}
            table(f'THR_CPU {layer} native threads by CPU in window' +
                  (' (core_coord = roles 261/262)' if layer == 'core' else ''),
                  [f'{e[0] / NS_MS:8.2f}ms role={THREAD_ROLES.get(a, a)} bsdtid={t} {names_.get(t, "")}'
                   for (a, t), e in sorted(cpu.items(), key=lambda x: -x[1][0])])
        gpud, comp = recs['gpud'], recs['comp']
        for layer in ('gpud', 'comp'):
            out(f'  [{layer}] kinds: ' + ', '.join(
                f'{k}={v}' for k, v in Counter(r.kind for r in recs[layer]).most_common(12)))
        out('  radv: ' + ('; '.join(s for s in (spans(comp + gpud, k) for k in CRASH_RADV) if s) or 'none'))
        out('  venus/gpud:')
        for kind in CRASH_VENUS:
            line = spans(gpud, kind)
            if line:
                out(f'    {line}')
        locks = defaultdict(lambda: [0, 0, 0])
        for r in gpud:
            if r.kind == 'GPUD_LOCK':
                e = locks[r.b >> 32]
                e[0] += 1
                e[1] += r.end - r.t
                e[2] = max(e[2], r.end - r.t)
        table(f'GPUD_LOCK hold by class ({GPUD_LOCK_CLASSES})',
              [f'class {k}: n={e[0]} total={e[1] / NS_MS:.2f}ms max={e[2] / NS_MS:.2f}ms'
               for k, e in sorted(locks.items())])
        ring = defaultdict(lambda: [0, 0])
        for r in gpud:
            if r.kind == 'VIRGL_RING_CMD':
                e = ring[r.c & U32]
                e[0] += 1
                e[1] += r.end - r.t
            elif r.kind == 'VIRGL_RING_CMD_SUMMARY':
                e = ring[r.a]
                e[0] += r.b
                e[1] += r.c
        table('Venus ring commands by opcode',
              [f'opcode {k}: n={e[0]} total={e[1] / NS_MS:.2f}ms'
               for k, e in sorted(ring.items(), key=lambda x: -x[1][1])])
        comp_spans = Counter()
        for r in comp:
            if r.kind.startswith('COMP_'):
                comp_spans[r.kind] += r.end - r.t
        table('comp spans by total', [f'{k}: {v / NS_MS:.2f}ms' for k, v in comp_spans.most_common()])
        # hcpu
        host = recs['gpud'] + recs['comp']
        process_names = {r.tid: thread_name(r.a, r.b) for r in host if r.kind == 'HCPU_PROCESS_NAME'}
        processes = [r for r in host if r.kind == 'HCPU_PROCESS']
        hcpu = Counter(r.kind for r in host if r.kind.startswith('HCPU'))
        out(f'  hcpu: {dict(hcpu) or "no HCPU records"}')
        table('HCPU_PROCESS (pid, runtime us total, threads)',
              [f'pid={r.tid} {process_names.get(r.tid, "?")} runtime={r.a / 1000:.0f}ms threads={r.b}'
               for r in sorted(processes, key=lambda r: -r.a)])


def main():
    kernel = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run_log', type=Path)
    parser.add_argument('frametimes', type=Path, nargs='?', help='omit for a scanout-only report')
    parser.add_argument('--frame-boundary', choices=('auto', *BOUNDARY_SOURCES), default='auto',
                        help='present event that cuts frames: flush (guest virtio-gpu '
                             'RESOURCE_FLUSH), atomic (guest DRM atomic commit installing a '
                             'framebuffer) or callback (core scanout callback). auto picks the '
                             'first family, in that order, that yields frames anywhere in the '
                             'capture; one family is used for the whole capture')
    parser.add_argument('--table-only', action='store_true',
                        help='text mode: print only the per-frame layer table and summary')
    parser.add_argument('--game-comm', type=re.compile, default=None, metavar='REGEX',
                        help='narrow the target-process layer to processes with a thread comm '
                             'matching REGEX; default is every process the core profiled')
    parser.add_argument('--kernel', type=Path, default=kernel, help='matching kernel source checkout')
    parser.add_argument('--frontend', type=Path, default=kernel.parent / 'InnerOS-Frontend',
                        help='matching frontend source checkout')
    parser.add_argument('--symbols', type=Path, action='append', default=[], metavar='DIR',
                        help='root of a guest filesystem mirror, or directory of binaries and '
                             '.sym/.nm sidecars (repeatable)')
    parser.add_argument('--kernel-symbols', type=Path, metavar='FILE',
                        help='matching guest vmlinux or /proc/kallsyms')
    parser.add_argument('--game-unit', choices=('ns', 'us', 'ms', 's'), default='ms',
                        help='unit for game durations and timestamps without an explicit header unit')
    parser.add_argument('--game-clock', choices=('auto', 'mono', 'real', 'host', 'relative'),
                        default='auto', help='clock domain of game timestamp column')
    parser.add_argument('--game-delay-ms', type=float, default=100,
                        help='maximum absolute difference between game and scanout timestamps')
    parser.add_argument('--match-tolerance-ms', type=float, default=3,
                        help='soft error scale for interval-sequence matching')
    parser.add_argument('--target-ms', type=float, default=13.3)
    parser.add_argument('--json', action='store_true', help='emit structured report with full window timelines')
    parser.add_argument('--radv-calibration-start', action='store_true',
                        help='recover legacy RADV GPU timestamps calibrated at the CPU bracket midpoint')
    parser.add_argument('--crash', metavar='WINDOWS',
                        help='forensic digest of what was running in these windows instead of the '
                             'frame budget: last:N or comma-separated window ids; absolute core '
                             'chunks of a window whose header never arrived are included. '
                             'RUN_LOG must be the raw "pf ..."/"pfb ..." lines of ONE session '
                             '(unwrap manager-ws JSON text first); counts are partial, compare '
                             'declared vs received per layer')
    parser.add_argument('--crash-top', type=int, default=6, help='rows per --crash table')
    args = parser.parse_args()
    for key in ('game_delay_ms', 'match_tolerance_ms', 'target_ms'):
        value = getattr(args, key)
        if not isfinite(value * NS_MS) or value * NS_MS < 1:
            parser.error(f'--{key.replace("_", "-")} must be finite and at least 1 ns')
    try:
        names, numbers = read_kinds(args.kernel, args.frontend)
        windows, warnings = read_run(args.run_log, names, numbers)
        if args.crash:
            if args.json:
                raise ValueError('--crash is text-only; drop --json')
            if warnings:
                print(f'warnings: {dict(warnings)}')
            crash_report(windows, crash_window_ids(args.crash, windows), args.crash_top)
            return
        game, absolute = read_frametimes(args.frametimes, args.game_unit) if args.frametimes else ([], False)
        if args.game_clock not in ('auto', 'relative') and not absolute:
            raise ValueError('--game-clock requires a timestamp column (or use relative)')
        ordered = [windows[k] for k in sorted(windows)]
        normalize_windows(ordered, warnings)
        if args.radv_calibration_start:
            reanchor_radv_calibration(ordered, warnings)
        qualities = [win.quality() for win in ordered]
        incomplete = [not complete_layers(quality) for quality in qualities]
        geometry = [geometry_mismatch(quality) for quality in qualities]
        core_absent = ['core' not in quality for quality in qualities]
        indexes = [None if absent or mismatched or win.unanchored else WindowIndex(win)
                   for win, absent, mismatched in zip(ordered, core_absent, geometry)]
        boundary, boundary_counts = choose_boundary(indexes, args.frame_boundary)
        cuts = [sampled_frames(index, boundary) if index is not None and boundary else []
                for index in indexes]
        if not any(cuts):
            warnings['no present-boundary frame interval (core virtio flush, DRM atomic commit or '
                     'scanout callback) in any scorable window'] += 1
        symbols = Symbolizer(args.symbols, args.kernel_symbols, warnings)
        clocks = [clock for win in ordered for clock in win.clocks]
        if game:
            aligned, alignment = align_frames(cuts, game, absolute, clocks, args.game_clock,
                                              int(args.game_delay_ms * NS_MS),
                                              int(args.match_tolerance_ms * NS_MS))
        else:
            aligned, alignment = {}, dict(clock='none', candidates=[], windows=[], matched=0)
        if game and not aligned:
            warnings['no unambiguous game-frame alignment; report uses scanout intervals only'] += 1
        frames = []
        window_info = []
        for win, index, quality, missing, mismatched, window_frames in zip(
                ordered, indexes, qualities, incomplete, geometry, cuts):
            scored = index is not None
            if mismatched:
                warnings['window geometry mismatch; use matching PF_PERIOD_MS and PF_WINDOW_MS'] += 1
            for layer in LAYERS:
                if layer not in quality:
                    warnings[f'missing {layer} window header'] += 1
                elif quality[layer]['mismatch']:
                    warnings[f'{layer} window record count mismatch'] += 1
            cpu_counts = Counter(r.layer for r in win.records if r.kind == 'THR_CPU')
            cpu_drops = {layer: quality.get(layer, {}).get('drops_by_kind', {}).get('THR_CPU', 0)
                         for layer in LAYERS}
            data = dict(window=win.id, quality=quality, clocks=win.clocks,
                        core_schema='packed' if win.packed_core else 'legacy' if 'core' in quality else None,
                        delivery_incomplete=missing, geometry_mismatch=mismatched, scored=scored,
                        clock_unavailable=win.unanchored,
                        host_clocks=win.host_clocks, paths=win.paths, threads=win.threads,
                        native_threads=win.host_threads,
                        host_telemetry=host_telemetry(win.records),
                        thread_cpu_records={layer: cpu_counts[layer] for layer in LAYERS},
                        thread_cpu_dropped=cpu_drops)
            data['lane_drain'] = sampled_lane_drains(win.records, quality.get('gpud'))
            if args.json:
                data['timeline'] = records_json(win.records)
            window_info.append(data)
            if not window_frames:
                continue
            for layer in LAYERS:
                if not cpu_counts[layer]:
                    warnings[f'{layer} scored window lacks THR_CPU samples'] += 1
                if cpu_drops[layer]:
                    warnings[f'{layer} scored window dropped THR_CPU samples'] += 1
            gpu = GpuIndex(index)
            gpu.conn_bridge = vtest_bridge(gpu)
            host = collect_host(index)
            waits = collect_waits(index)
            tokens = collect_tokens(index)
            for frame in window_frames:
                row = per_frame(index, gpu, host, waits, tokens, frame,
                                aligned.get((frame.window, frame.id)), symbols, args.game_comm)
                row['boundary_source'] = frame.source
                row['delivery'] = {layer: dict(received=q['received'], declared=q['declared'],
                                               dropped=q['dropped'], complete=not q['mismatch'])
                                   for layer, q in quality.items()}
                row['partial'] = missing
                row['coverage'] = {
                    layer: None if layer not in win.layer_headers else round(
                        max(0, min(frame.end, win.layer_headers[layer]['retained_t1']) - frame.start)
                        / (frame.end - frame.start), 4)
                    for layer in LAYERS}
                frames.append(row)
        report = dict(alignment=alignment, warnings=warnings, kinds=names, windows=window_info,
                      boundary=dict(source=BOUNDARY_SOURCES.get(boundary), candidates={
                          BOUNDARY_SOURCES[k]: v for k, v in boundary_counts.items()}),
                      frames=frames, summary=summary(frames, args.target_ms),
                      layer_summary=layer_summary(frames),
                      net=net_report(ordered))
    except (OSError, ValueError, csv.Error) as exc:
        parser.exit(2, f'{parser.prog}: {exc}\n')
    if args.json:
        json.dump(report, sys.stdout, ensure_ascii=True, allow_nan=False)
        print()
    else:
        print_text(report, args.table_only)


if __name__ == '__main__':
    main()
