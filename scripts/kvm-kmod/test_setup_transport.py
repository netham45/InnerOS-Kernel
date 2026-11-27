#!/usr/bin/env python3
"""Setup transport failure injection; never contact SSH, QEMU, or a guest."""
import ast
import base64
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import setup_transport as transport

spec = importlib.util.spec_from_file_location("setup_frontend", HERE.parent / "kvm-kmod.py")
frontend = importlib.util.module_from_spec(spec)
spec.loader.exec_module(frontend)
BANNER = "Connection timed out during banner exchange\nConnection to 127.0.0.1 port 2360 timed out\n"
CONNECT = "ssh: connect to host 127.0.0.1 port 2360: Connection timed out\n"


def result(status=0, stdout="ok", stderr=""):
    return subprocess.CompletedProcess([], status, stdout, stderr)


class TransportTests(unittest.TestCase):
    def test_connect_and_banner_recovery_record_each_attempt_and_timing(self):
        attempts = []
        with mock.patch.object(transport.subprocess, "run", side_effect=[
            result(255, "", CONNECT), result(255, "", BANNER), result()
        ]) as run, mock.patch.object(transport.time, "monotonic", side_effect=[1, 1.25, 2, 2.5, 3, 3.75]):
            actual = transport.run_setup_transport(["ssh", "host"], attempts=attempts,
                                                  timeout=17, capture_output=True, check=False)
        self.assertEqual(actual.returncode, 0)
        self.assertEqual(run.call_count, 3)
        self.assertEqual([x["attempt"] for x in attempts], [1, 2, 3])
        self.assertEqual([x["duration_seconds"] for x in attempts], [0.25, 0.5, 0.75])
        self.assertEqual([x["retry_reason"] for x in attempts],
                         ["ssh-connect-timeout", "ssh-banner-timeout", None])
        self.assertEqual([x["retry_scheduled"] for x in attempts], [True, True, False])
        self.assertTrue(all(x["started_at"] and not x["timed_out"] for x in attempts))
        self.assertTrue(all(call.kwargs["timeout"] == 17 for call in run.call_args_list))

    def test_third_failure_stays_failure_and_never_tries_four(self):
        attempts = []
        with mock.patch.object(transport.subprocess, "run", return_value=result(255, "", BANNER)) as run:
            actual = transport.run_setup_transport(["ssh", "host"], attempts=attempts)
        self.assertEqual(actual.returncode, 255)
        self.assertEqual(run.call_count, 3)
        self.assertEqual(len(attempts), 3)
        self.assertFalse(attempts[-1]["retry_scheduled"])

    def test_rsync_transport_statuses_retry_but_data_failures_do_not(self):
        for status in (12, 255):
            with self.subTest(status=status), mock.patch.object(transport.subprocess, "run", side_effect=[
                result(status, "", CONNECT), result()
            ]) as run:
                attempts = []
                self.assertEqual(transport.run_setup_transport(["rsync", "source", "target"],
                                 attempts=attempts).returncode, 0)
                self.assertEqual(run.call_count, 2)
        with mock.patch.object(transport.subprocess, "run", return_value=result(23, "", CONNECT)) as run:
            self.assertEqual(transport.run_setup_transport(["rsync"], attempts=[]).returncode, 23)
            run.assert_called_once()

    def test_other_errors_and_remote_statuses_are_single_attempt(self):
        cases = [(255, "Permission denied (publickey)."),
                 (255, "Connection reset by peer"),
                 (255, "ssh: connect to host x port 22: Connection refused"),
                 (255, "Timeout, server x not responding."),
                 (1, CONNECT), (124, BANNER), (0, BANNER)]
        for status, stderr in cases:
            with self.subTest(status=status, stderr=stderr), mock.patch.object(
                transport.subprocess, "run", return_value=result(status, "", stderr)
            ) as run:
                attempts = []
                self.assertEqual(transport.run_setup_transport(["ssh", "host"], attempts=attempts).returncode, status)
                self.assertEqual(len(attempts), 1)
                run.assert_called_once()
        with mock.patch.object(transport.subprocess, "run", return_value=result(255, "", BANNER)) as run:
            transport.run_setup_transport(["some-other-program"], attempts=[])
            run.assert_called_once()

    def test_command_deadline_is_not_retried_and_partial_bytes_are_preserved(self):
        attempts = []
        error = subprocess.TimeoutExpired(["ssh"], 17, output=b"out\x80", stderr=b"err\xff")
        with mock.patch.object(transport.subprocess, "run", side_effect=error) as run:
            with self.assertRaises(subprocess.TimeoutExpired):
                transport.run_setup_transport(["ssh"], attempts=attempts, timeout=17)
        run.assert_called_once()
        self.assertTrue(attempts[0]["timed_out"])
        self.assertFalse(attempts[0]["retry_scheduled"])
        self.assertIsNone(attempts[0]["exit_status"])
        self.assertEqual(base64.b64decode(attempts[0]["stdout_base64"]), b"out\x80")

    def test_os_error_is_recorded_once(self):
        attempts = []
        with mock.patch.object(transport.subprocess, "run", side_effect=OSError("not found")) as run:
            with self.assertRaises(OSError):
                transport.run_setup_transport(["ssh"], attempts=attempts)
        run.assert_called_once()
        self.assertEqual(len(attempts), 1)
        self.assertIn("not found", attempts[0]["error"])


