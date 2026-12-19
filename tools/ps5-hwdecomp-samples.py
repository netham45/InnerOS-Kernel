#!/usr/bin/env python3
"""Make the LOCAL sample file of the PS5 hardware decompression experiment (core/target/ps5/ps5_hwdecomp.c) from the user's own installed game.

Nothing the game contains may be committed to this repository, so the experiment reads its blocks at run time from a file you make here and copy to the console as
/data/inneros/hwdecomp-samples.bin (format: HD_FILE_* in core/target/ps5_hwdecomp/ps5_hwdecomp_lib.h).  The expected SHA-256 of each block is the digest of a SOFTWARE decode of it.

  1. where the game is installed (the guest; read-only):   python3 tools/ps5-hwdecomp-extract.py > samples.json
  2. where a software decoder is available:                  python3 tools/ps5-hwdecomp-samples.py --ooz-src <powzix/ooz checkout> samples.json hwdecomp-samples.bin
     (or --ooz-lib <libooz.so> with `int ooz_decompress(src, n, dst, dn)`; tools/ps5_hwdecomp_ooz.py builds one)
  3. copy hwdecomp-samples.bin to /data/inneros/ on the console and boot with `ps5_hwdecomp=1` in the launcher's boot.extra_cmdline.
Keep samples.json and hwdecomp-samples.bin out of git.
"""
import argparse, base64, ctypes, hashlib, json, struct, sys, tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
MAGIC = b'HWDS0001'


def build_file(samples, decode):
    """samples: [{block: bytes, dec_len, index, mode}]; decode(block, dec_len) -> the software-decoded bytes."""
    head = MAGIC + struct.pack('<II', len(samples), 0)
    body = b''
    entries = b''
    for s in samples:
        out = decode(s['block'], s['dec_len'])
        assert len(out) == s['dec_len'], 'software decode failed for block %d' % s['index']
        entries += struct.pack('<IIII', len(s['block']), s['dec_len'], s['index'], s['mode']) + hashlib.sha256(out).digest()
        body += s['block']
    return head + entries + body


def main():
    ap = argparse.ArgumentParser()
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument('--ooz-lib')
    g.add_argument('--ooz-src')
    ap.add_argument('json')
    ap.add_argument('out')
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as t:
        if a.ooz_src:
            from ps5_hwdecomp_ooz import build_ooz
            lib = ctypes.CDLL(str(build_ooz(Path(a.ooz_src), Path(t))))
        else:
            lib = ctypes.CDLL(a.ooz_lib)
        lib.ooz_decompress.restype = ctypes.c_int

        def decode(block, dec_len):
            dst = ctypes.create_string_buffer(dec_len + 64)
            got = lib.ooz_decompress(block, len(block), dst, dec_len)
            return dst.raw[:dec_len] if got == dec_len else b''

        j = json.load(open(a.json))
        samples = [dict(block=base64.b64decode(s['block']), dec_len=s['dec_len'], index=s['index'], mode=s['mode']) for s in j['samples']]
        data = build_file(samples, decode)
    Path(a.out).write_bytes(data)
    print('wrote %s: %d samples, %d bytes' % (a.out, len(samples), len(data)), file=sys.stderr)


if __name__ == '__main__':
    main()
