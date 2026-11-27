#!/usr/bin/env python3
"""Host test of the in-guest acceptance checks (fixtures/guest-checks/guest-checks.sh) and their runner (scripts/core-guest-checks.sh).

The checks themselves need a booted guest, but their logic must not be wrong: this test
  1. syntax-checks both shell scripts;
  2. runs the embedded socket helper's loopback checks on this (real Linux) host: every dual-stack AF_INET6 expectation must hold on genuine Linux
     semantics, so a FAIL on the guest is a defect of the core, never of the check (8 checks, 0 failures);
  3. mutants: flipping an expectation (V6ONLY=0 listener -> 1, v4-mapped target -> closed port) makes the helper report failures, so the grammar and
     the failure counting work;
  4. the runner's `--verdict` rule on synthetic transcripts: clean run passes; any FAIL line, a missing GUESTCHK_DONE, DONE with fail>0, or an empty
     transcript each fail;
  5. an inventory of the checks the guest script can emit (config options, squashfs compressions, facilities, v6, dual-stack, curl): none may silently
     disappear (a removed check is a mutant the inventory must catch).
"""
import json, os, re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / 'fixtures/guest-checks/guest-checks.sh'
RUNNER = ROOT / 'scripts/core-guest-checks.sh'
EXPECTED_DIRECT = {'root_mount_namespace', 'config_gz', 'dmesg_no_unsupported_compression', 'bpffs', 'mqueue', 'psi', 'proc_keys', 'binfmt_misc', 'autofs', 'af_alg_sha256',
                   'taskstats_io', 'v6_loopback_reaches_host', 'v4_external_connect', 'create_connection_dualstack_goes_v4', 'dual_v4mapped_tcp_connect',
                   'dual_v4mapped_udp_sendto', 'dual_listener_v6only0_accepts_v4', 'dual_peer_reported_v4mapped', 'dual_listener_v6only1_refuses_v4',
                   'dual_v6only1_v4mapped_enetunreach', 'curl_dualstack_ipv4', 'curl_6_fails_fast', 'dns_google_v4', 'create_connection_v4_target_fast',
                   'nonblocking_connect_refused_reports_econnrefused', 'timeout_connect_refused_is_econnrefused'}
CONFIG_OPTIONS = ('SQUASHFS_LZO SQUASHFS_LZ4 SQUASHFS_ZSTD SQUASHFS_XZ EROFS_FS BPF_SYSCALL CGROUP_BPF KEYS AUDIT POSIX_MQUEUE BINFMT_MISC AUTOFS_FS PSI AIO '
                  'IKCONFIG_PROC').split()
V6_NAMES = ('v6_tcp_global', 'v6_udp_global', 'v6_tcp_ula')
COMPRESSIONS = ('gzip', 'lzo', 'lz4', 'xz', 'zstd')


def missing_checks(script):
    """Check names the guest script can no longer emit."""
    missing = [n for n in sorted(EXPECTED_DIRECT) if n not in script]
    loop = re.search(r'for o in ([A-Z0-9_ ]+); do', script)
    listed = set(loop.group(1).split()) if loop else set()
    missing += ['config_' + o for o in CONFIG_OPTIONS if o not in listed]
    missing += [n for n in V6_NAMES if f'"{n}"' not in script]
    if '_enetunreach_fast' not in script:
        missing.append('*_enetunreach_fast')
    comp = re.search(r'for c in ([a-z0-9 ]+); do', script)
    have = set(comp.group(1).split()) if comp else set()
    missing += [f'squashfs_{c}' for c in COMPRESSIONS if c not in have]
    return missing


def helper_source():
    match = re.search(r"<<'PY'\n(.*?)\nPY\n", SCRIPT.read_text(), re.S)
    assert match, 'embedded python helper not found'
    return match.group(1) + '\n'


def run_helper(source):
    with tempfile.NamedTemporaryFile('w', suffix='.py', delete=False) as f:
        f.write(source)
    try:
        r = subprocess.run([sys.executable, f.name], capture_output=True, text=True, timeout=120, env=dict(os.environ, GUESTCHK_NET_LOOPBACK_ONLY='1'))
    finally:
        os.unlink(f.name)
    summary = re.search(r'^GUESTCHK_NET total=(\d+) fail=(\d+)$', r.stdout, re.M)
    return r, (int(summary.group(1)), int(summary.group(2))) if summary else None


def verdict(text, mode='baseline'):
    with tempfile.NamedTemporaryFile('w', suffix='.txt', delete=False) as f:
        f.write(text)
    try:
        return subprocess.run(['sh', str(RUNNER), '--verdict', f.name, mode], capture_output=True, text=True).returncode
    finally:
        os.unlink(f.name)


