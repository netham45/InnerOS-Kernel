#!/usr/bin/env python3
"""The opt-in PS5 guest THP build switch (make CORE_THP=1 / kernel.py --thp / build.py --thp): default OFF everywhere (default cache keys and make plans unchanged); ON = the kernel fragment
config/lkl-ps5-thp.config (keyed by its sha256) + core -DLKL_PS5_MAP2M=1 + a separate `-thp` kernel build dir; the pair is enforced by pack.py."""
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
import kernel_cache  # noqa: E402


def make_plan(*extra):
    done = subprocess.run(['make', '-n', '-C', str(ROOT), 'core-kernel-native', 'LKL_TARGET=ps5', *extra], capture_output=True, text=True)
    return done


class ThpOptIn(unittest.TestCase):
    def identity(self, **kw):
        tool = {name: 'x' for name in ('cc', 'hostcc', 'ld', 'as', 'ar', 'nm', 'objcopy', 'objdump', 'make', 'flex', 'bison', 'm4', 'bc', 'perl')}
        return kernel_cache.identity(ROOT, '0' * 40, b'base', 'kernel', '', tool, {}, False, True, **kw)

    def test_cache_key_default_unchanged_and_thp_keyed_by_the_fragment(self):
        default, thp = self.identity(), self.identity(thp=True)
        self.assertNotIn('thp_fragment_sha256', default)
        self.assertEqual(thp['thp_fragment_sha256'], kernel_cache.file_digest(ROOT / 'config/lkl-ps5-thp.config'))
        self.assertNotEqual(kernel_cache.content_key(default), kernel_cache.content_key(thp))
        self.assertEqual(kernel_cache.content_key(default), kernel_cache.content_key(self.identity(thp=False)))

    def test_make_plan_default_has_no_thp(self):
        done = make_plan()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertNotIn('--thp', done.stdout)
        self.assertNotIn('-thp', done.stdout.split('--output')[1].split()[0])

    def test_make_plan_thp(self):
        done = make_plan('CORE_THP=1')
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn('--thp', done.stdout)
        self.assertTrue(done.stdout.split('--output')[1].split()[0].endswith('-quartet-thp'), done.stdout)
        obj = 'build/zz-thp-plan/obj/core/host/host_timer.o'
        on = subprocess.run(['make', '-n', '-C', str(ROOT), 'LKL_TARGET=ps5', 'CORE_THP=1', 'CORE_BUILD=build/zz-thp-plan', obj], capture_output=True, text=True).stdout
        off = subprocess.run(['make', '-n', '-C', str(ROOT), 'LKL_TARGET=ps5', 'CORE_BUILD=build/zz-thp-plan', obj], capture_output=True, text=True).stdout
        self.assertIn('-DLKL_PS5_MAP2M=1', on)
        self.assertNotIn('LKL_PS5_MAP2M', off)

    def test_thp_needs_the_quartet_kernel(self):
        done = subprocess.run(['make', '-n', '-C', str(ROOT), 'core-kernel-native', 'LKL_TARGET=freebsd', 'CORE_THP=1'], capture_output=True, text=True)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn('CORE_THP=1 needs the quartet kernel', done.stderr + done.stdout)

    def test_kernel_py_thp_flag_and_pack_pairing(self):
        help_text = subprocess.run([sys.executable, str(ROOT / 'core/build/kernel.py'), '--help'], capture_output=True, text=True).stdout
        self.assertIn('--thp', help_text)
        pack = (ROOT / 'core/build/pack.py').read_text()
        self.assertIn("flags = args.flags.read_text()", pack)
        self.assertIn("config = args.config.read_text().splitlines()", pack)
        self.assertIn("thp_core = '-DLKL_PS5_MAP2M=1' in flags", pack)
        self.assertIn("thp_kernel = 'CONFIG_LKL_EXT_USER_THP=y' in config", pack)
        self.assertIn("if thp_core != thp_kernel:", pack)
        self.assertIn('CORE_THP', (ROOT / 'core/build/build.py').read_text())


if __name__ == '__main__':
    unittest.main()
