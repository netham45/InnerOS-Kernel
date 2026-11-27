#!/usr/bin/env python3
"""Host-qualify the static thread diagnostic and one fault per failure class."""
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'fixtures/diag/kmod_threads_diag.c'
WORK = ROOT / 'build/ps5core-kmod-diag-host'
FLAGS = ['nice', '-n', '19', 'gcc', '-std=gnu11', '-O2', '-static', '-pthread',
         '-fno-pie', '-no-pie', '-mavx2', '-Wall', '-Wextra']


def compile_and_run(label, text):
    source = WORK / (label + '.c')
    executable = WORK / label
    source.write_text(text)
    subprocess.run([*FLAGS, str(source), '-o', str(executable)], check=True,
                   capture_output=True, text=True, timeout=90)
    run = subprocess.run(['nice', '-n', '19', 'unshare', '--user', '--map-root-user',
                          '--pid', '--fork', str(executable)], capture_output=True,
                         text=True, timeout=65)
    (WORK / (label + '.log')).write_text(run.stdout + run.stderr)
    return run


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    original = SOURCE.read_text()
    host = compile_and_run('host', original)
    assert host.returncode == 0, host.stdout + host.stderr
    assert '"fixture":"kmod_threads_diag","event":"selftest","ok":true' in host.stdout
    assert all(re.search(r'DIAG: kmod_threads step %d ' % step, host.stdout)
               for step in (1, 2, 3, 4, 5, 6, 7, 8, 11, 18, 27))
    mask_words = re.findall(r'^DIAG: kmod_threads step 2 allowed_mask_word rc=(\d+) '
                            r'errno=0 got=(?:0x)?[0-9a-f]+ count=(\d+)$', host.stdout, re.M)
    assert [int(index) for index, _ in mask_words] == list(range(16)), mask_words
    assert len({int(count) for _, count in mask_words}) == 1 and int(mask_words[0][1]) >= 2
    print('HOST PASS: static diagnostic exit=0; affinity, pins, worker and CPU checkpoints present')
    mutants = [
        ('getaffinity', 'sched_getaffinity(0, sizeof(allowed), &allowed)',
         'sched_getaffinity(0, 0, &allowed)', 1, r'rc=-1 errno=22'),
        ('cpu_selection', 'if (cpu_b < 0) {', 'if (cpu_b >= 0) {', 3, r'selected_cpu_a_and_b'),
        ('sigaction', 'sigaction(SIGUSR1, &action, NULL);',
         'sigaction(0, &action, NULL);', 4, r'rc=-1 errno=22'),
        ('main_pin', 'if (!native_control && !pin(cpu_a)) return false;',
         'if (!native_control && !pin(CPU_SETSIZE - 1)) return false;', 5, r'pin_setaffinity cpu rc=-1'),
        ('pthread_create', 'int create_rc = pthread_create(&thread, NULL, ping_worker, NULL);',
         'int create_rc = EAGAIN;', 8, r'pthread_create rc=11'),
        ('worker_pin', 'native_control || pin(cpu_b)',
         'native_control || pin(CPU_SETSIZE - 1)', 7, r'worker_pin want rc=0'),
        ('worker_tls', 'current_physical != physical_b || tls_cookie != 0x2222)',
         'current_physical != physical_b || tls_cookie != 0x1111)', 14, r'worker_cpu_or_tls round'),
        ('main_tls', 'tls_cookie != 0x1111 || tls_signals != 0)',
         'tls_cookie != 0x2222 || tls_signals != 0)', 25, r'main_cpu_or_tls round'),
        ('distinct_physical_cpu', 'bool distinct_physical = physical_a != physical_b;',
         'bool distinct_physical = physical_a == physical_b;', 27, r'final_signals_worker_distinct'),
    ]
    for label, before, after, step, extra in mutants:
        assert original.count(before) == 1, (label, original.count(before))
        result = compile_and_run(label, original.replace(before, after))
        assert result.returncode == 1, (label, result.returncode, result.stdout, result.stderr)
        line = next((s for s in result.stdout.splitlines()
                     if s.startswith('DIAG: kmod_threads step %d ' % step) and
                     re.search(extra, s)), None)
        assert line is not None, (label, step, result.stdout)
        assert '"event":"selftest","ok":false' in result.stdout, (label, result.stdout)
        print('MUTANT PASS:', label, 'step', step)
    print('PASS: 1 static host success, %d independent numbered mutants' % len(mutants))

if __name__ == '__main__':
    main()
