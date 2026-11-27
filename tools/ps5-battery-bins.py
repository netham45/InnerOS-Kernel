#!/usr/bin/env python3
"""Build and host-qualify static Linux ABI battery binaries, without creating an image.

LTP recipe: copy the unmodified ltp-20260930 source to build/ps5core-p3/ltp-build,
run its shipped ./configure --prefix=<copy>/installed CFLAGS='-O2 -static'
LDFLAGS='-static', then make -C lib and make -C each selected
 testcases/kernel/syscalls/<family> <case> (not the whole LTP suite).
Every case runs directly on Linux with TMPDIR/LTP_TMPDIR set to a writable scratch
folder; only exit=0 with >=1 TPASS and zero TFAIL/TBROK/TCONF/TWARN is accepted.
The source copy and host run logs live below build/ps5core-p3; only accepted,
stripped static ELFs enter battery-bin. --check never compiles or runs cases.
"""
import argparse
import hashlib
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / 'build/ps5core-p3'
OUT = WORK / 'battery-bin'
SOURCE = ROOT / 'build/ltp-20260930-ia32exec-source'
COPY = WORK / 'ltp-build'
LOGDIR = WORK / 'host-logs' / (datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ') + '-' + str(os.getpid()))
# Existing FreeBSD-tier and quartet Linux-ABI tests. Guest argv are exact host argv.
FIXTURES = {
    'kmod_threads': ([], 25), 'kmod_fork_provenance': ([], 40),
    'kmod_mm_revoke': ([], 35), 'reap_exit': ([], 35),
    'quartet_probe': ([], 30), 'cow_stress': (['4:2', '4', '0', '1024'], 20),
    'fork_race': (['300', '4'], 30), 'fault_loop': (['3'], 10),
    'guard_grow': (['2', '3'], 12), 'file_map': (['200', '2'], 25),
    'futex_mmap_race': (['3', '2', '1', '1'], 12),
    'exec_threads': (['1', '2'], 25), 'exec_fsbase': (['-w', '1', '-n', '30', '-l', '1', '-d', '0'], 30),
    'exec_noexec': ([], 20), 'exec_txtbsy': ([], 20),
    'exec_txtbsy_leak': ([], 20), 'fpu_clone': (['2', '3'], 12),
    'gsbase_probe': (['3', '2'], 12), 'gs_stress': (['2', '3'], 12),
    'signal_race': (['3'], 12),
    'mm_semantics_probe': ([], 20), 'zero_fill': ([], 20),
    'clone_try': (['12'], 20), 'sigctx_probe': ([], 20),
}
ASM_FIXTURES = {
    'hello': ([], 5),
    'linux_signal_frame': ([], 15),
    'process_timer_abi': ([], 20),
    'ext_user_lifecycle': (['/bat/bin/hello'], 20),
}
FIXTURE_MARKERS = {
    'kmod_threads': ['"event":"selftest","ok":true'],
    'kmod_fork_provenance': ['"check":"result","ok":true'],
    'kmod_mm_revoke': ['"check":"result","ok":true'],
    'reap_exit': ['"check":"result","ok":true'],
    'quartet_probe': ['quartet_probe: PASSED (0 failures)'],
    'cow_stress': ['COWSTRESS RESULT pass'],
    'fork_race': ['fork_race ok'],
    'guard_grow': ['PASSED'], 'file_map': ['file_map ok'],
    'exec_threads': ['"exited":1,"status":0'],
    'exec_fsbase': ['\nOK\n'],
    'exec_noexec': ['exec_noexec ok'],
    'exec_txtbsy': ['exec_txtbsy ok'],
    'exec_txtbsy_leak': ['exec_txtbsy_leak ok'],
    'fpu_clone': ['fpu_clone ok'],
    'gsbase_probe': ['GSBASE_RESULT PASS'],
    'gs_stress': ['PASSED'],
    'signal_race': ['"event":"done"', '"ok":true'],
    'mm_semantics_probe': ['MMSEM_RESULT PASS'],
    'zero_fill': ['zero_fill ok'],
    'sigctx_probe': ['SIGCTX_RESULT PASS'],
    'linux_signal_frame': ['"event":"selftest","ok":true'],
    'hello': ['hello\n'],
    'ext_user_lifecycle': ['hello\n'],
}
FIXTURE_JSON = {
    'clone_try': {'thread_fail': 0, 'fork_fail': 0, 'thread_ok': 12, 'fork_ok': 12},
    'futex_mmap_race': {'futex_ops': '>0', 'map_ops': '>0', 'fault_ops': '>0'},
}
# Explicit candidate list: no root-only device/filesystem/cgroup/network/ptrace tests.
# Compile and host-execute each; any failed/config-only case is recorded but NOT staged.
CASES = '''fork01 fork02 clone01 vfork01 wait401 waitpid01 waitpid02
execve01 pipe01 pipe02 pipe2_01 dup01 dup02 dup201 dup202 dup3_01
fcntl01 fcntl02 kill01 sigaction01 sigaction02 sigprocmask01
sigaltstack01 sigsuspend01 rt_sigaction01 rt_sigprocmask01
nanosleep01 nanosleep02 clock_gettime01 gettimeofday01
mmap01 mmap02 munmap01 mprotect01 mprotect02 mremap01 madvise01 madvise02 brk01
read01 read02 write01 write02 pread01 pwrite01 lseek01 lseek02
ftruncate01 fsync01 open01 open02 openat01 close01 close02
stat01 stat02 fstat01 fstat02 lstat01 rename01 unlink01 unlink05 link01 link02 symlink01
mkdir01 rmdir01 getdents01 futex_wait01 futex_wake01
futex_wait02 futex_wake02 eventfd01 timerfd01 epoll01 epoll_ctl01 epoll_wait01
poll01 select01 getpid01 gettid01 uname01 getrlimit01 prctl01'''.split()
LTP_RE = re.compile(r'\b(TPASS|TFAIL|TBROK|TCONF|TWARN)\s*:') 

def fixture_source(name):
    if name in ASM_FIXTURES:
        return ROOT / 'fixtures' / (name + '.S')
    if name in FIXTURES:
        return ROOT / 'fixtures' / (name + '.c')
    return None


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd, *, cwd=ROOT, timeout=180, env=None, log=None, isolated=False):
    command = list(map(str, cmd))
    if isolated:
        scratch = str(WORK / 'host-tmp')
        command = ['bwrap', '--ro-bind', '/', '/', '--dev-bind', '/dev', '/dev',
                   '--bind', scratch, scratch, '--bind', scratch, '/tmp',
                   '--bind', scratch, '/dev/shm', '--', *command]
    try:
        proc = subprocess.run(['nice', '-n', '19', *command], cwd=cwd,
                              capture_output=True, text=True, errors='replace',
                              timeout=timeout, env=env)
        result = dict(exit_code=proc.returncode, stdout=proc.stdout,
                      stderr=proc.stderr, timed_out=False)
    except subprocess.TimeoutExpired as error:
        result = dict(exit_code=None, stdout=(error.stdout or b'').decode('utf8', 'replace'),
                      stderr=(error.stderr or b'').decode('utf8', 'replace'), timed_out=True)
    if log:
        log.parent.mkdir(parents=True, exist_ok=True)
        log.write_text(json.dumps(dict(command=list(map(str,cmd)), **result), indent=2) + '\n')
    return result


