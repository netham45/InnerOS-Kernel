#!/usr/bin/env python3
"""Host-only K6 probe contract with simulated SSH and poweroff, never a VM.

The static getppid fixture executes on reference Linux; wake/fairness/latency
and thread-limit results are explicitly simulated independent K6 gates.
"""

import argparse
import json
import os
from pathlib import Path
import sys
import tempfile

from k6_benchmark import parse_measurement, run_command
from k6_probes import host_forward, run_probes, wakelat_row_ok

SSH_SIMULATOR = r'''#!/usr/bin/env python3
import hashlib, json, os
from pathlib import Path
import subprocess, sys
assert os.environ['K6_SIMULATED_GUEST'] == '1'
a = sys.argv[1:]
assert a[-2] in ('ubuntu@127.0.0.1', 'root@127.0.0.1')
if a[-2] == 'ubuntu@127.0.0.1':
    assert a[a.index('-J') + 1] == 'kvmhost'
else:
    assert '-J' not in a
assert a[a.index('-p') + 1] == ('2310' if a[-2] == 'root@127.0.0.1' else '2312')
root = Path(os.environ['K6_SIMULATED_ROOT'])
command = a[-1]
with (root / 'ssh.jsonl').open('a') as log:
    log.write(json.dumps(a) + '\n')
assert not (root / 'powered-off').exists(), 'probe ran after poweroff'
if a[-2] == 'root@127.0.0.1':
    assert 'ProxyCommand=ssh kvmhost -W %h:%p' in a
    assert command == '/home/builder/lkl-kernel/tools/lklctl/lklctl state', command
    bad_state = os.environ.get('K6_SIMULATED_THREADS_BAD_STATE') == '1'
    bad_reason = os.environ.get('K6_SIMULATED_THREADS_BAD_REASON') == '1'
    print(json.dumps({'operation': 'state', 'state': 5 if bad_state else 2,
                      'dead_reason': 7 if bad_state or bad_reason else 0,
                      'boot_generation': 1}))
    sys.exit(0)
if command == 'true':
    pass
elif 'NETWORK_PACKAGE_BEGIN' in command:
    bad = os.environ.get('K6_SIMULATED_PACKAGE_FAIL') == '1'
    for name in ('getent','resolvectl','dig','dns_udp_1_1_1_1','wget','curl_https','apt_update','apt_install_sl','dpkg_sl'):
        print('NETWORK_PACKAGE_STATUS', name, int(bad and name == 'apt_install_sl'))
    print('NETWORK_PACKAGE_REQUIRED_RESULT', int(bad))
    sys.exit(int(bad))
elif 'core_pattern' in command:
    print('/var/crash/core.%e.%p.%t')
elif command == 'sudo -n dmesg':
    print('[33.0] apt: segfault at 0 ip 1234 sp 5678 error 4' if os.environ.get('K6_SIMULATED_PACKAGE_FAIL') == '1' else 'boot ok')
elif command.startswith('sudo -n find /var/crash'):
    if os.environ.get('K6_SIMULATED_PACKAGE_FAIL') == '1':
        print('/var/crash/core.http.123.456')
elif command == 'sudo -n cat -- /var/crash/core.http.123.456':
    sys.stdout.buffer.write(b'APT-HTTP-COREFILE')
elif command.startswith('umask 077; cat > /tmp/lkl-k6-getppid'):
    binary = root / 'getppid-linux'
    binary.write_bytes(sys.stdin.buffer.read())
    binary.chmod(0o700)
    print(hashlib.sha256(binary.read_bytes()).hexdigest(), '/tmp/lkl-k6-getppid')
elif command.startswith('LC_ALL=C timeout -k 5 ') and ' /tmp/lkl-k6-getppid ' in command:
    sys.exit(subprocess.call([str(root / 'getppid-linux'), 'k6-getppid']))
elif command == 'rm -f /tmp/lkl-k6-getppid':
    (root / 'getppid-linux').unlink(missing_ok=True)
elif command.startswith('umask 077; cat > /tmp/lkl-k6-') and any(command.startswith('umask 077; cat > /tmp/lkl-k6-' + name) for name in ('wake_stress', 'lease_fairness', 'lease_wait_latency', 'wakelat_prof', 'threads_many')):
    name = command.split('/tmp/lkl-k6-', 1)[1].split()[0]
    binary = root / name
    binary.write_bytes(sys.stdin.buffer.read())
    binary.chmod(0o700)
    print(hashlib.sha256(binary.read_bytes()).hexdigest(), '/tmp/lkl-k6-' + name)
elif any(' /tmp/lkl-k6-' + name + ' ' in command for name in ('wake_stress', 'lease_fairness', 'lease_wait_latency', 'wakelat_prof', 'threads_many')):
    name = command.split('/tmp/lkl-k6-', 1)[1].split()[0]
    args = command.split('/tmp/lkl-k6-' + name + ' ', 1)[1].split()
    expected = {'wake_stress': ['60','2','0xff','1000'], 'lease_fairness': ['16','30','500'],
                'lease_wait_latency': ['10','4','100000'], 'wakelat_prof': ['1500','300','200','40','1400'], 'threads_many': ['3500','1','0']}
    assert args == expected[name], args
    if name == 'wake_stress' and os.environ.get('K6_SIMULATED_WAKE_FAIL') == '1':
        print('wake_stress: FAIL 1 lost or stalled (>1000 ms) wakeups in 1 primitives')
        sys.exit(1)
    if name == 'lease_fairness' and os.environ.get('K6_SIMULATED_FAIRNESS_FAIL') == '1':
        print('lease_fairness: FAIL 1 threads starved > 500 ms')
        sys.exit(1)
    if name == 'lease_wait_latency':
        max_us = 100001 if os.environ.get('K6_SIMULATED_LATENCY_FAIL') == '1' else 400
        print(json.dumps({'probe': name, 'seconds': 10, 'hogs': 4, 'probes': 1000,
                          'hog_reads': 20, 'max_us': max_us, 'limit_us': 100000}))
        sys.exit(0)  # False zero is a regression: the harness must enforce the 100 ms bound.
    if name == 'wakelat_prof':
        slow = os.environ.get('K6_SIMULATED_WAKELAT_FAIL') == '1'
        print(json.dumps({'probe': name, 'n': int(os.environ.get('K6_SIMULATED_WAKELAT_N', '1490')), 'spin_us': 300, 'settle_us': 200, 'p50_us': 45 if slow else 16, 'p90_us': 60 if slow else 23,
                          'p99_us': 80 if slow else 35, 'max_us': 300, 'ran_inside': 1490, 'waker_gaps': 900 if slow else 20,
                          'gap_p50_us': 6, 'gap_p90_us': 12, 'gap_p99_us': 29, 'gap_max_us': 60,
                          'x_cpus': 2, 'x_pinned': 1, 'x_n': int(os.environ.get('K6_SIMULATED_WAKELAT_N', '1490')), 'x_p50_us': 45 if slow else 16, 'x_p90_us': 60 if slow else 23, 'x_p99_us': 80 if slow else 35,
                          'x_max_us': 300, 'x_ran_inside': 1490, 'x_waker_gaps': 900 if slow else 20, 'x_gap_p50_us': 5, 'x_gap_p90_us': 12, 'x_gap_p99_us': 29, 'x_gap_max_us': 60,
                          'limit_p50_us': 40, 'limit_gaps': 1400}))
        sys.exit(0)  # the harness must enforce the limits: a slow wake path exits 0 too
    if name == 'threads_many':
        full = os.environ.get('K6_SIMULATED_THREADS_FULL_COUNT') == '1'
        print(json.dumps({'round': 1, 'threads': 3500,
                          'created': 3500 if full else int(os.environ.get('K6_SIMULATED_THREADS_CREATED', '257')),
                          'first_errno': 0 if full else 12 if os.environ.get('K6_SIMULATED_THREADS_BAD_ERRNO') == '1' else 11,
                          'first_errno_text': '' if full else 'Resource temporarily unavailable',
                          'alive_threads_status': 3501 if full else 258, 'create_ms': 40}))
        sys.exit(0 if full else 1)
    print(name + ': ok')
elif command.startswith('rm -f /tmp/lkl-k6-') and any(command.endswith('/tmp/lkl-k6-' + name) for name in ('wake_stress', 'lease_fairness', 'lease_wait_latency', 'wakelat_prof', 'threads_many')):
    (root / command.split('/tmp/lkl-k6-', 1)[1]).unlink(missing_ok=True)
elif 'TWO_HOP_BOOT_GATE_BEGIN' in command:
    print('uid=1000(ubuntu) gid=1000(ubuntu) groups=1000(ubuntu)')
    print('/dev/pts/0')
    print('TWO_HOP_BOOT_GATE_BEGIN\nTWO_HOP_BOOT_GATE_END TWO_HOP_COMMAND_SESSION')
    print('PID1_CLOUD_INIT_WAIT_STATUS 0\nPID1_SYSTEM_RUNNING_WAIT_STATUS 0 state=running')
    print('PID1_FAILED_UNITS_BEGIN\nPID1_FAILED_UNITS_END')
    print('PID1_UNIT_TIMING_BEGIN\nPID1_UNIT_TIMING_STATUS 0\nPID1_UNIT_TIMING_END')
    print('PID1_ACTIVE_QUERY_BEGIN')
    for unit in ('systemd-networkd.service','systemd-networkd-wait-online.service','network-online.target','ssh.service','multi-user.target'):
        print('PID1_UNIT', unit, 'active')
    print('PID1_SSH_SERVICE_ACTIVE_USEC=123456')
    print('PID1_TRUE_ITERATIONS=100 PID1_TRUE_TOTAL_NS=10000000 PID1_TRUE_MEAN_NS=100000')
    print('PID1_STATIC_NETWORK address=10.0.2.15/24 gateway=10.0.2.2 dns=1.1.1.1 transport=host_socket_passthrough')
    print('PID1_ACTIVE_QUERY_END TWO_HOP_OK')
elif 'lkl-acceptance-poweroff.service' in command:
    (root / 'powered-off').write_text('simulated orderly poweroff\n')
else:
    raise AssertionError('unexpected simulated SSH command: ' + command)
'''

