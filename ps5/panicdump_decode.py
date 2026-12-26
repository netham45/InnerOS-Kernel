#!/usr/bin/env python3
"""Decode an FCRAM crash dump (core/target/ps5_diag/ps5_panicdump_fmt.h) into text.

  ps5/panicdump_decode.py DUMP [--symbols FILE] [--ring-only] [--raw-stack]

DUMP is the region as read back from FCRAM [0x1fa00000, +total_len) (at least total_len bytes; a longer read is fine).  The output has: header and validity, the panic text and registers,
the thread, the backtraces as `text+0xOFFSET` (with a symbol where one is known), the stage-2 status of the graceful shutdown, the core's log ring as the text the guest printed, the
newest pf rows and the path table.  A torn or foreign region is reported, not decoded, except a dump that was cut off before its first header: its leading sections have fixed places and
are shown, unverified.

Symbols: the built-in table holds the Sony functions the dump code itself relies on; FILE adds more, one `<hex offset> <name>` per line (offsets are raw kernel_1060.bin offsets; the
`text` printed in the header is the live base to subtract) or a JSON object {name: offset}.  A symbol is shown as name+0xN when the address is within 0x1000 bytes after a known entry
(the symbol sizes are not known, so those are marked with `?`).
"""
import argparse
import json
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import core_ring  # noqa: E402

MAGIC = 0x504d554450444b4c
HDR = 0x200
STATES = {0: 'EMPTY', 0x54495257: 'WRITING', 0x504d4f43: 'COMPLETE', 0x534e4f43: 'CONSUMED'}
MODES = {0: 'PARK', 1: 'IMMEDIATE', 2: 'GRACEFUL'}
ENTRIES = {1: 'vpanic', 2: 'double fault'}
FLAGS = [(0x1, 'TRUNCATED'), (0x2, 'RUNNING'), (0x4, 'RECURSIVE'), (0x8, 'NOTRAP'), (0x10, 'RESET')]
SECTIONS = {1: 'regs', 2: 'panictext', 3: 'sonyrec', 4: 'thread', 5: 'backtrace', 6: 'stack', 7: 'corehdr', 8: 'vitals', 9: 'logring', 10: 'pfrows', 11: 'pfpaths', 12: 'notes'}
S2_STEPS = ['guest', 'hostio', 'bufshutdown', 'unmount', 'nvme', 'icc']
FALLBACK = {0: 'none', 1: 'deadline passed', 2: 'rescue thread absent or never picked the request up', 3: 'recursion (a fault re-entered the dump path)', 4: 'a step exceeded its watchdog',
            5: 'the rescue thread returned without resetting'}
TEXT_BYTES = 0xcc0000
HOOK_RETURNS = ((1, 0x7fd951), (2, 0x42ce4b))   # entry -> the return address in the registers' rip: vpanic's call of the hooked function, the #DF handler's hooked call
BUILTIN_SYMBOLS = {
    0x7fd810: 'vpanic', 0x7fd7c0: 'panic', 0xc951a0: 'panic', 0x802be0: 'vpanic_dump(P3)', 0x802f70: 'trap_dump_record', 0x802d80: 'save_system_error_info', 0x8017b0: 'systemdump',
    0x42c5e0: 'trap_fatal', 0x42cd70: 'dbl_fault', 0xaff5e0: 'stop_cpus_hard', 0x7fd250: 'kern_reboot', 0xa9bd00: 'bufshutdown', 0x5ff820: 'dounmount', 0x600660: 'unmount_by_dev',
    0xca9a50: 'bfs_unmount', 0xca7c00: 'bfs_write_superblock', 0xca8b90: 'bfs_mount', 0x3e4ca0: 'nvme_shutdown_final', 0x615e00: 'nvme_ctrlr_shutdown', 0x613710: 'nvme_nvs_clear',
    0xa42a60: 'icc_set_crash', 0xa420b0: 'icc_query_on_final', 0xa41150: 'icc_query', 0x826240: 'icc_power_shutdown_final', 0x826b60: 'icc_panic_tail', 0x2d8820: 'emc_crash_begin',
    0x2d8790: 'emc_crash_state', 0x4eec40: 'mtx_lock_flags', 0x4ef1d0: 'mtx_unlock_flags', 0x2abb60: 'printf', 0x24ba30: 'save_cpu_regs', 0x803350: 'unwind_to_record',
}
REG_NAMES = ['rax', 'rbx', 'rcx', 'rdx', 'rsi', 'rdi', 'rbp', 'rsp', 'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15', 'rip', 'rflags', 'cs', 'ss', 'cr0', 'cr2', 'cr3', 'cr4',
             'gs_base', 'kgs_base', 'fs_base', 'efer']


