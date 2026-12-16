#!/usr/bin/env python3
"""The masked signature in core/target/ps5/ps5_tables.c (bfs_sync_sig) must match the live bytes of ps5.func.bfs_fbc_sync in every corpus image.

The offsets come from the recipe database itself (ps5-fwscan over ps5/fw/recipes), so this also proves the recipe resolves on 10.60 and 13.60.  A missing image is a failure."""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ID = 'ps5.func.bfs_fbc_sync'


def c_array(text, name):
    body = re.search(name + r'\[0x76\] = \{(.*?)\};', text, re.S).group(1)
    return [int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', body)]


def main():
    src = (ROOT / 'core/target/ps5/ps5_tables.c').read_text()
    sig, mask = c_array(src, 'bfs_sync_sig'), c_array(src, 'bfs_sync_sig_mask')
    assert len(sig) == len(mask) == 0x76, (len(sig), len(mask))
    assert sum(mask) > 80, 'signature too loose'
    corpus = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())
    scan = ROOT / 'ps5/fwscan/build/ps5-fwscan'
    if not scan.exists():
        subprocess.run(['make', '-C', str(ROOT / 'ps5/fwscan')], check=True, stdout=subprocess.DEVNULL)
    for image in corpus['images']:
        path = Path(os.path.expanduser(image['path']))
        assert path.exists(), f'missing image {path}'
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'resolved.json'
            subprocess.run([str(scan), '--image', str(path), '--base', image['base'], '--size-check', str(image['size']),
                            '--text-end', image['text_end'], '--data-start', image['data_start'],
                            '--recipes', str(ROOT / 'ps5/fw/recipes'), '--out', str(out)],
                           check=True, stdout=subprocess.DEVNULL)
            rec = json.loads(out.read_text())['ids'][ID]
        assert rec['status'] == 'resolved', (image['name'], rec)
        off = int(rec['value'], 16)
        with path.open('rb') as f:
            f.seek(off)
            code = f.read(0x76)
        for i in range(0x76):
            assert not mask[i] or code[i] == sig[i], (image['name'], hex(i), code[i], sig[i])
        print(f'{image["name"]}: {ID} = {rec["value"]}, signature matches ({sum(mask)} of 118 bytes fixed)')
    print('PASS')


if __name__ == '__main__':
    sys.exit(main())
