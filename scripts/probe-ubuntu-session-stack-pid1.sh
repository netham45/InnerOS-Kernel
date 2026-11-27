#!/bin/sh
# Native retained PID-1 diagnostics, using core-k6's sealed-input VM lifecycle.
# No legacy launch environment is supported. All entry points accept --help.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
exec python3 - "$root" "$@" <<'PY'
"""Boot a disposable authenticated Ubuntu image through core/lklctl.

The first-boot probe judges native boot, image integrity and orderly cleanup.
The session probe retains the independent SSH/PAM inventory and trace audit.
The console probe runs the unchanged HTTP/websocket/PTY geometry assertions.
These are diagnostics, not the two-consecutive-run K6 acceptance entry point.
"""
import argparse
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import struct
import sys
import tempfile
import time
import threading

ROOT = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from k6_benchmark import run_command, succeeded
from k6_probes import default_key, ssh_command

spec = importlib.util.spec_from_file_location('retained_probe_k6', ROOT / 'scripts/core-k6.py')
k6 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(k6)


def record(args, row):
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('a') as output:
        output.write(json.dumps(row, sort_keys=True) + '\n')
    print(json.dumps(row, sort_keys=True), flush=True)


def command(args, label, argv, *, timeout, env=None, input=None):
    result = run_command(argv, timeout=timeout, env=env, input=input)
    record(args, dict(kind='probe-command', probe=args.probe, step=label,
                      timeout_seconds=timeout, **result))
    return result


def management(args):
    return k6.management_ssh(args.slot, args.host)


def ubuntu(args):
    return ssh_command(args.host, 2300 + args.slot * 10 + 2, args.key)


def poweroff(args):
    return command(args, 'orderly-poweroff', [*ubuntu(args),
        'sudo -n systemd-run --quiet --unit=lkl-retained-probe-poweroff '
        '--on-active=2s /bin/systemctl poweroff --no-block'], timeout=60)


def session_probe(args, emit):
    transcript = args.directory / 'session.log'
    status = args.directory / 'session.status'
    for path in (transcript, status):
        path.unlink(missing_ok=True)
    environment = dict(os.environ, LKL_SSH_JUMP_HOST=args.host,
                       LKL_SESSION_HOST='127.0.0.1', LKL_SSH_USER='ubuntu',
                       LKL_HOST_SOCKET_SSH_PORT=str(2300 + args.slot * 10 + 2),
                       LKL_SSH_PROBE_KEY=str(args.key),
                       LKL_SESSION_TRANSCRIPT=str(transcript),
                       LKL_SESSION_STATUS_RECORD=str(status),
                       LKL_SESSION_TIMEOUT_SECONDS=str(args.session_timeout))
    # The guest starts streaming from ticket 1 before BOOT, retaining service
    # exec identities as well as this session's descendants. Stop and bank the
    # actual stream, not a late ring snapshot, before running the trace audit.
    # Coverage requires known metadata and explicit zero dropped, not just
    # contiguous tickets: v15 BUSY-slot drops never receive a ticket.
    audit = command(args, 'session-stack', ['sh', str(ROOT / 'scripts/probe-ubuntu-session-stack.sh')],
                    timeout=args.session_timeout + 30, env=environment)
    names, _ = k6.plan(args)
    trace = names['log'] + '.trace.jsonl'
    fetch_script = (
        f'test "$(cat {shlex.quote(names["owner"])}/token)" = {shlex.quote(args.run_id)} || exit 2; '
        f'touch {shlex.quote(trace + ".stop")}; '
        f'timeout 90 sh -c \'while [ ! -e "$1" ]; do sleep 0.1; done\' sh {shlex.quote(trace + ".done")} '
        f'&& cat {shlex.quote(trace)} && test ! -s {shlex.quote(trace + ".failure")}')
    collected = command(args, 'stream-native-trace', [*management(args), fetch_script], timeout=120)
    (args.directory / 'trace.raw.jsonl').write_text(collected['stdout'])
    collector = dict(passed=succeeded(collected), command=collected)
    try:
        collector['coverage'] = k6.native_trace_coverage(collected['stdout'])
    except ValueError as error:
        collector.update(passed=False, error=str(error))
    trace_status = trace_audit(args)
    stop = poweroff(args)
    fields = k6.parse_status(status)
    # All independent SSH/PAM/session inventory assertions remain mandatory.
    inventory_passed = succeeded(audit) and succeeded(stop) and fields.get('complete') == 'true'
    result = dict(passed=inventory_passed and collector['passed'] and trace_status == 0,
                  inventory_passed=inventory_passed, audit=audit, poweroff=stop,
                  status_fields=fields, trace_collector=collector, trace_audit_status=trace_status)
    emit(dict(kind='probe', probe='session-stack', **result))
    return result


