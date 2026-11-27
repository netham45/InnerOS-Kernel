#!/usr/bin/env python3
"""UNIT: scripts/matrix-ops/watch.sh, which guards an 8-hour formal matrix run: it must report a NEW failed row while the controller lives, must not fire on the baseline
failures, must report controller exit (with the row/failed counts) when no row failed, and must report exit when the controller died mid-run.  Synthetic result.json trees and a
sleep(1) 'controller'; WATCH_INTERVAL=1."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
WATCH = ROOT / 'scripts/matrix-ops/watch.sh'


def row(directory, name, qualified):
    path = directory / name
    path.mkdir(parents=True)
    (path / 'result.json').write_text(json.dumps({'id': name, 'qualified': qualified}, indent=2) + '\n')    # pretty-printed like the controller's: `"qualified": false`


def run(prefix, pid, baseline, timeout=60):
    env = dict(os.environ, WATCH_INTERVAL='1')
    return subprocess.run(['sh', str(WATCH), str(pid), str(prefix), str(baseline)], capture_output=True, text=True, timeout=timeout, env=env).stdout.split()


def main():
    checks = {}
    with tempfile.TemporaryDirectory() as t:
        base = Path(t)
        prefix = base / 'matrix-X'
        run_dir = base / 'matrix-X-run1-run-abc'
        row(run_dir, 'k0-14', True)
        row(run_dir, 'k1-14', True)
        # 1. a finished run, nothing failed, controller already dead: reports exit and counts
        out = run(prefix, 99999999, 0)
        checks['dead controller, no failures: exit + rows=2 failed= '] = out == ['rows=2', 'failed=', 'controller_exited']
        # 2. dead controller, failures present at/below the baseline: no NEW_FAILURE, failures listed
        row(run_dir, 'k3-14', False)
        out = run(prefix, 99999999, 1)
        checks['baseline failure is not new'] = 'NEW_FAILURE' not in out and out[-1] == 'controller_exited' and 'failed=k3-14' in out
        # 3. live controller, a new failure appears: fires while the controller is alive
        controller = subprocess.Popen(['sleep', '30'])
        try:
            watcher = subprocess.Popen(['sh', str(WATCH), str(controller.pid), str(prefix), '1'], stdout=subprocess.PIPE, text=True, env=dict(os.environ, WATCH_INTERVAL='1'))
            time.sleep(2.5)
            checks['quiet while nothing new fails'] = watcher.poll() is None
            row(run_dir, 'k4-14', False)
            out = watcher.communicate(timeout=30)[0].split()
            checks['new failure fires with the controller alive'] = out[0] == 'NEW_FAILURE' and 'failed=k3-14' in ' '.join(out) and out[-1] == 'controller_running'
        finally:
            controller.kill()
            controller.wait()
        # 4. the controller dies mid-run without any failure: the watcher exits by itself
        quiet = base / 'matrix-Y-run1-run-def'
        row(quiet, 'k0-14', True)
        controller = subprocess.Popen(['sleep', '3'])
        threading.Thread(target=controller.wait, daemon=True).start()          # reap it when it exits: kill -0 succeeds on a zombie
        out = subprocess.run(['sh', str(WATCH), str(controller.pid), str(base / 'matrix-Y'), '0'], capture_output=True, text=True, timeout=60,
                             env=dict(os.environ, WATCH_INTERVAL='1')).stdout.split()
        checks['controller exit without a failure ends the watch'] = out == ['rows=1', 'failed=', 'controller_exited']
        # 5. the real matrix #7 run 1 index (kept data): a finished run reports its failures
        real = sorted((ROOT / 'artifacts').glob('core-matrix-v16.3-nightly-53025abe-slots45-20261117T022247Z*-run-*'))
        if real:
            out = run(real[0].parent / 'core-matrix-v16.3-nightly-53025abe-slots45-20261117T022247Z', 99999999, 0)
            checks['real matrix #7 run 1 data: exit, 29 rows, k3-14 listed'] = out[-1] == 'controller_exited' and 'rows=29' in out and any('k3-14' in item for item in out)
    ok = all(checks.values())
    print(json.dumps(dict(test='hostops_watch_host', scope='unit', checks=checks, ok=ok)))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