def static_elf(path):
    result = subprocess.run(['readelf', '-l', str(path)], capture_output=True, text=True)
    kind = subprocess.run(['file', '-b', str(path)], capture_output=True, text=True)
    return (result.returncode == 0 and kind.returncode == 0 and
            'ELF 64-bit LSB executable, x86-64' in kind.stdout and
            'INTERP' not in result.stdout and 'DYNAMIC' not in result.stdout)


def check():
    manifest = json.loads((OUT / 'manifest.json').read_text())
    assert manifest['schema_version'] == 1
    entries = manifest['entries']
    names = set()
    for entry in entries:
        assert entry['name'] not in names and entry['host_pass'] is True
        names.add(entry['name'])
        assert entry['class'] in ('fixture', 'ltp', 'shell') and entry['expect_exit'] == 0
        assert entry['path'].startswith('/bat/bin/') and '/' not in entry['name']
        path = OUT / entry['path'].removeprefix('/bat/')
        assert path.is_file() and os.access(path, os.X_OK), path
        assert sha(path) == entry['sha256'] and path.stat().st_size == entry['size_bytes'], path
        assert static_elf(path), path
        assert entry['host']['exit_code'] == 0 and not entry['host']['timed_out']
        if entry['class'] == 'fixture':
            source = fixture_source(entry['name'])
            assert source is not None and source.is_file(), entry['name']
            assert entry.get('source_sha256') == sha(source), source
        if entry['class'] == 'ltp':
            counts = entry['host']['counts']
            assert counts['TPASS'] and all(counts[k] == 0 for k in ('TFAIL', 'TBROK', 'TCONF', 'TWARN'))
            assert entry['expect_ltp'] == {'min_passed': 1, 'failed': 0, 'broken': 0,
                                           'skipped': 0, 'warnings': 0}
        else:
            assert entry['expect_stdout'] == FIXTURE_MARKERS.get(entry['name'], [])
            assert entry['expect_json'] == FIXTURE_JSON.get(entry['name'], {})
            observed = entry['host']['json_observed']
            for key, value in entry['expect_json'].items():
                assert key in observed and (observed[key] > 0 if value == '>0' else observed[key] == value)
    for helper in manifest.get('companions', []):
        assert helper['name'] == 'execve01_child' and helper['path'] == '/bat/bin/execve01_child'
        path = OUT / helper['path'].removeprefix('/bat/')
        assert path.is_file() and os.access(path, os.X_OK) and static_elf(path)
        assert sha(path) == helper['sha256'] and path.stat().st_size == helper['size_bytes']
    assert {p.name for p in (OUT / 'bin').iterdir()} == names | {
        helper['name'] for helper in manifest.get('companions', [])
    }
    size = sum((OUT / e['path'].removeprefix('/bat/')).stat().st_size
               for e in entries + manifest.get('companions', []))
    assert size == manifest['payload_bytes']
    print(f'CHECK PASS entries={len(entries)} payload_bytes={size} sha256={sha(OUT / "manifest.json")}')


