#!/usr/bin/env python3
"""lkl_target_bfs_* (core/target/ps5/ps5_hostbe.c), through which the core copies the block maps of its disk files and gives them back, on Sony's own map code from every corpus
image: ps5_bfs_maps_host.c runs BFS's lookup, store and drop natively, with the locks, malloc and the SSD replaced.  It shows that a file of several GiB holds one map at a time,
that a map given back saves the read, and that nothing leaks.  The addresses of the find and the store come from the recipes; a missing image is a failure."""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDS = ('ps5.func.bfs_map_find', 'ps5.func.bfs_map_store')
# lookup, find, store, drop, map lock, unlock, mutex lock, unlock, malloc, free, memcpy, SSD read, SSD write, buffer get, put, first block, printf;
# the head of the list of files with maps; in the inode: the first place for a map, the allocation type, the direct block numbers.  And the code that gives the places their types.
IMAGES = {
    '10.60': ('b351a0 b38ff0 b39110 b38dc0 c45a40 c46390 4eec40 4ef1d0 c04a50 c04cf0 28e300 8a6e00 8a70a0 ca7aa0 ca7b90 8bd790 2abb60  27ad570 170 c8 cc',
              0xb34aa6, b'\xc7\x83\x8c\x01\x00\x00\x01\x00\x00\x00\xc7\x83\xb4\x01\x00\x00\x02\x00\x00\x00'),
    '13.60': ('b3cc60 b40b80 b40c90 b40950 c4bb20 c4c4b0 4c6a00 4c6fa0 c08b50 c08df0 2590b0 89eff0 89f2b0 cad070 cad1c0 8b85f0 25d410  28d43b0 190 e8 ec',
              0xb3c502, b'\xc7\x86\xac\x01\x00\x00\x01\x00\x00\x00\x41\xc7\x86\xd4\x01\x00\x00\x02\x00\x00\x00'),
}


def main():
    source = (ROOT / 'core/target/ps5/ps5_hostbe.c').read_text()
    code = re.search(r'^#define BFS_MAP_BLOCKS.*?^void lkl_target_bfs_map_put.*?^}\n', source, re.S | re.M).group(0)
    scan = ROOT / 'ps5/fwscan/build/ps5-fwscan'
    if not scan.exists():
        subprocess.run(['make', '-C', str(ROOT / 'ps5/fwscan')], check=True, stdout=subprocess.DEVNULL)
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / 'bfs_maps.inc').write_text(code)
        run = Path(tmp) / 'run'
        subprocess.run(['cc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-I', tmp, str(ROOT / 'tests/ps5_bfs_maps_host.c'), '-o', str(run)], check=True)
        for image in json.loads((ROOT / 'ps5/fw/corpus.json').read_text())['images']:
            path = Path(os.path.expanduser(image['path']))
            assert path.exists(), f'missing image {path}'
            out = Path(tmp) / 'resolved.json'
            subprocess.run([str(scan), '--image', str(path), '--base', image['base'], '--size-check', str(image['size']), '--text-end', image['text_end'],
                            '--data-start', image['data_start'], '--recipes', str(ROOT / 'ps5/fw/recipes'), '--out', str(out)], check=True, stdout=subprocess.DEVNULL)
            ids = json.loads(out.read_text())['ids']
            facts, types_at, types = IMAGES[image['name']]
            facts = facts.split()
            assert [int(ids[i]['value'], 16) for i in IDS] == [int(facts[1], 16), int(facts[2], 16)], (image['name'], [ids[i] for i in IDS])
            with path.open('rb') as f:
                f.seek(types_at)
                assert f.read(len(types)) == types, (image['name'], 'the two places of an inode are no longer for the map types 1 and 2')
            subprocess.run([str(run), str(path), *facts], check=True, stdout=subprocess.DEVNULL)
            print(f'{image["name"]}: one map a file, given back without a read')
    print('PASS')


if __name__ == '__main__':
    sys.exit(main())
