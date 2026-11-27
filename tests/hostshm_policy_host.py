#!/usr/bin/env python3
"""Build and run tests/hostshm_policy_host.c (kernel/arch/lkl/kernel/hostshm_policy.h: which mappings of a hostshm file may be executable).  Exit 0 only when every check passed."""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'hostshm_policy_host'
        build = subprocess.run(['gcc', '-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(ROOT / 'tests/hostshm_policy_host.c'), '-o', str(exe)], capture_output=True, text=True)
        if build.returncode:
            print(json.dumps(dict(ok=False, build_stderr=build.stderr[-1500:])))
            return 1
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    print(run.stdout.strip())
    return run.returncode


if __name__ == '__main__':
    sys.exit(main())
