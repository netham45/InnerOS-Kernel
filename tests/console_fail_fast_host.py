#!/usr/bin/env python3
"""Exercise Ubuntu log fail-fast without touching the console."""

import importlib.util
import io
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("ps5_console", ROOT / "ps5/console.py")
console = importlib.util.module_from_spec(spec)
spec.loader.exec_module(console)


class FakeSocket:
    def __init__(self, chunks):
        self.chunks = iter(chunks)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False

    def settimeout(self, *_):
        pass

    def recv(self, *_):
        return next(self.chunks, b"")


class CapturedOutput:
    def __init__(self):
        self.buffer = io.BytesIO()


fatal = b'{"event":"linux_process_runtime_error"}\n'
with patch.object(console.socket, "create_connection",
                  return_value=FakeSocket([b"prefix\n" + fatal[:13],
                                           fatal[13:] + b"other\n"])):
    output = CapturedOutput()
    with patch.object(console.sys, "stdout", output):
        try:
            console.pull_logs("unused", 1, 1, 1, fail_fast_runtime=True)
        except console.ConsoleError as error:
            assert str(error) == "fatal guest runtime event"
        else:
            raise AssertionError("fatal event crossed a receive boundary")
    assert fatal in output.buffer.getvalue()

with patch.object(console.socket, "create_connection",
                  return_value=FakeSocket([fatal, b"EXIT 0\n"])):
    output = CapturedOutput()
    with patch.object(console.sys, "stdout", output):
        console.pull_logs("unused", 1, 1, 1)
    assert output.buffer.getvalue().endswith(b"EXIT 0\n")

print("PASS console fail-fast host")
