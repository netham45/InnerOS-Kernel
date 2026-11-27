#!/usr/bin/env python3
"""Bounded run of a diagnostic ELF INSIDE the PS5 foreground app (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2 gates).

The path is the one ps5_wayland's launcher already uses (`launcher/test.sh --diagnostic-elf`): a plain elfldr payload (the driver,
launcher/diagnostic.c, built outside ~/ps5_wayland by ps5/app/build_driver.sh with OUR bounded diagnostic ELF embedded) starts the ELF
as the foreground BigApp through websrv's hbldr technique, logs on TCP 9586 (driver) and 9530 (the diagnostic's own ps5log), and ends
when the child disappears. The diagnostic must exit through sceSystemServiceLoadExec("exit") (PS5-DEV-GUIDE rule 3).

Same gates as ps5/loader_run.py: dry run unless --launch; --confirm-launch must equal the first 16 hex of the driver's sha256; the
console is checked read-only before (idle) and after; a RUNS.tsv row is written BEFORE the upload; nothing is ever signalled or killed
(an app that does not leave is reported and left for the coordinator's close helper); never overlap runs (flock on
build/ps5loader.lock, the same single-instance lock as the loader scripts).

Exit codes: 0 pass, 2 gate/refusal, 3 upload, 4 launch, 5 run failed (log verdict), 6 timeout (child still present), 7 console not clean.
"""
import argparse
import fcntl
import hashlib
import json
import os
import re
import sys
import threading
import time
from pathlib import Path
from urllib.parse import quote

sys.path.insert(0, str(Path(__file__).resolve().parent))
import console  # noqa: E402
from loader_run import Refused, append_runs_row, update_runs_row, utc_stamp  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
RUNS = ROOT / 'ps5/RUNS.tsv'
DRIVER_PATH = '/data/pldmgr/payloads/ml_app/ml-app-driver.elf'
LOCK = ROOT / 'build/ps5loader.lock'
DRIVER_LOG_PORT, BODY_LOG_PORT = 9586, 9530


def collect(host, port, dest, retry, deadline, state):
    """Pull a ps5log stream into `dest` (bounded; the stream ends when the process exits)."""
    end_connect = time.monotonic() + retry
    sock = None
    import socket
    while time.monotonic() < end_connect and sock is None:
        try:
            sock = socket.create_connection((host, port), timeout=1)
        except OSError:
            time.sleep(0.1)
    if sock is None:
        state['error'] = f'log port {port} did not open within {retry}s'
        return
    end = time.monotonic() + deadline
    with sock, open(dest, 'wb') as out:
        while time.monotonic() < end:
            sock.settimeout(1)
            try:
                data = sock.recv(65536)
            except socket.timeout:
                continue
            except OSError as error:
                state['error'] = str(error)
                return
            if not data:
                state['eof'] = True
                return
            out.write(data)
            out.flush()
            os.fsync(out.fileno())
    state['error'] = f'log deadline {deadline}s expired on port {port}'


