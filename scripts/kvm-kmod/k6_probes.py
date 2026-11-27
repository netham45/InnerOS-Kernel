"""External-user K6 probes; call while the core's run-pid1 process is alive.

The final legacy two-hop probe requests orderly PID-1 poweroff.  Run the
network/package and getppid probes first, then wait for the native driver
and judge its HALT/RESET/unload records separately.  Nothing here boots a VM.
"""

import hashlib
import json
import os
from pathlib import Path
import errno
import re
import shlex
import sys

from k6_benchmark import build_benchmark, run_benchmark, run_command, succeeded
from vm_key import resolve_ssh_key

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
from pid1_evidence import (parse_network_package, parse_status,
                           PID1_NETWORK_PACKAGE_TIMEOUT_SECONDS,
                           PID1_TWO_HOP_TIMEOUT_SECONDS)


K6_FIXTURES = (
    ("wake_stress", ("60", "2", "0xff", "1000"), 100),
    ("lease_fairness", ("16", "30", "500"), 70),
    ("lease_wait_latency", ("10", "4", "100000"), 30),
    # wake-to-run latency of a futex waiter (fixtures/wakelat_prof.c: n, waker spin us, settle us, p50 limit us, waker-gap limit).  Per row the gate only catches CATASTROPHIC values:
    # p50 > 40 us (the pre-fix wake path measured 25-30) or waker gaps > 1400 of 1500 wakes.  A single row's numbers are not a regression signal: the waker's gap count
    # depends on where the FreeBSD scheduler put the two threads and on vCPU steal (one 11.0 row measured 987 gaps with a p50 of 13 us).  The regression gate is the GROUP gate
    # (core_matrix.k6_group_results): per tier the MEDIAN p50 <= 22 us (rows 15-21) and the MEDIAN waker gaps <= 300 (rows 35-280; the pre-fix path 700-1150 with p50 25-30).
    # The sample count n follows the same rule: per row only catastrophic (n >= K6_WAKELAT_MIN_N = 300 of 1500; a VM host at load 16-22 on 14 cores left rows with 748-806 valid samples
    # and p50 26 us), per tier the MEDIAN n >= 1000 (core_matrix.K6_WAKELAT_GROUP_MIN_N).
    # The row measures TWO placements in one process (so the pair stays synchronized): same-CPU (waker and waiter pinned to one CPU: the waiter preempts the waker; gated on p50 wake latency,
    # the waker-gap percentiles are KPI only) and cross-CPU (waker CPU 0, waiter CPU 1, best effort: the x_ fields, always present; the paired gaps ratio is gated on these).  The reference blob predates real affinity
    # (fbe2bcdb: sched_setaffinity was a no-op, getcpu always 0), so it never co-located the two threads and only the cross-CPU placement is comparable with it.
    ("wakelat_prof", ("1500", "300", "200", "40", "1400"), 60),
    ("threads_many", ("3500", "1", "0"), 120),
)


K6_WAKELAT_MIN_N = 300           # per-row catastrophic floor of valid wake samples (of 1500); the per-tier median floor (1000) is core_matrix.K6_WAKELAT_GROUP_MIN_N


K6_WAKELAT_X_KEYS = ('x_cpus', 'x_pinned', 'x_n', 'x_p50_us', 'x_p90_us', 'x_p99_us', 'x_max_us', 'x_ran_inside', 'x_waker_gaps', 'x_gap_p50_us', 'x_gap_p90_us', 'x_gap_p99_us', 'x_gap_max_us')
K6_WAKELAT_GAP_KEYS = ('gap_p50_us', 'gap_p90_us', 'gap_p99_us', 'gap_max_us')


