#!/usr/bin/env python3
"""Host test of the stranded-endpoint watch's scheduler view (core/target/ps5/ps5_rqprobe.inc): an independent model of the firmware layout against rq_td_probe / rq_cpu_read over random words, and
mutants of the probe (every field, every stride, the admission loop, the hook install) that the model must kill."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-DLKL_SMP=1', '-DLKL_PRI_CEILING=680',
      '-DLKL_PRI_KTHREAD=0']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'
PS5 = ROOT / 'core/target/ps5'


def golden(tmp):
    path = Path(tmp) / 'golden.bin'
    if not path.exists():
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(path)], check=True, cwd=ROOT)
    return {**os.environ, 'PS5_FW_GOLDEN_TABLE': str(path)}


def mutants():
    return [
        ('priority', 'o->pri = *(const volatile unsigned short *)(t + PS5_TD_PRIORITY);', 'o->pri = *(const volatile unsigned short *)(t + PS5_TD_BASE_PRI);'),
        ('queued priority', 'ps5_fw(PS5_FW_PS5_OFF_TD_QUEUED_PRI)', 'PS5_TD_PRIORITY'),
        ('pin count', 'ps5_fw(PS5_FW_PS5_OFF_TD_PIN_COUNT)', 'ps5_fw(PS5_FW_PS5_OFF_TD_SLICE)'),
        ('slice', 'ps5_fw(PS5_FW_PS5_OFF_TD_SLICE)', 'ps5_fw(PS5_FW_PS5_OFF_TD_PIN_COUNT)'),
        ('sched bits', 't[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)]', 't[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)]'),
        ('reschedule byte', 't[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)]', 't[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)]'),
        ('last cpu', 't[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)]', 't[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)]'),
        ('override sum', 'o->cm_ovr = (int)ovr[0] + (int)ovr[1] + (int)ovr[2];', 'o->cm_ovr = (int)ovr[0] + (int)ovr[1];'),
        ('cpuset', 'o->cpuset = cpu_td_mask(td);', 'o->cpuset = 0;'),
        ('gate', 'o->gate = cpu_gate_eligible(td);', 'o->gate = ps5_fw(PS5_FW_PS5_CONST_ALL_CPUS);'),
        ('admission loop stops early', 'cpu < LKL_HOST_RQ_CPUS; cpu++) {\n        int flag = 0;', 'cpu < LKL_HOST_RQ_CPUS - 1; cpu++) {\n        int flag = 0;'),
        ('admission result inverted', 'sched_admit_fn(td, (int)cpu, o->runq_cpu, &flag) != 0)', 'sched_admit_fn(td, (int)cpu, o->runq_cpu, &flag) == 0)'),
        ('admission arg', 'sched_admit_fn(td, (int)cpu, o->runq_cpu, &flag)', 'sched_admit_fn(td, (int)cpu, 0, &flag)'),
        ('summary', 'o->summary = *(const volatile unsigned long long *)blk;', 'o->summary = 0;'),
        ('bits word', 'wsz * group) : 0;', 'wsz * (group & 7u)) : 0;'),
        ('bits group bound', 'group < nwords ?', 'group < nwords + 1 ?'),
        ('bits offset', 'blk + ps5_fw(PS5_FW_PS5_OFF_RUNQ_BITS) + wsz * group', 'blk + wsz * group'),
        ('bits word count', '(ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE) - ps5_fw(PS5_FW_PS5_OFF_RUNQ_BITS)) / wsz', '(ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE) - ps5_fw(PS5_FW_PS5_OFF_RUNQ_BITS)) / wsz / 2'),
        ('cpu stride', 'blk = b + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);', 'blk = b + (unsigned long)cpu * 0x80;'),
        ('current thread', 'o->cur = *(const volatile unsigned long long *)(b + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CUR) + (unsigned long)cpu * cstride);', 'o->cur = 0;'),
        ('cached stride', '(unsigned long)cpu * cstride);\n    o->cur_pri', '(unsigned long)cpu * 8ul);\n    o->cur_pri'),
        ('running priority', 'o->cur_pri = *(const volatile unsigned short *)(b + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + (unsigned long)cpu * cstride);', 'o->cur_pri = 0;'),
        ('outstanding', 'ps5_fw(PS5_FW_PS5_OFF_RUNQ_OUTSTANDING) + wsz * cpu', 'ps5_fw(PS5_FW_PS5_OFF_RUNQ_OUTSTANDING) + 2 * wsz * cpu'),
        ('pending', 'o->pending = b[ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING) + cpu];', 'o->pending = 0;'),
        ('cpu range', 'cpu >= LKL_HOST_RQ_CPUS ||', 'cpu > LKL_HOST_RQ_CPUS ||'),
        ('no scheduler model', 'if (b == NULL ||', 'if (0 ||'),
    ]


class RqProbe(unittest.TestCase):
    def build_run(self, tmp, name, inc_text=None):
        test = (ROOT / 'tests/ps5_rqprobe_host.c').read_text()
        if inc_text is not None:
            d = Path(tmp) / name
            d.mkdir()
            for f in ('ps5_pri.c', 'ps5_cpu.inc'):
                shutil.copy(PS5 / f, d / f)
            (d / 'ps5_rqprobe.inc').write_text(inc_text)
            test = test.replace('#include "ps5_pri.c"', '#include "%s"' % (d / 'ps5_pri.c'))
        c = Path(tmp) / (name + '.c')
        c.write_text(test)
        exe = Path(tmp) / name
        r = subprocess.run(CC + ['-Itests'] + INC + [str(c), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0 and inc_text is not None:
            return r
        self.assertEqual(r.returncode, 0, r.stderr[-1200:])
        return subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp), timeout=120)

    def test_model(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            r = self.build_run(tmp, 'clean')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_rqprobe_host: ok', r.stdout)

    def test_mutants(self):
        src = (PS5 / 'ps5_rqprobe.inc').read_text()
        survivors = []
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            for i, (name, old, new) in enumerate(mutants()):
                self.assertEqual(src.count(old), 1, name)
                r = self.build_run(tmp, 'm%d' % i, src.replace(old, new, 1))
                if r.returncode == 0:
                    survivors.append(name)
        self.assertEqual(survivors, [], 'surviving mutants')


if __name__ == '__main__':
    unittest.main()
