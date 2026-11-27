#!/usr/bin/env python3
"""Security semantics in a named disposable Linux6.12 guest, never the workstation.

Build fixtures/parity_security.c as a Linux x86-64 executable, then, IN THE GUEST:
  sudo python3 parity-security.py --expected-guest-hostname DISPOSABLE_NAME \
      --fixture /absolute/path/parity_security --cases apparmor,landlock,yama
Use --cases safesetid on an alternate boot whose actual LSM list includes safesetid.
Comma-separated --cases selects independently runnable cases; all are REQUIRED.
--verdict FILE --exit-status RC checks a transcript and its captured process status
without touching privileged guest state.

Requires mounted procfs and securityfs, stock apparmor_parser and aa-exec for the
AppArmor case, Python >=3.9, and guest root in the initial user namespace. No package
installation, mounts, policy relaxation, sandbox bypass or feature skips are done.
UID/GID must be unused reserved IDs (default 61100), including the next two IDs.
SafeSetID refuses any preexisting UID OR GID policy: its interface replaces a whole
ruleset. Only the fixture-owned empty -> test -> empty state is restored. The empty
policy write uses one NUL byte because a zero-byte write does not call the kernel
policy-update handler. Global mutation requires an otherwise quiescent disposable
guest; a guest-local directory lock excludes concurrent copies of this fixture.

This qualifies the named file/exec, file-inheritance, ptrace and set-ID
cases. The Landlock helper additionally requires ABI >= 4 and tests
allowed/denied TCP bind/connect both before and after fork/exec; VM
qualification of that expanded probe is separate. It does NOT claim
snapd/snap or AppArmor mmap/namespace mediation. Host tests prove
orchestration only.

Configuration: SECURITY, SECURITYFS, SECURITY_PATH, SECURITY_NETWORK, NET, AUDIT,
SECURITY_APPARMOR, SECURITY_LANDLOCK, SECURITY_YAMA, SECURITY_SAFESETID built in;
PROC_FS, SYSCTL, PROC_SYSCTL, SYSFS, MULTIUSER and BINFMT_ELF available. Default
LSM selection: landlock,lockdown,yama,integrity,apparmor; the alternate SafeSetID
boot must also explicitly activate safesetid. AppArmor must not be disabled.
The helper requires Linux UAPI syscall headers >=5.13 when compiled; static
linking is supported, with no libcap/libapparmor dependency. Runtime libraries
are needed if linked dynamically. Ubuntu's apparmor package supplies the stock
parser and aa-exec. Root needs policy administration, set-ID and Yama sysctl
authority; /tmp must permit exec, and ptrace_scope must initially be 0 or 1.
"""
import argparse
import contextlib
import grp
import json
import os
from pathlib import Path
import pwd
import re
import shutil
import signal
import socket
import subprocess
import tempfile

DEFAULT_CASES = ('apparmor', 'landlock', 'yama')
SAFESETID_CASES = ('safesetid',)
ALL_CASES = DEFAULT_CASES + SAFESETID_CASES
SECURITY = Path('/sys/kernel/security')
YAMA = Path('/proc/sys/kernel/yama/ptrace_scope')
LOCK = Path('/run/lkl-parity-security.lock')


class Failure(RuntimeError):
    pass


def require(ok, message):
    if not ok:
        raise Failure(message)


def parse_results(text, expected, returncode=0, stderr=''):
    """Strict protocol and exit-status check, usable without guest privileges."""
    require(returncode == 0, 'nonzero command exit status: %s' % returncode)
    require(not stderr.strip(), 'command stderr: ' + stderr.strip())
    expected = tuple(expected)
    require(expected and len(set(expected)) == len(expected), 'invalid required case list')
    seen = {}
    done = None
    for line in text.splitlines():
        if line.startswith('GUESTCHK_DONE'):
            match = re.fullmatch(r'GUESTCHK_DONE total=(\d+) fail=(\d+)', line)
            require(match is not None and done is None, 'malformed/duplicate summary')
            done = tuple(map(int, match.groups()))
        elif line.startswith('GUESTCHK'):
            match = re.fullmatch(r'GUESTCHK ([a-z][a-z0-9_]*) (PASS|FAIL)(?: (.*))?', line)
            require(match is not None and done is None, 'malformed result or result after summary')
            name, status, detail = match.groups()
            require(name in expected and name not in seen, 'unexpected/duplicate result: ' + name)
            require(not detail or not re.search(r'(?<![-\w])(ERROR|FAIL|timeout|skip(?:ped|ping)?)(?![-\w])', detail, re.I),
                    'error detail on result: ' + name)
            seen[name] = status
        else:
            require(not re.search(r'(?<![-\w])(ERROR|Traceback|timeout|skip(?:ped|ping)?)(?![-\w])', line, re.I),
                    'error commentary in transcript')
    require(set(seen) == set(expected), 'missing required results: ' + ','.join(sorted(set(expected) - set(seen))))
    failures = sum(value != 'PASS' for value in seen.values())
    require(done == (len(expected), failures), 'missing/inconsistent summary')
    require(failures == 0, 'reported failed cases')
    return seen


