#!/usr/bin/env python3
"""Host test of the stutter attribution (core/entry/stutter.c).  "bench" also prints the cost of its inputs."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

with tempfile.TemporaryDirectory() as d:
    exe = os.path.join(d, 't')
    subprocess.check_call(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-DLKL_CORE_TEST=1',
                           '-Icore/include', '-Icore/entry', '-Ikernel/arch/lkl/include', '-Ikernel/arch/lkl/include/uapi',
                           'core/entry/stutter.c', 'tests/core_stutter_host.c', '-o', exe], cwd=ROOT)
    sys.exit(subprocess.call([exe] + sys.argv[1:]))
