#!/usr/bin/env python3
"""Exercise shared K2–K5 blob mode and actual command rendering, without a VM."""
import ast
import importlib.util
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest

DRIVER = Path(__file__).resolve().parents[1] / 'core-k2.py'
spec = importlib.util.spec_from_file_location('core_stage_mode_host', DRIVER)
common = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = common
spec.loader.exec_module(common)


class NativeModeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tree = ast.parse(DRIVER.read_text())
        call = next(node for node in ast.walk(tree)
                    if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                    and node.func.attr == 'run' and node.args
                    and isinstance(node.args[0], ast.Constant)
                    and node.args[0].value == 'build-native')
        cls.command = compile(ast.Expression(call.args[1]), str(DRIVER), 'eval')

    def check_mode(self, flags, expected):
        header = (0x0045524F434C4B4C).to_bytes(8, 'little') + bytes(8)
        header += flags.to_bytes(4, 'little') + bytes(4)
        mode = common.native_core_test_flag(header)
        self.assertEqual(mode, expected)
        command = eval(self.command, {'GUEST': common.GUEST,
                                     'self': SimpleNamespace(core_test=mode)})
        self.assertIn(f'make LKL_CORE_TEST={expected} &&', command)
        self.assertNotIn(f'LKL_CORE_TEST={1 - expected}', command)

    def test_production_blob_builds_production_native_module(self):
        self.check_mode(0, 0)

    def test_test_blob_builds_test_native_module(self):
        self.check_mode(1, 1)

    def test_other_flag_bits_do_not_enable_tests(self):
        self.check_mode(0x80, 0)

    def test_test_bit_survives_other_flag_bits(self):
        self.check_mode(0x81, 1)


if __name__ == '__main__':
    unittest.main()
