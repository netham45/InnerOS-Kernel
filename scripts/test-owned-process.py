#!/usr/bin/env python3
"""Bounded regressions for PID1 owned-process cancellation and cleanup."""

import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest


SCRIPTS = Path(__file__).resolve().parent
OWNED_PROCESS = SCRIPTS / "owned_process.py"
TEST_TIMEOUT = 5


class OwnedProcessTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="owned-process-test-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.owner = self.root / "owner.json"
        self.abort = self.root / "abort.json"
        self.token = "owned-process-test"

    def helper_command(self, command):
        return [
            sys.executable, str(OWNED_PROCESS), "run",
            "--owner-file", str(self.owner),
            "--abort-file", str(self.abort),
            "--token", self.token,
            "--grace", "0.2", "--", *command,
        ]

    def force_cleanup(self, helper):
        try:
            record = json.loads(self.owner.read_text())
            os.killpg(record["process_group"], signal.SIGKILL)
        except (FileNotFoundError, ProcessLookupError, KeyError,
                json.JSONDecodeError):
            pass
        if helper.poll() is None:
            helper.kill()
        helper.wait()

    def communicate(self, helper):
        try:
            return helper.communicate(timeout=TEST_TIMEOUT)
        except subprocess.TimeoutExpired:
            self.force_cleanup(helper)
            self.fail(f"owned process helper exceeded {TEST_TIMEOUT}s bound")

    def wait_for_path(self, path):
        deadline = time.monotonic() + 2
        while not path.exists():
            if time.monotonic() >= deadline:
                self.fail(f"timed out waiting for {path}")
            time.sleep(0.01)

    def assert_pid_gone(self, pid):
        deadline = time.monotonic() + 2
        while True:
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                return
            if time.monotonic() >= deadline:
                self.fail(f"owned descendant {pid} survived cleanup")
            time.sleep(0.01)

    def test_normal_exit_cleans_orphan_descendant(self):
        descendant = self.root / "descendant.pid"
        leader = (
            "import pathlib,subprocess,sys; "
            "child=subprocess.Popen([sys.executable,'-c',"
            "'import time; time.sleep(30)']); "
            "pathlib.Path(sys.argv[1]).write_text(str(child.pid))"
        )
        helper = subprocess.Popen(
            self.helper_command([sys.executable, "-c", leader, str(descendant)]),
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        output, _ = self.communicate(helper)
        self.assertEqual(helper.returncode, 0, output.decode(errors="replace"))
        self.assert_pid_gone(int(descendant.read_text()))
        self.assertFalse(self.owner.exists())

    def test_abort_before_publication_stops_new_group(self):
        scenario = r'''
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
import subprocess
import sys
import owned_process

owner, abort, token = sys.argv[1:4]
actual_popen = subprocess.Popen
def publish_abort(*arguments, **keywords):
    Path(abort).write_text("requested\n")
    return actual_popen(*arguments, **keywords)
args = SimpleNamespace(
    owner_file=owner,
    abort_file=abort,
    token=token,
    grace=0.2,
    command=[sys.executable, "-c", "import time; time.sleep(30)"],
)
with patch.object(owned_process.subprocess, "Popen", side_effect=publish_abort):
    status = owned_process.run_owned(args)
raise SystemExit(0 if status == 143 else status or 1)
'''
        environment = os.environ.copy()
        environment["PYTHONPATH"] = str(SCRIPTS)
        helper = subprocess.Popen(
            [sys.executable, "-c", scenario, str(self.owner),
             str(self.abort), self.token],
            cwd=SCRIPTS, env=environment,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        output, _ = self.communicate(helper)
        self.assertEqual(helper.returncode, 0, output.decode(errors="replace"))
        self.assertFalse(self.owner.exists())

    def test_controller_term_cleans_owned_group(self):
        runtime_pid = self.root / "runtime.pid"
        command = (
            "import os,pathlib,sys,time; "
            "pathlib.Path(sys.argv[1]).write_text(str(os.getpid())); "
            "time.sleep(30)"
        )
        helper = subprocess.Popen(
            self.helper_command(
                [sys.executable, "-c", command, str(runtime_pid)]
            ),
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        try:
            self.wait_for_path(self.owner)
            self.wait_for_path(runtime_pid)
            pid = int(runtime_pid.read_text())
            helper.send_signal(signal.SIGTERM)
            output, _ = self.communicate(helper)
        finally:
            if helper.poll() is None:
                self.force_cleanup(helper)
        self.assertEqual(helper.returncode, 143, output.decode(errors="replace"))
        self.assert_pid_gone(pid)
        self.assertFalse(self.owner.exists())


if __name__ == "__main__":
    unittest.main()
