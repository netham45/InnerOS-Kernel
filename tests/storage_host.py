#!/usr/bin/env python3
"""Build and run tests/storage_host.c (kernel/arch/lkl/kernel/storage.c without its kernel headers).  Usage: tests/storage_host.py"""
import re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory() as d:
    body = re.sub(r'^#include .*\n', '', (ROOT / 'kernel/arch/lkl/kernel/storage.c').read_text(), flags=re.M)
    Path(d, 'storage_body.inc').write_text(body)
    for sanitizer in ('address,undefined', 'thread'):
        subprocess.run(['gcc', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-std=gnu11', '-pthread', f'-fsanitize={sanitizer}', '-I', d,
                        str(ROOT / 'tests/storage_host.c'), '-o', d + '/t'], check=True)
        r = subprocess.run([d + '/t'], timeout=120).returncode
        if r:
            sys.exit(r)
