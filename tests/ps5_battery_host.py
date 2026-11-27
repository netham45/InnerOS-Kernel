#!/usr/bin/env python3
"""Offline real-Linux battery, grammar/mutant, image and SDK build acceptance."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/ps5core-p3'
STAGE = OUT / 'stage-battery'
DIAG_STAGE = OUT / 'stage-battery-diag'
DIAG2_STAGE = OUT / 'stage-battery-diag2'
DIAG3_STAGE = OUT / 'stage-battery-diag3'
DIAG4_STAGE = OUT / 'stage-battery-diag4'

def run(args, **kwargs):
    r = subprocess.run(args, cwd=ROOT, text=True, capture_output=True, **kwargs)
    if r.returncode:
        print('COMMAND FAILED:', ' '.join(map(str, args)), r.stdout[-3000:], r.stderr[-3000:])
    return r

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def check(cond, msg):
    if not cond:
        raise AssertionError(msg)
    print('ok', msg)

def battery(env_overrides=None, label='host', stage=STAGE):
    scratch = OUT / ('battery-host-' + label)
    tmp = scratch / 'tmp'
    shm = scratch / 'shm'
    for d in (scratch, tmp, shm):
        d.mkdir(parents=True, exist_ok=True)
    sink = scratch / 'fake-kmsg'
    sink.write_bytes(b'')
    env = dict(os.environ, BAT_ROOT=str(stage), BAT_HOST='1', BAT_KMSG=str(sink), BAT_TMP='/tmp',
               TMPDIR='/tmp', PATH=str(stage / 'bin') + ':' + os.environ['PATH'])
    env.update(env_overrides or {})
    script = ('mount --make-rprivate /; mount -t proc proc /proc; '
              'mount --bind "$BAT_SANDBOX_TMP" /tmp; mount --bind "$BAT_SANDBOX_SHM" /dev/shm; '
              'cd "$BAT_ROOT/bat"; '
              'exec /usr/bin/setpriv --bounding-set=-sys_resource -- "$BAT_ROOT/bin/sh" "$BAT_ROOT/bat/run.sh"')
    env.update(BAT_SANDBOX_TMP=str(tmp), BAT_SANDBOX_SHM=str(shm))
    p = run(['nice', '-n', '19', 'unshare', '--user', '--map-root-user', '--pid', '--fork', '--mount',
             'sh', '-ec', script], env=env, timeout=920)
    text = p.stdout
    (scratch / 'stdout.log').write_text(text + p.stderr)
    (scratch / 'kmsg.log').write_bytes(sink.read_bytes())
    check(p.returncode == 0, label + ' sandbox/runner exit=0')
    check(text.count('BAT: BEGIN ') == 1 and text.count('BAT: DONE') == 1, label + ' BEGIN/DONE exactly once')
    lines = re.findall(r'^BAT: ([a-zA-Z0-9_-]+) (PASS|FAIL|SKIP)(?: ([^\n]*))?$', text, re.M)
    summary = re.findall(r'^BAT: SUMMARY pass=(\d+) fail=(\d+) skip=(\d+) total=(\d+)$', text, re.M)
    check(len(summary) == 1, label + ' exactly one summary')
    pa, fa, sk, total = map(int, summary[0])
    check((pa, fa, sk, total) == (sum(v == 'PASS' for _, v, _ in lines),
                                      sum(v == 'FAIL' for _, v, _ in lines),
                                      sum(v == 'SKIP' for _, v, _ in lines), len(lines)), label + ' counters match each case')
    check(len({name for name, _, _ in lines}) == len(lines), label + ' one verdict per test')
    check('BAT: SUMMARY ' in sink.read_text() and 'BAT: DONE' in sink.read_text(), label + ' kmsg receives summary and DONE')
    return lines, (pa, fa, sk, total), text

def image_dynamic_true():
    true = STAGE / 'bin/true'
    elf = run(['readelf', '-lW', str(true)])
    check(elf.returncode == 0 and 'INTERP' in elf.stdout,
          'standalone /bin/true retains PT_INTERP (not a copied BusyBox applet)')
    script = ('mount --make-rprivate /; '
              'mount -t proc proc \"$BAT_ROOT/proc\"; '
              'mount -t tmpfs tmpfs \"$BAT_ROOT/tmp\"; '
              'chroot \"$BAT_ROOT\" /bin/true; '
              'chroot \"$BAT_ROOT\" /bat/bin/exec_txtbsy_leak')
    result = run(['nice', '-n', '19', 'unshare', '--user', '--map-root-user', '--pid', '--fork',
                  '--mount', 'sh', '-ec', script],
                 env=dict(os.environ, BAT_ROOT=str(STAGE)), timeout=60)
    check(result.returncode == 0 and 'exec_txtbsy_leak ok' in result.stdout,
          'image-contained exec_txtbsy_leak copies and execs dynamic /bin/true')


def fixture_sources_match(entries, stage):
    for entry in entries:
        if entry['class'] != 'fixture':
            continue
        name = entry['name']
        source = ROOT / 'fixtures' / (name + '.c')
        if not source.is_file():
            source = ROOT / 'fixtures' / (name + '.S')
        binary = stage / entry['path'].lstrip('/')
        if not source.is_file() or not binary.is_file():
            return False
        if (entry.get('source_sha256') != sha(source) or
                entry['sha256'] != sha(binary)):
            return False
    return True


def affinity_skip_classifier():
    """The unavailable-confinement marker never masks a real fixture failure."""
    source = (ROOT / 'fixtures/ps5/battery/run.sh').read_text()
    helper = source.split('bat_kmod_confinement_skip() {', 1)[1].split('\n}\n', 1)[0]
    command = 'bat_kmod_confinement_skip() {' + helper + '\n}\nbat_kmod_confinement_skip "$1" "$2" "$3"\n'
    checks = ('arch_prctl', 'pthread_cancel', 'busy_sigalrm', 'faults_and_avx')
    marker = '{"fixture":"kmod_threads","check":"cross_cpu_available","skipped":true,"reason":"cpu confinement unavailable on this target"}'
    good = ([f'{{"fixture":"kmod_threads","check":"{name}","ok":true}}' for name in checks] +
            ['{"fixture":"kmod_threads","check":"pthreads_cross_cpu_futex","ok":false}'])
    with tempfile.TemporaryDirectory(prefix='ps5core-affinity-', dir=OUT) as scratch:
        output = Path(scratch) / 'output'
        for label, lines, rc, expected, skip in (
            ('early unavailable confinement', [marker, *good], 1, 0, True),
            ('late cross-CPU failure', [marker, *good, '{"check":"cross_cpu_futex","ok":false}'], 1, 0, False),
            ('unmarked fixture failure', good, 1, 0, False),
            ('missing fixture verdict', [marker, *good[:-1]], 1, 0, False),
            ('another subcheck failed', [marker, *good[:3], '{"check":"faults_and_avx","ok":false}', good[-1]], 1, 0, False),
            ('wrong fixture exit', [marker, *good], 2, 0, False),
            ('mutated expectation', [marker, *good], 1, 99, False),
        ):
            output.write_text('\n'.join(lines) + '\n')
            result = subprocess.run(['sh', '-c', command, 'sh', str(rc), str(expected), str(output)], cwd=ROOT, capture_output=True, text=True)
            check((result.returncode == 0) == skip, 'kmod_threads classifier: ' + label)


def full_main():
    OUT.mkdir(parents=True, exist_ok=True)
    affinity_skip_classifier()
    legacy = {p.name: sha(p) for p in (OUT / 'root.img', OUT / 'root-faults.img', OUT / 'root-spawn.img') if p.exists()}
    build = ['nice', '-n', '19', sys.executable, str(ROOT / 'tools/ps5-p3-rootfs.py'),
             '--init', 'battery', '--image', 'root-battery-hostcheck.img']
    r = run(build, timeout=300); check(r.returncode == 0, 'battery image builds')
    busybox = OUT / 'battery-deps/busybox'
    check(busybox.is_file(), 'static BusyBox downloaded at battery-deps/busybox')
    for name in ('run.sh', 'shell_tests.sh'):
        src = ROOT / 'fixtures/ps5/battery' / name
        p = run([str(busybox), 'sh', '-n', str(src)])
        check(p.returncode == 0, name + ' BusyBox ash -n syntax')
    image = OUT / 'root-battery-hostcheck.img'
    first_sha = sha(image)
    r = run(build, timeout=300); check(r.returncode == 0 and sha(image) == first_sha, 'two images byte-identical')
    check(image.stat().st_size == 192 * 1024 * 1024, 'battery image 192 MiB')
    for name, digest in legacy.items():
        check(sha(OUT / name) == digest, name + ' stays byte-identical')
    if (STAGE / 'bat/bin/exec_txtbsy_leak').exists():
        image_dynamic_true()
    manifest = OUT / 'battery-bin/manifest.json'
    entries = json.loads(manifest.read_text())['entries'] if manifest.is_file() else []
    check(fixture_sources_match(entries, STAGE),
          'every staged fixture binary matches manifest and current source SHA-256')
    fixture = next(e for e in entries if e['class'] == 'fixture')
    stale = [dict(e) for e in entries]
    next(e for e in stale if e['name'] == fixture['name'])['source_sha256'] = '0' * 64
    check(not fixture_sources_match(stale, STAGE),
          'fixture source-hash mutant detects a stale staged binary')
    cases, counts, _ = battery(label='complete')
    expected = {'fork_exec_wait', 'pipes', 'signals', 'threads_futex', 'mmap_cow', 'file_io', 'file_io_ops',
                'proc_sys', 'time', 'misc', 'p3_faults', 'file_remount'} | {entry['name'] for entry in entries}
    check({name for name, _, _ in cases} == expected, 'all twelve built-in cases plus manifest cases recorded')
    check(next((v, detail) for name, v, detail in cases if name == 'file_remount') ==
          ('SKIP', 'host root remount is unsafe'), 'host remount explicitly SKIP with reason')
    check(counts[1] == 0, 'full Linux battery has zero FAIL')
    print('HOST_PASS_LIST', ','.join(name for name, status, _ in cases if status == 'PASS'))
    diag_build = ['nice', '-n', '19', sys.executable, str(ROOT / 'tools/ps5-p3-rootfs.py'),
                  '--init', 'battery', '--battery-diag']
    r = run(diag_build, timeout=300); check(r.returncode == 0, 'diagnostic image builds')
    diag_image = OUT / 'root-battery-diag.img'
    diag_sha = sha(diag_image)
    r = run(diag_build, timeout=300)
    check(r.returncode == 0 and sha(diag_image) == diag_sha, 'two diagnostic images byte-identical')
    diag_cases, diag_counts, _ = battery(label='diagnostic-complete', stage=DIAG_STAGE)
    check(diag_counts == (105, 0, 1, 106), 'full diagnostic Linux battery 106/0 (105 PASS, 1 SKIP)')
    check([name for name, _, _ in diag_cases][-3:-1] ==
          ['linux_signal_frame_diag', 'process_timer_abi_diag'],
          'diagnostic fixtures run after both original cases')
    diag2_build = ['nice', '-n', '19', sys.executable, str(ROOT / 'tools/ps5-p3-rootfs.py'),
                   '--init', 'battery', '--battery-diag2']
    r = run(diag2_build, timeout=300); check(r.returncode == 0, 'second diagnostic image builds')
    diag2_image = OUT / 'root-battery-diag2.img'
    diag2_sha = sha(diag2_image)
    r = run(diag2_build, timeout=300)
    check(r.returncode == 0 and sha(diag2_image) == diag2_sha,
          'two second diagnostic images byte-identical')
    diag2_cases, diag2_counts, _ = battery(label='diagnostic2-complete', stage=DIAG2_STAGE)
    check(diag2_counts == (106, 0, 1, 107), 'second diagnostic Linux battery 107/0 (106 PASS, 1 SKIP)')
    check([name for name, _, _ in diag2_cases][-4:-1] ==
          ['linux_signal_frame_diag', 'process_timer_abi_diag', 'kmod_threads_diag'],
          'all diagnostic fixtures run after their original cases')
    diag2_failed, failed_counts, failed_text = battery(
        {'BAT_ONLY': 'kmod_threads_diag', 'BAT_MUTATE': 'kmod_threads_diag'},
        'diagnostic2-output-forwarding', stage=DIAG2_STAGE)
    check(failed_counts == (0, 1, 0, 1) and diag2_failed[0][0] == 'kmod_threads_diag' and
          sum(line.startswith('BAT: kmod_threads_diag out: ') for line in failed_text.splitlines()) > 8,
          'thread diagnostic failure forwards all diagnostic lines')
    diag3_build = ['nice', '-n', '19', sys.executable, str(ROOT / 'tools/ps5-p3-rootfs.py'),
                   '--init', 'battery', '--battery-diag3']
    previous_images = {name: sha(OUT / name) for name in
                       ('root-battery-diag.img', 'root-battery-diag2.img')}
    r = run(diag3_build, timeout=300); check(r.returncode == 0, 'third diagnostic image builds')
    diag3_image = OUT / 'root-battery-diag3.img'
    diag3_sha = sha(diag3_image)
    r = run(diag3_build, timeout=300)
    check(r.returncode == 0 and sha(diag3_image) == diag3_sha,
          'two third diagnostic images byte-identical')
    check(diag3_sha == 'd1930486c2f4a5ef6a572e249f1538ba314fed857802642656e633c44674ebe9',
          'qualified third diagnostic image remains byte-identical')
    print('DIAG3_SHA256', diag3_sha)
    check(all(sha(OUT / name) == digest for name, digest in previous_images.items()),
          'diagnostic and diagnostic2 images stay byte-identical')
    check('mxcsr_probe|literal|MXP: SUMMARY ok=52 bad=0|' in
          (DIAG3_STAGE / 'bat/manifest.checks').read_text().splitlines(),
          'third diagnostic requires complete MXCSR zero-bad summary')
    diag3_cases, diag3_counts, diag3_text = battery(label='diagnostic3-complete', stage=DIAG3_STAGE)
    check(diag3_counts == (107, 0, 1, 108), 'third diagnostic Linux battery 108/0 (107 PASS, 1 SKIP)')
    check([name for name, _, _ in diag3_cases][-5:-1] ==
          ['linux_signal_frame_diag', 'process_timer_abi_diag', 'kmod_threads_diag', 'mxcsr_probe'],
          'four diagnostic fixtures run after their original cases')
    forwarded = [line for line in diag3_text.splitlines() if line.startswith('BAT: mxcsr_probe out: MXP: ')]
    check(len(forwarded) > 50 and any('MXP: SUMMARY ' in line for line in forwarded),
          'all MXCSR observations forwarded even on PASS')
    mxcsr_failed, mxcsr_counts, mxcsr_text = battery(
        {'BAT_ONLY': 'mxcsr_probe', 'BAT_MUTATE': 'mxcsr_probe'},
        'diagnostic3-output-forwarding', stage=DIAG3_STAGE)
    check(mxcsr_counts == (0, 1, 0, 1) and mxcsr_failed[0][0] == 'mxcsr_probe' and
          len([line for line in mxcsr_text.splitlines()
               if line.startswith('BAT: mxcsr_probe out: MXP: ')]) == len(forwarded),
          'all MXCSR observations forwarded on FAIL')
    diag4_build = ['nice', '-n', '19', sys.executable, str(ROOT / 'tools/ps5-p3-rootfs.py'),
                   '--init', 'battery', '--battery-diag4']
    prior_images = {name: sha(OUT / name) for name in
                    ('root-battery-diag.img', 'root-battery-diag2.img', 'root-battery-diag3.img')}
    r = run(diag4_build, timeout=300); check(r.returncode == 0, 'fourth diagnostic image builds')
    diag4_image = OUT / 'root-battery-diag4.img'
    diag4_sha = sha(diag4_image)
    r = run(diag4_build, timeout=300)
    check(r.returncode == 0 and sha(diag4_image) == diag4_sha,
          'two fourth diagnostic images byte-identical')
    print('DIAG4_SHA256', diag4_sha)
    check(all(sha(OUT / name) == digest for name, digest in prior_images.items()),
          'first three diagnostic images remain byte-identical after diag4')
    check('mxcsr_probe|literal|MXP: SUMMARY ok=68 bad=0|' in
          (DIAG4_STAGE / 'bat/manifest.checks').read_text().splitlines(),
          'fourth diagnostic requires all 68 MXCSR observations')
    diag4_cases, diag4_counts, diag4_text = battery(label='diagnostic4-complete', stage=DIAG4_STAGE)
    check(diag4_counts == (107, 0, 1, 108),
          'fourth diagnostic Linux battery 108/0 (107 PASS, 1 SKIP)')
    check([name for name, _, _ in diag4_cases][-5:-1] ==
          ['linux_signal_frame_diag', 'process_timer_abi_diag', 'kmod_threads_diag', 'mxcsr_probe'],
          'fourth diagnostic includes previous 108 battery ids')
    for n in range(201, 217):
        check(re.search(r'^BAT: mxcsr_probe out: MXP: %d C[1-4]_' % n, diag4_text, re.M)
              is not None, 'raw C event %d forwarded' % n)
    check('BAT: mxcsr_probe out: MXP: SUMMARY ok=68 bad=0' in diag4_text,
          'raw signal events and all 68 MXCSR values forwarded on PASS')
    mutated = 'fork_exec_wait,pipes,signals,threads_futex,mmap_cow'
    cases, counts, _ = battery({'BAT_ONLY': mutated + ',proc_sys', 'BAT_MUTATE': mutated}, 'five-mutants')
    check(counts == (1, 5, 0, 6), 'five deliberately wrong expectations FAIL; later test PASS')
    check([v for _, v, _ in cases] == ['FAIL'] * 5 + ['PASS'], 'mutants continue after each failure')
    cases, counts, _ = battery({'BAT_ONLY': 'pipes,signals', 'BAT_HANG': 'pipes'}, 'hang')
    check(counts == (1, 1, 0, 2) and cases[0] == ('pipes', 'FAIL', 'timeout'), 'hung test becomes FAIL timeout; next PASS')
    app = ROOT / 'build/ps5app/ml-app-battery.elf'
    extra = ('-Icore/include ' + ' '.join(str(ROOT / 'ps5/app' / part) for part in
             ('ps5wl_boot_root.c', 'ps5wl_boot_spawn.c', 'ps5wl_boot_bare.c')))
    r = run(['nice', '-n', '19', str(ROOT / 'ps5/app/build_app.sh'),
             'build/ps5loader-session-loop-core9/src', 'ps5/app/ml_app_battery_probe.c', str(app)],
            env=dict(os.environ, EXTRA=extra), timeout=300)
    check(r.returncode == 0 and app.is_file(), 'Prospero SDK app compile')
    print('APP_SHA256', sha(app), 'IMAGE_SHA256', first_sha, 'EXPECTED_TESTS', len(expected))
    print('PASS')

def light_main():
    """Normal acceptance (no network, no SDK, no prebuilt payload): classifier logic, shell syntax, and that every diagnostic id the host battery knows is wired in
    run.sh and the image builder.  The heavy exploratory run (builds 192 MiB images, downloads BusyBox, runs the whole battery in a user-namespace sandbox, compiles the
    Prospero app) is `PS5_BATTERY_FULL=1 python3 tests/ps5_battery_host.py`."""
    OUT.mkdir(parents=True, exist_ok=True)         # a pristine checkout has no build/ps5core-p3
    affinity_skip_classifier()
    for name in ('run.sh', 'shell_tests.sh'):
        src = ROOT / 'fixtures/ps5/battery' / name
        p = run(['sh', '-n', str(src)])
        check(p.returncode == 0, name + ' sh -n syntax (' + p.stderr.strip()[:80] + ')')
    runner = (ROOT / 'fixtures/ps5/battery/run.sh').read_text()
    builder = (ROOT / 'tools/ps5-p3-rootfs.py').read_text()
    for ident in ('linux_signal_frame_diag', 'process_timer_abi_diag', 'kmod_threads_diag', 'mxcsr_probe'):
        check(ident in runner, ident + ' is handled by run.sh')
        check(ident in builder, ident + ' is staged by tools/ps5-p3-rootfs.py')
        check(any((ROOT / 'fixtures/diag').glob(ident + '.*')) or ident == 'mxcsr_probe' and (ROOT / 'fixtures/diag/mxcsr_probe.c').is_file(), ident + ' fixture source exists')
    print('PASS (light mode: set PS5_BATTERY_FULL=1 for the full host battery)')


def main():
    return full_main() if os.environ.get('PS5_BATTERY_FULL') else light_main()


if __name__ == '__main__':
    sys.exit(main())
