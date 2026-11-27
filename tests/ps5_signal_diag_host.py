#!/usr/bin/env python3
"""Build both raw-syscall diagnostic fixtures and kill representative assertion mutants.

All test ELFs execute inside the same read-only bwrap sandbox used by
ps5-battery-bins.py; scratch is confined to build/ps5core-p3/diag-mutants.
"""
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / 'build/ps5core-p3/diag-mutants'
SOURCE = ROOT / 'fixtures/diag'
# (assertion class, exact source instruction, mutated instruction, failure edge)
MUTANTS = {
    'linux_signal_frame': [
        ('setup syscall', 'mov $131, %eax              /* sigaltstack */',
         'mov $132, %eax              /* sigaltstack */', 'jne'),
        ('handler stack alignment', 'cmp $8, %eax', 'cmp $0, %eax', 'jne'),
        ('tgkill siginfo code', 'cmpl $-6, 8(%rsi)', 'cmpl $-5, 8(%rsi)', 'jne'),
        ('frame signal mask', 'cmpq $INITIAL_MASK, 296(%rdx)',
         'cmpq $0x400, 296(%rdx)', 'jne'),
        ('restored GPR', 'cmp %rax, %r12', 'cmp %rax, %r13', 'jne'),
        ('restored SSE/MXCSR', 'cmpl $0x1f80, observed_mxcsr(%rip)',
         'cmpl $0x1f81, observed_mxcsr(%rip)', 'jne'),
        ('fault trap number', 'cmpq $6, 200(%rdx)', 'cmpq $7, 200(%rdx)', 'jne'),
    ],
    'process_timer_abi': [
        ('alarm siginfo code', 'cmpl $128, 8(%rsi)', 'cmpl $127, 8(%rsi)', 'jne'),
        ('handler blocked mask', 'cmpq $76288, observed_mask(%rip)',
         'cmpq $76289, observed_mask(%rip)', 'jne'),
        ('read interrupted EINTR', 'cmp $-4, %rax               /* Real interrupted read, no SA_RESTART. */',
         'cmp $-5, %rax               /* Real interrupted read, no SA_RESTART. */', 'jne'),
        ('read CF', '    stc\n    pushfq', '    clc\n    pushfq', 'jnc'),
        ('restored R11', 'cmp saved_flags(%rip), %r11', 'cmp $0, %r11', 'jne'),
        ('restored RFLAGS', 'cmp returned_flags(%rip), %rax', 'cmp $0, %rax', 'jne'),
        ('restored RCX', 'cmp %rax, %rcx', 'cmp $0, %rcx', 'jne'),
        ('restored RSP', 'cmp saved_sp(%rip), %rsp', 'cmp $0, %rsp', 'jne'),
        ('restored callee GPR', 'cmp $0x12345678, %rbx',
         'cmp $0x12345679, %rbx', 'jne'),
        ('restored mask', 'cmpq $66048, observed_mask(%rip)',
         'cmpq $66049, observed_mask(%rip)', 'jne'),
    ],
}


def build(source, dest, observed=False):
    cmd = ['nice', '-n', '19', 'gcc', '-static', '-nostdlib', '-no-pie',
           *(['-DMXP_OBSERVED_HEX=1'] if observed else []),
           '-Wl,-e,_start', '-Wl,-z,noexecstack', '-I' + str(SOURCE),
           str(source), '-o', str(dest)]
    result = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    assert result.returncode == 0, (cmd, result.stderr)


def run(exe):
    scratch = ROOT / 'build/ps5core-p3/host-tmp'
    scratch.mkdir(parents=True, exist_ok=True)
    cmd = ['nice', '-n', '19', 'bwrap', '--ro-bind', '/', '/',
           '--dev-bind', '/dev', '/dev', '--bind', str(scratch), str(scratch),
           '--bind', str(scratch), '/tmp', '--bind', str(scratch), '/dev/shm',
           '--', str(exe)]
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=30)


