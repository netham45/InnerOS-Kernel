#!/usr/bin/env python3
"""Compile the existing core/dev mock transport and run balloon-only protocol checks."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="lkl-balloon-host-") as tmp:
    exe = Path(tmp) / "dev-balloon-host"
    sources = sorted((ROOT / "core/dev").glob("dev_*.c"))
    cmd = ["cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra",
           "-DLKL_DEV_TEST", "-DLKL_CORE_TEST=1", "-DBALLOON_TICK_MS=100u", "-DBALLOON_HOLD_SOFT=3u", "-DBALLOON_HOLD_HARD=6u", "-DBALLOON_REGROW_TICKS=12u", "-DBALLOON_STUCK_TICKS=4u", "-DBALLOON_STALE_STATS_MS=600u", "-DBALLOON_STARVED_TICKS=30u", "-DBALLOON_THRASH_WINDOW_MS=300u", "-DBALLOON_THRASH_HOLD_MS=800u"]
    cmd += ["-I" + str(ROOT / directory) for directory in (
        "core/include", "core/host", "core/dev", "core/bridge",
        "kernel/arch/lkl/include")]
    cmd += [str(ROOT / "core/host/host_ft.c"),
            *(str(s) for s in sources),
            str(ROOT / "core/host/host_mw.c"),
            str(ROOT / "core/dev/test/dev_blk_host.c"), "-lpthread", "-o", str(exe)]
    subprocess.run(cmd, check=True, cwd=ROOT)
    subprocess.run([str(exe)], check=True, cwd=ROOT,
                   env={**os.environ, "DEV_BALLOON_ONLY": "1"})
