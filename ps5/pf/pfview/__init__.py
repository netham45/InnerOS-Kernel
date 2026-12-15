"""pfview: per-session stores and whole-picture views over InnerOS profiling runs.

The decoder reuses ps5/pf/pf_analyze.py, which lives next to this package, so
that folder must be importable as top-level modules.
"""

import os
import sys

_PF_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _PF_DIR not in sys.path:
    sys.path.insert(0, _PF_DIR)

SCHEMA = 1