EXPECT_SIMULATOR = r'''#!/usr/bin/env python3
import os
from pathlib import Path
assert os.environ['K6_SIMULATED_GUEST'] == '1'
text = ('TWO_HOP_INTERACTIVE_BEGIN\n24 80\nTWO_HOP_JOB_CONTROL_STATUS 0\n'
        'TWO_HOP_WINCH_SIGNAL\n24 100\nTWO_HOP_WINCH_SEEN 1\n'
        'TWO_HOP_RESIZED_SIZE 24 100\nTWO_HOP_TOP_BEGIN\nTWO_HOP_TOP_END\nTWO_HOP_VIM_STATUS 0\n')
Path(os.environ['TWO_HOP_INTERACTIVE_TRANSCRIPT']).write_text(text)
print(text, end='')
'''


def check_wakelat_row_gate():
    """Per-row wakelat_prof gate: catastrophic values only (p50 > 40 us or waker gaps > 1400 of 1500); the regression gate is the matrix's group median.  Numbers are measurements."""
    def row(p50, gaps, p90=None, p99=None, mx=300):
        return dict(p50_us=p50, p90_us=p90 or p50 + 7, p99_us=p99 or p50 + 18, max_us=mx, waker_gaps=gaps, limit_p50_us=40, limit_gaps=1400)
    for p50, gaps in ((15, 11), (16, 29), (17, 87), (20, 63), (25, 20), (13, 987), (30, 1000), (28, 900), (40, 1400)):    # today's rows, the k6-11.0-r20 row (987 gaps, p50 13), and
        assert wakelat_row_ok(row(p50, gaps)), (p50, gaps)                                                              # pre-fix-looking single rows (the group gate judges those)
    for p50, gaps in ((41, 20), (45, 900), (20, 1401), (20, 1500)):                                                      # catastrophic: p50 > 40 us or the waker preempted at (almost) every wake
        assert not wakelat_row_ok(row(p50, gaps)), (p50, gaps)
    assert not wakelat_row_ok(row(20, 20, p90=19))                                                                       # percentiles must be ordered
    # the cross-CPU phase (x_ fields: waker CPU 0, waiter CPU 1; best effort pins, x_pinned 0 on the single-CPU reference guest) is judged like the same-CPU one when present; an older record shape is not judged
    def two(p50, gaps, x_p50, x_gaps):
        r = row(p50, gaps)
        r.update(gap_p50_us=6, gap_p90_us=12, gap_p99_us=29, gap_max_us=60, x_cpus=2, x_pinned=1, x_p50_us=x_p50, x_p90_us=x_p50 + 7, x_p99_us=x_p50 + 18, x_max_us=300, x_waker_gaps=x_gaps,
                 x_gap_p50_us=5, x_gap_p90_us=12, x_gap_p99_us=29, x_gap_max_us=60)
        return r
    assert wakelat_row_ok(two(5, 70, 14, 40))                                                                            # the K6 shape of a real-affinity blob on 11.0: same-CPU p50 5 us, cross-CPU 14 us
    assert not wakelat_row_ok(two(5, 70, 41, 40))                                                                        # cross-CPU p50 over the limit
    assert not wakelat_row_ok(two(5, 70, 14, 1401))                                                                      # cross-CPU waker gaps over the limit
    assert wakelat_row_ok(row(5, 70))                                                                                    # an older record shape without the x_ keys: the cross-CPU phase is not judged
    bad = two(5, 70, 14, 40)
    bad['gap_p90_us'] = 5                                                                                                # unordered gap percentiles
    assert not wakelat_row_ok(bad)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--provenance', type=Path, required=True)
    parser.add_argument('--output', type=Path, default=Path('artifacts/kvm-k6-probe-simulation.json'))
    args = parser.parse_args()
    check_wakelat_row_gate()
    provenance = json.loads(args.provenance.read_text())
    results = []
    assert host_forward(1, 2223) == '2312:2223'
    assert parse_measurement('{"label":"k6-getppid","n":1}') is None
    with tempfile.TemporaryDirectory(prefix='k6-simulated-guest-') as temporary:
        base = Path(temporary)
        fake_bin = base / 'bin'
        fake_bin.mkdir()
        key = base / 'simulated-key'
        key.write_text('SIMULATED KEY; NOT AN SSH PRIVATE KEY\n')
        for name, source in (('ssh', SSH_SIMULATOR), ('expect', EXPECT_SIMULATOR)):
            path = fake_bin / name
            path.write_text(source)
            path.chmod(0o700)
        for label in ('run1', 'run2', 'package-failure', 'wake-failure', 'fairness-failure',
                      'latency-failure', 'wakelat-failure', 'wakelat-n806', 'wakelat-n300', 'wakelat-n299', 'threads-wrong-errno', 'threads-core-dead',
                      'threads-dead-reason', 'threads-full-count'):
            package_failure = label == 'package-failure'
            wake_failure = label == 'wake-failure'
            fairness_failure = label == 'fairness-failure'
            latency_failure = label == 'latency-failure'
            wakelat_failure = label in ('wakelat-failure', 'wakelat-n299')                 # n < 300 valid samples is catastrophic; 806 and 300 (a loaded host) are not
            wakelat_n = {'wakelat-n806': '806', 'wakelat-n300': '300', 'wakelat-n299': '299'}.get(label, '1490')
            thread_failure = label.startswith('threads-')
            guest = base / label
            guest.mkdir()
            evidence = args.output.resolve().parent / (args.output.stem + '-' + label)
            def simulated_runner(command, *, timeout, env=None, input=None):
                environment = dict(os.environ if env is None else env,
                                   PATH=str(fake_bin) + os.pathsep + os.environ['PATH'],
                                   K6_SIMULATED_GUEST='1', K6_SIMULATED_ROOT=str(guest),
                                   K6_SIMULATED_PACKAGE_FAIL=str(int(package_failure)),
                                   K6_SIMULATED_WAKE_FAIL=str(int(wake_failure)),
                                   K6_SIMULATED_FAIRNESS_FAIL=str(int(fairness_failure)),
                                   K6_SIMULATED_LATENCY_FAIL=str(int(latency_failure)),
                                   K6_SIMULATED_WAKELAT_FAIL=str(int(label == 'wakelat-failure')), K6_SIMULATED_WAKELAT_N=wakelat_n,
                                   K6_SIMULATED_THREADS_CREATED='1' if label == 'run1' else '257',
                                   K6_SIMULATED_THREADS_BAD_ERRNO=str(int(label == 'threads-wrong-errno')),
                                   K6_SIMULATED_THREADS_BAD_STATE=str(int(label == 'threads-core-dead')),
                                   K6_SIMULATED_THREADS_BAD_REASON=str(int(label == 'threads-dead-reason')),
                                   K6_SIMULATED_THREADS_FULL_COUNT=str(int(label == 'threads-full-count')))
                return run_command(command, timeout=timeout, env=environment, input=input)
            record = run_probes(host='kvmhost', slot=1, port=2312, key=key, directory=evidence,
                                benchmark=provenance, ctl_path='/home/builder/lkl-kernel/tools/lklctl/lklctl',
                                runner=simulated_runner)
            assert record['passed'] is not (package_failure or wake_failure or fairness_failure or latency_failure or wakelat_failure or thread_failure), record
            assert [row['probe'] for row in record['records']] == ['network-package', 'getppid', 'wake_stress', 'lease_fairness', 'lease_wait_latency', 'wakelat_prof', 'threads_many', 'crash-capture', 'two-hop']
            assert record['records'][0]['passed'] is not package_failure
            assert record['records'][2]['passed'] is not wake_failure
            assert record['records'][3]['passed'] is not fairness_failure
            assert record['records'][4]['passed'] is not latency_failure
            assert record['records'][5]['passed'] is not wakelat_failure, record['records'][5]
            thread = record['records'][6]
            assert thread['passed'] is not thread_failure, thread
            assert thread['execution']['exit_status'] == (0 if label == 'threads-full-count' else 1), thread
            assert thread['state_record']['state'] == (5 if label == 'threads-core-dead' else 2), thread
            assert thread['state_record']['dead_reason'] == (7 if label in ('threads-core-dead','threads-dead-reason') else 0), thread
            assert all(row['passed'] for row in (record['records'][1], record['records'][7], record['records'][8])), record
            assert (guest / 'powered-off').is_file()
            assert not (guest / 'getppid-linux').exists()
            assert not any((guest / name).exists() for name in ('wake_stress', 'lease_fairness', 'lease_wait_latency', 'wakelat_prof', 'threads_many'))
            if package_failure:
                copied = evidence / 'crash-capture/network/core.http.123.456'
                check = evidence / 'crash-capture/before-poweroff/core.http.123.456'
                assert copied.read_bytes() == check.read_bytes() == b'APT-HTTP-COREFILE'
            record['case'] = label
            record['ssh_calls'] = [json.loads(line) for line in (guest / 'ssh.jsonl').read_text().splitlines()]
            results.append(record)
    result = {'simulation': True, 'real_pid1_booted': False,
              'performance_environment': 'reference Linux getppid fixture; wake/fairness/latency/thread-limit results, native core state and SSH services explicitly simulated',
              'benchmark': provenance, 'cases': results, 'passed': True}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'passed': True, 'simulation': True, 'real_pid1_booted': False,
                      'cases': len(results), 'record': str(args.output)}))
    return 0


if __name__ == '__main__':
    sys.exit(main())
