#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_signal.c (tdsignal, kern_sigaction adapters) plus its mutation check.

Builds tests/ps5_ad_signal_host.c with the host compiler (`gcc -O1 -std=gnu11 -Wall -Wextra -Werror`) against the real adapter source and runs it; then builds
every mutant of the adapter (one deliberate break each, applied to a private copy of the .c/.h) and requires the test to FAIL (non-zero exit, crash or
build error counts as a kill).  Exit 0 only when the real adapter passes and every mutant is killed.  Usage: tests/ps5_ad_signal_host.py [--no-mutants]
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include']
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', '-fno-builtin-printf']

# (name, file, old text, new text): each must change the source exactly once and make the test fail
MUTANTS = [
    ('flags accepted', 'c', 'if (flags != 0)\n        return sigaction_refuse("flags', 'if (0)\n        return sigaction_refuse("flags'),
    ('geometry unchecked', 'c', 'if (!geometry_ok(kva, uva)) {', 'if (0) {'),
    ('page crossing allowed', 'c', 'off + use <= page &&', ''),
    ('user limit unchecked', 'c', 'uva + use <= ps5_fw(PS5_FW_PS5_CONST_SIG_USER_LIMIT) &&', ''),
    ('page offset mismatch allowed', 'c', '((ps5_u64)kva & (page - 1)) == off &&', ''),
    ('alignment unchecked', 'c', '(off & 7) == 0 &&', ''),
    ('unmap forgotten', 'c', '    scratch.unmap(scratch.ctx);\n    return err;\n}', '    return err;\n}'),
    ('unmap forgotten on bad geometry', 'c', '        scratch.unmap(scratch.ctx);\n        return sigaction_refuse("scratch page geometry', '        return sigaction_refuse("scratch page geometry'),
    ('old action at the action slot', 'c', 'uap.oact = uva + ps5_fw(PS5_FW_KABI_SIZE_SIGACTION);', 'uap.oact = uva;'),
    ('old action copied out on error', 'c', 'if (err == 0 && oact != 0)', 'if (oact != 0)'),
    ('kernel pointer in the uap', 'c', 'uap.act = uva;', 'uap.act = (ps5_u64)act;'),
    ('kernel oact pointer in the uap', 'c', 'uap.oact = uva + ps5_fw(PS5_FW_KABI_SIZE_SIGACTION);', 'uap.oact = (ps5_u64)oact;'),
    ('pointer-less shortcut removed', 'c', 'if (act == 0 && oact == 0) {', 'if (0) {'),
    ('scratch required check removed', 'c', 'if (scratch.map == 0 || scratch.unmap == 0)', 'if (0)'),
    ('wrong signal in uap', 'c', 'uap.sig = (ps5_u32)sig;', 'uap.sig = 0;'),
    ('map errno swallowed', 'c', '        return err;\n    }\n    PS5_STAT_INC(stats.scratch_maps);', '        return LKL_ENOSYS;\n    }\n    PS5_STAT_INC(stats.scratch_maps);'),
    ('action length 0x1c', 'c', 'i < ps5_fw(PS5_FW_KABI_SIZE_SIGACTION)', 'i < ps5_fw(PS5_FW_KABI_SIZE_SIGACTION) - 4'),
    ('old action offset 0x18', 'c', 'uap.oact = uva + ps5_fw(PS5_FW_KABI_SIZE_SIGACTION);', 'uap.oact = uva + ps5_fw(PS5_FW_KABI_SIZE_SIGACTION) - 8;'),
    ('signal bound 129', 'c', '(ps5_u32)sig > ps5_fw(PS5_FW_PS5_CONST_SIG_NSIG)', '(ps5_u32)sig > ps5_fw(PS5_FW_PS5_CONST_SIG_NSIG) + 1'),
    ('signal zero allowed', 'c', 'sig < 1 ||', 'sig < 0 ||'),
    ('lock flag bits not masked', 'c', '(*lock & ~ps5_fw(PS5_FW_PS5_CONST_MTX_FLAGMASK))', '(*lock)'),
    ('lock owner unchecked', 'c', 'if ((*lock & ~ps5_fw(PS5_FW_PS5_CONST_MTX_FLAGMASK)) != (ps5_u64)curthread()) {', 'if (0) {'),
    ('lock owner is the argument thread', 'c', '!= (ps5_u64)curthread()) {\n        if (PS5_STAT_INC(stats.tdsignal_refused)', '!= (ps5_u64)td) {\n        if (PS5_STAT_INC(stats.tdsignal_refused)'),
    ('proc null unchecked', 'c', 'if (p == 0) {', 'if (0) {'),
    ('td null unchecked', 'c', 'if (td == 0 || sig < 1', 'if (sig < 1'),
    ('wrong proc lock offset', 'c', 'p + ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD)', 'p + ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD) - 0x18'),
    ('wrong raw tdsignal offset', 'c', 'ps5_fw_text(PS5_FW_KIMPORTS_TDSIGNAL, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_TDSIGNAL, b) + 0x80'),
    ('wrong raw sigaction offset', 'c', 'ps5_fw_text(PS5_FW_PS5_FUNC_SIGACTION, b)', 'ps5_fw_text(PS5_FW_PS5_FUNC_SIGACTION, b) + 0x500'),
    ('tdsignal not installed', 'c', '*(sig_u64a *)&imp->tdsignal = (ps5_u64)ps5_ki_tdsignal;', ''),
    ('kern_sigaction not installed', 'c', '*(sig_u64a *)&imp->kern_sigaction = (ps5_u64)ps5_ki_kern_sigaction;', ''),
    ('tdsignal swaps arguments', 'c', 'raw.tdsignal(td, sig);', 'raw.tdsignal(td, sig + 1);'),
]