def check_probe_hook(failures):
    """Exercise the real generated shell hook with local fake transports."""
    match = re.search(r"<<'PY'\n(.*?)\nPY\n", RUNNER.read_text(), re.S)
    if not match:
        failures.append('probe patch body is missing')
        return
    with tempfile.TemporaryDirectory() as directory:
        directory = Path(directory)
        probe = directory / 'probe.sh'
        probe.write_text('final_status=$status\n')
        patched = subprocess.run([sys.executable, '-', str(probe)], input=match[1],
                                 text=True, capture_output=True, cwd=ROOT)
        if patched.returncode:
            failures.append(f'probe patch failed: {patched.stderr}')
            return
        prefix = r'''
ssh() {
    for argument do last=$argument; done
    case "$last" in
        'mktemp -d '*) printf '%s\n' /tmp/lkl-parity-a1.Test1234 ;;
        'tar -xf '*) cat >/dev/null ;;
        'rm -rf '*) return 0 ;;
        *) printf '%s\n' 'GUESTCHK transport_fixture PASS' 'GUESTCHK_DONE total=1 fail=0'
           return "$FAKE_SSH_STATUS" ;;
    esac
}
tar() { printf 'fixture archive'; }
ready_status=0
status=0
jump=unused
host_port=0
key=unused
guest_user=unused
'''
        for mode in ('baseline', 'a1', 'independent', 'safesetid'):
            for code in (0, 255):
                output, status = directory / 'checks.txt', directory / 'checks.status'
                env = dict(os.environ, LKL_GUEST_CHECKS_MODE=mode,
                           LKL_GUEST_CHECKS_OUT=str(output),
                           LKL_GUEST_CHECKS_STATUS=str(status), FAKE_SSH_STATUS=str(code))
                run = subprocess.run(['sh'], input=prefix + probe.read_text(),
                                     text=True, capture_output=True, cwd=ROOT, env=env)
                if run.returncode or not status.is_file() or status.read_text() != f'{code}\n':
                    failures.append(f'probe transport status {mode}/{code}: {run.returncode}, {run.stderr}')


def main():
    failures = []
    for path in (SCRIPT, RUNNER):
        if subprocess.run(['sh', '-n', str(path)], capture_output=True).returncode:
            failures.append(f'sh -n {path.name}')
    source = helper_source()
    r, summary = run_helper(source)
    if summary != (8, 0):
        failures.append(f'loopback checks on real Linux: {summary}; stderr {r.stderr[-300:]}')
    # mutants
    for name, old, new in (('V6ONLY=0 listener', 'IPV6_V6ONLY, 0); l.bind', 'IPV6_V6ONLY, 1); l.bind'),
                           ('v4-mapped target', 'c.connect(("::ffff:127.0.0.1", port))', 'c.connect(("::ffff:127.0.0.1", 9))')):
        assert old in source, name
        _, summary = run_helper(source.replace(old, new, 1))
        if summary is None or summary[1] < 1:
            failures.append(f'mutant "{name}" went unnoticed: {summary}')
    # verdict rule
    good = 'GUESTCHK a PASS\nGUESTCHK b PASS detail\nGUESTCHK_DONE total=2 fail=0\n'
    for label, text, want in (('clean', good, 0), ('fail line', good.replace('b PASS', 'b FAIL'), 1), ('no DONE', 'GUESTCHK a PASS\n', 1),
                              ('DONE with fails', good.replace('fail=0', 'fail=1'), 1), ('empty', '', 1),
                              ('FAIL line but DONE fail=0', 'GUESTCHK a FAIL x\nGUESTCHK_DONE total=1 fail=0\n', 1)):
        got = verdict(text)
        if (got == 0) != (want == 0):
            failures.append(f'verdict({label}) = {got}')
    security = 'GUESTCHK parity_apparmor PASS\nGUESTCHK parity_landlock PASS\nGUESTCHK parity_yama PASS\nGUESTCHK_DONE total=3 fail=0\n'
    events = ''.join('GUESTCHK %s PASS\n' % name for name in
                     ('parity_fanotify', 'parity_anon_vma', 'parity_proc_connector', 'parity_configfs')) + 'GUESTCHK_DONE total=4 fail=0\n'
    a1 = good + security + events
    independent = good + 'GUESTCHK parity_landlock PASS\nGUESTCHK parity_yama PASS\nGUESTCHK_DONE total=2 fail=0\n'
    for label, text, mode, want in (
            ('complete A1', a1, 'a1', 0),
            ('independent complete', independent, 'independent', 0),
            ('independent missing Yama', independent.replace('GUESTCHK parity_yama PASS\n', ''), 'independent', 1),
            ('missing A1 after successful baseline', good, 'a1', 1),
            ('missing final event section', good + security, 'a1', 1),
            ('missing required parity check', a1.replace('GUESTCHK parity_fanotify PASS\n', ''), 'a1', 1),
            ('duplicate parity check', a1.replace('GUESTCHK parity_fanotify PASS\n', 'GUESTCHK parity_fanotify PASS\n' * 2), 'a1', 1),
            ('inconsistent total', good.replace('total=2', 'total=3'), 'baseline', 1),
            ('duplicate baseline check', good.replace('GUESTCHK a PASS\n', 'GUESTCHK a PASS\n' * 2), 'baseline', 1),
            ('extra section', good + good, 'baseline', 1),
            ('SafeSetID complete', good + 'GUESTCHK parity_safesetid PASS\nGUESTCHK_DONE total=1 fail=0\n', 'safesetid', 0),
            ('SafeSetID absent', good, 'safesetid', 1)):
        got = verdict(text, mode)
        if (got == 0) != (want == 0):
            failures.append(f'verdict({label}, {mode}) = {got}')
    check_probe_hook(failures)
    # inventory: no check may silently disappear from the guest script
    script = SCRIPT.read_text()
    missing = missing_checks(script)
    if missing:
        failures.append(f'checks missing from the guest script: {missing}')
    if not missing_checks(script.replace('af_alg_sha256', 'af_alg_removed')) or not missing_checks(script.replace('"v6_udp_global"', '"v6_removed"')):
        failures.append('mutant: a removed check went unnoticed by the inventory')
    print(json.dumps({'test': 'guest_checks_host', 'failures': len(failures), 'detail': failures}))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
