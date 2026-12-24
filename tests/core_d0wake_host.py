#!/usr/bin/env python3
"""Build and run tests/core_d0wake_host.c: the real lease sampler and PS5 wake-up against a model of the console's wait and wake rule."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory(prefix='core-d0wake-host-') as tmp:
        exe = str(Path(tmp) / 'core_d0wake_host')
        subprocess.run([os.environ.get('CORE_CC', 'gcc'), '-O1', '-g', '-std=gnu11', '-fno-builtin', '-fvisibility=hidden', '-DLKL_SMP=1', '-DLKL_TARGET_PS5=1',
                        '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                        *[a for d in ('core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include') for a in ('-I', str(ROOT / d))],
                        str(ROOT / 'core/entry/lease.c'), str(ROOT / 'core/target/ps5/ps5_hostbe.c'), str(ROOT / 'tests/core_d0wake_host.c'), '-pthread', '-o', exe], check=True)
        return subprocess.run([exe], timeout=60).returncode


if __name__ == '__main__':
    sys.exit(main())