def fixture_bytes(path):
    """Require the caller's real static x86-64 Linux ELF, not a host relay."""
    data = path.read_bytes()
    if len(data) < 64 or data[:7] != b'\x7fELF\x02\x01\x01' or data[7] not in (0, 3):
        raise ValueError('PTY fixture must be a static ELF64 little-endian Linux executable')
    kind, machine, version = struct.unpack_from('<HHI', data, 16)
    phoff = struct.unpack_from('<Q', data, 32)[0]
    ehsize, phsize, phnum = struct.unpack_from('<HHH', data, 52)
    if (kind not in (2, 3) or machine != 62 or version != 1 or ehsize != 64 or phsize != 56
            or not phnum or phoff < 64 or phoff + phsize * phnum > len(data)):
        raise ValueError('PTY fixture must be a complete static x86-64 Linux ELF executable')
    segments = [struct.unpack_from('<IIQQQQQQ', data, phoff + n * phsize) for n in range(phnum)]
    if not any(segment[0] == 1 for segment in segments) or any(segment[0] == 3 for segment in segments):
        raise ValueError('PTY fixture must be static: PT_LOAD required; PT_INTERP forbidden')
    for segment in segments:
        segment_type, _, offset, _, _, size, _, _ = segment
        if offset + size > len(data):
            raise ValueError('PTY fixture has a truncated ELF segment')
        if segment_type == 2:  # Static PIE may have PT_DYNAMIC, but never DT_NEEDED.
            if size % 16 or not size:
                raise ValueError('PTY fixture has malformed PT_DYNAMIC')
            tags = [struct.unpack_from('<qQ', data, position)[0]
                    for position in range(offset, offset + size, 16)]
            if 1 in tags or 0 not in tags:
                raise ValueError('PTY fixture requires a dynamic loader or libraries')
    return data


def json_rows(text):
    rows = []
    for line in text.splitlines():
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if isinstance(row, dict):
            rows.append(row)
    return rows


def build_console_fixtures(args):
    """Build real static Linux fixtures, recording source identity and status."""
    sources = [('winsize_probe.c', 'winsize_fixture')]
    if args.pty_fixture is None:
        sources.append(('console_pty.c', 'pty_fixture'))
    for source_name, attribute in sources:
        source = ROOT / 'fixtures' / source_name
        binary = args.directory / (source.stem + '-linux')
        result = command(args, 'build-' + source.stem,
                         ['gcc', '-static', '-O2', '-Wall', '-Wextra',
                          '-o', str(binary), str(source)], timeout=120)
        record(args, dict(kind='fixture-source', source=str(source),
                          source_sha256=hashlib.sha256(source.read_bytes()).hexdigest(),
                          build=result))
        if not succeeded(result):
            return False
        fixture_bytes(binary)
        setattr(args, attribute, binary)
    return True