def fixture_verdict(name, text):
    markers = FIXTURE_MARKERS.get(name, [])
    if any(marker not in text for marker in markers):
        return False, {}
    expected = FIXTURE_JSON.get(name, {})
    if not expected:
        return True, {}
    try:
        rows = [json.loads(line) for line in text.splitlines() if line.startswith('{')]
        observed = next(row for row in reversed(rows) if all(key in row for key in expected))
    except (ValueError, StopIteration):
        return False, {}
    for key, value in expected.items():
        if value == '>0':
            if not isinstance(observed[key], int) or observed[key] <= 0:
                return False, observed
        elif observed[key] != value:
            return False, observed
    return True, {key: observed[key] for key in expected}


def stage(name, source, klass, argv, timeout, host, entries):
    dest = OUT / 'bin' / name
    shutil.copy2(source, dest)
    subprocess.run(['strip', '--strip-all', str(dest)], check=True)
    if not static_elf(dest):
        dest.unlink()
        raise RuntimeError(f'not static x86-64 ELF: {source}')
    needs = ['proc', 'tmp', 'ext4', 'shm'] if klass == 'ltp' else ['proc', 'tmp']
    if name in ('exec_noexec', 'exec_txtbsy_leak'):
        needs.append('shell')
    entries.append(dict(name=name, path='/bat/bin/' + name, argv=argv,
                        timeout_s=timeout, expect_exit=0, **{'class': klass},
                        needs=needs,
                        notes='Host Linux direct execution; positive LTP PASS and zero failures/skips required' if klass == 'ltp' else
                        'Host Linux direct execution; exit=0 plus fixture markers/counters',
                        host_pass=True, sha256=sha(dest), size_bytes=dest.stat().st_size,
                        **({'source_sha256': sha(fixture_source(name))} if klass == 'fixture' else {}),
                        host=host,
                        **({'expect_ltp': {'min_passed': 1, 'failed': 0, 'broken': 0,
                                           'skipped': 0, 'warnings': 0}} if klass == 'ltp' else
                           {'expect_stdout': FIXTURE_MARKERS.get(name, []),
                            'expect_json': FIXTURE_JSON.get(name, {})})))