def wakelat_row_ok(measurement):
    """Per-row wakelat_prof gate (pure), catastrophic values only: ordered percentiles, the echoed limits (p50 <= 40 us, waker gaps <= 1400) for the same-CPU phase and, when the cross-CPU phase
    present (x_p50_us: every current record; an older record shape has none and is not judged).  The gap percentiles must be ordered."""
    ok = (0 < measurement['p50_us'] <= measurement['p90_us'] <= measurement['p99_us'] <= measurement['max_us']
          and measurement['p50_us'] <= measurement['limit_p50_us']
          and 0 <= measurement['waker_gaps'] <= measurement['limit_gaps'])
    if all(key in measurement for key in K6_WAKELAT_GAP_KEYS):
        ok = ok and 0 <= measurement['gap_p50_us'] <= measurement['gap_p90_us'] <= measurement['gap_p99_us'] <= measurement['gap_max_us']
    if 'x_p50_us' in measurement:
        ok = (ok and 0 < measurement['x_p50_us'] <= measurement['x_p90_us'] <= measurement['x_p99_us'] <= measurement['x_max_us']
              and measurement['x_p50_us'] <= measurement['limit_p50_us']
              and 0 <= measurement['x_waker_gaps'] <= measurement['limit_gaps']
              and 0 <= measurement['x_gap_p50_us'] <= measurement['x_gap_p90_us'] <= measurement['x_gap_p99_us'] <= measurement['x_gap_max_us'])
    return ok


def run_k6_fixture(name, arguments, timeout, ssh, directory, *, runner=run_command,
                   state_ssh=None, ctl_path=None):
    """Build a static Linux fixture from the frozen source, verify its guest bytes, and gate on its real result."""
    source = ROOT / 'fixtures' / (name + '.c')
    binary = directory / name
    binary.unlink(missing_ok=True)
    compiler = shlex.split(os.environ.get("CC", "cc"))
    build = runner([*compiler, '-O2', '-static', '-pthread', '-Wall', '-Wextra',
                    '-Werror', str(source), '-o', str(binary)], timeout=120)
    record = dict(source=str(source.relative_to(ROOT)),
                  source_sha256=hashlib.sha256(source.read_bytes()).hexdigest(),
                  build=build, build_passed=succeeded(build) and binary.is_file(),
                  arguments=list(arguments), timeout_seconds=timeout)
    if not record['build_passed']:
        record['passed'] = False
        return record
    payload = binary.read_bytes()
    expected = hashlib.sha256(payload).hexdigest()
    record['binary_sha256'] = expected
    remote = '/tmp/lkl-k6-' + name
    deploy = runner([*ssh, f'umask 077; cat > {remote} && chmod 700 {remote} && sha256sum {remote}'],
                    timeout=60, input=payload)
    record['deploy'] = deploy
    record['guest_sha256_verified'] = succeeded(deploy) and deploy['stdout'].split()[:1] == [expected]
    execution = None
    try:
        if record['guest_sha256_verified']:
            execution = runner([*ssh, f"LC_ALL=C timeout -k 5 {timeout} {remote} {shlex.join(arguments)}"],
                               timeout=timeout + 15)
    finally:
        record['cleanup'] = runner([*ssh, f'rm -f {remote}'], timeout=30)
    record['execution'] = execution
    if name == 'lease_wait_latency' and execution is not None:
        try:
            measurement = json.loads(execution['stdout'].strip())
        except (ValueError, TypeError):
            measurement = None
        record['measurement'] = measurement
        measured = (isinstance(measurement, dict)
                    and measurement.get('probe') == name
                    and all(type(measurement.get(key)) is int for key in
                            ('seconds', 'hogs', 'probes', 'hog_reads', 'max_us', 'limit_us'))
                    and measurement['seconds'] == int(arguments[0])
                    and measurement['hogs'] == int(arguments[1])
                    and measurement['probes'] > 0 and measurement['hog_reads'] > 0
                    and 0 <= measurement['max_us'] <= measurement['limit_us'] == int(arguments[2]))
    elif name == 'wakelat_prof' and execution is not None:
        try:
            measurement = json.loads(execution['stdout'].strip())
        except (ValueError, TypeError):
            measurement = None
        record['measurement'] = measurement
        measured = (isinstance(measurement, dict)
                    and measurement.get('probe') == name
                    and all(type(measurement.get(key)) is int for key in
                            ('n', 'spin_us', 'settle_us', 'p50_us', 'p90_us', 'p99_us', 'max_us', 'ran_inside', 'waker_gaps',
                             'limit_p50_us', 'limit_gaps') + K6_WAKELAT_GAP_KEYS + K6_WAKELAT_X_KEYS)
                    and measurement['n'] >= K6_WAKELAT_MIN_N and measurement['n'] <= int(arguments[0])
                    and measurement['x_pinned'] in (0, 1) and measurement['x_cpus'] >= 1
                    and K6_WAKELAT_MIN_N <= measurement['x_n'] <= int(arguments[0])
                    and measurement['spin_us'] == int(arguments[1]) and measurement['settle_us'] == int(arguments[2])
                    and measurement['limit_p50_us'] == int(arguments[3]) and measurement['limit_gaps'] == int(arguments[4])
                    and wakelat_row_ok(measurement))
    elif name == 'threads_many' and execution is not None:
        try:
            measurement = json.loads(execution['stdout'].strip())
        except (ValueError, TypeError):
            measurement = None
        record['measurement'] = measurement
        measured = (isinstance(measurement, dict)
                    and all(type(measurement.get(key)) is int for key in
                            ('round', 'threads', 'created', 'first_errno', 'alive_threads_status'))
                    and measurement['round'] == 1 and measurement['threads'] == 3500
                    and 0 <= measurement['created'] < measurement['threads']
                    and measurement['first_errno'] == errno.EAGAIN
                    and execution['exit_status'] == 1 and not execution['timed_out'])
    else:
        measured = execution is not None and execution['stdout'].splitlines()[-1:] == [name + ': ok']
    record['expected_result'] = measured
    if name == 'threads_many':
        if state_ssh is None or ctl_path is None:
            raise ValueError('threads_many requires the live native core state command')
        state_result = runner([*state_ssh, shlex.quote(ctl_path) + ' state'], timeout=30)
        try:
            states = [json.loads(line) for line in state_result['stdout'].splitlines()]
        except (ValueError, TypeError):
            states = []
        state = states[0] if len(states) == 1 and isinstance(states[0], dict) else None
        record['state_after'] = state_result
        record['state_record'] = state
        record['core_running'] = (succeeded(state_result) and state is not None
                                  and state.get('operation') == 'state'
                                  and type(state.get('state')) is int and state['state'] == 2
                                  and type(state.get('dead_reason')) is int and state['dead_reason'] == 0)
    record['passed'] = (record['guest_sha256_verified'] and execution is not None
                        and succeeded(record['cleanup']) and measured
                        and (record['core_running'] if name == 'threads_many' else succeeded(execution)))
    return record