def check_full_failure_output():
    """The battery reporter must forward every diagnostic line, not its first four."""
    import os

    stage = WORK / 'noisy-root'
    case = stage / 'bat'
    binary = case / 'bin/linux_signal_frame_diag'
    binary.parent.mkdir(parents=True, exist_ok=True)
    binary.write_text('#!/bin/sh\nfor n in 1 2 3 4 5 6 7; do echo "DIAG: sentinel $n"; done\nexit 101\n')
    binary.chmod(0o755)
    (case / 'manifest.list').write_text(
        'linux_signal_frame_diag|fixture|5|0|/bat/bin/linux_signal_frame_diag\n')
    (case / 'manifest.sha256').write_text('synthetic-output-test\n')
    runner = case / 'run.sh'
    if not runner.exists():
        runner.symlink_to(ROOT / 'fixtures/ps5/battery/run.sh')
    sink = stage / 'kmsg'
    sink.write_text('')
    env = dict(os.environ, BAT_ROOT=str(stage), BAT_ONLY='linux_signal_frame_diag',
               BAT_TMP=str(stage), BAT_KMSG=str(sink))
    cmd = ['nice', '-n', '19', 'bwrap', '--ro-bind', '/', '/',
           '--dev-bind', '/dev', '/dev', '--bind', str(WORK), str(WORK),
           '--', '/bin/sh', str(case / 'run.sh')]
    result = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                            timeout=20, env=env)
    assert result.returncode == 0, result
    assert 'BAT: linux_signal_frame_diag FAIL exit=101' in result.stdout, result.stdout
    for n in range(1, 8):
        line = 'BAT: linux_signal_frame_diag out: DIAG: sentinel ' + str(n)
        assert line in result.stdout and line in sink.read_text(), line
    print('diagnostic reporter forwards all seven failing output lines', flush=True)


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    for name, cases in MUTANTS.items():
        source = SOURCE / (name + '_diag.S')
        body = source.read_text()
        original_section, diag_section = body.split('/* Each original failure edge', 1)
        binary = WORK / (name + '_diag')
        build(source, binary)
        result = run(binary)
        assert result.returncode == 0 and 'DIAG:' not in result.stderr, (name, result)
        print(name, 'host PASS exit=0', flush=True)
        for index, (klass, needle, replacement, condition) in enumerate(cases):
            assert original_section.count(needle) >= 1, (
                name, klass, original_section.count(needle))
            start = original_section.index(needle) + len(needle)
            next_branch = re.search(r'\b' + condition + r' \.Ldiag_(\d+)\b',
                                    original_section[start:])
            assert next_branch is not None, (name, klass)
            check = int(next_branch.group(1))
            mutant = WORK / ('mutant-' + name + '-' + str(index) + '.S')
            mutant.write_text(original_section.replace(needle, replacement, 1) +
                              '/* Each original failure edge' + diag_section)
            dest = mutant.with_suffix('')
            build(mutant, dest)
            result = run(dest)
            expected_exit = (100 if name == 'linux_signal_frame' else 40) + check
            assert result.returncode == expected_exit, (name, klass, check, result)
            assert re.search(r'^DIAG: ' + name + r' check ' + str(check) + r'\b',
                             result.stderr, re.M), (name, klass, check, result.stderr)
            print(name, klass, 'mutant PASS check', check, 'exit', expected_exit, flush=True)
        if name == 'linux_signal_frame':
            observed = WORK / 'linux_signal_frame_observed'
            build(source, observed, observed=True)
            clean = run(observed)
            assert clean.returncode == 0, clean
            needle = 'cmpl $0x1f80, observed_mxcsr(%rip)'
            assert original_section.count(needle) == 2
            for check, at in ((9, original_section.index(needle)),
                              (16, original_section.rindex(needle))):
                mutant = WORK / ('observed-' + str(check) + '.S')
                edited = (original_section[:at] +
                          original_section[at:].replace(needle,
                              'cmpl $0x1f81, observed_mxcsr(%rip)', 1))
                mutant.write_text(edited + '/* Each original failure edge' + diag_section)
                dest = WORK / ('observed-' + str(check))
                build(mutant, dest, observed=True)
                output = run(dest)
                assert output.returncode == 100 + check, (check, output)
                assert ('DIAG: linux_signal_frame check %d got=0x00001f80\n' % check
                        in output.stderr), output.stderr
                print('signal MXCSR observed hex mutant check', check, flush=True)
    check_full_failure_output()
    print('PASS')


if __name__ == '__main__':
    main()
