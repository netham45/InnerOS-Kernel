#!/usr/bin/env python3
"""The test bed's Vulkan layer over the machine's lavapipe (tests/pool_layer_host.c).

    tests/pool_layer_host.py [--frontend ~/ps5_wayland] [--layer FILE]

RADV's functions for freed buffers come from the frontend's Mesa patches, as in the desktop check. It needs the Vulkan headers and loader and
lavapipe (kvmhost has them). Exit status 0: every check passed."""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LAYER = ROOT / 'testbed/desktop/layer'
OUT = ROOT / 'build/pool-layer'
DRIVER = 'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.c'


def driver_source(frontend):
    """The driver's file as the PS5 recipe and the frontend's patches make it: neither needs the rest of Mesa."""
    sys.path.insert(0, str(frontend / 'deps'))
    from sources import PINS, fetch
    with tarfile.open(fetch(PINS['pacbrew-mesa'])) as recipe:
        patches = [recipe.extractfile(m).read().decode() for m in sorted(recipe.getmembers(), key=lambda m: m.name) if re.search(r'/mesa/[^/]+\.patch$', m.name)]
    patches += [p.read_text() for p in sorted((frontend / 'deps/mesa/patches').glob('*.patch'))]
    shutil.rmtree(OUT / 'mesa', ignore_errors=True)
    (OUT / 'mesa').mkdir(parents=True)
    for patch in patches:
        for part in re.split(r'^(?=diff --git |--- \S+.*\n\+\+\+ )', patch, flags=re.M):
            if re.match(rf'--- \S+.*\n\+\+\+ b/{re.escape(DRIVER)}\b', part):
                subprocess.run(['patch', '--batch', '--silent', '-p1', '-d', OUT / 'mesa'], input=part, text=True, check=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--frontend', type=Path, default=Path.home() / 'ps5_wayland')
    ap.add_argument('--layer', type=Path, default=LAYER / 'tb_pool_layer.c')
    args = ap.parse_args()
    driver_source(args.frontend)
    subprocess.run([sys.executable, LAYER / 'radv_retire.py', OUT / 'mesa', OUT / 'radv_retire.inc'], check=True)
    cc = ['cc', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-result']
    subprocess.run([*cc, '-shared', '-fPIC', f'-I{OUT}', '-o', OUT / 'libtb_pool_layer.so', args.layer, '-lvulkan', '-lpthread'], check=True)
    subprocess.run([*cc, '-o', OUT / 'pool_layer_host', ROOT / 'tests/pool_layer_host.c', '-lvulkan'], check=True)
    (OUT / 'VK_LAYER_TESTBED_pool.json').write_text((LAYER / 'VK_LAYER_TESTBED_pool.json.in').read_text().replace('@LIBRARY@', str(OUT / 'libtb_pool_layer.so')))
    drivers = os.environ.get('VK_DRIVER_FILES') or glob.glob('/usr/share/vulkan/icd.d/lvp_icd*.json')[0]
    env = dict(os.environ, VK_DRIVER_FILES=drivers, VK_LAYER_PATH=str(OUT), VK_INSTANCE_LAYERS='VK_LAYER_TESTBED_pool', TB_POOL_STAT=str(OUT / 'stat'))
    return subprocess.run([OUT / 'pool_layer_host'], env=env, timeout=60).returncode


if __name__ == '__main__':
    sys.exit(main())
