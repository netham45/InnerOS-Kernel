"""Host write log (`ps5: blk wlog`) decoder and the join with the host-error lines.

core/dev/dev_blk_file.c file_wlog_* prints one line per up to 32 host calls (writes and fsyncs) of a disk:

    ps5: blk wlog d=<a|b> s=<seq> t=<ms> n=<records> <base64>

`seq` is the sequence number of the line's first record (u32, wraps; every record of a disk has the next number), `t` the completion
time of that record in milliseconds of the core's lkl_mw_now() clock (u32).  The base64 payload is zero padded to a multiple of 3 bytes
(no '='); `n` says where the records end.  A record is

    flags         bit0 fsync, bit1 hole fill (some block of the call was not yet known allocated), bit2 failed (errno follows),
                  bit3 write of exactly one block, bits 4-7 part index (15: a varint part follows)
    [varint part] only when the nibble is 15
    varint dt     milliseconds since the previous record of the line (the first record: 0)
    write only:   varint zigzag(first 64 KiB block - end block of the previous write to this part in the line; 0 at the start of a line)
                  [varint count - 2]   unless bit3
    [varint errno]  the Linux errno, only when bit2

so every line decodes alone, a lost line is a jump in `seq` (the number of missing records is exact), and the order of lines can differ a
little from the order of records (two threads print their sealed lines outside the lock): the join sorts by `seq`.

`BlkWriteLog` keeps the lines, reconstructs the last writes of any (disk, part, 64 KiB block), counts the sequence gaps and joins the
blocks named by `blk hosterr` / `blk hostprobe` lines and the manager's `hosterr-map` lines with their write history.
"""
import re
from collections import defaultdict, namedtuple

U32 = 1 << 32
BLOCK = 65536
LAST_WRITES = 8                     # writes shown per error block
NS_MS = 1000000

Rec = namedtuple('Rec', 'disk seq ms op part blk cnt hole err')      # op 'w' | 'f'; blk/cnt 0 for an fsync; err = Linux errno or 0

RX_LINE = re.compile(r'^ps5: blk wlog d=(\w) s=(\d+) t=(\d+) n=(\d+) ([A-Za-z0-9+/]*)$')
RX_KV = re.compile(r'(\w+)=(\S+)')
_B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'
_B64_INV = {c: i for i, c in enumerate(_B64)}


def b64decode(s):
    out = bytearray()
    acc = bits = 0
    for c in s:
        acc = (acc << 6) | _B64_INV[c]
        bits += 6
        if bits >= 8:
            bits -= 8
            out.append((acc >> bits) & 0xff)
            acc &= (1 << bits) - 1
    return bytes(out)


def b64encode(raw):
    raw = bytes(raw) + b'\0' * (-len(raw) % 3)
    out = []
    for i in range(0, len(raw), 3):
        v = raw[i] << 16 | raw[i + 1] << 8 | raw[i + 2]
        out.append(_B64[v >> 18] + _B64[v >> 12 & 63] + _B64[v >> 6 & 63] + _B64[v & 63])
    return ''.join(out)


def _varint(buf, i):
    v = sh = 0
    while True:
        if i >= len(buf):
            raise ValueError('truncated varint')
        b = buf[i]
        i += 1
        v |= (b & 0x7f) << sh
        if not b & 0x80:
            return v, i
        sh += 7


def _put_varint(v):
    out = bytearray()
    while v >= 0x80:
        out.append(v & 0x7f | 0x80)
        v >>= 7
    out.append(v)
    return out


def decode_line(text):
    """`ps5: blk wlog ...` -> (disk, seq, ms, [Rec]).  ValueError for anything that is not a well formed line."""
    m = RX_LINE.match(text.strip())
    if not m:
        raise ValueError('not a blk wlog line')
    disk, seq, ms, n = m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4))
    if seq >= U32 or ms >= U32 or n == 0 or n > 64:
        raise ValueError('blk wlog header out of range')
    buf = b64decode(m.group(5))
    i = 0
    cur_ms = ms
    end = defaultdict(int)
    recs = []
    for k in range(n):
        if i >= len(buf):
            raise ValueError('blk wlog payload ends before record %d of %d' % (k, n))
        f = buf[i]
        i += 1
        part = f >> 4
        if part == 15:
            part, i = _varint(buf, i)
        dt, i = _varint(buf, i)
        cur_ms += dt
        blk = cnt = 0
        op = 'f' if f & 1 else 'w'
        if op == 'w':
            z, i = _varint(buf, i)
            blk = end[part] + ((z >> 1) ^ -(z & 1))
            if blk < 0:
                raise ValueError('blk wlog block below zero')
            cnt = 1
            if not f & 8:
                c, i = _varint(buf, i)
                cnt = c + 2
            end[part] = (blk + cnt) % U32
        err = 0
        if f & 4:
            err, i = _varint(buf, i)
        recs.append(Rec(disk, (seq + k) % U32, cur_ms % U32, op, part, blk, cnt, bool(f & 2), err))
    if any(buf[i:]):
        raise ValueError('blk wlog payload has bytes after record n')
    return disk, seq, ms, recs