def command(argv, *, env=None, uid=None, gid=None, timeout=20, protocol=None):
    """Bound the complete process group, including forked helpers and aa-exec."""
    kwargs = dict(text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                  start_new_session=True, env=env)
    if uid is not None:
        kwargs.update(user=uid, group=gid, extra_groups=())
    proc = subprocess.Popen([str(a) for a in argv], **kwargs)
    try:
        stdout, stderr = proc.communicate(timeout=timeout)
    except BaseException:
        # A completed communicate() may have reaped before raising (for
        # example during decoding). Never signal a reusable numeric PGID.
        if proc.returncode is None:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        proc.communicate()
        raise
    print('SECURITY_COMMAND ' + json.dumps(dict(argv=list(map(str, argv)), returncode=proc.returncode,
                                               stdout=stdout, stderr=stderr)), flush=True)
    require(proc.returncode == 0, 'command failed: %s rc=%s stderr=%s' % (argv[0], proc.returncode, stderr))
    if protocol:
        parse_results(stdout, (protocol,), proc.returncode, stderr)
    else:
        require(not re.search(r'(?<![-\w])(ERROR|Traceback|timeout|skip(?:ped|ping)?)(?![-\w])', stdout + '\n' + stderr, re.I),
                'command reported an error despite zero exit status')
    return stdout


def guard(args):
    require(args.expected_guest_hostname and socket.gethostname() == args.expected_guest_hostname,
            'explicit guest hostname does not match')
    require(os.uname().sysname == 'Linux' and os.uname().release == '6.12.0',
            'only the named Linux6.12.0 guest is allowed')
    require(os.getuid() == 0 and os.geteuid() == 0, 'driver requires guest root; probes drop child credentials')
    require(Path('/proc/self/uid_map').read_text().split() == ['0', '0', '4294967295'] and
            Path('/proc/self/gid_map').read_text().split() == ['0', '0', '4294967295'],
            'initial guest user namespace is required')
    require(60000 <= args.uid <= 65000 and 60000 <= args.gid <= 65000,
            'reserve unused UID/GID ranges in 60000..65002')
    for table, base in ((pwd.getpwall(), args.uid), (grp.getgrall(), args.gid)):
        field = 'pw_uid' if table and hasattr(table[0], 'pw_uid') else 'gr_gid'
        require(not any(base <= getattr(entry, field) <= base + 2 for entry in table),
                'reserved child ID range already has an account/group')
    # Do not reuse an anonymous service's numeric credentials either.
    for status in Path('/proc').glob('[0-9]*/status'):
        try:
            text = status.read_text()
        except FileNotFoundError:
            continue
        for key, base in (('Uid', args.uid), ('Gid', args.gid)):
            match = re.search(r'^' + key + r':\s+([0-9 \t]+)$', text, re.M)
            require(match is not None, 'cannot inspect process credentials')
            require(not any(base <= int(n) <= base + 2 for n in match[1].split()),
                    'reserved ID range is used by a guest process')
    require(args.fixture is not None and args.fixture.is_absolute(), 'an absolute Linux fixture path is required')
    helper = args.fixture.resolve(strict=True)
    require(helper.is_file() and os.access(helper, os.X_OK), 'missing executable helper')
    # This mount is deliberately provisioned by the parent, never the host fixture.
    mounts = Path('/proc/self/mountinfo').read_text().splitlines()
    require(any(line.split()[4] == str(SECURITY) and ' - securityfs ' in line for line in mounts),
            'securityfs must already be mounted at /sys/kernel/security')
    return helper


def active(name):
    names = (SECURITY / 'lsm').read_text().strip().split(',')
    require(name in names, name + ' is not in the actual active LSM list: ' + ','.join(names))


def write_once(path, data):
    fd = os.open(path, os.O_WRONLY | os.O_CLOEXEC)
    try:
        require(os.write(fd, data) == len(data), 'short policy/sysctl write: ' + str(path))
    finally:
        os.close(fd)


@contextlib.contextmanager
def yama_policy():
    old = YAMA.read_bytes()
    require(old.strip() in (b'0', b'1'), 'refusing to relax ptrace_scope=2/3 or unknown policy')
    changed = old.strip() != b'1'
    try:
        if changed:
            write_once(YAMA, b'1\n')
        require(YAMA.read_bytes().strip() == b'1', 'ptrace_scope did not become 1')
        yield
    finally:
        current = YAMA.read_bytes()
        require(current.strip() == b'1', 'Yama state changed externally; refusing to overwrite')
        if changed:
            write_once(YAMA, old)
        require(YAMA.read_bytes() == old, 'failed to restore original ptrace_scope')