def fixture_build(entries, dropped, only=None):
    for name, (argv, timeout) in FIXTURES.items():
        if only is not None and name != only:
            continue
        src = ROOT / 'fixtures' / (name + '.c')
        if not src.is_file():
            dropped.append(dict(name=name, reason='source absent'))
            continue
        candidate = WORK / 'fixture-build' / name
        candidate.parent.mkdir(parents=True, exist_ok=True)
        cmd = (['gcc', '-std=gnu11', '-O2', '-static', '-pthread', '-fno-pie', '-no-pie',
                '-Wall', '-Wextra'] + (['-mavx2'] if name == 'kmod_threads' else []) +
               [str(src), '-o', str(candidate)])
        build = run(cmd, timeout=180, log=LOGDIR / f'fixture-{name}-build.json')
        if build['exit_code'] != 0:
            dropped.append(dict(name=name, reason='compile failed', detail=build['stderr'][-400:]))
            continue
        env = os.environ.copy()
        env['TMPDIR'] = str(WORK / 'host-tmp')
        host = run([str(candidate), *argv], timeout=timeout, env=env, isolated=True,
                   log=LOGDIR / f'fixture-{name}-run.json')
        text = host['stdout'] + host['stderr']
        # Numeric exit alone is insufficient when forked children's test failures are swallowed.
        failed = bool(re.search(r'(?i)(?:"ok"\s*:\s*false|\bFAIL(?:ED)?\b|"result"\s*:\s*"TIMEOUT")', text))
        verdict, observed = fixture_verdict(name, text)
        if host['exit_code'] != 0 or host['timed_out'] or failed or not verdict or (not text.strip() and name != 'fault_loop'):
            dropped.append(dict(name=name, reason='host nonpass', exit_code=host['exit_code'],
                                timed_out=host['timed_out'], marker=text[-220:]))
            continue
        host['markers'] = text.strip().splitlines()[-3:] or ['silent exit 0']
        host['json_observed'] = observed
        host.pop('stdout'); host.pop('stderr')
        stage(name, candidate, 'fixture', argv, timeout, host, entries)
        print('fixture', name, 'PASS', host['markers'][-1], flush=True)
    for name, (argv, timeout) in ASM_FIXTURES.items():
        if only is not None and name != only:
            continue
        src = ROOT / 'fixtures' / (name + '.S')
        candidate = WORK / 'fixture-build' / name
        build = run(['gcc', '-static', '-nostdlib', '-no-pie', '-Wl,-e,_start',
                     '-Wl,-z,noexecstack', str(src), '-o', str(candidate)],
                    timeout=100, log=LOGDIR / f'fixture-{name}-build.json')
        if build['exit_code'] != 0:
            dropped.append(dict(name=name, reason='assembly compile failed', detail=build['stderr'][-400:]))
            continue
        host_argv = [str(WORK / 'fixture-build' / 'hello') if arg == '/bat/bin/hello' else arg for arg in argv]
        host = run([str(candidate), *host_argv], timeout=timeout, isolated=True,
                   log=LOGDIR / f'fixture-{name}-run.json')
        text = host['stdout'] + host['stderr']
        verdict, observed = fixture_verdict(name, text)
        if host['exit_code'] != 0 or host['timed_out'] or not verdict or (name not in ('ext_user_lifecycle', 'process_timer_abi') and not text.strip()):
            dropped.append(dict(name=name, reason='assembly host nonpass', exit_code=host['exit_code'],
                                timed_out=host['timed_out'], marker=text[-220:]))
            continue
        host['markers'] = text.strip().splitlines()[-3:] or ['silent exit 0']
        host['json_observed'] = observed
        host.pop('stdout'); host.pop('stderr')
        stage(name, candidate, 'fixture', argv, timeout, host, entries)
        print('fixture', name, 'PASS', host['markers'], flush=True)