def build(workdir, out, strict=True):
    flags = FLAGS if strict else [f for f in FLAGS if f != '-Werror']      # a mutant that only breaks the warning-free build is not a kill
    cmd = [CC, *flags, '-I' + str(ROOT / 'tests'), *['-I' + str(ROOT / d) for d in INC], str(workdir / 'ps5_ad_signal.c'), str(ROOT / 'core/target/ps5/ps5_fw.c'), str(ROOT / 'tests/ps5_ad_signal_host.c'), '-o', str(out)]
    return subprocess.run(cmd, capture_output=True, text=True)


def run(out):
    try:
        return subprocess.run([str(out)], capture_output=True, text=True, timeout=60, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(out.parent / 'golden.bin')})
    except subprocess.TimeoutExpired:
        return None


def stage(workdir, mutation=None):
    shutil.copy(ROOT / 'core/target/ps5/ps5_ad_signal.h', workdir / 'ps5_ad_signal.h')
    shutil.copy(ROOT / 'core/target/ps5/ps5_ad_signal.c', workdir / 'ps5_ad_signal.c')
    if mutation:
        name, which, old, new = mutation
        path = workdir / ('ps5_ad_signal.c' if which == 'c' else 'ps5_ad_signal.h')
        text = path.read_text()
        if text.count(old) != 1:
            raise SystemExit(f'mutant "{name}": pattern occurs {text.count(old)} times (must be exactly 1)')
        path.write_text(text.replace(old, new))


def main():
    mutants = '--no-mutants' not in sys.argv
    with tempfile.TemporaryDirectory(prefix='ps5-ad-signal-') as t:
        tmp = Path(t)
        generated = subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check', '--golden-table', str(tmp / 'golden.bin')], capture_output=True, text=True)
        if generated.returncode:
            print(generated.stdout + generated.stderr)
            return generated.returncode
        work = tmp / 'real'
        work.mkdir()
        stage(work)
        b = build(work, tmp / 'real.bin')
        if b.returncode:
            print(b.stderr)
            return 1
        r = run(tmp / 'real.bin')
        print((r.stdout if r else 'timeout').rstrip())
        if r is None or r.returncode != 0:
            print('REAL ADAPTER FAILED')
            return 1
        if not mutants:
            return 0
        survived = []
        for i, m in enumerate(MUTANTS):
            w = tmp / f'm{i}'
            w.mkdir()
            stage(w, m)
            bm = build(w, tmp / f'm{i}.bin', strict=False)
            if bm.returncode:
                print(bm.stderr)
                return 1  # a build error does not exercise the model
            else:
                rm = run(tmp / f'm{i}.bin')
                killed = 'timeout' if rm is None else (f'exit {rm.returncode}' if rm.returncode else None)
            print(f'mutant {i:2d} {m[0]:36s} ' + (f'killed ({killed})' if killed else 'SURVIVED'))
            if not killed:
                survived.append(m[0])
        print(f'{len(MUTANTS) - len(survived)}/{len(MUTANTS)} mutants killed')
        return 0 if not survived else 1


if __name__ == '__main__':
    sys.exit(main())