@contextlib.contextmanager
def safesetid_policy(kind, source, allowed):
    active('safesetid')
    paths = {k: SECURITY / 'safesetid' / (k + '_allowlist_policy') for k in ('uid', 'gid')}
    before = {k: path.read_bytes() for k, path in paths.items()}
    require(all(value == b'' for value in before.values()),
            'refusing to replace any existing SafeSetID policy')
    path = paths[kind]
    payload = ('%d:%d\n%d:%d\n' % (source, allowed, allowed, allowed)).encode()
    attempted = False
    try:
        attempted = True
        write_once(path, payload)
        require(path.read_bytes() == payload, 'SafeSetID policy readback differs')
        yield
    finally:
        if attempted:
            current = path.read_bytes()
            require(current in (payload, b''), 'SafeSetID state changed externally; refusing to overwrite')
            if current == payload:
                write_once(path, b'\0')
            require(path.read_bytes() == b'', 'failed to restore empty SafeSetID policy')
        other = 'gid' if kind == 'uid' else 'uid'
        require(paths[other].read_bytes() == before[other], 'unowned SafeSetID policy changed')


class Fixture:
    def __init__(self, args, helper, directory):
        self.args = args
        self.directory = directory
        self.helper = directory / 'helper'
        shutil.copyfile(helper, self.helper)
        self.helper.chmod(0o755)
        self.env = dict(os.environ, PARITY_SECURITY_DISPOSABLE='1',
                        PARITY_SECURITY_GUEST_HOSTNAME=args.expected_guest_hostname,
                        PARITY_SECURITY_KERNEL_RELEASE='6.12.0',
                        PARITY_SECURITY_TEST_UID=str(args.uid), PARITY_SECURITY_TEST_GID=str(args.gid))
        self.files = [directory / 'file_a', directory / 'file_b']
        self.execs = [directory / 'exec_a', directory / 'exec_b']
        for path in self.files:
            path.write_bytes(b'controlled fixture data\n')
            path.chmod(0o666)
        for path in self.execs:
            shutil.copyfile(self.helper, path)
            path.chmod(0o755)

    def probe(self, mode, *args, user=False, prefix=()):
        return command([*prefix, self.helper, mode, *args], env=self.env,
                       uid=self.args.uid if user else None, gid=self.args.gid if user else None,
                       protocol=mode)

    def landlock(self):
        active('landlock')
        self.probe('landlock', *self.files, self.args.uid, self.args.gid)

    def yama(self):
        active('yama')
        with yama_policy():
            self.probe('yama', self.args.uid, self.args.gid)

    def safesetid_kind(self, kind):
        active('safesetid')
        # Refuse policy before credential setup/control probes, not only before writing.
        for k in ('uid', 'gid'):
            require((SECURITY / 'safesetid' / (k + '_allowlist_policy')).read_bytes() == b'',
                    'SafeSetID control needs initially empty UID and GID policies')
        source = self.args.uid if kind == 'uid' else self.args.gid
        # The C helper deliberately uses the same source UID and GID.
        require(self.args.uid == self.args.gid, 'SafeSetID requires equal reserved source UID/GID')
        for destination in (source + 1, source + 2):
            self.probe('transition', kind, source, destination, 'allow')
        with safesetid_policy(kind, source, source + 1):
            self.probe('transition', kind, source, source + 1, 'allow')
            self.probe('transition', kind, source, source + 2, 'deny')
        # Restoration is also an operation, not merely a policy-file equality assertion.
        self.probe('transition', kind, source, source + 2, 'allow')

    def safesetid(self):
        self.safesetid_kind('uid')
        self.safesetid_kind('gid')

    def apparmor(self):
        active('apparmor')
        parser = shutil.which('apparmor_parser')
        executor = shutil.which('aa-exec')
        require(parser and executor, 'stock apparmor_parser and aa-exec are required')
        feature_root = SECURITY / 'apparmor/features'
        features = {}
        for path in sorted(feature_root.rglob('*')):
            if path.is_file():
                require(len(features) < 256, 'unexpectedly large AppArmor feature ABI')
                data = path.read_bytes()
                require(len(data) <= 8192, 'oversized AppArmor feature ABI entry')
                features[str(path.relative_to(feature_root))] = data.decode('ascii').strip()
        require(features and 'file/mask' in features, 'AppArmor file feature ABI is missing')
        print('SECURITY_APPARMOR_ABI ' + json.dumps(features, sort_keys=True), flush=True)
        profile = 'lkl_parity_' + self.directory.name.replace('-', '_')
        policy = self.directory / 'profile'
        profiles = SECURITY / 'apparmor/profiles'
        require(not any(line.split(' ', 1)[0] == profile for line in profiles.read_text().splitlines()),
                'refusing to replace an existing AppArmor profile')
        self.probe('baseline', *self.files, *self.execs, user=True)
        attempted = False
        try:
            for generation in (0, 1):
                allow, deny = self.files[::1 if generation == 0 else -1]
                execute, blocked = self.execs[::1 if generation == 0 else -1]
                policy.write_text('profile %s {\n' % profile +
                                  '  "%s" mrix,\n' % self.helper +
                                  '  /{,usr/}lib{,32,64}/** mr,\n'
                                  '  /etc/ld.so.cache r,\n'
                                  '  /proc/[0-9]*/attr/current r,\n' +
                                  '  network inet %s,\n' % ('dgram' if generation == 0 else 'stream') +
                                  '  deny network inet %s,\n' % ('stream' if generation == 0 else 'dgram') +
                                  '  "%s" rw,\n' % allow +
                                  '  deny "%s" rw,\n' % deny +
                                  '  "%s" mrix,\n' % execute +
                                  '  deny "%s" x,\n' % blocked + '}\n')
                attempted = True
                # Compile against the guest's actual feature ABI (including network rules), never a parser fallback ABI.
                command([parser, '--skip-cache', '--policy-features', str(feature_root),
                         '--add' if generation == 0 else '--replace', policy], env=self.env)
                self.probe('apparmor', allow, deny, execute, blocked, profile,
                           socket.SOCK_DGRAM if generation == 0 else socket.SOCK_STREAM,
                           user=True, prefix=(executor, '-p', profile, '--'))
        finally:
            if attempted:
                # A parser failure can still have loaded policy. Remove only our unique name.
                present = any(line.split(' ', 1)[0] == profile for line in profiles.read_text().splitlines())
                if present:
                    command([parser, '--skip-cache', '--remove', policy], env=self.env)
                require(not any(line.split(' ', 1)[0] == profile for line in profiles.read_text().splitlines()),
                        'owned AppArmor profile remained after cleanup')


