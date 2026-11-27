#!/usr/bin/env python3
"""Host-only frontend transport tests: every subprocess call is mocked."""
import base64
import importlib.util
import io
import json
from pathlib import Path
import shlex
import subprocess
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("kvm_kmod_frontend", HERE.parent / "kvm-kmod.py")
frontend = importlib.util.module_from_spec(spec)
spec.loader.exec_module(frontend)

from recovery_budget import STOP_BUDGET_SECONDS, TIMEOUTS


class ShutdownTransportTests(unittest.TestCase):
    def invoke(self, arguments, *, result=None, error=None):
        stdout_bytes, stderr_bytes = io.BytesIO(), io.BytesIO()
        stdout = io.TextIOWrapper(stdout_bytes, encoding="utf-8", newline="", write_through=True)
        stderr = io.TextIOWrapper(stderr_bytes, encoding="utf-8", newline="", write_through=True)
        with mock.patch.object(frontend.sys, "argv", ["kvm-kmod.py", *arguments]), \
             mock.patch.object(frontend.sys, "stdout", stdout), \
             mock.patch.object(frontend.sys, "stderr", stderr), \
             mock.patch.object(frontend.subprocess, "run", return_value=result,
                               side_effect=error) as ssh, \
             mock.patch.object(frontend, "resolve_ssh_key",
                               side_effect=AssertionError("host SSH must not resolve a guest key")):
            status = frontend.main()
        stdout.flush()
        stderr.flush()
        return status, stdout_bytes.getvalue(), stderr_bytes.getvalue(), ssh

    def assert_bounded_shutdown(self, ssh, action):
        ssh.assert_called_once()
        command = ssh.call_args.args[0]
        self.assertEqual(command[:4], ["ssh", "-o", "ConnectTimeout=" + str(TIMEOUTS["host_connect"]),
                                      "test-kvmhost.invalid"])
        remote = shlex.split(command[4])
        self.assertEqual(remote[:2], ["python3", "-"])
        request = json.loads(remote[2])
        self.assertEqual(request["action"], action)
        self.assertEqual(request["slot"], 2)
        self.assertEqual(request["timeouts"], TIMEOUTS)
        options = ssh.call_args.kwargs
        self.assertEqual(options["timeout"], STOP_BUDGET_SECONDS)
        self.assertIs(options["capture_output"], True)
        self.assertIs(options["check"], False)
        self.assertNotIn("text", options)
        self.assertIsInstance(options["input"], bytes)
        self.assertTrue(options["input"])
        self.assertNotIn(b"# INJECT_SHARED_DEBUG_FINDINGS", options["input"])

    def test_timeout_emits_one_record_and_preserves_binary_partial_streams(self):
        partial_stdout = b'{"exit_status":0,"partial":"\x80\x00\r\n'
        partial_stderr = b"ssh diagnostic\xff\r\n"
        for action in ("down", "reset"):
            with self.subTest(action=action):
                error = subprocess.TimeoutExpired(["ssh"], STOP_BUDGET_SECONDS,
                                                   output=partial_stdout, stderr=partial_stderr)
                status, stdout, stderr, ssh = self.invoke(
                    [action, "--slot", "2", "--host", "test-kvmhost.invalid"], error=error)
                self.assertEqual(status, 1)
                self.assertEqual(stderr, b"")
                self.assertEqual(len(stdout.splitlines()), 1)
                record = json.loads(stdout)
                self.assertEqual(record["command"], action)
                self.assertEqual(record["slot"], 2)
                self.assertIsNone(record["exit_status"])
                self.assertIs(record["timed_out"], True)
                self.assertEqual(record["stop_budget_seconds"], STOP_BUDGET_SECONDS)
                self.assertIn("timed out", record["error"])
                self.assertEqual(record["stdout"], partial_stdout.decode("utf-8", errors="replace"))
                self.assertEqual(record["stderr"], partial_stderr.decode("utf-8", errors="replace"))
                self.assertEqual(base64.b64decode(record["non_utf8_output"]["stdout_base64"]),
                                 partial_stdout)
                self.assertEqual(base64.b64decode(record["non_utf8_output"]["stderr_base64"]),
                                 partial_stderr)
                self.assert_bounded_shutdown(ssh, action)

    def test_timeout_utf8_and_absent_partial_streams(self):
        for partial_stdout, partial_stderr in (("partial λ\r\n".encode(), b"warning\n"), (None, None)):
            with self.subTest(stdout=partial_stdout):
                error = subprocess.TimeoutExpired(["ssh"], STOP_BUDGET_SECONDS,
                                                   output=partial_stdout, stderr=partial_stderr)
                status, stdout, stderr, ssh = self.invoke(
                    ["down", "--slot", "2", "--host", "test-kvmhost.invalid"], error=error)
                record = json.loads(stdout)
                self.assertEqual(status, 1)
                self.assertIsNone(record["exit_status"])
                self.assertIs(record["timed_out"], True)
                self.assertEqual(record["stdout"].encode(), partial_stdout or b"")
                self.assertEqual(record["stderr"].encode(), partial_stderr or b"")
                self.assertEqual(record["non_utf8_output"], {})
                self.assertEqual(stderr, b"")
                self.assertEqual(len(stdout.splitlines()), 1)
                self.assert_bounded_shutdown(ssh, "down")

    def test_nonzero_escalation_preserves_remote_json_and_actual_ssh_status(self):
        for action in ("down", "reset"):
            for ssh_status in (1, 7, 255, -15):
                with self.subTest(action=action, ssh_status=ssh_status):
                    remote_record = {"command": action, "exit_status": 1, "timed_out": False,
                                     "shutdown": {"stopped": True, "escalated": True,
                                                  "phases": ["qmp", "SIGTERM"]}}
                    remote_stdout = (json.dumps(remote_record) + "\r\n").encode()
                    remote_stderr = b"SSH diagnostic\xff\r\n"
                    result = subprocess.CompletedProcess(["ssh"], ssh_status,
                                                         stdout=remote_stdout, stderr=remote_stderr)
                    status, stdout, stderr, ssh = self.invoke(
                        [action, "--slot", "2", "--host", "test-kvmhost.invalid"], result=result)
                    self.assertEqual(status, ssh_status)
                    self.assertEqual(stdout, remote_stdout)
                    self.assertEqual(stderr, remote_stderr)
                    self.assertEqual(json.loads(stdout), remote_record)
                    self.assert_bounded_shutdown(ssh, action)

    def test_normal_transport_forwards_even_non_utf8_output_verbatim(self):
        for action in ("down", "reset"):
            with self.subTest(action=action):
                result = subprocess.CompletedProcess(["ssh"], 0, stdout=b"raw\x80\x00\r\n",
                                                     stderr=b"diagnostic\xff\r\n")
                status, stdout, stderr, ssh = self.invoke(
                    [action, "--slot", "2", "--host", "test-kvmhost.invalid"], result=result)
                self.assertEqual(status, 0)
                self.assertEqual(stdout, result.stdout)
                self.assertEqual(stderr, result.stderr)
                self.assert_bounded_shutdown(ssh, action)

    def test_non_setup_actions_keep_inherited_streams_and_existing_transport_options(self):
        for arguments in (["run", "--", "true"], ["savecore"]):
            with self.subTest(action=arguments[0]):
                arguments = [arguments[0], "--slot", "2", "--host", "test-kvmhost.invalid",
                             *arguments[1:]]
                result = subprocess.CompletedProcess(["ssh"], 7)
                status, stdout, stderr, ssh = self.invoke(arguments, result=result)
                self.assertEqual(status, 7)
                self.assertEqual((stdout, stderr), (b"", b""))
                ssh.assert_called_once()
                options = ssh.call_args.kwargs
                self.assertEqual(set(options), {"input", "text", "check"})
                self.assertIs(options["text"], True)
                self.assertIs(options["check"], False)
                self.assertIsInstance(options["input"], str)

    def test_setup_actions_record_attempts_and_forward_the_actual_remote_result(self):
        for arguments in (["up", "--tier", "14"], ["stage-inputs"]):
            with self.subTest(action=arguments[0]):
                arguments = [arguments[0], "--slot", "2", "--host", "test-kvmhost.invalid",
                             *arguments[1:]]
                remote_record = {"command": arguments[0], "exit_status": 7, "timed_out": False}
                result = subprocess.CompletedProcess(["ssh"], 7,
                                                     stdout=json.dumps(remote_record) + "\n",
                                                     stderr="diagnostic\n")
                status, stdout, stderr, ssh = self.invoke(arguments, result=result)
                self.assertEqual(status, 7)
                records = [json.loads(line) for line in stdout.decode().splitlines()]
                self.assertEqual(records[-1], remote_record)
                self.assertEqual(records[0]["kind"], "setup_transport")
                self.assertNotIn("exit_status", records[0])
                self.assertEqual(records[0]["transport_exit_status"], 7)
                self.assertEqual(len(records[0]["transport_attempts"]), 1)
                self.assertEqual(stderr, b"diagnostic\n")
                ssh.assert_called_once()
                options = ssh.call_args.kwargs
                self.assertEqual(set(options), {"input", "text", "check", "capture_output"})
                self.assertIs(options["capture_output"], True)
                self.assertIs(options["text"], True)
                self.assertIs(options["check"], False)
                self.assertIsInstance(options["input"], str)


if __name__ == "__main__":
    unittest.main()
