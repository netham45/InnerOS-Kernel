#!/usr/bin/env python3
"""snd_gate_local.py - run the gate functions of scripts/core-snd.py (snd, hotplug, absent) on the workstation, without a VM, a blob or a FreeBSD guest.

    python3 fixtures/snd_gate_local.py {snd|hotplug|absent|all} [--cycles N] [--workdir DIR] [--keep]

What is real: pa_peer (the fake PulseAudio server), pa_client (the native control), snd_probe (the Linux guest fixture) and the gate code itself, line for line.  What is
stand-in: the ALSA PCM (fixtures/snd_mock.c, an LD_PRELOAD shim that models the virtio-snd device against the real pa_peer over a real socket: connect/AUTH/CREATE on PREPARE,
writes paced by REQUEST credit, XRUN on UNDERFLOW or a lost server, drain + delete on release), and `lklctl status|state|snd stats` (synthetic rows; the `snd` counters are the
mock device's own, summed from $SND_MOCK_STATS).  The harness of the real gates (VM, kvm-kmod, lklctl, ssh) is replaced by plain local processes.  A pass here proves that the gate
sequencing, the fixtures and the peer agree with each other; it proves nothing about the core's device (that needs the blob).
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import types

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_snd', ROOT / 'scripts/core-snd.py')
snd = importlib.util.module_from_spec(spec)
sys.modules['core_snd'] = snd
spec.loader.exec_module(snd)


class Failure(Exception):
    pass


class Blocked(Failure):
    pass


class FakeQualification:
    """The part of scripts/core-k2.py's Qualification that the snd gates use, over local processes."""

    work_dir = None
    mock_env = {}

    def __init__(self, stage):
        self.stage = stage
        self.args = types.SimpleNamespace(slot=1, host='local', tier='14')
        self.attempted, self.completed, self.rows = set(), [], []
        self.any_timeout = False
        self.consumed = set()
        self.fixture_dir_linux = str(self.work_dir)
        self.procs = {}
        self.console = self.work_dir / 'console.log'
        self.console.write_text('')
        self.ledger = (self.work_dir / f'ledger-{stage}.jsonl').open('a')

    def emit(self, row):
        row.setdefault('exit_status', 0)
        row['timestamp'] = time.time()
        self.ledger.write(json.dumps(row, sort_keys=True, default=str) + '\n')
        self.ledger.flush()
        self.rows.append(row)

    def check(self, step, condition, details=None, blocked=False):
        self.attempted.add(step)
        self.emit(dict(kind='assertion', step=step, ok=bool(condition), details=details))
        if not condition:
            raise (Blocked if blocked else Failure)(step + (': ' + json.dumps(details, default=str)[:1500] if details else ''))
        if step not in self.completed:
            self.completed.append(step)

    def invoke(self, step, action, *extra, limit=600, required=True):
        return dict(exit_status=0)

    def run(self, step, command, limit=120, required=True, *, setup_transport=False):
        env = dict(os.environ)
        started = time.monotonic()
        result = subprocess.run(['sh', '-c', command], capture_output=True, text=True, timeout=limit + 30, env=env)
        row = dict(kind='command', step=step, command=command, exit_status=result.returncode, stdout=result.stdout, stderr=result.stderr[-1500:], timed_out=False,
                   elapsed_seconds=time.monotonic() - started)
        self.emit(dict(row))
        if required and result.returncode != 0:
            raise Failure(f'{step}: exit {result.returncode}: {(result.stdout + result.stderr)[-800:]}')
        return row

    def mgmt(self, step, remote, timeout=60):
        return self.run(step, remote, timeout)['stdout']

    def control(self, step, *arguments, required=True):
        if arguments[:1] == ('status',):
            rows = [dict(operation='status', nkthread=4, nupcall=2, mem_wired_bytes=123456789)]
        elif arguments[:1] == ('state',):
            rows = [dict(operation='state', state=2)]
        elif arguments[:2] == ('snd', 'stats'):
            row = dict(operation='snd', action='stats', ctl_requests=0, ctl_errors=0, malformed=0, pa_bytes_out=0, pa_streams_created=0, pa_streams_lost=0, tx_io_err=0,
                       pa_underflows=0, pa_requests=0, pa_connect_failures=0, pa_connects=0, io_errors=0, io_timeouts=0, streams_live=0, native_fds=3, nthreads=2)
            stats = Path(self.mock_env['SND_MOCK_STATS'])
            if stats.exists():
                for line in stats.read_text().splitlines():
                    for key, value in json.loads(line).items():
                        row[key] = row.get(key, 0) + value
            rows = [row]
        else:
            raise Failure(f'{step}: control {arguments} is not modelled')
        self.emit(dict(kind='control', step=step, arguments=list(arguments), rows=rows))
        return rows

    def kproc_fds(self, step):
        self.check(step + '-count', True, 3)
        return 3

    def spawn(self, step, path, *argv, expected_errno=0, console=True):
        log = self.console.open('a')
        proc = subprocess.Popen([path, *map(str, argv)], stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        self.procs[proc.pid] = proc
        self.emit(dict(kind='spawn', step=step, path=path, argv=list(map(str, argv)), pid=proc.pid))
        return proc.pid

    def wait(self, step, pid, expected_status=0):
        proc = self.procs.get(pid)
        try:
            status = proc.wait(timeout=240)
        except subprocess.TimeoutExpired:
            proc.kill()
            self.any_timeout = True
            raise Failure(f'{step}: the process did not exit')
        self.emit(dict(kind='wait', step=step, pid=pid, status=status))
        if expected_status is not None and status != expected_status:
            raise Failure(f'{step}: exit status {status}')
        return status

    def logs(self, step):
        return self.console.read_text()


def build(work):
    fx = ROOT / 'fixtures'
    run = lambda *a: subprocess.run(a, check=True, capture_output=True, text=True)
    run('cc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-o', str(work / 'pa_peer'), str(fx / 'pa_peer.c'))
    run('cc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-o', str(work / 'pa_client'), str(fx / 'pa_client.c'))
    run('cc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-o', str(work / 'snd_probe_dyn'), str(fx / 'snd_probe.c'))
    run('cc', '-shared', '-fPIC', '-Wall', '-Wextra', '-o', str(work / 'snd_mock.so'), str(fx / 'snd_mock.c'), '-ldl')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('gate', choices=('snd', 'hotplug', 'absent', 'all'))
    parser.add_argument('--cycles', type=int, default=20)
    parser.add_argument('--workdir')
    parser.add_argument('--keep', action='store_true')
    opts = parser.parse_args()
    work = Path(opts.workdir or tempfile.mkdtemp(prefix='snd-gate-local-'))
    work.mkdir(parents=True, exist_ok=True)
    build(work)
    # the module constants of the gates point into the work directory
    snd.PEER, snd.CLIENT = str(work / 'pa_peer'), str(work / 'pa_client')
    snd.PEER_LOG, snd.PEER_PID, snd.PEER_OUT = str(work / 'pa_peer.log'), str(work / 'pa_peer.pid'), str(work / 'pa_peer.out')
    snd.REC_DIR, snd.SERVER_DIR = str(work / 'rec'), str(work / 'server')
    snd.SOCK_PATH = f'{snd.SERVER_DIR}/{snd.SOCK}'
    snd.CYCLES = opts.cycles
    snd.REPLY_BOUND_MS = 9000
    snd.STOP_BOUND_MS = 20000
    (work / 'server').mkdir(exist_ok=True)
    FakeQualification.work_dir = work
    FakeQualification.mock_env = dict(LD_PRELOAD=str(work / 'snd_mock.so'), SND_MOCK_PA=snd.SOCK_PATH, SND_MOCK_STATS=str(work / 'mock.stats'))
    (work / 'snd_probe-linux').write_text('#!/bin/sh\n' + ''.join(f'export {k}={v}\n' for k, v in FakeQualification.mock_env.items()) + f'exec {work}/snd_probe_dyn "$@"\n')
    (work / 'snd_probe-linux').chmod(0o755)
    common = types.SimpleNamespace(Qualification=FakeQualification, Failure=Failure, Blocked=Blocked, GUEST=str(work))
    Snd = snd.make_snd_class(common)

    class Local(Snd):
        def mgmt(self, step, remote, timeout=60):        # no ssh: a local shell
            return FakeQualification.mgmt(self, step, remote, timeout)

        def kproc_fds(self, step):
            return FakeQualification.kproc_fds(self, step)

    results = {}
    gates = ('snd', 'hotplug', 'absent') if opts.gate == 'all' else (opts.gate,)
    for gate in gates:
        (work / 'mock.stats').write_text('')
        shutil.rmtree(work / 'rec', ignore_errors=True)
        q = Local('snd')
        q.planned = list(snd.PLAN[gate]['steps'])
        started = time.monotonic()
        error = None
        try:
            if gate != 'absent':
                q.start_peer('peer-boot')
            snd.GATES[gate](q)
        except Failure as failure:
            error = str(failure)
        finally:
            q.run('stop-peer', f'kill -9 $(cat {snd.PEER_PID}) 2>/dev/null; rm -f {snd.SOCK_PATH}; true', required=False)
        missing = [s for s in q.planned if s not in q.completed]
        results[gate] = dict(ok=error is None and not missing, error=error, completed=len(q.completed), planned=len(q.planned), not_completed=missing,
                             seconds=round(time.monotonic() - started, 1))
        print(json.dumps({gate: results[gate]}, sort_keys=True), flush=True)
    print(json.dumps(dict(kind='snd_gate_local', ok=all(r['ok'] for r in results.values()), workdir=str(work), gates=results), sort_keys=True))
    if not opts.keep and all(r['ok'] for r in results.values()):
        shutil.rmtree(work, ignore_errors=True)
    return 0 if all(r['ok'] for r in results.values()) else 1


if __name__ == '__main__':
    sys.exit(main())
