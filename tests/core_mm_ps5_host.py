#!/usr/bin/env python3
"""tests/core_mm_host.py --ps5: the PS5 projector, the page-table pool's guard and donated RAM over a scripted Sony pmap model."""
import sys

import core_mm_host

if __name__ == "__main__":
    sys.argv.insert(1, "--ps5")
    sys.exit(core_mm_host.main())