def load_symbols(path):
    syms = dict(BUILTIN_SYMBOLS)
    if not path:
        return syms
    text = Path(path).read_text()
    if text.lstrip().startswith('{'):
        for name, off in json.loads(text).items():
            syms[int(off, 16) if isinstance(off, str) else int(off)] = name
        return syms
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 2:
            try:
                syms[int(parts[0], 16)] = parts[1]
            except ValueError:
                pass
    return syms


class Dump:
    def __init__(self, data):
        self.d = data

    def u32(self, off):
        return struct.unpack_from('<I', self.d, off)[0]

    def u64(self, off):
        return struct.unpack_from('<Q', self.d, off)[0]


def cut_off(data):
    """data with a header for the leading sections of a dump that was cut off before its first commit (state WRITING; the header is none or an older dump's), else None."""
    if len(data) < 0x1000 or struct.unpack_from('<I', data, 0x78)[0] != 0x54495257:
        return None
    rip = struct.unpack_from('<Q', data, HDR + 16 * 8)[0]
    entry, base = next(((e, rip - ret) for e, ret in HOOK_RETURNS if (rip - ret) & 0xffff == 0), (0, 0))
    secs, at = [], HDR
    for typ, ln in ((1, 0x100), (2, 0x110), (3, 0x380), (4, 0x40)):
        secs.append((typ, 0, at, ln))
        at += ln
    end = at
    for _ in range(2):                                       # the two walks, each as long as it says
        end += 24 + 8 * min(struct.unpack_from('<I', data, end + 12)[0], 64)
    secs.append((5, 0, at, end - at))
    out = bytearray(data)
    out[0:HDR] = bytes(HDR)
    struct.pack_into('<QII', out, 0, MAGIC, 1, HDR)
    struct.pack_into('<QIIIII', out, 0x20, base, 0, 0, end, len(secs), entry)
    struct.pack_into('<I', out, 0x78, 0x54495257)
    for i, s in enumerate(secs):
        struct.pack_into('<IIII', out, 0x100 + 16 * i, *s)
    return bytes(out)


def check(data):
    """(code, text): 0 = OK."""
    if len(data) < HDR or struct.unpack_from('<Q', data, 0)[0] != MAGIC:
        return 1, 'no dump (magic absent)'
    state = struct.unpack_from('<I', data, 0x78)[0]
    if struct.unpack_from('<II', data, 8) != (1, HDR):
        return 6, 'unknown version'
    if state not in (0x504d4f43, 0x534e4f43):
        return 2, f'torn: state is {STATES.get(state, hex(state))}'
    hcrc = zlib.crc32(data[0x100:0x200], zlib.crc32(data[0:0x54])) & 0xffffffff
    if hcrc != struct.unpack_from('<I', data, 0x54)[0]:
        return 3, 'header checksum mismatch'
    total = struct.unpack_from('<I', data, 0x30)[0]
    if total < HDR or total > 0x400000 or total > len(data):
        return 4, f'bad total_len {total:#x} (have {len(data):#x} bytes)'
    if zlib.crc32(data[HDR:total]) & 0xffffffff != struct.unpack_from('<I', data, 0x50)[0]:
        return 5, 'data checksum mismatch'
    return 0, 'OK'


def symbolize(off, syms):
    if off < 0 or off >= TEXT_BYTES:
        return None
    best = None
    for s in syms:
        if s <= off and (best is None or s > best):
            best = s
    if best is None:
        return None
    if off == best:
        return syms[best]
    if off - best < 0x1000:
        return f'{syms[best]}+{off - best:#x}?'
    return None


def addr_text(v, text_base, syms):
    if text_base and text_base <= v < text_base + TEXT_BYTES:
        off = v - text_base
        sym = symbolize(off, syms)
        return f'text+{off:#x}' + (f' <{sym}>' if sym else '')
    return f'{v:#x}'


def sections(d):
    n = d.u32(0x34)
    out = {}
    for i in range(n):
        typ, flags, off, ln = struct.unpack_from('<IIII', d.d, 0x100 + 16 * i)
        out.setdefault(typ, []).append((flags, off, ln))
    return out


def cstr(b):
    b = b.split(b'\0')[0]
    return b.decode('ascii', 'replace')


