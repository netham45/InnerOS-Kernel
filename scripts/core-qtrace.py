#!/usr/bin/env python3
"""Projector traces from the quartet-shim VM tier (Ps5Mem's replay input).  A TEST blob built with `core/build/private.py --quartet-shim 1` emits one compact ring line per
projector event (`mmt A <mm> <pid> <tid>`, `mmt O <mm> <kind> <addr> <len> <physoff> <prot> <reserved> <rc>`, `mmt R <mm>`).  Per fixture a dedicated guest SSH session
drains `lklctl logs --follow --tail --poll-us 1000` (1 ms idle poll; it reports lost bytes on stderr) while the fixture runs.  The normal slot-locked harness cannot launch background children: its
`timeout` wrapper waits for the entire process group.  Only the `mmt ` lines are kept verbatim, in order, as <out-dir>/mmtrace-<name>.txt.  Lost bytes flag a trace unusable.

  python3 scripts/core-qtrace.py --slot 5 --tier 14 --blob build/<private>/lkl-core.bin --output artifacts/hostops-quartet/qtrace-14.jsonl  [--trace-dir artifacts/hostops-quartet] [--only fixture-name[,fixture-name...]]
"""
import base64
import gzip
import importlib.util
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_quartet_base', ROOT / 'scripts/core-quartet.py')
qbase = importlib.util.module_from_spec(spec)
sys.modules['core_quartet_base'] = qbase
spec.loader.exec_module(qbase)
common = qbase.common
base = qbase.base

TRACES = (
    ('quartet_probe', 'quartet_probe', ()),
    ('quartet_probe-shared', 'quartet_probe', ('--shared',)),
    ('fork_race', 'fork_race', ('20', '4')),
    ('file_map', 'file_map', ('20', '4')),
    ('static-elf-exec', 'hello', ()),
)
DRAIN_LOG, DRAIN_PID = '/var/tmp/mmt-drain.log', '/var/tmp/mmt-drain.pid'


class Traces(qbase.Quartet):
    def logs(self, step):
        if not getattr(self, 'drain_active', False):
            return super().logs(step)
        # The background follower is the only reader of the destructive core
        # ring cursor.  Keep draining the independent fixture console here.
        for action in ('read-out', 'read-err'):
            while True:
                row = self.console(step + '-' + action, action)
                data = bytes.fromhex(row['data_hex'])
                self.check(step + '-' + action + '-length', len(data) == row['out_len'], row)
                self.console_text += data.decode(errors='replace')
                if not data:
                    break
        return self.console_text

    def trace(self, label, fixture, argv, directory):
        self.run('qt-clean-' + label, f'rm -f {DRAIN_LOG} {DRAIN_PID}')
        stderr_path = directory / f'drain-{label}.stderr.txt'
        # This SSH connection is intentionally NOT sent through kvm-kmod.py:
        # its exclusive slot lock and process-group timeout forbid concurrent
        # fixture commands.  A separate foreground guest SSH reader keeps the
        # ring cursor alive, and its exact guest PID is signalled on completion.
        guest = shlex.join(('/bin/sh', '-c',
                            f'echo $$ > {DRAIN_PID}; exec {shlex.quote(self.ctl_path)} logs --follow --tail --poll-us 1000 --output {DRAIN_LOG}'))
        remote = shlex.join(('ssh', '-i', '/root/klkl/id_ed25519', '-o', 'BatchMode=yes',
                             '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
                             '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=3',
                             '-p', str(2300 + self.args.slot * 10), 'root@127.0.0.1', guest))
        command = ['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=10', self.args.host, remote]
        with stderr_path.open('w') as stream:
            follower = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.DEVNULL, stderr=stream)
        self.drain_active = True
        try:
            time.sleep(1)
            self.run('qt-drain-ready-' + label,
                     f'test -s {DRAIN_PID} && kill -0 "$(cat {DRAIN_PID})" && test -f {DRAIN_LOG}')
            record = self.fixture(fixture, argv, tolerant=True)
        finally:
            try:
                stopped = self.run('qt-drain-stop-' + label,
                                   f'pid=$(cat {DRAIN_PID}) && '
                                   'case "$pid" in ""|*[!0-9]*) exit 1;; esac; '
                                   'kill -TERM "$pid"', required=False)
                try:
                    follower.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    follower.terminate()
                    follower.wait(timeout=10)
                error_text = stderr_path.read_text()
                self.emit(dict(kind='drain', step='qt-drain-follow-' + label, command=command,
                               exit_status=follower.returncode, guest_stop_status=stopped.get('exit_status'),
                               stderr=error_text[-2000:]))
                self.check('qt-drain-stopped-' + label,
                           stopped.get('exit_status') == 0 and follower.returncode == 0,
                           dict(stop=stopped.get('exit_status'), follower=follower.returncode, stderr=error_text[-2000:]))
            finally:
                self.drain_active = False
        fetched = self.run('qt-fetch-' + label, f"grep -a -E '(^|[^a-z])mmt [AOR] ' {DRAIN_LOG} | gzip -c | b64encode -r trace", 120)
        data = gzip.decompress(base64.b64decode(fetched['stdout'])).decode(errors='replace')
        lines = [match.group(0) for line in data.splitlines() if (match := re.search(r'mmt [AOR] .*$', line))]
        path = directory / f'mmtrace-{label}.txt'
        path.write_text(''.join(line + '\n' for line in lines))
        lost_bytes = sum(int(n) for n in re.findall(r'log_lost_bytes":(\d+)', error_text))
        usable = bool(lines) and lost_bytes == 0 and 'log-read' not in error_text and 'log output' not in error_text
        self.emit(dict(kind='mmtrace', name=label, fixture=fixture, argv=list(argv), lines=len(lines), lost_bytes=lost_bytes, path=str(path), fixture_passed=record.get('passed'),
                       drain_errors=error_text[-2000:], usable=usable, first=lines[:3], last=lines[-3:]))
        self.check('qt-usable-' + label, usable, dict(lines=len(lines), lost_bytes=lost_bytes, drain_errors=error_text[-2000:]))
        return len(lines), lost_bytes


def qtrace(q):
    for label, fixture, argv in q.selected_traces:
        q.gate('qt-' + label, lambda label=label, fixture=fixture, argv=argv: q.trace(label, fixture, argv, q.trace_dir))
    q.gate('qt-counters', lambda: q.counters('post-traces'))
    q.control('final-halt', 'halt')


def main():
    argv = sys.argv[1:]
    directory = ROOT / 'artifacts/hostops-quartet'
    if '--trace-dir' in argv:
        index = argv.index('--trace-dir'); directory = Path(argv[index + 1]); del argv[index:index + 2]
    selected = TRACES
    if '--only' in argv:
        index = argv.index('--only')
        names = argv[index + 1].split(',')
        del argv[index:index + 2]
        selected = tuple(row for row in TRACES if row[0] in names)
        if not names or len(names) != len(selected):
            sys.exit('--only must list distinct known fixture names')
    sys.argv[1:] = argv
    directory.mkdir(parents=True, exist_ok=True)
    q = Traces()
    q.trace_dir = directory
    q.selected_traces = selected
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader'] + ['qt-' + label for label, _, _ in selected] + ['qt-counters']
    return base.run_guarded(q, qtrace)


if __name__ == '__main__':
    sys.exit(main())
