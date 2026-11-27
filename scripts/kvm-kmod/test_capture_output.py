#!/usr/bin/env python3
"""Exercise the remote capture functions without executing the guest program."""
import ast
import base64
from pathlib import Path
import subprocess
import sys
import unittest

source = ast.parse(Path(__file__).with_name("remote.py").read_text())
functions = ast.Module(body=[node for node in source.body
                             if isinstance(node, ast.FunctionDef)
                             and node.name in {"decode_output", "invoke"}], type_ignores=[])
namespace = {"base64": base64, "subprocess": subprocess}
exec(compile(functions, "remote-capture", "exec"), namespace)


class CaptureTests(unittest.TestCase):
    def test_binary_exit_status_and_lossless_payload(self):
        result = namespace["invoke"]([sys.executable, "-c",
            "import os; os.write(1, b'out\\x80'); os.write(2, b'err\\xff'); raise SystemExit(7)"])
        self.assertEqual(result.returncode, 7)
        self.assertEqual(result.stdout, "out\ufffd")
        self.assertEqual(result.stderr, "err\ufffd")
        self.assertEqual(base64.b64decode(result.non_utf8_output["stdout_base64"]), b"out\x80")
        self.assertEqual(base64.b64decode(result.non_utf8_output["stderr_base64"]), b"err\xff")

    def test_utf8_does_not_duplicate_output(self):
        self.assertEqual(namespace["decode_output"]("ok\u03bb".encode(), b""), ("ok\u03bb", "", {}))

    def test_timeout_payload_stays_lossless(self):
        with self.assertRaises(subprocess.TimeoutExpired) as caught:
            namespace["invoke"]([sys.executable, "-c",
                "import os,time; os.write(1, b'partial\\x80'); time.sleep(2)"], timeout=0.3)
        stdout, stderr, binary = namespace["decode_output"](caught.exception.stdout, caught.exception.stderr)
        self.assertEqual(stdout, "partial\ufffd")
        self.assertEqual(stderr, "")
        self.assertEqual(base64.b64decode(binary["stdout_base64"]), b"partial\x80")


if __name__ == "__main__":
    unittest.main()