class FrontendTests(unittest.TestCase):
    def invoke(self, argv, responses):
        output = io.StringIO()
        with mock.patch.object(frontend.sys, "argv", ["kvm-kmod.py", *argv]), mock.patch.object(
            frontend.subprocess, "run", side_effect=responses
        ) as run, contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO()):
            status = frontend.main()
        return status, [json.loads(line) for line in output.getvalue().splitlines()], run

    def test_setup_host_transport_retries_and_injects_the_same_helper(self):
        status, rows, run = self.invoke(["stage-inputs", "--slot", "6"],
                                       [result(255, "", BANNER), result(0, '{"exit_status":0}\n')])
        self.assertEqual(status, 0)
        self.assertEqual(run.call_count, 2)
        self.assertEqual(len(rows[0]["transport_attempts"]), 2)
        self.assertEqual(rows[-1]["exit_status"], 0)
        self.assertNotIn("exit_status", rows[0], "transport metadata must not masquerade as a guest result")
        injected = run.call_args.kwargs["input"]
        self.assertNotIn("# INJECT_SETUP_TRANSPORT", injected)
        self.assertIn("def run_setup_transport", injected)
        compile(injected, "injected-inputs", "exec")

    def test_setup_exhaustion_is_nonzero_with_three_attempts(self):
        status, rows, run = self.invoke(["stage-inputs", "--slot", "6"], [result(255, "", CONNECT)] * 3)
        self.assertEqual(status, 255)
        self.assertEqual(run.call_count, 3)
        self.assertEqual(rows[0]["transport_exit_status"], 255)
        self.assertEqual(len(rows[0]["transport_attempts"]), 3)

    def test_plain_product_run_never_retries_even_for_matching_diagnostic(self):
        status, rows, run = self.invoke(["run", "--slot", "6", "--timeout", "17", "--", "false"],
                                       [result(255, "", BANNER)])
        self.assertEqual(status, 255)
        run.assert_called_once()
        self.assertEqual(rows, [])

    def test_explicit_setup_run_keeps_timeout_and_request_flag(self):
        status, rows, run = self.invoke(["run", "--slot", "6", "--setup-transport", "--timeout", "17", "--", "true"],
                                       [result(255, "", CONNECT), result(0, '{"exit_status":0}\n')])
        self.assertEqual(status, 0)
        self.assertEqual(run.call_count, 2)
        request = json.loads(shlex.split(run.call_args.args[0][-1])[-1])
        self.assertTrue(request["setup_transport"])
        self.assertEqual(request["timeout"], 17)
        self.assertEqual(len(rows[0]["transport_attempts"]), 2)

    def test_sync_transfer_and_post_sync_setup_are_both_auditable(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "payload").write_text("fixture")
            with mock.patch.object(frontend, "ROOT", root), mock.patch.object(
                frontend, "resolve_ssh_key", return_value=root / "key"
            ):
                status, rows, run = self.invoke(["sync", "--slot", "6", "payload"], [
                    result(255, "", BANNER), result(), result(0, '{"exit_status":0}\n')])
        self.assertEqual(status, 0)
        self.assertEqual(run.call_count, 3)
        self.assertEqual(rows[0]["hop"], "workstation-to-guest-rsync")
        self.assertEqual(len(rows[0]["transport_attempts"]), 2)
        request = json.loads(shlex.split(run.call_args.args[0][-1])[-1])
        self.assertTrue(request["setup_transport"])
        self.assertEqual(request["action"], "run")


class GuestTests(unittest.TestCase):
    def namespace(self):
        tree = ast.parse((HERE / "remote.py").read_text())
        selected = ast.Module(body=[n for n in tree.body if isinstance(n, ast.FunctionDef) and
                                    n.name in {"decode_output", "invoke", "guest"}], type_ignores=[])
        namespace = {"base64": base64, "subprocess": subprocess, "shlex": shlex,
                     "SSH": ["ssh", "host"], "run_setup_transport": transport.run_setup_transport}
        exec(compile(selected, "guest-setup", "exec"), namespace)
        return namespace

    def test_guest_probe_single_attempt_and_opt_in_setup_three(self):
        namespace = self.namespace()
        with mock.patch.object(subprocess, "run", return_value=result(255, b"", BANNER.encode())) as run:
            self.assertEqual(namespace["guest"]("false", 47).returncode, 255)
            run.assert_called_once()
        attempts = []
        with mock.patch.object(subprocess, "run", side_effect=[result(255, b"", BANNER.encode()), result(0, b"ok", b"")]) as run:
            actual = namespace["guest"]("true", 47, setup_attempts=attempts)
        self.assertEqual(actual.returncode, 0)
        self.assertEqual(actual.stdout, "ok")
        self.assertEqual(len(attempts), 2)
        self.assertTrue(all(call.kwargs["timeout"] == 47 for call in run.call_args_list))