def encode_line(disk, seq, recs):
    """Inverse of decode_line (the C encoder's wire format), for tests: recs are Rec-likes (op, part, blk, cnt, hole, err, ms) in order."""
    ms0 = recs[0].ms
    raw = bytearray()
    cur = ms0
    end = defaultdict(int)
    for r in recs:
        one = r.op == 'w' and r.cnt == 1
        f = (1 if r.op == 'f' else 0) | (2 if r.hole else 0) | (4 if r.err else 0) | (8 if one else 0) | (min(r.part, 15) << 4)
        raw.append(f)
        if r.part >= 15:
            raw += _put_varint(r.part)
        raw += _put_varint(max(0, r.ms - cur))
        cur = max(cur, r.ms)
        if r.op == 'w':
            d = r.blk - end[r.part]
            raw += _put_varint(((d << 1) ^ (d >> 63)) & 0xffffffffffffffff)
            if not one:
                raw += _put_varint(r.cnt - 2)
            end[r.part] = r.blk + r.cnt
        if r.err:
            raw += _put_varint(r.err)
    return 'ps5: blk wlog d=%s s=%d t=%d n=%d %s' % (disk, seq, ms0, len(recs), b64encode(raw))


class BlkWriteLog:
    """Lines in, per-block write history and sequence gaps out.  `t_ns` of a line is the guest time at which the text parser saw it; it only
    anchors the core's ms clock to guest time (the earliest line fixes the offset: a line is never printed before its first record)."""

    def __init__(self):
        self.lines = defaultdict(dict)       # disk -> {seq: (ms, n, payload text, t_ns)}
        self.duplicates = 0
        self.bad = 0
        self.offset_ns = None                # guest ns - core ms*1e6, the minimum over the lines
        self.interest = []                   # (source, disk, part, blk, t_ns, text)
        self._recs = None

    # ---- input ----------------------------------------------------------------------------------------------------------------------------

    def feed(self, text, t_ns):
        """One `ps5: blk wlog` line; returns False if it is malformed."""
        try:
            disk, seq, ms, recs = decode_line(text)
        except (ValueError, KeyError):
            self.bad += 1
            return False
        d = self.lines[disk]
        if seq in d:
            self.duplicates += 1
            return True
        d[seq] = (ms, len(recs), recs, t_ns)
        off = t_ns - ms * NS_MS
        if self.offset_ns is None or off < self.offset_ns:
            self.offset_ns = off
        self._recs = None
        return True

    def note(self, source, disk, part, blk, t_ns, text=''):
        """A block the join must explain: `source` is hosterr | hostprobe | hosterr-map."""
        self.interest.append((source, disk, int(part), int(blk), t_ns, text))

    def note_line(self, text, t_ns, source=None):
        """Parse a `blk hosterr` / `blk hostprobe` core line or a manager `hosterr-map` line and note its block (a line without one is ignored)."""
        kv = dict(RX_KV.findall(text))
        if source is None:
            source = 'hostprobe' if 'blk hostprobe' in text else 'hosterr'
        try:
            disk = kv['disk'][-1]
            part = int(kv['part'])
            if source == 'hosterr-map':
                blk = int(kv['blk']) if kv.get('blk', '-').isdigit() else int(kv['off'], 16) // BLOCK
            elif source == 'hostprobe':
                blk = int(kv['blk'])
            else:
                blk = int(kv['blk'])
        except (KeyError, ValueError):
            return False
        self.note(source, disk, part, blk, t_ns, text)
        return True

    # ---- reconstruction -------------------------------------------------------------------------------------------------------------------

    def records(self, disk):
        """All decoded records of a disk, in sequence order (gaps simply missing)."""
        if self._recs is None:
            self._recs = {}
        if disk not in self._recs:
            out = []
            for seq in sorted(self.lines[disk]):
                out.extend(self.lines[disk][seq][2])
            self._recs[disk] = out
        return self._recs[disk]

    def gaps(self, disk):
        """[(first_missing_seq, count)] between consecutive lines of the disk (sorted by sequence; u32 wrap ignored)."""
        out = []
        prev = None
        for seq in sorted(self.lines[disk]):
            if prev is not None and seq != prev:
                out.append((prev, seq - prev))
            prev = seq + self.lines[disk][seq][1]
        return out

    def timeline(self, disk, part, blk, limit=LAST_WRITES):
        """The last `limit` records that wrote (part, blk), oldest first."""
        hit = [r for r in self.records(disk) if r.op == 'w' and r.part == part and r.blk <= blk < r.blk + r.cnt]
        return hit[-limit:]

    def guest_ns(self, ms):
        return None if self.offset_ns is None else self.offset_ns + ms * NS_MS

    def summary(self):
        """JSON-able: coverage per disk and, for each noted block, its write history."""
        disks = {}
        for disk in sorted(self.lines):
            lines = self.lines[disk]
            if not lines:
                continue
            seqs = sorted(lines)
            recs = sum(lines[s][1] for s in seqs)
            gaps = self.gaps(disk)
            holes = sum(1 for r in self.records(disk) if r.op == 'w' and r.hole)
            disks[disk] = {'lines': len(lines), 'records': recs, 'first_seq': seqs[0], 'last_seq': seqs[-1] + lines[seqs[-1]][1] - 1,
                           'first_ms': lines[seqs[0]][0], 'last_ms': lines[seqs[-1]][0],
                           'gap_records': sum(c for _, c in gaps), 'gaps': [list(g) for g in gaps[:20]], 'hole_writes': holes,
                           'fsyncs': sum(1 for r in self.records(disk) if r.op == 'f')}
        errors = {}
        for source, disk, part, blk, t_ns, text in self.interest:
            e = errors.setdefault((disk, part, blk), {'disk': disk, 'part': part, 'blk': blk, 'sources': [], 't_ns': t_ns})
            if source not in e['sources']:
                e['sources'].append(source)
            if t_ns is not None and (e['t_ns'] is None or t_ns < e['t_ns']):
                e['t_ns'] = t_ns
            if source == 'hosterr-map':             # the host part file's state of the block (manager/src/hosterr.c)
                kv = dict(RX_KV.findall(text))
                e['map'] = {k: kv[k] for k in ('state', 'nb', 'row', 'st_blocks', 'st_size') if k in kv}
        out = []
        for key in sorted(errors):
            e = errors[key]
            disk, part, blk = key
            t_err = e['t_ns']
            writes = []
            if disk in self.lines:
                for r in self.timeline(disk, part, blk):
                    ns = self.guest_ns(r.ms)
                    writes.append({'seq': r.seq, 'ms': r.ms, 'cnt': r.cnt, 'blk0': r.blk, 'hole': r.hole, 'err': r.err,
                                   'age_ms': None if ns is None or t_err is None else round((t_err - ns) / NS_MS)})
                fs = [r for r in self.records(disk) if r.op == 'f' and r.part == part]
                before = [r for r in fs if writes and r.seq > writes[-1]['seq']]
                e['next_fsync'] = ({'seq': before[0].seq, 'ms': before[0].ms, 'err': before[0].err} if before else None)
                e['fsyncs_of_part'] = len(fs)
            e['writes'] = writes
            e['logged'] = disk in self.lines
            out.append(e)
        return {'disks': disks, 'errors': out, 'bad_lines': self.bad, 'duplicate_lines': self.duplicates}