def decode_stage2(d, lines):
    s = d.d[0x80:0x100]
    started, done, failed, updates = struct.unpack_from('<IIII', s, 0)
    tsc, fallback = struct.unpack_from('<QI', s, 0x10)
    res = struct.unpack_from('<16I', s, 0x20)
    lines.append('-- stage 2 (graceful shutdown status; written after the dump was COMPLETE)')
    if updates == 0 and fallback == 0:
        lines.append('  no stage-2 update: the rescue kthread never started it (PARK, IMMEDIATE, #DF, or the console died first)')
        return
    lines.append(f'  updates={updates} last_tsc={tsc} fallback={fallback} ({FALLBACK.get(fallback, "?")})')
    for i, name in enumerate(S2_STEPS):
        bit = 1 << i
        st = 'not started'
        if started & bit:
            st = 'started'
        if done & bit:
            st = 'done'
        if failed & bit:
            st = 'FAILED'
        extra = ''
        if i == 3 and (started & bit):
            r = res[3]
            extra = f' mounts attempted={r >> 16 & 0xffff} clean={r >> 8 & 0xff} bad={r & 0xff}'
        elif started & bit:
            extra = f' result={res[i]:#x}'
        if i == 5 and (started & bit) and not (done & bit):
            extra += ' (the console resets inside the call: no done bit is the normal outcome)'
        lines.append(f'  step {i} {name}: {st}{extra}')
    for k in range(8):
        w = res[8 + k]
        if w & 0x80000000:
            lines.append(f'  mount #{k} (reverse order): errno={w & 0xffff} {"bfs" if w >> 16 & 1 else "nullfs"} flush-error-flag={w >> 17 & 1} post-read={"stale" if w >> 18 & 1 else "none"}')