def winsize_probe(args, emit):
    """Require two actual SIGWINCH deliveries and no signal for equal geometry."""
    ctl = k6.native_root(args) + '/tools/lklctl/lklctl'
    data = fixture_bytes(args.winsize_fixture)
    digest = hashlib.sha256(data).hexdigest()
    guest = '/tmp/lkl-winsize-' + args.run_id
    deploy = command(args, 'deploy-winsize-fixture', [*ubuntu(args), 'sudo -n sh -c ' + shlex.quote(
        f'cat > {guest} && chmod 700 {guest} && sha256sum {guest}')], timeout=60, input=data)
    checks = [succeeded(deploy) and deploy['stdout'].split()[:1] == [digest]]
    events = []
    pid = None

    def control(label, *arguments, timeout=60):
        result = command(args, label, [*management(args), shlex.join([ctl, *arguments])], timeout=timeout)
        checks.append(succeeded(result))
        return result

    def observe(event, signals=None):
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            result = control('winsize-read-output', 'console', 'read-out')
            for row in json_rows(result['stdout']):
                if row.get('operation') == 'console' and row.get('action') == 'read-out':
                    pending.extend(bytes.fromhex(row.get('data_hex', '')))
            while b'\n' in pending:
                line, _, remainder = pending.partition(b'\n')
                pending[:] = remainder
                events.extend(json_rows(line.decode(errors='replace')))
            if any(row.get('fixture') == 'winsize_probe' and row.get('event') == event
                   and (signals is None or row.get('n') == signals) for row in events):
                return True
            if not checks[-1] or any(row.get('event') == 'error' for row in events):
                return False
            time.sleep(0.1)
        return False

    pending = bytearray()
    if checks[0]:
        control('winsize-baseline', 'console', 'winsize', '24', '60')
        spawned = control('spawn-winsize-fixture', 'spawn', '--console', guest, '2', '60')
        for row in json_rows(spawned['stdout']):
            if row.get('operation') == 'spawn' and row.get('linux_errno') == 0 and type(row.get('pid')) is int:
                pid = row['pid']
        checks.append(pid is not None and pid > 0)
        if checks[-1] and observe('ready'):
            control('winsize-first-change', 'console', 'winsize', '24', '80')
            checks.append(observe('sigwinch', 1))
            control('winsize-second-change', 'console', 'winsize', '24', '100')
            checks.append(observe('sigwinch', 2))
            control('winsize-unchanged', 'console', 'winsize', '24', '100')
            checks.append(observe('done'))
        else:
            checks.append(False)
        if pid is not None:
            waited = command(args, 'wait-winsize-fixture', [*management(args),
                shlex.join(['timeout', '70', ctl, 'wait', str(pid)])], timeout=80)
            checks.append(succeeded(waited) and any(
                row.get('operation') == 'wait' and row.get('pid') == pid
                and type(row.get('status')) is int and row['status'] == 0
                and type(row.get('linux_errno')) is int and row['linux_errno'] == 0
                for row in json_rows(waited['stdout'])))
    done = [row for row in events if row.get('fixture') == 'winsize_probe' and row.get('event') == 'done']
    signal_events = [row for row in events if row.get('fixture') == 'winsize_probe' and row.get('event') == 'sigwinch']
    passed = all(checks) and len(done) == 1 and len(signal_events) == 2 and done[0].get('ok') is True \
        and done[0].get('signals') == 2 and done[0].get('expected') == 2 \
        and done[0].get('rows') == 24 and done[0].get('cols') == 100
    passed = passed and [(row.get('n'), row.get('rows'), row.get('cols')) for row in signal_events] == [
        (1, 24, 80), (2, 24, 100)]
    result = dict(passed=passed, events=events, fixture_sha256=digest, checks=checks)
    emit(dict(kind='probe', probe='console-winsize', **result))
    return result


