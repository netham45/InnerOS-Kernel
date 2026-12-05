#!/usr/bin/env python3
"""Host test of the PS5 thread2 adapters (core/target/ps5/ps5_ad_thread2.{h,c}: cpu_copy_thread, thread_single, endpoint_cred_set).

Builds tests/ps5_ad_thread2_host.c with the host compiler against a scripted model of the Sony 10.60 entries and runs it, then
MUTATION-checks the test: each mutant breaks one line of the adapter (or one constant of its header) in a scratch copy, and the
test must fail (build error counts as killed only for the compile-time mutants listed as such; the others must build and exit
non-zero).  Exit 0 only when the real adapter passes and every mutant is killed.

    python3 tests/ps5_ad_thread2_host.py [--no-mutants] [--json PATH]
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1']
NICE = ['nice', '-n', '19']

SRC_C = ROOT / 'core/target/ps5/ps5_ad_thread2.c'
SRC_H = ROOT / 'core/target/ps5/ps5_ad_thread2.h'
TEST_C = ROOT / 'tests/ps5_ad_thread2_host.c'

# (name, file, old, new): `old` must occur exactly once
MUTANTS = [
    ('copy: frame offset below the pcb', 'c', '- ps5_fw(PS5_FW_PS5_OFF_THREAD_FRAME_BELOW_PCB)', ''),
    ('copy: td == td0 allowed', 'c', 'else if (td == td0)', 'else if (0)'),
    ('copy: td0 layout not checked', 'c', 'if (!td_layout_ok(td0, ext))', 'if (0)'),
    ('copy: td layout not checked', 'c', 'else if (!td_layout_ok(td, ext))', 'else if (0)'),
    ('copy: ext size not read from the kernel', 'c', 'ext = *raw.ext_state_size;', 'ext = 0x340;'),
    ('copy: ext size not rounded to 64', 'c', 'sz = (ext + align - 1) & ~(align - 1)', 'sz = (ext + align - 2) & ~(align - 1)'),
    ('copy: zero kstack pages accepted', 'c', '|| pages == 0)', ')'),
    ('copy: arguments swapped', 'c', 'raw.cpu_copy_thread(td, td0);', 'raw.cpu_copy_thread(td0, td);'),
    ('single: any mode below 4 accepted', 'c', 'mode != (int)ps5_fw(PS5_FW_PS5_CONST_T2_SINGLE_EXIT)', 'mode > 3'),
    ('single: lock ownership not checked', 'c', 'if ((w & ~ps5_fw(PS5_FW_PS5_CONST_T2_MTX_FLAGS)) != (ps5_u64)cur)', 'if (w == 0 && 0)'),
    ('single: lock flag bits not masked', 'c', 'if ((w & ~ps5_fw(PS5_FW_PS5_CONST_T2_MTX_FLAGS)) != (ps5_u64)cur)', 'if (w != (ps5_u64)cur)'),
    ('single: curthread not required in p', 'c', 'else if ((void *)rd64(cur, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)) != p)', 'else if (0)'),
    ('single: raw answer normalised', 'c', 'return raw.thread_single(p, mode);', 'return raw.thread_single(p, mode) != 0;'),
    ('single: refusal answers 0', 'c', 'single_refused);\n        lkl_printf("ps5: thread_single refused: %s (p=%p mode=%d)\\n", why, p, mode);\n        return 1;',
     'single_refused);\n        lkl_printf("ps5: thread_single refused: %s (p=%p mode=%d)\\n", why, p, mode);\n        return 0;'),
    ('cred: proc lock not taken', 'c', 'raw.mtx_lock(lockword, 0, 0, 0);', '(void)lockword;'),
    ('cred: proc lock not released', 'c', 'raw.mtx_unlock(lockword, 0, 0, 0);', '(void)lockword;'),
    ('cred: thread credential not held', 'c', 'raw.crhold((void *)rd64(p, ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_UCRED)))', '(void *)rd64(p, ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_UCRED))'),
    ('cred: new credential not held for the process', 'c', 'held = raw.crhold(cred);', 'held = cred;'),
    ('cred: NULL old thread credential freed', 'c', 'if (oldtd != 0)', 'if (1)'),
    ('cred: NULL old process credential freed', 'c', 'if (old != 0)', 'if (1)'),
    ('cred: old thread credential leaked', 'c', 'raw.crfree(oldtd);', '(void)oldtd;'),
    ('cred: running thread accepted', 'c', 'else if (td == cur)', 'else if (td == cur && 0)'),
    ('cred: td of another process accepted', 'c', 'else if ((void *)rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)) != p)', 'else if (0)'),
    ('cred: refusal answers 0', 'c', 'return PS5_T2_EINVAL;', 'return 0;'),
    ('install: thread_single not stored', 'c', 'U64(imp->thread_single) = (ps5_u64)ps5_ki_thread_single;', ''),
    ('install: cpu_copy_thread stored wrong', 'c', 'U64(imp->cpu_copy_thread) = (ps5_u64)ps5_ki_cpu_copy_thread;',
     'U64(imp->cpu_copy_thread) = (ps5_u64)ps5_ki_thread_single;'),
    ('bind: crfree bound to crhold', 'c', 'ps5_fw_text(PS5_FW_KIMPORTS_CRFREE, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_CRHOLD, b)'),
    ('bind: cpu_copy_thread ID wrong', 'c', 'ps5_fw_text(PS5_FW_KIMPORTS_CPU_COPY_THREAD, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_THREAD_SINGLE, b)'),
    ('bind: thread_single ID wrong', 'c', 'ps5_fw_text(PS5_FW_KIMPORTS_THREAD_SINGLE, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_CPU_COPY_THREAD, b)'),
    ('bind: proc_set_cred ID wrong', 'c', 'ps5_fw_text(PS5_FW_KIMPORTS_ENDPOINT_CRED_SET, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_CRHOLD, b)'),
    ('bind: ext-state-size ID wrong', 'c', 'ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_SAVE_CAP, b)', 'ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_MXCSR_MASK, b)'),
    ('proc lock ID wrong', 'c', 'w = rd64(p, ps5_fw(PS5_FW_PS5_OFF_T2_P_LOCK))', 'w = rd64(p, ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_UCRED))'),
    ('thread credential ID wrong', 'c', 'oldtd = (void *)rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED))', 'oldtd = (void *)rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC))'),
    ('proc credential ID wrong', 'c', 'ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_UCRED)', 'ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED)'),
    ('pcb size ID wrong', 'c', 'return pcb == a - ps5_fw(PS5_FW_PS5_SIZE_T2_PCB_SIZE)', 'return pcb == a - ps5_fw(PS5_FW_PS5_SIZE_T2_PAGE_SHIFT)'),
    ('trapframe size ID wrong', 'c', 'ps5_fw(PS5_FW_PS5_OFF_THREAD_FRAME_BELOW_PCB)', 'ps5_fw(PS5_FW_PS5_SIZE_T2_PAGE_SHIFT)'),
    ('kstack page shift ID wrong', 'c', 'ps5_fw(PS5_FW_PS5_SIZE_T2_PAGE_SHIFT)', 'ps5_fw(PS5_FW_PS5_CONST_T2_FPU_ALIGN)'),
    ('mutex flag mask ID wrong', 'c', 'ps5_fw(PS5_FW_PS5_CONST_T2_MTX_FLAGS)', 'ps5_fw(PS5_FW_PS5_CONST_T2_SINGLE_EXIT)'),
]


def build(workdir, c_text, h_text, out):
    (workdir / 'ps5_ad_thread2.c').write_text(c_text)
    (workdir / 'ps5_ad_thread2.h').write_text(h_text)
    cmd = [*NICE, CC, *FLAGS, '-I' + str(workdir), *INC, str(workdir / 'ps5_ad_thread2.c'),
           str(ROOT / 'core/target/ps5/ps5_fw.c'), str(TEST_C), '-o', str(out)]
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    want_mutants = '--no-mutants' not in sys.argv
    json_path = sys.argv[sys.argv.index('--json') + 1] if '--json' in sys.argv else None
    c_text, h_text = SRC_C.read_text(), SRC_H.read_text()
    result = {'real': None, 'mutants': []}
    ok = True
    with tempfile.TemporaryDirectory(prefix='ps5ad-thread2-') as td:
        tmp = Path(td)
        subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check',
                        '--golden-table', str(tmp / 'golden.bin')], check=True)
        exe = tmp / 'real'
        b = build(tmp, c_text, h_text, exe)
        if b.returncode:
            print('BUILD FAILED\n' + b.stderr)
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True,
                           env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(tmp / 'golden.bin')})
        print(r.stdout.strip())
        result['real'] = {'exit': r.returncode, 'stdout': r.stdout.strip()}
        if r.returncode:
            print('real adapter FAILED')
            ok = False
        if want_mutants and ok:
            for name, which, old, new in MUTANTS:
                text = c_text if which == 'c' else h_text
                n = text.count(old)
                if n != 1:
                    print(f'MUTANT SETUP BAD ({n} matches): {name}')
                    ok = False
                    continue
                mc, mh = (text.replace(old, new), h_text) if which == 'c' else (c_text, text.replace(old, new))
                mexe = tmp / 'mutant'
                if mexe.exists():
                    mexe.unlink()
                mb = build(tmp, mc, mh, mexe)
                if mb.returncode:
                    status, killed = 'build error', True
                else:
                    mr = subprocess.run([str(mexe)], capture_output=True, text=True,
                                        env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(tmp / 'golden.bin')})
                    killed = mr.returncode != 0
                    status = f'exit {mr.returncode}'
                result['mutants'].append({'name': name, 'killed': killed, 'status': status})
                print(f'  mutant {"killed " if killed else "SURVIVED"} [{status}] {name}')
                ok = ok and killed
    print('ps5_ad_thread2_host.py: ' + ('PASS' if ok else 'FAIL') + (f' ({len(MUTANTS)} mutants)' if want_mutants else ''))
    if json_path:
        Path(json_path).write_text(json.dumps(result, indent=1) + '\n')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
