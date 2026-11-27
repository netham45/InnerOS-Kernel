#!/usr/bin/env python3
"""Host test of ps5/core_ring_layout.h (asserted against the real core headers) and ps5/core_ring.py (decoder checked against
the real ring writer, including wrap-around and the collector's chunk format)."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import core_ring  # noqa: E402

FAILURES = []


def check(cond, message):
    if not cond:
        FAILURES.append(message)
        print('FAIL', message)


def main():
    cc = os.environ.get('CORE_CC', 'gcc')
    inc = ['-I' + str(ROOT / d) for d in ('core/include', 'core/host', 'ps5', 'core/target/ps5', 'kernel/arch/lkl/include')]
    with tempfile.TemporaryDirectory(prefix='ps5-ring-') as t:
        tmp = Path(t)
        exe = tmp / 'ring'
        build = subprocess.run([cc, '-O1', '-std=gnu11', '-fno-builtin', '-fno-stack-protector', '-fvisibility=hidden', '-no-pie',
                                '-DLKL_CORE_TEST=0', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', *inc,
                                str(ROOT / 'tests/ps5_core_ring_host.c'), str(ROOT / 'core/host/host_log.c'),
                                str(ROOT / 'core/host/host_str.c'), '-o', str(exe)], capture_output=True, text=True)
        check(build.returncode == 0, 'build: ' + build.stderr)
        if build.returncode == 0:
            check(subprocess.run([str(exe)], capture_output=True, text=True).stdout == 'layout ok\n', 'layout run')
            words = [int(w) for w in subprocess.run([str(exe), 'status'], capture_output=True, text=True).stdout.split()]
            want = [dict(done=2, requested=2, code=0, detail=0), dict(done=0, requested=1, code=7, detail=5),
                    dict(done=1, requested=2, code=9, detail=22)]
            for word, expect in zip(words, want):
                got = core_ring.decode_status(word)
                check(all(got[k] == v for k, v in expect.items()) and got['max_stage'] == 2, f'status decode {word:#x}: {got}')
            for count in (3, 40, 5000):          # 5000 lines wrap the 2048-entry ring
                dump = tmp / f'ring{count}.bin'
                run = subprocess.run([str(exe), 'dump', str(dump), str(count)], capture_output=True, text=True)
                check(run.returncode == 0, f'dump {count}: {run.stderr}')
                ring = dump.read_bytes()
                check(len(ring) == core_ring.RING_BYTES, 'ring size')
                text, lost, head = core_ring.decode(ring)
                lines = text.splitlines()
                if count <= 40:
                    check(lost == 0 and any(l.startswith(f'ring line {count - 1}:') for l in lines), f'decode {count}')
                    check(lines[0].startswith('ring line 0: a payload long'), 'first line')
                else:
                    check(lost > 0 and head > core_ring.ENTRIES, 'wrap loses the oldest entries')
                    check(any(l.startswith(f'ring line {count - 1}:') for l in lines), 'newest line survives the wrap')
                # the loader core mode sends header + ring as acknowledged chunks: rebuild and decode from them
                header = bytearray(0x200)
                struct.pack_into('<QIIQ', header, 0, core_ring.HEADER_MAGIC, 1, 0x130, 0)
                struct.pack_into('<QQ', header, 0xc0, 0x16d3b00, core_ring.RING_BYTES)
                lines_out = [f'PHASE3_ACK ring-header off={0:016x} len={0x200:04x} {bytes(header).hex()}']
                for off in range(0, core_ring.RING_BYTES, 0x1000):
                    piece = ring[off:off + 0x1000]
                    lines_out.append(f'PHASE3_ACK ring off={0x16d3b00 + off:016x} len={len(piece):04x} {piece.hex()}')
                rebuilt = core_ring.ring_from_chunks(core_ring.parse_ack_lines(lines_out))
                check(rebuilt == ring, f'chunk rebuild {count}')
                try:
                    core_ring.ring_from_chunks(core_ring.parse_ack_lines(lines_out[:-1]))
                    check(False, 'missing chunk accepted')
                except ValueError:
                    pass
    print(f'ps5_core_ring_host: {len(FAILURES)} failures')
    if len(sys.argv) > 1:
        Path(sys.argv[1]).write_text(json.dumps({'test': 'ps5_core_ring_host', 'failures': FAILURES}, indent=2) + '\n')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
