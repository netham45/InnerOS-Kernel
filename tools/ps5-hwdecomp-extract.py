#!/usr/bin/env python3
"""Pick real Kraken blocks out of an Unreal IoStore container (read-only) for the PS5 hardware-decompression experiment (core/target/ps5/ps5_hwdecomp.c).

Run it where the game is installed (the guest, or any machine with the files):  python3 tools/ps5-hwdecomp-extract.py [--paks DIR] > samples.json
Then feed samples.json to tools/ps5-hwdecomp-samples.py, which writes core/target/ps5/ps5_hwdecomp_samples.h.

An IoStore .utoc (version 8) lists compression blocks of 64 KiB; each block is one independent Oodle stream.  Only full 64 KiB blocks whose stream is `8C 06` (Kraken, no checksums), one
quantum whose size is exact, and one LZ chunk are taken, so core/target/ps5/ps5_hwdecomp_lib.c can frame them.  Four are picked: two chunk modes (0 and 1) at two sizes each.
"""
import argparse, base64, collections, glob, json, os, random, struct

WANT = [(0, 4000, 9000), (1, 12000, 16000), (0, 22000, 26000), (1, 28000, 34000)]   # (chunk mode, min body bytes, max body bytes)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--paks', default=os.path.expanduser('~/.local/share/Steam/steamapps/common/Borderlands 4/OakGame/Content/Paks'))
    ap.add_argument('--seed', type=int, default=7)
    a = ap.parse_args()
    toc = sorted(glob.glob(a.paks + '/*.utoc'), key=lambda p: os.path.getsize(p.replace('.utoc', '.ucas')))[-1]
    f = open(toc, 'rb')
    hdr = f.read(0x90)
    assert hdr[:16] == b'-==--==--==--==-' and hdr[16] == 8, 'not an IoStore TOC version 8'
    header_size, entries, blocks, block_entry = struct.unpack_from('<4I', hdr, 20)
    seeds, = struct.unpack_from('<I', hdr, 84)
    nohash, = struct.unpack_from('<I', hdr, 96)
    f.seek(header_size + entries * 12 + entries * 10 + seeds * 4 + nohash * 4)
    table = f.read(blocks * block_entry)
    ucas = open(toc.replace('.utoc', '.ucas'), 'rb')
    order = list(range(blocks))
    random.Random(a.seed).shuffle(order)
    found = {}
    for i in order[:200000]:
        e = table[i * 12:(i + 1) * 12]
        off = int.from_bytes(e[0:5], 'little'); csz = int.from_bytes(e[5:8], 'little'); usz = int.from_bytes(e[8:11], 'little')
        if not e[11] or usz != 65536:
            continue
        ucas.seek(off)
        d = ucas.read(csz)
        if d[0] != 0x8c or d[1] != 6:
            continue
        q = (d[2] << 16) | (d[3] << 8) | d[4]
        if (q & 0x3ffff) == 0x3ffff or (q & 0x3ffff) + 1 != csz - 5:
            continue
        ch = (d[5] << 16) | (d[6] << 8) | d[7]
        if not ch & 0x800000 or (ch & 0x7ffff) != csz - 8:
            continue
        mode, body = (ch >> 19) & 15, csz - 8
        for k, (wm, lo, hi) in enumerate(WANT):
            if k not in found and wm == mode and lo <= body <= hi:
                found[k] = dict(index=i, mode=mode, dec_len=usz, block=base64.b64encode(d).decode())
        if len(found) == len(WANT):
            break
    assert len(found) == len(WANT), 'not every sample class found: %s' % sorted(found)
    print(json.dumps(dict(container=os.path.basename(toc), samples=[found[k] for k in sorted(found)])))


main()