def console_probe(args, emit):
    fixture = fixture_bytes(args.pty_fixture)
    digest = hashlib.sha256(fixture).hexdigest()
    guest_fixture = '/tmp/lkl-console-pty-' + args.run_id
    deploy_script = (f'cat > {shlex.quote(guest_fixture)} && chmod 700 {shlex.quote(guest_fixture)} '
                     "&& printf 'LKL_CONSOLE_ONLY_FILE\\n' > /console-only.txt "
                     f'&& sha256sum {shlex.quote(guest_fixture)}')
    deploy = command(args, 'deploy-pty-fixture', [*ubuntu(args), 'sudo -n sh -c ' + shlex.quote(deploy_script)],
                     timeout=60, input=fixture)
    deployed = succeeded(deploy) and deploy['stdout'].split()[:1] == [digest]
    if not deployed:
        return dict(passed=False, deploy=deploy, fixture_sha256=digest)
    winsize = winsize_probe(args, emit)
    if not winsize['passed']:
        return dict(passed=False, winsize=winsize)
    ctl = k6.GUEST + '/tools/lklctl/lklctl'
    owner = k6.GUEST + '/build/core-k6-owner'
    browser_pid = owner + '/browser'
    token = 'console-proof-' + args.run_id
    log = args.directory / 'browser.log'
    transcript = args.directory / 'console.transcript'
    client = waited = stopped = None
    tunnel = browser = None
    client_thread = None
    client_box = {}
    pid = None
    try:
        spawn = command(args, 'spawn-pty-fixture', [*management(args),
                        shlex.join([ctl, 'spawn', '--console', guest_fixture])], timeout=60)
        for line in spawn['stdout'].splitlines():
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if (row.get('operation') == 'spawn' and row.get('linux_errno') == 0
                    and type(row.get('pid')) is int and row['pid'] > 0):
                pid = row['pid']
        if not succeeded(spawn) or pid is None:
            return dict(passed=False, deploy=deploy, spawn=spawn, error='missing real SPAWN PID')
        # Use direct management SSH while run-pid1 owns the harness run lock.
        # The owner token is checked again before terminating the exact controller.
        browser_script = (f'test "$(cat {owner}/token)" = {shlex.quote(args.run_id)} || exit 2; '
            f'env LKL_CONSOLE_BIND=loopback LKL_CONSOLE_PORT={args.console_port} '
            f'LKL_CONSOLE_TOKEN={shlex.quote(token)} {ctl} logs --follow & p=$!; '
            f'echo "$p" > {browser_pid}; trap \'kill "$p" 2>/dev/null; wait "$p"\' HUP INT TERM; wait "$p"')
        with log.open('wb') as output:
            browser = subprocess.Popen([*management(args), browser_script], stdout=output, stderr=subprocess.STDOUT)
            tunnel = subprocess.Popen([*management(args)[:-1], '-N', '-o', 'ExitOnForwardFailure=yes',
                '-L', f'127.0.0.1:{args.console_port}:127.0.0.1:{args.console_port}', management(args)[-1]],
                stdout=output, stderr=subprocess.STDOUT)
            def run_client():
                client_box['result'] = command(args, 'console-websocket',
                    [sys.executable, str(ROOT / 'scripts/probe-console-websocket.py'),
                     '--port', str(args.console_port), '--token', token,
                     '--timeout', str(args.console_timeout), '--transcript', str(transcript)],
                    timeout=args.console_timeout + 60)
            client_thread = threading.Thread(target=run_client, daemon=True)
            client_thread.start()
            # Real Linux WAIT, not an output marker, determines when to close
            # this owned browser relay. The unchanged client requires EOF.
            waited = command(args, 'wait-pty-fixture', [*management(args),
                shlex.join(['timeout', str(args.console_timeout + 30), ctl, 'wait', str(pid)])],
                timeout=args.console_timeout + 45)
    finally:
        stopped = command(args, 'stop-browser', [*management(args),
            f'test "$(cat {owner}/token)" = {shlex.quote(args.run_id)} && '
            f'if [ -s {browser_pid} ]; then p=$(cat {browser_pid}); '
            f'case "$(ps -p "$p" -o command=)" in "{ctl} logs --follow") '
            f'kill "$p"; wait_status=$?; rm -f {browser_pid}; exit "$wait_status";; *) exit 2;; esac; fi'], timeout=30)
        if client_thread is not None:
            client_thread.join()
            client = client_box.get('result')
        for process in (tunnel, browser):
            if process is not None:
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
        poweroff_result = poweroff(args)
    wait_rows = []
    if waited is not None:
        for line in waited['stdout'].splitlines():
            try:
                wait_rows.append(json.loads(line))
            except ValueError:
                pass
    wait_ok = waited is not None and succeeded(waited) and any(
        row.get('operation') == 'wait' and row.get('pid') == pid
        and type(row.get('status')) is int and row['status'] == 0
        and type(row.get('linux_errno')) is int and row['linux_errno'] == 0 for row in wait_rows)
    # No --observe/ready-marker substitution: the unchanged client demands
    # actual stty geometry, file I/O, fork/exec, HTTP authentication and assets.
    result = dict(passed=client is not None and succeeded(client) and wait_ok and succeeded(stopped)
                  and succeeded(poweroff_result) and winsize['passed'] and browser.returncode == 0,
                  client=client, fixture_wait=waited, browser_stop=stopped,
                  browser_exit_status=browser.returncode if browser else None,
                  fixture_sha256=digest, poweroff=poweroff_result,
                  resize_required=True, winsize=winsize)
    emit(dict(kind='probe', probe='console-server', **result))
    return result


def trace_audit(args):
    environment = dict(os.environ, LKL_SESSION_TRANSCRIPT=str(args.directory / 'session.log'),
                       LKL_SESSION_RUNTIME_LOG=str(args.directory / 'trace.raw.jsonl'),
                       LKL_SESSION_TRACE_AUDIT=str(args.directory / 'trace.jsonl'),
                       LKL_SESSION_TRACE_SUMMARY=str(args.directory / 'trace.status'))
    result = command(args, 'session-trace-audit', ['sh', str(ROOT / 'scripts/probe-ubuntu-session-trace-audit.sh')],
                     timeout=120, env=environment)
    record(args, dict(kind='trace-audit', probe='session-stack',
                      passed=succeeded(result), audit=result))
    return 0 if succeeded(result) else 4


