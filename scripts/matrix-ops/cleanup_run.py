#!/usr/bin/env python3
"""scripts/matrix-ops/cleanup_run.py LAUNCH_RECEIPT.json [--wait-pid PID]

After a release-smoke (or formal matrix) run is TERMINAL and its receipt is written, free its bulk:
  * the immutable source export under ~/.local/share/lkl-matrix-sources (the launch receipt's source_root + source.tar, ~6 GB);
  * per run directory (the nightly result's matrix.artifacts, ~3 GB for the full matrix): the frozen source copies (`source`, `source-cache`, `pair`, every component's `source`),
    leaving the JSON results, ledgers, logs and crash captures.
Nothing is removed unless the nightly result file exists, is terminal (finished_at present) and every path is inside the two expected roots.  --wait-pid blocks until that process exits
(launch-smoke.sh runs this detached right after starting the controller).  Prints what it removed; exit 0 even when a path was already gone, 1 when the run is not terminal."""
import argparse
import json
import os
from pathlib import Path
import shutil
import sys
import time

HOME = Path.home()
SOURCES = (HOME / '.local/share/lkl-matrix-sources').resolve()
REPO = Path(__file__).resolve().parents[2]
ARTIFACTS = (REPO / 'artifacts').resolve()
RUN_DIR_BULK = ('source', 'source-cache', 'pair')


def inside(path, root):
    path = Path(path).resolve()
    return path != root and root in path.parents


def remove(path, report):
    path = Path(path)
    if not path.exists() and not path.is_symlink():
        return
    for current, directories, files in os.walk(path, topdown=True):          # the frozen exports are read-only
        os.chmod(current, 0o755)
    shutil.rmtree(path, ignore_errors=True)
    report.append(str(path))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('receipt', type=Path)
    parser.add_argument('--wait-pid', type=int)
    args = parser.parse_args()
    if args.wait_pid:
        while True:
            try:
                os.kill(args.wait_pid, 0)
            except ProcessLookupError:
                break
            time.sleep(10)
    launch = json.loads(args.receipt.read_text())
    result_path = Path(launch['index'])
    if not result_path.exists():
        print('not terminal: no result file', result_path)
        return 1
    result = json.loads(result_path.read_text())
    if not result.get('finished_at'):
        print('not terminal: no finished_at in', result_path)
        return 1
    report = []
    source_root = Path(launch['source_root']).resolve()
    export = source_root.parent                                 # .../core-matrix-...-immutable-SHA-TOKEN (holds source/ and source.tar)
    if inside(export, SOURCES):
        remove(export, report)
    for run in result.get('results', []):
        artifacts = (run.get('matrix') or {}).get('artifacts')
        if not artifacts or not inside(artifacts, ARTIFACTS):
            continue
        run_dir = Path(artifacts)
        for name in RUN_DIR_BULK:
            remove(run_dir / name, report)
        for component in run_dir.iterdir() if run_dir.is_dir() else ():
            if component.is_dir():
                remove(component / 'source', report)
    print(json.dumps(dict(receipt=str(args.receipt), removed=report)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