def selected_cases(args):
    names = tuple(args.cases.split(','))
    require(names and all(name in ALL_CASES for name in names), 'unknown or empty requested case')
    require(len(set(names)) == len(names), 'duplicate requested case')
    return names


def clean_detail(exc):
    return ' '.join(str(exc).split())[:1000]


def execute(args, names):
    results = {}
    try:
        helper = guard(args)
        LOCK.mkdir(mode=0o700)  # Never remove another run's lock.
        try:
            with tempfile.TemporaryDirectory(prefix='lkl-parity-security-', dir='/tmp') as temporary:
                directory = Path(temporary)
                directory.chmod(0o755)
                fixture = Fixture(args, helper, directory)
                for name in names:
                    try:
                        getattr(fixture, name)()
                        results[name] = (True, '')
                    except Exception as exc:
                        results[name] = (False, clean_detail(exc))
                        # Unknown cleanup state cannot contaminate the next case.
                        break
        finally:
            LOCK.rmdir()
    except Exception as exc:
        for name in names:
            results.setdefault(name, (False, clean_detail(exc)))
        if results:
            # Cleanup failure after all operations must invalidate the run too.
            results[names[-1]] = (False, clean_detail(exc))
    for name in names:
        ok, detail = results.get(name, (False, 'not run after earlier failure'))
        print('GUESTCHK parity_%s %s%s' % (name, 'PASS' if ok else 'FAIL', (' ' + detail) if detail else ''))
    failures = sum(not results.get(name, (False, ''))[0] for name in names)
    print('GUESTCHK_DONE total=%d fail=%d' % (len(names), failures))
    return int(failures != 0)


def interrupted(signum, _frame):
    raise Failure('interrupted by signal %d' % signum)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cases', default=','.join(DEFAULT_CASES))
    parser.add_argument('--verdict', type=Path)
    parser.add_argument('--exit-status', type=int)
    parser.add_argument('--expected-guest-hostname')
    parser.add_argument('--fixture', type=Path)
    parser.add_argument('--uid', type=int, default=61100)
    parser.add_argument('--gid', type=int, default=61100)
    args = parser.parse_args()
    try:
        names = selected_cases(args)
        if args.verdict:
            require(args.exit_status is not None, '--verdict requires the captured --exit-status')
            parse_results(args.verdict.read_text(), tuple('parity_' + name for name in names), args.exit_status)
            return 0
    except (Failure, OSError) as exc:
        print(str(exc))
        return 1
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, interrupted)
    return execute(args, names)


if __name__ == '__main__':
    raise SystemExit(main())
