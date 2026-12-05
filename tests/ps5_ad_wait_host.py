#!/usr/bin/env python3
"""Host test of the PS5 `wait` adapters (core/target/ps5/ps5_ad_wait.c): builds tests/ps5_ad_wait_host.c with the host compiler, runs it, then runs the
mutation check: each mutant of the adapter source (one deliberate break) must make the same test FAIL (build error does not count as a kill).
Exit 0 only when the clean build passes and every mutant is killed."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'kernel/arch/lkl/include', 'core/target/ps5')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', '-DLKL_CORE_TEST=0', *INC]
SRC = ROOT / 'core/target/ps5/ps5_ad_wait.c'
TEST = ROOT / 'tests/ps5_ad_wait_host.c'

# (name, old text, new text): every `old` must occur exactly once in the adapter source
MUTANTS = [
    ('no curthread check', 'if (td == 0 || td != curthread())', 'if (td == 0 || (curthread() && 0))'),
    ('NULL td accepted', 'if (td == 0 || td != curthread())', 'if (td != curthread())'),
    ('WEXITED not required', '(options & ps5_fw(PS5_FW_PS5_CONST_WEXITED)) == 0)', '(options & ps5_fw(PS5_FW_PS5_CONST_WEXITED)) != 0)'),
    ('WUNTRACED allowed', 'ps5_fw(PS5_FW_PS5_CONST_WNOWAIT))) != 0', 'ps5_fw(PS5_FW_PS5_CONST_WNOWAIT) | 0x2 | 0x4 | 0x20)) != 0'),
    ('other idtypes allowed', 'idtype != (int)ps5_fw(PS5_FW_PS5_CONST_P_PID) && idtype != (int)ps5_fw(PS5_FW_PS5_CONST_P_ALL)', 'idtype < 0'),
    ('P_PID id 0 allowed', '(id <= 0 || id > 0x7fffffffll)', '(id < 0 || id > 0x7fffffffll)'),
    ('P_PID id above int allowed', '(id <= 0 || id > 0x7fffffffll)', '(id <= 0)'),
    ('wrusage forwarded', 'else if (wrusage != 0)', 'else if (0)'),
    ('siginfo dropped', 'options, 0, siginfo)', 'options, 0, 0)'),
    ('refusal answers ECHILD', 'return PS5_EINVAL;', 'return ps5_fw(PS5_FW_PS5_CONST_ECHILD);'),
    ('refusal without ring line', ('lkl_printf("ps5: kern_wait6 refused', 'noprint("ps5: kern_wait6 refused'), ('extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;', 'extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;\nstatic inline int noprint(const char *f, ...) { (void)f; return 0; }')),
    ('id dropped', '(long long)id, status, options', '0, status, options'),
    ('status dropped', '(long long)id, status, options', '(long long)id, 0, options'),
    ('options altered', 'return raw.kern_wait6(td, idtype, (long long)id, status, options,', 'return raw.kern_wait6(td, idtype, (long long)id, status, options | ps5_fw(PS5_FW_PS5_CONST_WNOHANG),'),
    ('alignment mask 4 KiB', '(ps5_fw(PS5_FW_PS5_SIZE_VM_GROUP_BYTES) - 1)', '0xfffull'),
    ('end bound unchecked', '((start | end) &', '((start) &'),
    ('start bound unchecked', '((start | end) &', '((end) &'),
    ('NULL map accepted', 'if (map == 0 || ((start', 'if (((start'),
    ('empty range enters Sony', 'if (start >= end)\n        return 0;', 'if (start > end)\n        return 0;'),
    ('refusal value 0', 'return ps5_fw(PS5_FW_PS5_CONST_KERN_INVALID_ARGUMENT);', 'return 0;'),
    ('vm refusal without ring line', ('lkl_printf("ps5: vm_map_remove refused', 'noprint("ps5: vm_map_remove refused'), ('extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;', 'extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;\nstatic inline int noprint(const char *f, ...) { (void)f; return 0; }')),
    ('vm range altered', 'return raw.vm_map_remove(map, start, end);', 'return raw.vm_map_remove(map, start, end + ps5_fw(PS5_FW_PS5_SIZE_VM_GROUP_BYTES));'),
    ('wrong wait6 raw offset', 'ps5_fw_text(PS5_FW_KIMPORTS_KERN_WAIT6, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_VM_MAP_REMOVE, b)'),
    ('wrong vm_map_remove raw offset', 'ps5_fw_text(PS5_FW_KIMPORTS_VM_MAP_REMOVE, b)', 'ps5_fw_text(PS5_FW_KIMPORTS_KERN_WAIT6, b)'),
    ('install forgets vm_map_remove', '*(ps5_u64a *)&imp->vm_map_remove = (ps5_u64)ps5_ki_vm_map_remove;', ''),
    ('install forgets kern_wait6', '*(ps5_u64a *)&imp->kern_wait6 = (ps5_u64)ps5_ki_kern_wait6;', ''),
]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_and_run(tmp, name, src_text, hdr_text):
    d = tmp / name
    d.mkdir()
    (d / 'ps5_ad_wait.c').write_text(src_text)
    (d / 'ps5_ad_wait.h').write_text(hdr_text)
    exe = d / 'test'
    b = run([CC, *FLAGS, '-I' + str(d), str(d / 'ps5_ad_wait.c'),
             str(ROOT / 'core/target/ps5/ps5_fw.c'), str(TEST), '-o', str(exe)])
    if b.returncode:
        return None, b.stderr
    r = run([str(exe)], timeout=60,
            env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(tmp / 'golden.bin')})
    return r.returncode, r.stdout + r.stderr


def main():
    src = SRC.read_text()
    hdr = (ROOT / 'core/target/ps5/ps5_ad_wait.h').read_text()
    ok = True
    with tempfile.TemporaryDirectory(prefix='ps5-ad-wait-') as t:
        tmp = Path(t)
        run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check',
             '--golden-table', str(tmp / 'golden.bin')], check=True)
        # the mutant copies include the header from their own directory first (-I d precedes the repo's core/target/ps5)
        rc, out = build_and_run(tmp, 'clean', src, hdr)
        print(out, end='')
        if rc != 0:
            print('FAIL: clean build/run exit', rc)
            return 1
        killed = 0
        for n, mut in enumerate(MUTANTS if '--no-mutants' not in sys.argv else ()):
            name = mut[0]
            pairs = [(mut[1], mut[2])] if isinstance(mut[1], str) else [tuple(x) for x in mut[1:]]
            s, h = src, hdr
            applicable = True
            for old, new in pairs:
                if s.count(old) == 1:
                    s = s.replace(old, new)
                elif s.count(old) == 0 and h.count(old) == 1:
                    h = h.replace(old, new)
                else:
                    applicable = False
            if not applicable:
                print('MUTANT NOT APPLICABLE', name)
                ok = False
                continue
            rc, out = build_and_run(tmp, 'm%d' % n, s, h)
            if rc is None:
                print('MUTANT %-34s build error (not a kill):\n%s' % (name, out))
                ok = False
            elif rc == 0:
                print('MUTANT %-34s SURVIVED' % name)
                ok = False
            else:
                killed += 1
                print('MUTANT %-34s killed' % name)
        print('mutants killed: %d of %d' % (killed, len(MUTANTS)))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