def options(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', choices=('first-boot', 'session-stack', 'console-server'), default='session-stack')
    parser.add_argument('--slot', type=int, choices=range(1, 7), required=True)
    parser.add_argument('--tier', choices=('11', '14', '11d', '14d'), default='14')
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--blob', type=Path, required=True, help='production blob with its complete sealed bundle/ beside it')
    parser.add_argument('--seed-guest', default='/home/builder/lkl-inputs/cidata.img')
    parser.add_argument('--seed-local', type=Path)
    parser.add_argument('--key', type=Path, default=default_key(), help='key authorized by the selected NoCloud seed')
    parser.add_argument('--run-id', default='retained-pid1-' + str(time.time_ns()))
    parser.add_argument('--memory-mib', type=int, default=512)
    parser.add_argument('--runtime-port', type=int, default=2223)
    parser.add_argument('--vnc-port', type=int)
    parser.add_argument('--bind', choices=('0.0.0.0', '127.0.0.1'), default='0.0.0.0')
    parser.add_argument('--init-timeout', type=int, default=1200)
    parser.add_argument('--poweroff-wait', type=int, default=240)
    parser.add_argument('--session-timeout', type=int, default=900)
    parser.add_argument('--console-timeout', type=int, default=180)
    parser.add_argument('--console-port', type=int, default=17681)
    parser.add_argument('--pty-fixture', type=Path,
                        help='optional static Linux PTY relay override; default builds fixtures/console_pty.c')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--execute', action='store_true')
    parser.add_argument('--allow-pid1', action='store_true', help='Main authorization after K2-K4 pass; required to execute')
    args = parser.parse_args(argv)
    if not re.fullmatch(r'[A-Za-z0-9_.-]+', args.run_id):
        parser.error('invalid --run-id')
    if not 64 <= args.memory_mib <= 2048:
        parser.error('--memory-mib must be 64..2048')
    if min(args.init_timeout, args.session_timeout, args.console_timeout) < 1:
        parser.error('timeouts must be positive')
    if any(port is not None and not 1 <= port <= 65535 for port in (args.runtime_port, args.vnc_port, args.console_port)):
        parser.error('ports must be 1..65535')
    if args.vnc_port == args.runtime_port:
        parser.error('SSH and VNC ports must differ')
    if args.seed_local and (args.seed_local.is_absolute() or '..' in args.seed_local.parts):
        parser.error('--seed-local must be repository-relative')
    if args.execute and not args.allow_pid1:
        parser.error('execution requires --allow-pid1 after K2-K4 pass')
    args.key = args.key.expanduser().resolve()
    args.directory = ROOT / 'artifacts' / args.run_id
    args.output = args.output or args.directory / 'probe.jsonl'
    args.probes = args.probe != 'first-boot'
    args.probe_fn = session_probe if args.probe == 'session-stack' else console_probe
    args.exploratory_test_blob = False
    args.trace = args.probe == 'session-stack'
    return args


def main(argv):
    args = options(argv)
    names, steps = k6.plan(args)
    if not args.execute:
        print(json.dumps(dict(backend='core', probe=args.probe, qualified=False, dry_run=True,
                              expected_source_image_sha256=k6.IMAGE_SHA256, steps=steps)))
        return 0
    if args.probes and not args.key.is_file():
        raise SystemExit('selected NoCloud seed SSH key not found: ' + str(args.key))
    if args.pty_fixture is not None and not args.pty_fixture.is_file():
        raise SystemExit('real PTY fixture not found: ' + str(args.pty_fixture))
    if args.pty_fixture is not None:
        fixture_bytes(args.pty_fixture)
    args.directory.mkdir(parents=True, exist_ok=False)
    if args.probe == 'console-server' and not build_console_fixtures(args):
        return 1
    identity = hashlib.sha256(args.host.encode()).hexdigest()[:12]
    lock_path = Path(tempfile.gettempdir()) / f'klkl-k6-{os.getuid()}-{identity}-slot{args.slot}.lock'
    selected = [args.blob, args.blob.parent / 'bundle']
    selected += [path for path in (args.seed_local, args.pty_fixture) if path is not None]
    if args.probe == 'console-server':
        selected.append(args.winsize_fixture)
    with lock_path.open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        before = k6.source_fingerprint(ROOT, selected)
        args.blob_sha256 = k6.bank(args)
        names, steps = k6.plan(args)
        status = k6.execute(args, names, steps)
        # core-k6 returns 3 for a successful native-only diagnostic: it is not
        # full acceptance. First-boot has never claimed the external K6 suite.
        if args.probe == 'first-boot' and status == 3:
            status = 0
        after = k6.source_fingerprint(ROOT, selected)
        if before != after:
            status = 1
    record(args, dict(kind='retained-probe-summary', backend='core', probe=args.probe,
                      qualified=False, exit_status=status, passed=status == 0,
                      blob_sha256=args.blob_sha256, source_stable=before == after,
                      source_fingerprint_before=before, source_fingerprint_after=after))
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[2:]))
PY
