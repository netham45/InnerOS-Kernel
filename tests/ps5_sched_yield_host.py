#!/usr/bin/env python3
"""Host test of the guest's sched_yield on the PS5 CPU: tests/ps5_sched_yield_host.c (the real core/vec dispatcher and lease-free path) over tests/ps5_sched_yield_cpu.c (the real
core/target/ps5/ps5_pri.c on a model CPU).  An equal or better thread queued for the CPU runs at the spinner's first sched_yield, on both paths and both ABIs; nothing else yields.  Each mutant
must fail it."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/vec/test', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include', '-Itests']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function']
PS5 = ['-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-DLKL_SMP=1', '-DLKL_PRI_CEILING=680', '-DLKL_PRI_KTHREAD=0', '-Dlkl_host_curthread=ps5_curthread', '-Dvec_ktask_of=ps5_ktask_of',
       '-Dvec_ktask_registered=ps5_ktask_registered']
GEN = ROOT / 'tools/ps5-fw-table-gen.py'

MUTANTS = [
    ('core/vec/vec_fast.c', '        (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_YIELD);\n', '        (void)0;\n', 'the lease-free answer does not yield'),
    ('core/vec/vec_dispatch.c', '        (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_YIELD);\n', '        (void)0;\n', 'the ordinary entry does not yield'),
    ('core/vec/vec_dispatch.c', ' || nr == LKL_WREC_NR_IA32 + LKL_IA32_NR_SCHED_YIELD)', ')', 'the i386 call is not a yield'),
    ('core/target/ps5/ps5_pri.c', '    kern_yield_fn(PS5_PRI_UNCHANGED);', '    ;', 'no switch is asked for'),
    ('core/target/ps5/ps5_pri.c', '((runq_bit(pri) << 1) - 1u)) == 0)', '(runq_bit(pri) - 1u)) == 0)', 'an equal thread is left queued'),
    ('core/target/ps5/ps5_pri.c', '    if ((summary & ((1ull << (pri >> ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT))) - 1u)) == 0 && ', '    if (', 'a better thread in a lower word is left queued'),
    ('core/target/ps5/ps5_pri.c', ' && (runq_word(blk, pri) & ((runq_bit(pri) << 1) - 1u)) == 0)\n        return;', ' && 0)\n        return;', 'a worse thread in the same word costs a switch'),
    ('core/target/ps5/ps5_pri.c', '- (1ull << (LKL_PRI_CEILING >> shift));', '- 1ull;', 'a kernel thread in line ends the spin on a guest lock'),
    ('core/target/ps5/ps5_pri.c', '        return guest_queued();', '        return 0;', 'nobody is ever in line'),
]


def build_run(tmp, name, mutate=None):
    d = Path(tmp) / name
    d.mkdir()
    sources = {p: ROOT / p for p in ['core/vec/' + f.name for f in (ROOT / 'core/vec').glob('vec_*.c')] + ['core/target/ps5/ps5_pri.c']}
    if mutate:
        rel, old, new, _ = mutate
        text = sources[rel].read_text()
        assert text.count(old) == 1, mutate
        sources[rel] = d / Path(rel).name
        sources[rel].write_text(text.replace(old, new, 1))
    cpu = d / 'cpu.c'
    cpu.write_text((ROOT / 'tests/ps5_sched_yield_cpu.c').read_text().replace('#include "ps5_pri.c"', '#include "%s"' % sources.pop('core/target/ps5/ps5_pri.c')))
    objects = []
    units = [(cpu, PS5), (ROOT / 'core/target/ps5/ps5_fw.c', PS5), (ROOT / 'tests/ps5_sched_yield_host.c', ['-DLKL_VEC_TEST']), (ROOT / 'core/dev/dev_errno.c', [])]
    units += [(p, ['-DLKL_VEC_TEST']) for p in sources.values()]
    for i, (src, flags) in enumerate(units):
        obj = d / ('%d.o' % i)
        r = subprocess.run(CC + flags + INC + ['-c', str(src), '-o', str(obj)], capture_output=True, text=True, cwd=ROOT)
        if r.returncode:
            raise AssertionError('%s does not compile: %s' % (src, r.stderr[-1500:]))
        objects.append(str(obj))
    exe = d / 'yield'
    r = subprocess.run(['gcc', *objects, '-lpthread', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
    if r.returncode:
        raise AssertionError('link: ' + r.stderr[-1500:])
    table = Path(tmp) / 'golden.bin'
    if not table.exists():
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(table)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(table)}, timeout=120)


class SchedYield(unittest.TestCase):
    def test_queued_thread_runs(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            r = build_run(tmp, 'real')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-2000:])
            self.assertIn('checks ok', r.stdout)

    def test_mutants(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            survivors = [m[3] for i, m in enumerate(MUTANTS) if build_run(tmp, 'm%d' % i, m).returncode == 0]
        self.assertEqual(survivors, [], 'surviving mutants')


if __name__ == '__main__':
    unittest.main()