def body_exit_code(body_log):
    """The diagnostic's own exit status, not its driver's cleanup status."""
    markers = re.findall(r'(?m)^\[[0-9]+ ms\] [^:\n]+: EXIT ([0-9]+)\s*$', body_log)
    return int(markers[-1]) if markers else None


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--driver', type=Path, required=True, help='driver ELF from ps5/app/build_driver.sh')
    parser.add_argument('--probe', type=Path, required=True, help='the diagnostic ELF embedded in it (recorded by sha256)')
    parser.add_argument('--label', required=True)
    parser.add_argument('--question', required=True)
    parser.add_argument('--seconds', type=int, default=60, help='the driver was built for this many seconds')
    parser.add_argument('--pass-pattern', default=r'Q-L2 PASS', help='regex that must appear in the body log')
    parser.add_argument('--launch', action='store_true')
    parser.add_argument('--confirm-launch', default='')
    parser.add_argument('--runs-tsv', type=Path, default=RUNS)
    args = parser.parse_args()
    driver = args.driver.read_bytes()
    driver_sha = hashlib.sha256(driver).hexdigest()
    probe_sha = hashlib.sha256(args.probe.read_bytes()).hexdigest()
    plan = {'driver': str(args.driver), 'driver_sha256': driver_sha, 'probe_sha256': probe_sha, 'upload': DRIVER_PATH,
            'launch': 'POST /loadpayload:' + DRIVER_PATH, 'logs': [DRIVER_LOG_PORT, BODY_LOG_PORT], 'bound_seconds': args.seconds}
    print(json.dumps(plan, indent=2))
    if not args.launch:
        print('DRY RUN: nothing uploaded or launched; the console was not contacted.')
        return 0
    if args.confirm_launch != driver_sha[:16]:
        print(f'refused: --confirm-launch must be {driver_sha[:16]}', file=sys.stderr)
        return 2
    if not os.environ.get('LKL_LOCK_HELD'):      # a sequence script that already holds the single-instance lock exports this
        LOCK.parent.mkdir(parents=True, exist_ok=True)
        lock_fd = os.open(LOCK, os.O_RDWR | os.O_CREAT)
        try:
            fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            print('LOCKED: another loader/app run is active', file=sys.stderr)
            return 99
    ts = utc_stamp()
    run_dir = ROOT / 'artifacts/ps5' / f'{ts}-app-{args.label}'
    run_dir.mkdir(parents=True)
    result = {'label': args.label, 'ts': ts, 'driver_sha256': driver_sha, 'probe_sha256': probe_sha, 'errors': [], 'killed': False}
    client = console.Client()
    code = 0
    row = False
    try:
        before = {p['pid'] for p in client.idle_check()['processes']}
        append_runs_row(args.runs_tsv, ts, driver_sha, 'app-run', f'app-run label={args.label} question={args.question} | probe={probe_sha[:16]}',
                        'PENDING (launched; result not yet recorded)', 'none-yet')
        row = True
        client.ensure_ftp()
        size, digest = client.ftp_put(args.driver, DRIVER_PATH)
        if (size is not None and size != len(driver)) or digest not in (None, driver_sha) or client.ftp_sha256(DRIVER_PATH) != driver_sha:
            raise console.ConsoleError('driver upload verification failed')
        driver_state, body_state = {}, {}
        deadline = args.seconds + 60
        threads = [
            threading.Thread(target=collect, args=(client.host, DRIVER_LOG_PORT, run_dir / 'driver.log', 30, deadline, driver_state)),
            threading.Thread(target=collect, args=(client.host, BODY_LOG_PORT, run_dir / 'body.log', args.seconds + 40, deadline, body_state)),
        ]
        for thread in threads:
            thread.start()
        text = client.request('/loadpayload:' + quote(DRIVER_PATH, safe='/'), post=True)
        if text.strip() != 'OK':
            raise console.ConsoleError(f'launch rejected: {text}')
        for thread in threads:
            thread.join(deadline + 5)
        driver_log = (run_dir / 'driver.log').read_text(errors='replace') if (run_dir / 'driver.log').exists() else ''
        body_log = (run_dir / 'body.log').read_text(errors='replace') if (run_dir / 'body.log').exists() else ''
        result.update(driver_state=driver_state, body_state=body_state)
        if not re.search(r'diagnostic result=0 child=', driver_log):
            code = 6 if 'still present' in driver_log else 4
            result['errors'].append('driver log has no `diagnostic result=0`')
        elif (child_exit := body_exit_code(body_log)) not in (None, 0):
            code = 5
            result['errors'].append(f'diagnostic exited with status {child_exit}')
        elif not re.search(args.pass_pattern, body_log):
            code = 5
            result['errors'].append(f'body log has no match for {args.pass_pattern!r}')
    except (console.ConsoleError, OSError, Refused) as error:
        result['errors'].append(f'{type(error).__name__}: {error}')
        code = code or 3
    finally:
        try:
            after = {p['pid']: p.get('name', '') for p in json.loads(client.request('/processes_list'))['processes']}
            leftover = sorted(name for pid, name in after.items() if pid not in before and
                              ('ps5wl' in name.lower() or 'ml-app' in name.lower() or 'diag' in name.lower() or 'PSWL' in name))
            result['process_count_after'] = len(after)
            result['leftover'] = leftover
            if leftover:
                result['errors'].append(f'processes of this run still present: {leftover}; coordinator cleanup required (nothing was signalled)')
                code = code or 7
        except Exception as error:  # noqa: BLE001
            result['errors'].append(f'post-run process check failed: {error}')
            code = code or 7
        result['exit'] = code
        (run_dir / 'run-result.json').write_text(json.dumps(result, indent=2) + '\n')
        if row:
            verdict = 'PASS' if code == 0 else f'FAIL exit={code}'
            try:
                update_runs_row(args.runs_tsv, ts, driver_sha, f'{verdict} evidence={run_dir}', result['errors'][0] if result['errors'] else 'none')
            except (OSError, Refused) as error:
                print('RUNS.tsv update failed:', error, file=sys.stderr)
        print(json.dumps({'exit': code, 'errors': result['errors'], 'dir': str(run_dir)}))
    return code


if __name__ == '__main__':
    sys.exit(main())
