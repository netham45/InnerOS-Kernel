#!/usr/bin/env python3
"""Host execution and numbered wrong-expectation mutations of the MXCSR probe."""
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / 'build/ps5core-p3/mxcsr-probe-host'
SOURCE = ROOT / 'fixtures/diag/mxcsr_probe.c'
FLAGS = ['nice', '-n', '19', 'gcc', '-std=gnu11', '-O1', '-static', '-pthread',
         '-mgeneral-regs-only', '-fno-pie', '-no-pie', '-Wall', '-Wextra', '-Werror',
         '-Wl,--build-id=none,-e,mxp_start']


def trial(label, source, case_c=False):
    path, binary = WORK / (label + '.c'), WORK / label
    path.write_text(source)
    subprocess.run([*FLAGS, *(['-DMXP_CASE_C=1'] if case_c else []),
                    str(path), '-o', str(binary)], check=True,
                   capture_output=True, text=True, timeout=90)
    result = subprocess.run(['nice', '-n', '19', 'unshare', '--user', '--map-root-user',
                             '--pid', '--fork', str(binary)], capture_output=True,
                            text=True, timeout=40)
    (WORK / (label + '.log')).write_text(result.stdout + result.stderr)
    return result


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    source = SOURCE.read_text()
    baseline = trial('host', source)
    assert baseline.returncode == 0, baseline.stdout + baseline.stderr
    lines = baseline.stdout.splitlines()
    assert re.search(r'^MXP: SUMMARY ok=\d+ bad=0$', baseline.stdout, re.M), baseline.stdout
    for n in (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
              16, 17, 18, 19, 20, 21, 22, 23, 24, 26, 27, 29):
        assert any(re.match(r'^MXP: %d ' % n, line) for line in lines), n
        assert any(re.match(r'^MXP: %d ' % (n + 100), line) for line in lines), n + 100
    assert len([line for line in lines if 'handler_entry' in line]) == 12, baseline.stdout
    assert len([line for line in lines if 'handler_modified_after_write' in line]) == 12, baseline.stdout
    assert len([line for line in lines if 'after_sigreturn' in line]) == 12, baseline.stdout
    assert len([line for line in lines if 'fork_child' in line]) == 2, baseline.stdout
    print('HOST PASS: 2 cases, 12 signal deliveries, complete value/event log')

    # Startup code may use XMM0 before main. Exercise that case deterministically
    # while still requiring every field of the original entry image to match.
    clobber = trial('crt_xmm0', source + '''
__attribute__((constructor)) static void crt_xmm0(void)
{
    __asm__ volatile("pcmpeqb %%xmm0, %%xmm0" ::: "memory");
}
''')
    assert clobber.returncode == 0, clobber.stdout + clobber.stderr
    for n, case in ((1, 'A'), (101, 'B')):
        assert (f'MXP: {n} {case}_start mxcsr=0x00001f80 fcw=0x037f '
                f'xmm0={"0" * 32} case={case} process_start_snapshot') in clobber.stdout
    print('HOST PASS: startup XMM0 writes do not change the ELF-entry snapshot')

    # Mutate only one comparison in each event class, never the guest state
    # writer. A/B observations continue and every mutant reports its precise
    # checkpoint plus the observed/wanted values.
    mutants = [
        ('start', 'record((unsigned)(base + 1),', 1),
        ('set', 'record((unsigned)(base + 2),', 2),
        ('syscall', 'record((unsigned)(base + 3),', 3),
        ('yield', 'record((unsigned)(base + 4),', 4),
        ('sleep', 'record((unsigned)(base + 5),', 5),
        ('handler_entry', 'record(n, signal_name, entry,', 6),
        ('handler_write', 'record(n + 1, signal_name, changed,', 7),
        ('sigreturn', 'record((unsigned)(base + step + 2), event, returned,', 8),
        ('worker', 'record((unsigned)(base + 21),', 21),
        ('fork', 'record((unsigned)(base + 27),', 27),
    ]
    for label, anchor, number in mutants:
        assert source.count(anchor) == 1, label
        start = source.index(anchor)
        target = '0x1f80' if label in ('start', 'handler_entry') else (
            '0x1fa0' if label == 'handler_write' else '0x3f80')
        pos = source.index(target, start)
        assert pos < source.index(';', start), label
        altered = source[:pos] + '0x1f81' + source[pos + len(target):]
        result = trial(label, altered)
        assert result.returncode == 1, (label, result.returncode, result.stdout, result.stderr)
        assert re.search(r'^MXP: BAD %d .* mxcsr got=0x(?:00001f80|00001fa0|00003f80) want=0x00001f81$' % number,
                         result.stdout, re.M), (label, result.stdout)
        assert re.search(r'^MXP: SUMMARY ok=\d+ bad=[1-9]\d*$', result.stdout, re.M), label
        assert 'MXP: 129 fork_parent' in result.stdout, label
        print('MUTANT PASS:', label, 'checkpoint', number)
    return_anchor = 'record((unsigned)(base + step + 2), event, returned, 0x3f80,'
    assert source.count(return_anchor) == 1
    for label, step, number in (('raise', 9, 11), ('kill', 12, 14),
                                ('ud2', 15, 17), ('segv', 18, 20),
                                ('worker_tgkill', 22, 24)):
        replacement = return_anchor.replace('0x3f80,',
                                             '(step == %d ? 0x1f81 : 0x3f80),' % step)
        altered = source.replace(return_anchor, replacement)
        result = trial(label, altered)
        assert result.returncode == 1, (label, result.returncode, result.stdout)
        assert re.search(r'^MXP: BAD %d .* mxcsr got=0x00003f80 want=0x00001f81$' % number,
                         result.stdout, re.M), (label, result.stdout)
        print('MUTANT PASS:', label, 'checkpoint', number)
    altered = source.replace(return_anchor, return_anchor.replace(
        '0x3f80,', '(base == 100 ? 0x1f81 : 0x3f80),'))
    result = trial('onstack_sigreturn', altered)
    assert result.returncode == 1 and re.search(
        r'^MXP: BAD 108 tgkill mxcsr got=0x00003f80 want=0x00001f81$', result.stdout, re.M)
    print('MUTANT PASS: onstack_sigreturn checkpoint 108')
    for label, anchor, original, changed, field in (
        ('fcw', 'record(n, signal_name, entry,', '0x037f', '0x017f',
         'fcw got=0x037f want=0x017f'),
        ('xmm0', 'record((unsigned)(base + 2),', 'pattern,', 'zeros,',
         r'xmm0\[0\] got=0x02 want=0x00'),
    ):
        pos = source.index(anchor)
        target = source.index(original, pos)
        assert target < source.index(';', pos)
        altered = source[:target] + changed + source[target + len(original):]
        result = trial(label, altered)
        assert result.returncode == 1 and re.search(
            r'^MXP: BAD %d .* %s$' % (6 if label == 'fcw' else 2, field),
            result.stdout, re.M), (label, result.stdout)
        print('MUTANT PASS:', label)
    extended = trial('case-c-host', source, case_c=True)
    assert extended.returncode == 0, extended.stdout + extended.stderr
    for n in range(201, 217):
        assert re.search(r'^MXP: %d C[1-4]_' % n, extended.stdout, re.M), n
    assert 'MXP: SUMMARY ok=68 bad=0' in extended.stdout
    assert not re.search(r'^MXP: BAD ', extended.stdout, re.M)
    for label, variant, number, anchor, expected in (
        ('c_pre', 1, 201, 'record(n + 1, name, before,', '0x1f80'),
        ('c_entry', 1, 202, 'record(n + 2, name, volatile_state(&c_entry),', '0x1f80'),
        ('c_modified', 1, 203, 'record(n + 3, name, volatile_state(&c_modified),', '0x3f80'),
        ('c1_return', 1, 204, 'record(n + 4, name, returned,', '0x1f80'),
        ('c2_return', 2, 208, 'record(n + 4, name, returned,', '0x1f80'),
        ('c3_return', 3, 212, 'record(n + 4, name, returned,', '0x1f80'),
        ('c4_return', 4, 216, 'record(n + 4, name, returned,', '0x1f80'),
    ):
        assert source.count(anchor) == 1, label
        start = source.index(anchor)
        target = source.index(expected, start)
        assert target < source.index(';', start), label
        altered = (source[:target] + ('(c_mode == %d ? 0x1f81 : %s)' %
                   (variant, expected)) + source[target + len(expected):])
        result = trial(label, altered, case_c=True)
        assert result.returncode == 1, (label, result.returncode, result.stdout)
        assert re.search(r'^MXP: BAD %d C%d_.* mxcsr got=0x(?:00001f80|00003f80) want=0x00001f81$' %
                         (number, variant), result.stdout, re.M), (label, result.stdout)
        assert re.search(r'^MXP: SUMMARY ok=68 bad=[1-9]\d*$', result.stdout, re.M), label
        print('MUTANT PASS:', label, 'checkpoint', number)
    print('HOST PASS: raw C1-C4, 16 observations and 7 numbered mutants')
    print('PASS: 1 Linux host run, %d numbered expectation mutants' % (len(mutants) + 8))


if __name__ == '__main__':
    main()