def prepare_ltp():
    if not COPY.exists():
        shutil.copytree(SOURCE, COPY, ignore=shutil.ignore_patterns('.git', '*.o', '*.a', 'autom4te.cache', '__pycache__'))
    config = COPY / 'include/mk/config.mk'
    if not config.is_file():
        result = run(['./configure', '--prefix=' + str(COPY / 'installed'), 'CFLAGS=-O2 -static',
                      'LDFLAGS=-static'], cwd=COPY, timeout=240,
                     log=LOGDIR / 'ltp-configure.json')
        if result['exit_code'] != 0:
            raise RuntimeError('LTP configure failed: ' + result['stderr'][-1200:])
    lib = COPY / 'lib/libltp.a'
    if not lib.exists():
        result = run(['make', '-C', 'lib', '-j2'], cwd=COPY, timeout=400,
                     log=LOGDIR / 'ltp-library.json')
        if result['exit_code'] != 0:
            raise RuntimeError('LTP static library failed: ' + result['stderr'][-1200:])


def ltp_build(entries, dropped, companions):
    prepare_ltp()
    root = COPY / 'testcases/kernel/syscalls'
    for name in CASES:
        family = next((p for p in root.iterdir() if p.is_dir() and (p / (name + '.c')).exists()), None)
        if family is None:
            dropped.append(dict(name=name, reason='LTP source absent'))
            continue
        source = family / (name + '.c')
        # Reject tests requiring privileges, mounts, device nodes, or external helpers up front.
        text = source.read_text(errors='replace')
        if re.search(r'\.needs_root\s*=\s*1|\.needs_device\s*=\s*1|\.format_device\s*=\s*1|\.mount_device\s*=\s*1|\.all_filesystems\s*=\s*1|\.needs_hugetlbfs\s*=\s*1|\.needs_cgroup_ctrls\s*=|\.needs_cmds\s*=', text):
            dropped.append(dict(name=name, reason='root/device/mount/external helper source requirement'))
            continue
        if name == 'execve01':
            helper_build = run(['make', '-C', str(family), 'execve01_child'], cwd=COPY,
                               timeout=180, log=LOGDIR / 'ltp-execve01_child-build.json')
            helper = family / 'execve01_child'
            if helper_build['exit_code'] != 0 or not helper.exists() or not static_elf(helper):
                dropped.append(dict(name=name, reason='execve01 static companion build failed',
                                    detail=helper_build['stderr'][-350:]))
                continue
        built = run(['make', '-C', str(family), name], cwd=COPY, timeout=180,
                    log=LOGDIR / f'ltp-{name}-build.json')
        binary = family / name
        if built['exit_code'] != 0 or not binary.exists() or not static_elf(binary):
            dropped.append(dict(name=name, reason='compile or static ELF failed', detail=built['stderr'][-350:]))
            continue
        env = os.environ.copy()
        env.update(TMPDIR=str(WORK / 'host-tmp'), LTP_TMPDIR=str(WORK / 'host-tmp'))
        if name == 'execve01':
            env['PATH'] = str(family) + ':' + env.get('PATH', '/usr/bin:/bin')
        host = run([str(binary)], cwd=WORK / 'host-tmp', timeout=30, env=env,
                   isolated=True, log=LOGDIR / f'ltp-{name}-run.json')
        text = host['stdout'] + host['stderr']
        counts = {key: 0 for key in ('TPASS', 'TFAIL', 'TBROK', 'TCONF', 'TWARN')}
        for match in LTP_RE.finditer(text):
            counts[match.group(1)] += 1
        if host['exit_code'] != 0 or host['timed_out'] or not counts['TPASS'] or any(counts[k] for k in ('TFAIL', 'TBROK', 'TCONF', 'TWARN')):
            dropped.append(dict(name=name, reason='host nonpass', exit_code=host['exit_code'],
                                counts=counts, marker=text[-250:]))
            continue
        host['counts'] = counts
        host['summary'] = text[text.rfind('Summary:'):][-450:] if 'Summary:' in text else ''
        host.pop('stdout'); host.pop('stderr')
        stage(name, binary, 'ltp', [], 35, host, entries)
        if name == 'execve01':
            companion = OUT / 'bin/execve01_child'
            shutil.copy2(helper, companion)
            subprocess.run(['strip', '--strip-all', str(companion)], check=True)
            assert static_elf(companion)
            companions.append(dict(name='execve01_child', path='/bat/bin/execve01_child',
                                   sha256=sha(companion), size_bytes=companion.stat().st_size))
        print('ltp', name, 'PASS', counts, flush=True)