def decode(data, symbols=None, raw_stack=False):
    syms = symbols if isinstance(symbols, dict) else load_symbols(symbols)
    cut = cut_off(data)
    if cut:
        data, code, why = cut, 0, 'NOT VERIFIED: cut off while it was written; what follows may be missing or older'
    else:
        code, why = check(data)
    lines = []
    if code in (1, 6):
        return f'no usable dump: {why}\n'
    d = Dump(data)
    state = d.u32(0x78)
    lines.append(f'== FCRAM crash dump: seq {d.u64(0x10)} version {d.u32(8)} ==')
    lines.append(f'state: {STATES.get(state, hex(state))}')
    lines.append(f'validity: {why}')
    if code in (2, 3, 4, 5):
        lines.append('refusing to decode sections of an unverified dump')
        return '\n'.join(lines) + '\n'
    text_base = d.u64(0x20)
    mode, entry, flags = d.u32(0x2c), d.u32(0x38), d.u32(0x3c)
    lines.append(f'mode: {MODES.get(mode, mode)}   entry: {ENTRIES.get(entry, entry)}   cpu: {d.u32(0x40)}   firmware: {d.u32(0x28):#x}')
    lines.append(f'text base: {text_base:#x}   tsc: {d.u64(0x18)}   tsc_end: {d.u64(0x48)}   total_len: {d.u32(0x30):#x}   flags: ' +
                 (','.join(n for b, n in FLAGS if flags & b) or 'none'))
    secs = sections(d)
    lines.append('sections: ' + ', '.join(f'{SECTIONS.get(t, t)}({ln:#x}{"*" if f & 1 else ""})' for t, lst in sorted(secs.items()) for f, o, ln in lst) + '   (* = short)')

    def body(t):
        if t not in secs:
            return None
        f, o, ln = secs[t][0]
        return data[o:o + ln]
    b = body(2)
    if b:
        ps, owner = struct.unpack_from('<QQ', b, 0)
        lines.append('-- panic')
        lines.append(f'  panicstr={ps:#x} owner={owner:#x}')
        lines.append(f'  text: {cstr(b[16:16 + 0x100])}')
    b = body(1)
    if b:
        lines.append('-- registers (rax rcx rdx r8-r11 are the landing pad\'s scratch; rsp = address of the hook\'s return address; rip = that return address)')
        vals = struct.unpack_from('<28Q', b, 0)
        for i in range(0, 24, 4):
            lines.append('  ' + '  '.join(f'{REG_NAMES[j]}={vals[j]:016x}' for j in range(i, i + 4)))
        lines.append(f'  rip -> {addr_text(vals[16], text_base, syms)}')
    b = body(4)
    if b:
        td, cpuid, tid, pid, valid = struct.unpack_from('<QIIII', b, 0)
        lines.append(f'-- thread: td={td:#x} cpu={cpuid} tid={tid} pid={pid} name="{cstr(b[24:24 + 0x20])}" valid={valid:#x}')
    b = body(3)
    if b:
        lines.append('-- sony records: saved registers (0x38b51e8) and the trap record (0x38b53b8):')
        rec = b[0x1c0:0x1c0 + 0x1b0]
        rip = struct.unpack_from('<Q', rec, 0x60)[0]
        lines.append(f'  trap rip {addr_text(rip, text_base, syms) if rip else "(none: plain panic)"}   lbr {struct.unpack_from("<QQ", b, 0x1c0 + 0x1b0)[0]:#x}>{struct.unpack_from("<QQ", b, 0x1c0 + 0x1b0)[1]:#x}')
        for i in range(0, len(rec), 8):
            v = struct.unpack_from('<Q', rec, i)[0]
            if text_base and text_base <= v < text_base + TEXT_BYTES:
                lines.append(f'  rec+{i:#04x}: {addr_text(v, text_base, syms)}')
    b = body(5)
    if b:
        lines.append('-- backtrace (frame-pointer walks; addresses as text+offset)')
        p = 0
        while p + 24 <= len(b):
            start, which, n, stop = struct.unpack_from('<QIII', b, p)
            p += 24
            lines.append(f'  walk {"from the hook entry rbp" if which == 0 else "from Sony\'s trap record rbp"}: {n} frame(s), ended at rbp={start:#x} ({["max frames", "null/misaligned rbp", "left the stack", "not increasing"][stop] if stop < 4 else stop})')
            for i in range(n):
                v = struct.unpack_from('<Q', b, p + 8 * i)[0]
                lines.append(f'    #{i} {addr_text(v, text_base, syms)}')
            p += 8 * n
    b = body(6)
    if b:
        rsp, lo, hi, ln = struct.unpack_from('<QQQI', b, 0)
        lines.append(f'-- stack: rsp={rsp:#x} bounds=[{lo:#x},{hi:#x}) {ln:#x} bytes saved')
        stack = b[32:32 + ln]
        shown = 0
        for i in range(0, len(stack) - 7, 8):
            v = struct.unpack_from('<Q', stack, i)[0]
            if text_base and text_base <= v < text_base + TEXT_BYTES:
                if shown < 40:
                    lines.append(f'  [rsp+{i:#x}] {addr_text(v, text_base, syms)}')
                shown += 1
        lines.append(f'  ({shown} stack word(s) point into kernel text)')
        if raw_stack:
            for i in range(0, len(stack), 32):
                lines.append(f'  {rsp + i:016x}: ' + stack[i:i + 32].hex(' ', 8))
    b = body(12)
    if b:
        m, e, us, rf, dl, used, depth = struct.unpack_from('<IIIIQQI', b, 0)
        lines.append(f'-- writer notes: stage 1 took {us} us, {used:#x} bytes used, reset_flags={rf:#x}, entries={depth}, graceful deadline tsc={dl}')
    decode_stage2(d, lines)
    b = body(8)
    if b:
        lines.append(f'-- vitals: {len(b)} bytes (struct ps5_vitals) first counters: ' + ' '.join(f'{v}' for v in struct.unpack_from('<6Q', b, 0)))
    b = body(7)
    if b:
        lines.append(f'-- core header: magic={struct.unpack_from("<Q", b, 0)[0]:#x} version={struct.unpack_from("<I", b, 8)[0]} image_size={struct.unpack_from("<Q", b, 0x20)[0]:#x}')
    b = body(9)
    if b:
        lines.append('-- core log ring (what the guest and the core printed, oldest first)')
        try:
            if len(b) >= core_ring.RING_BYTES:
                txt, lost, head = core_ring.decode(b)
                lines.append(f'   [ring head={head} lost={lost}]')
                lines.extend('   | ' + ln for ln in txt.splitlines())
            else:
                lines.append(f'   [short ring section {len(b):#x} bytes: head={struct.unpack_from("<Q", b, 0)[0]}] raw: {cstr(b[0x80:0x200])!r}')
        except ValueError as e:
            lines.append(f'   [undecodable ring: {e}]')
    b = body(10)
    if b:
        w, nrows, rsz, total = struct.unpack_from('<QIII', b, 0)
        lines.append(f'-- pf rows of window {w}: {nrows} row(s) of {rsz} bytes (bank held {total}); the last 8:')
        for i in range(max(0, nrows - 8), nrows):
            t0, t1, kind, tid, a, bb, c = struct.unpack_from('<QQIIQQQ', b, 24 + i * rsz)
            lines.append(f'   t0={t0} t1={t1} kind={kind:#x} tid={tid} a={a:#x} b={bb:#x} c={c:#x}')
    b = body(11)
    if b:
        w, n, sz, total = struct.unpack_from('<QIII', b, 0)
        lines.append(f'-- pf path table: {n} entr(ies)')
        for i in range(n):
            h, ln = struct.unpack_from('<QI', b, 24 + i * sz)
            lines.append(f'   {h:016x} {cstr(b[24 + i * sz + 12:24 + (i + 1) * sz])!r}')
    return '\n'.join(lines) + '\n'


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('dump')
    ap.add_argument('--symbols')
    ap.add_argument('--ring-only', action='store_true')
    ap.add_argument('--raw-stack', action='store_true')
    a = ap.parse_args(argv)
    data = Path(a.dump).read_bytes()
    out = decode(data, a.symbols, a.raw_stack)
    if a.ring_only:
        keep, on = [], False
        for ln in out.splitlines():
            if ln.startswith('-- '):
                on = ln.startswith('-- core log ring')
            if on and ln.startswith('   | '):
                keep.append(ln[5:])
        out = '\n'.join(keep) + '\n'
    sys.stdout.write(out)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
