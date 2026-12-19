#!/usr/bin/env python3
"""Stage the shipped gpud / RADV balloon logic next to `lklctl balloon gpu-e2e` (tools/lklctl/gpu_e2e/): the end-to-end test runs those headers, not a copy of their logic.

  python3 scripts/balloon-gpu-e2e-headers.py [--wayland ~/ps5_wayland] [--out tools/lklctl/gpu_e2e]

From <wayland>/gpu-server/core: ps5_balloon_gpud.h, ps5_balloon_heap.h, ps5_balloon_policy.h (copied).  radv_ps5_placement.h exists only inside the Mesa patch stack: the pinned Mesa
source is unpacked in a scratch directory, the pacbrew recipe's patches and deps/mesa/patches are applied in order, and the header is taken from the result.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--wayland', type=Path, default=Path.home() / 'ps5_wayland')
    parser.add_argument('--out', type=Path, default=Path(__file__).resolve().parents[1] / 'tools/lklctl/gpu_e2e')
    args = parser.parse_args()
    root, out = args.wayland, args.out
    out.mkdir(parents=True, exist_ok=True)
    for name in ('ps5_balloon_gpud.h', 'ps5_balloon_heap.h', 'ps5_balloon_policy.h'):
        shutil.copyfile(root / 'gpu-server/core' / name, out / name)
    cache = root / '.cache/deps'
    mesa = next(cache.glob('mesa-26.2.0.tar.xz'))
    pacbrew = next(cache.glob('pacbrew-mesa-*.tar.gz'))
    with tempfile.TemporaryDirectory(prefix='placement-') as tmp:
        tmp = Path(tmp)
        with tarfile.open(mesa) as tar:
            tar.extractall(tmp, filter='data')
        with tarfile.open(pacbrew) as tar:
            tar.extractall(tmp / 'pacbrew', filter='data')
        source = next(tmp.glob('mesa-*'))
        recipe = next((tmp / 'pacbrew').glob('*/mesa'))
        patches = sorted(recipe.glob('*.patch')) + sorted((root / 'deps/mesa/patches').glob('*.patch'))
        for patch in patches:
            result = subprocess.run(['patch', '--batch', '-p1', '-s', '-i', str(patch)], cwd=source, capture_output=True, text=True)
            if result.returncode:
                sys.exit(f'patch {patch.name} failed:\n{result.stdout}{result.stderr}')
        shutil.copyfile(source / 'src/amd/vulkan/winsys/ps5/radv_ps5_placement.h', out / 'radv_ps5_placement.h')
    print('staged', ', '.join(sorted(p.name for p in out.glob('*.h'))), 'in', out)


if __name__ == '__main__':
    main()
