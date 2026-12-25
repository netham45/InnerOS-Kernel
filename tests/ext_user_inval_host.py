#!/usr/bin/env python3
"""Build and run tests/ext_user_inval_host.c (kernel/arch/lkl/kernel/ext_user/inval_ranges.h).  Usage: tests/ext_user_inval_host.py"""
import subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory() as d:
    subprocess.run(['gcc', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-std=gnu11', '-pthread', str(ROOT / 'tests/ext_user_inval_host.c'), '-o', d + '/t'], check=True)
    sys.exit(subprocess.run([d + '/t'], timeout=60).returncode)
