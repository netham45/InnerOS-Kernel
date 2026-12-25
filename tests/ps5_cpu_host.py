#!/usr/bin/env python3
"""Exercise BOOT-time Game/all affinity and a guest thread's CPU-mode class, and kill the native policy mutants."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST']
INC_FILE = ROOT / 'core/target/ps5/ps5_cpu.inc'
TARGET_H = ROOT / 'core/include/lkl_target.h'
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'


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
        r = subprocess.run(CC + extra + ['-Itests'] + inc + [str(ROOT / 'tests/ps5_cpu_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            return r
        golden = d / 'golden.bin'
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
        return subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})


def mutated(old, new, header=False):
    path = TARGET_H if header else INC_FILE
    src = path.read_text()
    assert old in src, old
    name = path.name
    shadow = {name: src.replace(old, new, 1)}
    if not header:
        shadow['ps5_pri.c'] = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
    return build_run([], shadow)


class GameCores(unittest.TestCase):
    def test_runtime_policy(self):
        r = build_run([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ps5_cpu_host: ok', r.stdout)

    def killed(self, r):
        self.assertNotEqual(r.returncode, 0, 'the mutant survived: ' + r.stdout)

    def test_freestanding_policy_does_not_call_libgcc_popcount(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            obj = Path(tmp) / 'ps5_pri.o'
            cmd = ['gcc', '-O2', '-ffreestanding', '-fno-builtin',
                   '-fno-stack-protector', '-DLKL_TARGET_PS5=1',
                   '-DPS5_PRI_HOST', *INC,
                   '-c', str(ROOT / 'core/target/ps5/ps5_pri.c'), '-o', str(obj)]
            built = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(built.returncode, 0, built.stderr)
            symbols = subprocess.run(['nm', '-u', str(obj)], capture_output=True, text=True)
            self.assertEqual(symbols.returncode, 0, symbols.stderr)
            self.assertNotIn('__popcount', symbols.stdout)

    def test_mutant_no_intersection(self):          # asks for the Game mask itself: a bit outside the parent, and a System-class thread widened
        self.killed(mutated('req = cur & (unsigned long long)LKL_TARGET_GAME_CORES_MASK;', 'req = (unsigned long long)LKL_TARGET_GAME_CORES_MASK;'))

    def test_mutant_endpoint_calls_kernel(self):    # the endpoint hooks restrict instead of reading
        self.killed(mutated('if (role != LKL_CPU_ROLE_KTHREAD) {', 'if (role == 99) {'))

    def test_mutant_guest_not_a_title(self):        # a guest thread stays class 0: 11 of 13 CPUs
        self.killed(mutated('        cpu_title_class(td);', '        (void)0;'))

    def test_mutant_title_class_on_any_set(self):   # a killed class 2 thread would write the Game mask into a shared wider set
        self.killed(mutated('role != LKL_CPU_ROLE_KTHREAD && cur == (unsigned long long)LKL_TARGET_GAME_CORES_MASK', 'role != LKL_CPU_ROLE_KTHREAD'))

    def test_mutant_title_class_on_kthread(self):
        self.killed(mutated('role != LKL_CPU_ROLE_KTHREAD && cur == (unsigned long long)LKL_TARGET_GAME_CORES_MASK', 'cur == (unsigned long long)LKL_TARGET_GAME_CORES_MASK'))

    def test_mutant_retry_refused(self):            # a retry storm
        self.killed(mutated('    if (rc == 0) {\n        CPU_ADD(k->applied);', '    if (rc != 0)\n        rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);\n    if (rc == 0) {\n        CPU_ADD(k->applied);'))

    def test_mutant_floor_of_one(self):             # a one-CPU result is allowed: the M79 single-CPU stall
        self.killed(mutated('cpu_mask_popcount16(req & elig) < LKL_TARGET_GAME_CORES_MIN', 'cpu_mask_popcount16(req & elig) < 1u'))

    def test_mutant_wrong_constant(self):           # user CPUs 0..13 would include a System-only core
        self.killed(mutated('#define LKL_TARGET_GAME_CORES_USER_MASK 0x1fffu', '#define LKL_TARGET_GAME_CORES_USER_MASK 0x3fffu', header=True))

    def test_mutant_always_narrows(self):
        self.killed(mutated('if (!__atomic_load_n(&cpu_game, __ATOMIC_ACQUIRE))', 'if (0)'))

    def test_mutant_wrong_tid(self):                # another thread's tid: the call must name the thread itself
        self.killed(mutated('rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);', 'rc = cpuset_set_fn(0, mask);'))


    def test_mutant_no_gate_model(self):            # the mask is judged without the scheduler's CPU-mode gate: a {4,6} request on a class 0 thread leaves it no CPU
        self.killed(mutated('elig = cpu_gate_eligible(td);', 'elig = PS5_ALL_CPUS;'))

    def test_mutant_unknown_class_narrowed(self):   # class 0x40 (no CPU in the model) narrowed blind
        self.killed(mutated('    if (elig == 0) {\n        CPU_ADD(k->cls);', '    if (0) {\n        CPU_ADD(k->cls);'))

    def test_mutant_set_self_ignores_set_and_gate(self):    # LKL_CTL_CPUSET asks for the wanted mask itself: a System-only or gated CPU, or one the thread does not have
        self.killed(mutated('req = LKL_CPU_REV16(want_user & 0xffffull) & allowed;', 'req = LKL_CPU_REV16(want_user & 0xffffull) & cur;'))

    def test_mutant_set_self_user_numbering(self):          # the user mask is not reversed into the kernel's numbering
        self.killed(mutated('req = LKL_CPU_REV16(want_user & 0xffffull) & allowed;', 'req = (want_user & 0xffffull) & allowed;'))

    def test_mutant_set_self_floor(self):
        self.killed(mutated('if (cpu_mask_popcount16(req) < (set == 2 ? 1u : LKL_TARGET_GAME_CORES_MIN)) {\n        CPU_ADD(k->toofew);', 'if (cpu_mask_popcount16(req) < 1u) {\n        CPU_ADD(k->toofew);'))

    def test_mutant_set_self_wrong_tid(self):
        self.killed(mutated('    mask[0] = req;\n    rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);\n    if (rc != 0) {', '    mask[0] = req;\n    rc = cpuset_set_fn(0, mask);\n    if (rc != 0) {'))

    def test_mutant_set_self_get_asks(self):                # a GET (report only) makes the kernel call
        self.killed(mutated('    if (!set)\n        return 0;', '    if (0)\n        return 0;'))

    def test_mutant_special_flag_ignored(self):
        self.killed(mutated('(fl & PS5_CPUMODE_FLAG_SPECIAL) != 0 || sum > 0', '(fl & 0u) != 0 || sum > 0'))

    def test_mutant_pair_not_excluded(self):        # class 0 admitted on CPUs 4 and 6
        self.killed(mutated('ps5_fw_cpumode_pair_mask(cpu_text_base)', '0ull'))

if __name__ == '__main__':
    unittest.main()
