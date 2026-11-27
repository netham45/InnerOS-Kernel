#!/usr/bin/env python3
"""Run authenticated Ubuntu PID-1 acceptance on the native core, twice consecutively.

Uses core-k6's real plan, generic ring-event judge and unchanged SSH/network/
package probes. Execution requires --execute --allow-pid1 and an assigned slot;
without --execute only the unqualified plan is printed. No hosted backend exists.
"""

import importlib.util
from pathlib import Path
import sys

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPTS))
from pid1_evidence import parse_status  # Shared evidence contract, also used by core-k6.


def main(argv=None):
    spec = importlib.util.spec_from_file_location('native_pid1_acceptance', SCRIPTS / 'core-k6.py')
    backend = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(backend)
    return backend.main(argv, acceptance=True)


if __name__ == '__main__':
    sys.exit(main())