def refresh_fixture(name):
    if name not in FIXTURES:
        raise ValueError('only a C fixture can be refreshed without rebuilding LTP')
    document = json.loads((OUT / 'manifest.json').read_text())
    current = next((entry for entry in document['entries'] if entry['name'] == name), None)
    if current is None or current['class'] != 'fixture':
        raise ValueError('fixture absent from manifest: ' + name)
    (OUT / 'bin').mkdir(parents=True, exist_ok=True)
    (WORK / 'host-tmp').mkdir(parents=True, exist_ok=True)
    accepted, dropped = [], []
    fixture_build(accepted, dropped, only=name)
    if dropped or len(accepted) != 1:
        raise RuntimeError('fixture refresh failed: ' + str(dropped))
    for entry in document['entries']:
        if entry['name'] == name:
            entry.update(accepted[0])
        elif entry['class'] == 'fixture':
            source = fixture_source(entry['name'])
            if source is None or not source.is_file():
                raise ValueError('unavailable fixture source: ' + entry['name'])
            binary = OUT / entry['path'].removeprefix('/bat/')
            if source.stat().st_mtime > binary.stat().st_mtime:
                raise ValueError('another fixture source is newer than staged binary: ' + entry['name'])
            entry['source_sha256'] = sha(source)
    document['payload_bytes'] = sum(e['size_bytes'] for e in document['entries'] + document.get('companions', []))
    document['host_log_dir'] = str(LOGDIR.relative_to(ROOT))
    (OUT / 'manifest.json').write_text(json.dumps(document, indent=2, sort_keys=True) + '\n')
    check()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='validate manifest hashes and static ELFs; do not build/run')
    parser.add_argument('--refresh-fixture', metavar='NAME',
                        help='rebuild and host-qualify one C fixture; retain LTP binaries')
    args = parser.parse_args()
    if args.check:
        check()
        return
    if args.refresh_fixture:
        refresh_fixture(args.refresh_fixture)
        return
    (OUT / 'bin').mkdir(parents=True, exist_ok=True)
    (WORK / 'host-tmp').mkdir(parents=True, exist_ok=True)
    entries, dropped, companions = [], [], []
    fixture_build(entries, dropped)
    ltp_build(entries, dropped, companions)
    # Remove stale binaries from previous runs only in this tool's own output folder.
    accepted = {e['name'] for e in entries + companions}
    for stale in (OUT / 'bin').iterdir():
        if stale.name not in accepted:
            stale.unlink()
    entries.sort(key=lambda e: (e['class'], e['name']))
    manifest = dict(schema_version=1, entries=entries, companions=companions,
                    payload_bytes=sum(e['size_bytes'] for e in entries + companions),
                    host_platform=os.uname().sysname + ' ' + os.uname().release,
                    ltp_source=str(SOURCE.relative_to(ROOT)),
                    host_log_dir=str(LOGDIR.relative_to(ROOT)))
    (OUT / 'manifest.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
    (WORK / 'battery-dropped.json').write_text(json.dumps(dropped, indent=2, sort_keys=True) + '\n')
    (LOGDIR / 'battery-dropped.json').write_text(json.dumps(dropped, indent=2, sort_keys=True) + '\n')
    check()
    print(f'PASS fixture={sum(e["class"] == "fixture" for e in entries)} '
          f'ltp={sum(e["class"] == "ltp" for e in entries)} dropped={len(dropped)}', flush=True)


if __name__ == '__main__':
    main()