def render(summary):
    """Report lines of the BLK HOST-ERROR WRITE HISTORY section ([] when there was neither a write log nor a host error)."""
    if not summary or (not summary.get('disks') and not summary.get('errors')):
        return []
    out = ['BLK HOST-ERROR BLOCKS AND THEIR WRITE HISTORY (core `ps5: blk wlog`, every host write and fsync call)']
    if not summary.get('disks'):
        out.append('  no `ps5: blk wlog` line in this session (core without the write log, or the lines were lost)')
    for disk, d in sorted(summary.get('disks', {}).items()):
        out.append('  vd%s: %d lines, %d calls (seq %d..%d, core clock %d..%d ms), %d hole fills, %d fsyncs; missing records (sequence gaps): %d'
                   % (disk, d['lines'], d['records'], d['first_seq'], d['last_seq'], d['first_ms'], d['last_ms'], d['hole_writes'], d['fsyncs'], d['gap_records']))
        for seq, cnt in d['gaps']:
            out.append('      gap: %d records missing after seq %d' % (cnt, seq - 1))
    if summary.get('bad_lines') or summary.get('duplicate_lines'):
        out.append('  undecodable wlog lines: %d, duplicate lines ignored: %d' % (summary.get('bad_lines', 0), summary.get('duplicate_lines', 0)))
    for e in summary.get('errors', []):
        out.append('  vd%s part %d block %d (offset 0x%x): reported by %s' % (e['disk'], e['part'], e['blk'], e['blk'] * BLOCK, ', '.join(e['sources'])))
        if e.get('map'):
            out.append('      manager map of the host file: ' + ' '.join('%s=%s' % kv for kv in e['map'].items()))
        if not e['logged']:
            out.append('      no write log for this disk')
            continue
        if not e['writes']:
            gaps = summary['disks'].get(e['disk'], {}).get('gap_records', 0)
            out.append('      no write to this block in the log (%d records are missing from it)' % gaps)
        for w in reversed(e['writes']):
            age = '' if w['age_ms'] is None else ', %.1f s before the error' % (w['age_ms'] / 1000.0)
            out.append('      seq %d t=%d ms%s: write %d block%s from %d, %s%s' % (
                w['seq'], w['ms'], age, w['cnt'], '' if w['cnt'] == 1 else 's', w['blk0'],
                'HOLE FILL (a block of the call was not yet known allocated)' if w['hole'] else 'overwrite (all blocks known allocated)',
                ', FAILED errno %d' % w['err'] if w['err'] else ', ok'))
        if e['writes']:
            nf = e.get('next_fsync')
            out.append('      first fsync of the part after the last write: ' + ('seq %d t=%d ms%s' % (nf['seq'], nf['ms'], ', FAILED errno %d' % nf['err'] if nf['err'] else ', ok')
                                                                                   if nf else 'none in the log (the write was never covered by a logged fsync)'))
    return out
