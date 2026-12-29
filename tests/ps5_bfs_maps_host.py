#!/usr/bin/env python3
"""The core's copies of BFS's block maps (core/dev/dev_blk_maps.inc and lkl_target_bfs_* in core/target/ps5/ps5_hostbe.c) on Sony's own file system code from every corpus image:
ps5_bfs_maps_host.c runs BFS's lookup, insertion, release, batch allocation, store and drop natively, with the locks, malloc, the SSD and the block allocator replaced.  It
changes the file behind the core's back between two reads and two writes in every way BFS has, and compares every byte of the file and of the files that got its old blocks.
The addresses the core uses come from the recipes; a missing image is a failure."""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# In the order of the enum in ps5_bfs_maps_host.c.
FUNCTIONS = ('lookup store drop flush insert release batch xlock xunlock mtx_lock mtx_unlock malloc free memcpy bzero ssd_read ssd_write tmp_get tmp_put first_block printf '
             'alloc give inode_write bitmap_write note forget_buffers stamp allowed alloc_small cpu counters cpu_1 cpu_2 vn_lock vop_unlock guard').split()
IDS = {'lookup': 'ps5.func.bfs_block_lookup', 'store': 'ps5.func.bfs_map_store', 'vn_lock': 'ps5.func.vn_lock', 'vop_unlock': 'helpers.VOP_UNLOCK', 'xlock': 'kimports.sx_xlock_',
       'xunlock': 'kimports.sx_xunlock_'}
# The functions; then the head of the list of files with maps, and in the inode the place for a map, the kind of its block list and the block list.
IMAGES = {
    '10.60': ('b351a0 b39110 b38dc0 b38ca0 b36820 b35b10 b38000 c45a40 c46390 4eec40 4ef1d0 c04a50 c04cf0 28e300 28e240 8a6e00 8a70a0 ca7aa0 ca7b90 8bd790 2abb60 '
              'ca83c0 ca8860 b34100 8aeb20 8a6b60 56ec40 56dcf0 769e50 c482a0 8a4dd0 8a4d80 8a4d90 8a4db0 6ca6c0 5b27f0 718350', '27ad570 170 c8 cc'),
    '13.60': ('b3cc60 b40c90 b40950 b40850 b3e3b0 b3d600 b3fc20 c4bb20 c4c4b0 4c6a00 4c6fa0 c08b50 c08df0 2590b0 258ff0 89eff0 89f2b0 cad070 cad1c0 8b85f0 25d410 '
              'cadb20 cadfd0 b3bb50 8a8040 89ed50 548a40 547ad0 74e860 c4e330 89ce80 89ce30 89ce40 89ce60 6afb50 58ea90 6fd6b0', '28d43b0 190 e8 ec'),
}


def main():
    source = (ROOT / 'core/target/ps5/ps5_hostbe.c').read_text()
    code = re.search(r'^#define BFS_MAP_BLOCKS.*?^void lkl_target_bfs_store.*?^}\n', source, re.S | re.M).group(0)
    scan = ROOT / 'ps5/fwscan/build/ps5-fwscan'
    if not scan.exists():
        subprocess.run(['make', '-C', str(ROOT / 'ps5/fwscan')], check=True, stdout=subprocess.DEVNULL)
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / 'bfs_maps.inc').write_text(code)
        run = Path(tmp) / 'run'
        subprocess.run(['cc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-I', tmp, '-I', str(ROOT / 'core/dev'), str(ROOT / 'tests/ps5_bfs_maps_host.c'), '-o', str(run)],
                       check=True)
        for image in json.loads((ROOT / 'ps5/fw/corpus.json').read_text())['images']:
            path = Path(os.path.expanduser(image['path']))
            assert path.exists(), f'missing image {path}'
            out = Path(tmp) / 'resolved.json'
            subprocess.run([str(scan), '--image', str(path), '--base', image['base'], '--size-check', str(image['size']), '--text-end', image['text_end'],
                            '--data-start', image['data_start'], '--recipes', str(ROOT / 'ps5/fw/recipes'), '--out', str(out)], check=True, stdout=subprocess.DEVNULL)
            ids = json.loads(out.read_text())['ids']
            functions, facts = (part.split() for part in IMAGES[image['name']])
            at = dict(zip(FUNCTIONS, functions, strict=True))
            for name, fw_id in IDS.items():
                assert int(ids[fw_id]['value'], 16) == int(at[name], 16), (image['name'], fw_id, ids[fw_id])
            assert int(ids['ps5.off.bfs_inode_map']['value'], 16) == int(facts[1], 16), (image['name'], ids['ps5.off.bfs_inode_map'])
            ran = subprocess.run([str(run), str(path), *functions, *facts, image['firmware']], check=True, stdout=subprocess.PIPE, text=True)
            print(f'{image["name"]}: every byte right after: {ran.stdout.strip()}')
    print('PASS')


if __name__ == '__main__':
    sys.exit(main())