class StagingTests(unittest.TestCase):
    def stage(self, failures):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            images = root / "images"; images.mkdir()
            slot = root / "slot6"; slot.mkdir()
            namespace = {"__name__": "inputs_host_test"}
            source = (HERE / "inputs.py").read_text().replace("# INJECT_SETUP_TRANSPORT", (HERE / "setup_transport.py").read_text())
            exec(compile(source, "injected-inputs", "exec"), namespace)
            entries = {}
            for name in namespace["NAMES"]:
                path = images / name
                if name == "scratch.base.ext4":
                    with path.open("wb") as stream: stream.truncate(64 * 1024**2)
                else: path.write_bytes(b"fixture")
                entries[name] = {"path": str(path), "sha256": namespace["ROOT_SHA256"] if name == "rootfs.base.ext4" else name, "bytes": path.stat().st_size}
            manifest = images / "inputs.json"
            manifest.write_text(json.dumps({"inputs": entries}))
            namespace.update(BASE=root, IMAGES=images, MANIFEST=manifest,
                             digest=lambda path: entries[path.name]["sha256"])
            scratch_calls = []
            def run(command, **kwargs):
                if command[0] == "rsync" and command[-2].endswith("scratch.base.ext4"):
                    scratch_calls.append(command)
                    if len(scratch_calls) <= failures:
                        return result(255, "", BANNER)
                if command[0] == "ssh" and command[-1].startswith("sha256 -q "):
                    name = Path(shlex.split(command[-1])[-1]).name
                    if name == "scratch.ext4": name = "scratch.base.ext4"
                    return result(0, entries[name]["sha256"] + "\n")
                return result()
            stdout = io.StringIO()
            with mock.patch.object(subprocess, "run", side_effect=run), contextlib.redirect_stdout(stdout):
                status = namespace["main"]({"slot": 6, "timeout": 600})
            record = json.loads(stdout.getvalue())
            ledger = json.loads((slot / "records.jsonl").read_text())
            self.assertEqual(record, ledger)
            return status, record, len(scratch_calls)

    def test_recovered_staging_attempts_are_in_the_ledger(self):
        status, record, calls = self.stage(2)
        self.assertEqual(status, 0)
        self.assertEqual(calls, 3)
        step = next(s for s in record["steps"] if s["command"][0] == "rsync" and s["command"][-2].endswith("scratch.base.ext4"))
        self.assertEqual([a["exit_status"] for a in step["transport_attempts"]], [255, 255, 0])
        self.assertTrue(all("duration_seconds" in a and "started_at" in a for a in step["transport_attempts"]))
        self.assertTrue(all(entry["verified"] for entry in record["inputs"].values()))

    def test_three_staging_failures_fail_without_verifying_any_inputs(self):
        status, record, calls = self.stage(99)
        self.assertEqual(status, 1)
        self.assertEqual(record["exit_status"], 255)
        self.assertEqual(calls, 3)
        self.assertFalse(any(entry["verified"] for entry in record["inputs"].values()))


class DriverScopeTests(unittest.TestCase):
    def test_only_infrastructure_calls_opt_in(self):
        expected = {"install-matching-bundle", "build-native", "prepare-private-scratch", "install-blob"}
        for name, extra in (("core-k2.py", set()), ("core-k5.py", {"prepare-private-image", "free-slot-disk"})):
            tree = ast.parse((HERE.parent / name).read_text())
            flagged = {call.args[0].value for call in ast.walk(tree) if isinstance(call, ast.Call) and
                       isinstance(call.func, ast.Attribute) and call.func.attr == "run" and call.args and
                       isinstance(call.args[0], ast.Constant) and any(k.arg == "setup_transport" and
                       isinstance(k.value, ast.Constant) and k.value.value is True for k in call.keywords)}
            self.assertEqual(flagged, (expected - {"prepare-private-scratch"}) | extra if extra else expected)
        tree = ast.parse((HERE.parent / "core-k6.py").read_text())
        plan = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "plan")
        flagged = {n.elts[0].value for n in ast.walk(plan) if isinstance(n, ast.Tuple) and len(n.elts) == 2 and
                   isinstance(n.elts[0], ast.Constant) and isinstance(n.elts[1], ast.List) and
                   any(isinstance(x, ast.Constant) and x.value == "--setup-transport" for x in n.elts[1].elts)}
        self.assertEqual(flagged, {"install-frozen-abi", "build-native"})


if __name__ == "__main__":
    unittest.main()