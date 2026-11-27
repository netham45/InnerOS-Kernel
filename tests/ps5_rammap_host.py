#!/usr/bin/env python3
"""Build and run tests/ps5_rammap_host.c: ps5/app/ps5wl_rammap.c against a fake LKL_CTL_RAMMAP (a memfd is the guest RAM)."""
import json, os, subprocess, sys, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "ps5-rammap-host")


class RamMap(unittest.TestCase):
    def test_rammap(self):
        os.makedirs(OUT, exist_ok=True)
        exe = os.path.join(OUT, "ps5_rammap_host")
        cc = ["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I" + os.path.join(ROOT, "core", "include"),
              os.path.join(ROOT, "tests", "ps5_rammap_host.c"), os.path.join(ROOT, "ps5", "app", "ps5wl_rammap.c"), "-o", exe]
        b = subprocess.run(cc, capture_output=True, text=True)
        self.assertEqual(b.returncode, 0, b.stderr)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(json.loads(r.stdout.strip().splitlines()[-1])["failures"], 0)


if __name__ == "__main__":
    unittest.main()
