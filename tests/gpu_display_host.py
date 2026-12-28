#!/usr/bin/env python3
"""Build and run tests/gpu_edid_host.c (core/dev/dev_gpu_edid.inc) and tests/virtgpu_vblank_host.c (the guest driver's virtgpu_vblank_phase.h).
Usage: tests/gpu_display_host.py"""
import subprocess, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory() as d:
    for name in ('gpu_edid_host', 'virtgpu_vblank_host'):
        subprocess.run(['gcc', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-std=gnu11', '-fsanitize=address,undefined', '-fno-sanitize-recover', str(ROOT / f'tests/{name}.c'),
                        '-o', f'{d}/{name}', '-lm'], check=True)
        subprocess.run([f'{d}/{name}'], check=True, timeout=60)
