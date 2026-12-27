#!/usr/bin/env python3
"""ps5.data.bfs_map_limit (BFS's bound on files holding block maps, raised from 128 to 256 by core/dev/dev_blk_file.c) resolves in every corpus image, reads 128 there,
and the raise costs at most 16 MiB of console memory: each listed file holds at most two maps (types 1 and 2), and every call that stores one allocates 64 KiB.
The word before it is the number of listed files (lkl_target_bfs_map_list): the store function increments it.

The store function allocates `type == 2 ? length >> 12 : length * 4` bytes; every caller passes length 256 MiB with type 2 or 16 KiB with type 1.  A missing image is a
failure."""
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ID = 'ps5.data.bfs_map_limit'
STORE = {'10.60': 0xb39110, '13.60': 0xb40c90}
CALLS = {(0x10000000, 2), (0x4000, 1)}          # (length, type) a caller may pass
SIZE = lambda length, kind: length >> 12 if kind == 2 else length * 4


def main():
    corpus = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())
    build = ROOT / 'ps5/fwscan/build'
    scan = build / 'ps5-fwscan'
    if not scan.exists():
        subprocess.run(['make', '-C', str(ROOT / 'ps5/fwscan')], check=True, stdout=subprocess.DEVNULL)
    for image in corpus['images']:
        path = Path(os.path.expanduser(image['path']))
        assert path.exists(), f'missing image {path}'
        with tempfile.TemporaryDirectory(dir=build) as tmp:
            out = Path(tmp) / 'resolved.json'
            subprocess.run([str(scan), '--image', str(path), '--base', image['base'], '--size-check', str(image['size']),
                            '--text-end', image['text_end'], '--data-start', image['data_start'],
                            '--recipes', str(ROOT / 'ps5/fw/recipes'), '--out', str(out)],
                           check=True, stdout=subprocess.DEVNULL)
            rec = json.loads(out.read_text())['ids'][ID]
        assert rec['status'] == 'resolved', (image['name'], rec)
        data = path.read_bytes()
        limit = struct.unpack_from('<I', data, int(rec['value'], 16))[0]
        assert limit == 128, (image['name'], 'limit', limit)

        store = STORE[image['name']]
        # shr $0xc,%r15 next to cmp $0x2 and cmovne: length >> 12 for type 2, else length * 4
        body = data[store:store + 0x80]
        assert b'\x49\xc1\xef\x0c' in body and b'\x0f\x45\xf8' in body, (image['name'], 'size computation changed')
        # incl disp32(%rip): the count of listed files, the word before the limit
        body = data[store:store + 0x400]
        counts = [store + i + 6 + struct.unpack_from('<i', body, i + 2)[0] for i in range(len(body) - 6) if body[i:i + 2] == b'\xff\x05']
        assert counts == [int(rec['value'], 16) - 4], (image['name'], 'the count of listed files moved', [hex(c) for c in counts])
        assert 0 <= struct.unpack_from('<i', data, counts[0])[0] <= limit, (image['name'], 'count out of range')
        callers = 0
        text_end = int(image['text_end'], 16)
        at = data.find(b'\xe8')
        while 0 <= at < text_end:
            if at + 5 + struct.unpack_from('<i', data, at + 1)[0] == store:
                window = data[at - 60:at]
                passed = {(length, kind) for length, kind in CALLS
                          if b'\xba' + struct.pack('<I', length) in window and b'\xc7\x04\x24' + struct.pack('<I', kind) in window}
                assert len(passed) == 1, (image['name'], 'unknown map store call', hex(at), passed)
                assert all(SIZE(*c) == 0x10000 for c in passed), (image['name'], hex(at), 'map larger than 64 KiB')
                callers += 1
            at = data.find(b'\xe8', at + 1)
        assert callers, (image['name'], 'no caller of the map store found')
        worst = (256 - limit) * 2 * 0x10000
        assert worst <= 16 << 20
        print(f'{image["name"]}: {ID} = {rec["value"]} reads {limit}; {callers} map stores, 64 KiB each; raising to 256 costs at most {worst >> 20} MiB')
    print('PASS')


if __name__ == '__main__':
    sys.exit(main())
