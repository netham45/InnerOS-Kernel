#!/usr/bin/env python3
"""Compile and run tests/balloon_track_host.c: the balloon ownership tracker (core/dev/balloon_track.h) against a model of the Linux driver's LIFO balloon list."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="lkl-balloon-track-") as tmp:
    exe = Path(tmp) / "balloon-track-host"
    subprocess.run(["cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-I" + str(ROOT / "core/dev"),
                    str(ROOT / "tests/balloon_track_host.c"), "-o", str(exe)], check=True, cwd=ROOT)
    subprocess.run([str(exe)], check=True, cwd=ROOT)