def default_key():
    return resolve_ssh_key(ROOT)


def host_forward(slot, runtime_port=2223):
    """QEMU hostfwd -> FreeBSD core socket -> embedded Ubuntu sshd."""
    return f"{2300 + slot * 10 + 2}:{runtime_port}"


def ssh_command(host, port, key):
    return ["ssh", "-T", "-J", host, "-p", str(port), "-i", str(key),
            "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null", "-o", "ConnectTimeout=15", "ubuntu@127.0.0.1"]

def management_ssh(host, slot, key):
    """Bypass the slot's active harness lock; query the FreeBSD core directly."""
    return ['ssh', '-T', '-i', str(key), '-o', 'BatchMode=yes',
            '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
            '-o', 'UserKnownHostsFile=/dev/null',
            '-o', f'ProxyCommand=ssh {shlex.quote(host)} -W %h:%p',
            '-p', str(2300 + slot * 10), 'root@127.0.0.1']


def run_probes(*, host, slot, port, key, directory, benchmark, ctl_path, runner=run_command, emit=None):
    """Run unchanged acceptance scripts, saving actual statuses and transcripts.

    `runner` is injectable only for host-side simulated-guest tests.  The
    production default executes real commands; no simulated success fallback.
    `emit` receives one JSON-serializable record after each independent probe.
    """
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    key = Path(key).expanduser().resolve()
    if not key.is_file():
        raise FileNotFoundError(f"Ubuntu seed SSH key not found: {key}")
    network_transcript = directory / "network-package.log"
    network_status = directory / "network-package.status"
    command_transcript = directory / "two-hop-command.log"
    interactive_transcript = directory / "two-hop-interactive.log"
    status_record = directory / "two-hop.status"
    crash_directory = directory / 'crash-capture'
    # A repeated run must not judge stale evidence if a script fails before
    # opening its files (for example because expect is unavailable).
    for path in (network_transcript, network_status, command_transcript, interactive_transcript, status_record):
        path.unlink(missing_ok=True)
    environment = dict(os.environ, LKL_SSH_JUMP_HOST=host, LKL_HOST_SOCKET_SSH_PORT=str(port),
                       LKL_SSH_USER="ubuntu", LKL_SSH_SERVER_MODE="pid1", LKL_PID1_SSH_READY_ONLY="0",
                       LKL_SSH_PROBE_KEY=str(key), LKL_NETWORK_PACKAGE_TRANSCRIPT=str(network_transcript),
                       LKL_NETWORK_PACKAGE_STATUS_RECORD=str(network_status),
                       LKL_CORE_CAPTURE_DIR=str(crash_directory),
                       LKL_SSH_TWO_HOP_COMMAND_TRANSCRIPT=str(command_transcript),
                       LKL_SSH_TWO_HOP_INTERACTIVE_TRANSCRIPT=str(interactive_transcript),
                       LKL_SSH_TWO_HOP_STATUS_RECORD=str(status_record))
    records = []

    def record(name, result):
        row = {"probe": name, **result}
        records.append(row)
        (directory / f"{name}-result.json").write_text(json.dumps(row, indent=2) + "\n")
        if emit is not None:
            emit(row)
        return row

    command = runner(["sh", str(ROOT / "scripts/probe-ubuntu-network-package.sh")],
                     timeout=PID1_NETWORK_PACKAGE_TIMEOUT_SECONDS, env=environment)
    package = parse_network_package(network_transcript)
    record("network-package", {"command": command, "checks": package,
                               "passed": succeeded(command) and package["passed"]})
    performance = run_benchmark(ssh_command(host, port, key), benchmark, directory, runner=runner)
    record("getppid", performance)
    # Run lost-wake, fairness, latency and resource-limit checks before
    # two-hop requests PID 1 poweroff; preserve each guest and core status.
    native_ssh = management_ssh(host, slot, key)
    for name, arguments, timeout in K6_FIXTURES:
        fixture = run_k6_fixture(name, arguments, timeout, ssh_command(host, port, key), directory,
                                 runner=runner, state_ssh=native_ssh, ctl_path=ctl_path)
        record(name, fixture)
    capture_command = [sys.executable, str(ROOT / 'scripts/kvm-kmod/guest_crash.py'), 'capture',
                       '--host', host, '--port', str(port), '--key', str(key),
                       '--directory', str(crash_directory / 'before-poweroff')]
    crash = runner(capture_command, timeout=300, env=environment)
    capture_record = crash_directory / 'before-poweroff' / 'capture.json'
    captured = json.loads(capture_record.read_text()) if capture_record.is_file() else {}
    record('crash-capture', {'command': crash, 'capture': captured,
                             'passed': succeeded(crash) and captured.get('passed') is True})
    command = runner(["sh", str(ROOT / "scripts/probe-ubuntu-ssh-two-hop.sh")],
                     timeout=PID1_TWO_HOP_TIMEOUT_SECONDS, env=environment)
    fields = parse_status(status_record)
    transcript = command_transcript.read_text(errors="replace") if command_transcript.exists() else ""
    required = ("TWO_HOP_COMMAND_STATUS", "TWO_HOP_INTERACTIVE_STATUS", "TWO_HOP_STOP_STATUS", "PID1_NETWORK_STATUS")
    services = {unit: bool(re.search(r"^PID1_UNIT " + re.escape(unit) + r" active\r?$", transcript, re.MULTILINE))
                for unit in ("systemd-networkd.service", "systemd-networkd-wait-online.service", "network-online.target",
                             "ssh.service", "multi-user.target")}
    perf_fields = ("PID1_SSH_SERVICE_ACTIVE_USEC", "PID1_TRUE_TOTAL_NS", "PID1_TRUE_MEAN_NS")
    timing_ok = fields.get("PID1_TRUE_ITERATIONS") == "100" and all(
        fields.get(name, "").isdigit() and int(fields[name]) > 0 for name in perf_fields)
    record("two-hop", {"command": command, "status_fields": fields, "units_active": services,
                       "legacy_performance_valid": timing_ok,
                       "passed": succeeded(command) and all(fields.get(name) == "0" for name in required)
                                 and all(services.values()) and timing_ok})
    result = {"host": host, "port": port, "key": str(key), "records": records,
              "passed": all(row["passed"] for row in records)}
    (directory / "probes.json").write_text(json.dumps(result, indent=2) + "\n")
    return result
