#!/usr/bin/env python3
"""Host test of LKL_TARGET_GAME_CORES_ONLY (core/target/ps5/ps5_cpu.inc via ps5_pri.c): the core's threads run on the Game cores only.

Runs tests/ps5_cpu_host.c with the knob ON (the policy: current & game, the floor, a refused call kept and counted, endpoints only read, the dump) and OFF (nothing bound, nothing counted,
nothing printed: the default build is unchanged), and kills eleven mutants: the mask applied without intersecting the thread's current set, an endpoint thread restricted by a kernel call, a refused
call retried, the floor removed, a wrong mask constant, the policy compiled in with the knob off, the call taking the wrong tid, the CPU-mode gate model dropped / its unknown class narrowed / its special flag ignored / its excluded pair removed.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST']
KNOB = '-DLKL_TARGET_GAME_CORES_ONLY=1'
INC_FILE = ROOT / 'core/target/ps5/ps5_cpu.inc'
TARGET_H = ROOT / 'core/include/lkl_target.h'


def build_run(extra, shadow=None):
    """Compile tests/ps5_cpu_host.c; `shadow` = files copied into a directory searched first (the mutant sources)."""
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
        d = Path(tmp)
        exe = d / 't'
        inc = list(INC)
        if shadow:
            for name, text in shadow.items():
                (d / name).write_text(text)
            (d / 'ps5_pri.c').write_text((ROOT / 'core/target/ps5/ps5_pri.c').read_text()) if 'ps5_pri.c' not in shadow else None
            inc = ['-I' + str(d)] + inc
        r = subprocess.run(CC + extra + inc + [str(ROOT / 'tests/ps5_cpu_host.c'), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            return r
        return subprocess.run([str(exe)], capture_output=True, text=True)


def mutated(old, new, extra=(KNOB,), header=False):
    path = TARGET_H if header else INC_FILE
    src = path.read_text()
    assert old in src, old
    name = path.name
    shadow = {name: src.replace(old, new, 1)}
    if not header:
        shadow['ps5_pri.c'] = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
    return build_run(list(extra), shadow)


class GameCores(unittest.TestCase):
    def test_knob_on(self):
        r = build_run([KNOB])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ps5_cpu_host: ok', r.stdout)

    def test_knob_off_changes_nothing(self):
        r = build_run([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ps5_cpu_host: ok', r.stdout)

    def killed(self, r):
        self.assertNotEqual(r.returncode, 0, 'the mutant survived: ' + r.stdout)

    def test_mutant_no_intersection(self):          # asks for the Game mask itself: a bit outside the parent, and a System-class thread widened
        self.killed(mutated('req = cur & (unsigned long long)LKL_TARGET_GAME_CORES_MASK;', 'req = (unsigned long long)LKL_TARGET_GAME_CORES_MASK;'))

    def test_mutant_endpoint_calls_kernel(self):    # the endpoint hooks restrict instead of reading
        self.killed(mutated('if (role != LKL_CPU_ROLE_KTHREAD) {', 'if (role == 99) {'))

    def test_mutant_retry_refused(self):            # a retry storm
        self.killed(mutated('    if (rc == 0) {\n        CPU_ADD(k->applied);', '    if (rc != 0)\n        rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);\n    if (rc == 0) {\n        CPU_ADD(k->applied);'))

    def test_mutant_floor_of_one(self):             # a one-CPU result is allowed: the M79 single-CPU stall
        self.killed(mutated('(unsigned)__builtin_popcountll(req & elig) < LKL_TARGET_GAME_CORES_MIN', '(unsigned)__builtin_popcountll(req & elig) < 1u'))

    def test_mutant_wrong_constant(self):           # user CPUs 0..13 would include a System-only core
        self.killed(mutated('#define LKL_TARGET_GAME_CORES_USER_MASK 0x1fffu', '#define LKL_TARGET_GAME_CORES_USER_MASK 0x3fffu', header=True))

    def test_mutant_policy_with_knob_off(self):     # the knob-off build must install nothing
        self.killed(mutated('#if LKL_TARGET_GAME_CORES_ONLY\n\n#define PS5_CPUSET', '#if 1\n\n#define PS5_CPUSET', extra=()))

    def test_mutant_wrong_tid(self):                # another thread's tid: the call must name the thread itself
        self.killed(mutated('rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);', 'rc = cpuset_set_fn(0, mask);'))


    def test_mutant_no_gate_model(self):            # the mask is judged without the scheduler's CPU-mode gate: a {4,6} request on a class 0 thread leaves it no CPU
        self.killed(mutated('elig = cpu_gate_eligible(td);', 'elig = PS5_ALL_CPUS;'))

    def test_mutant_unknown_class_narrowed(self):   # class 0x40 (no CPU in the model) narrowed blind
        self.killed(mutated('    if (elig == 0) {\n        CPU_ADD(k->cls);', '    if (0) {\n        CPU_ADD(k->cls);'))

    def test_mutant_special_flag_ignored(self):
        self.killed(mutated('(fl & PS5_CPUMODE_FLAG_SPECIAL) != 0 || sum > 0', '(fl & 0u) != 0 || sum > 0'))

    def test_mutant_pair_not_excluded(self):        # class 0 admitted on CPUs 4 and 6
        self.killed(mutated('#define PS5_CPUMODE_PAIR_EXCLUDED 0x0050ull', '#define PS5_CPUMODE_PAIR_EXCLUDED 0x0000ull'))

if __name__ == '__main__':
    unittest.main()
