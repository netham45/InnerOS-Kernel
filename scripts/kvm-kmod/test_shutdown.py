#!/usr/bin/env python3
"""Host-only shutdown regressions; every process and QMP peer is simulated.

Run directly with Python; remote.py is AST-extracted, never imported or executed
as a request handler. No VM, SSH connection, or non-test process is used.
"""
import ast
import contextlib
import fcntl
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock


FUNCTION_NAMES = {
    "qmp_read", "qmp_connect", "qmp", "qemu_start_time", "recorded_qemu",
    "process_alive", "running", "wait_stopped", "stop", "acquire_slot_lock",
    "shutdown",
}
SOURCE_PATH = Path(__file__).with_name("remote.py")
SOURCE = ast.parse(SOURCE_PATH.read_text())
FUNCTIONS = ast.Module(
    body=[node for node in SOURCE.body
          if isinstance(node, ast.FunctionDef) and node.name in FUNCTION_NAMES],
    type_ignores=[],
)
REMOTE_CODE = compile(FUNCTIONS, str(SOURCE_PATH), "exec")

# Keep the same phase structure as production, but no multi-second waits.
TIMEOUTS = {
    "qmp": 0.25,
    "stop_lock": 0.10,
    "stop_quit": 0.15,
    "stop_term": 0.15,
    "stop_kill": 0.25,
}
STOP_SECONDS = sum(TIMEOUTS[key] for key in
                   ("qmp", "stop_quit", "stop_term", "stop_kill"))
SCHEDULER_SLACK = 0.60

SIMULATED_QEMU = """
import os
import signal
import sys

signal.signal(signal.SIGTERM, signal.SIG_IGN if sys.argv[1] == "ignore-term"
              else lambda *_: os._exit(0))
signal.signal(signal.SIGUSR1, lambda *_: os._exit(0))
print("simulated-qemu-ready", flush=True)
while True:
    signal.pause()
"""


@contextlib.contextmanager
def fake_qemu(directory, *, ignore_term=False, matching=True, record=True):
    """Own and reap a fake child; its argv explicitly marks the simulated disk."""
    disk = directory / ("disk.qcow2" if matching else "simulated-unrelated.img")
    child = subprocess.Popen(
        [sys.executable, "-u", "-c", SIMULATED_QEMU,
         "ignore-term" if ignore_term else "term-exits", str(disk)],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    reaper = None
    try:
        if not select.select([child.stdout], [], [], 2)[0]:
            raise AssertionError("simulated QEMU failed to become ready")
        if child.stdout.readline() != b"simulated-qemu-ready\n":
            raise AssertionError("simulated QEMU exited before readiness")
        # Real QEMU is reaped by its launcher. Do likewise so a dead fake child
        # cannot masquerade as a running process merely because it is a zombie.
        reaper = threading.Thread(target=child.wait, daemon=True)
        reaper.start()
        if record:
            (directory / "qemu.pid").write_text(str(child.pid))
        yield child
    finally:
        if child.poll() is None:
            child.kill()
        child.wait(timeout=2)
        if reaper is not None:
            reaper.join(timeout=2)
        child.stdout.close()
        child.stderr.close()


class FakeQmp:
    """One local Unix QMP connection, with finite failure-mode lifetimes."""

    def __init__(self, path, child=None, mode="quit", handshake_delay=0):
        self.path = path
        self.child = child
        self.mode = mode
        self.handshake_delay = handshake_delay
        self.done = threading.Event()
        self.accepted = threading.Event()
        self.commands = []
        self.errors = []
        self.listener = None
        self.connection = None
        self.thread = None

    def __enter__(self):
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self.listener.bind(str(self.path))
            self.listener.listen(1)
            self.listener.settimeout(0.05)
            self.thread = threading.Thread(target=self.serve, daemon=True)
            self.thread.start()
            return self
        except BaseException:
            self.listener.close()
            self.path.unlink(missing_ok=True)
            raise

    def send(self, value):
        self.connection.sendall((json.dumps(value) + "\r\n").encode())

    def serve(self):
        try:
            while not self.done.is_set():
                try:
                    self.connection, _ = self.listener.accept()
                    break
                except socket.timeout:
                    continue
            if self.connection is None:
                return
            self.accepted.set()
            self.connection.settimeout(2)
            with self.connection.makefile("rb") as stream:
                self.send({"QMP": {"version": {}, "capabilities": []}})
                while not self.done.is_set():
                    line = stream.readline()
                    if not line:
                        return
                    command = json.loads(line)["execute"]
                    self.commands.append(command)
                    if command == "qmp_capabilities":
                        if self.mode == "hang":
                            self.done.wait(2)
                            return
                        if self.done.wait(self.handshake_delay):
                            return
                        self.send({"return": {}})
                    elif self.mode in ("flood", "trickle"):
                        # A per-read timeout never expires under this stream.
                        # The finite lifetime also keeps a broken client test
                        # bounded instead of leaking a forever-running thread.
                        deadline = time.monotonic() + 2
                        while not self.done.is_set() and time.monotonic() < deadline:
                            if self.mode == "trickle":
                                # Never finish a JSON line: progress on recv
                                # must not renew the absolute QMP deadline.
                                self.connection.sendall(b" ")
                            else:
                                self.send({"event": "SIMULATED_EVENT"})
                            self.done.wait(0.005)
                        return
                    elif command == "quit":
                        if self.mode == "quit":
                            self.child.send_signal(signal.SIGUSR1)
                            self.child.wait(timeout=2)
                        self.send({"return": {}})
                        return
                    else:
                        raise AssertionError(f"unexpected simulated QMP command: {command}")
        except (BrokenPipeError, ConnectionResetError, socket.timeout):
            # Deadline expiry deliberately disconnects the peer mid-exchange.
            pass
        except OSError as error:
            if not self.done.is_set():
                self.errors.append(error)
        except BaseException as error:
            self.errors.append(error)
        finally:
            if self.connection is not None:
                self.connection.close()

    def __exit__(self, *_):
        try:
            self.done.set()
            if self.connection is not None:
                try:
                    self.connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                self.connection.close()
            self.listener.close()
            self.thread.join(timeout=3)
            if self.thread.is_alive():
                raise AssertionError("simulated QMP thread failed to stop")
            if self.errors:
                raise AssertionError(f"simulated QMP server failed: {self.errors!r}")
        finally:
            self.path.unlink(missing_ok=True)


class ShutdownTests(unittest.TestCase):
    def setUp(self):
        self.resources = contextlib.ExitStack()
        self.addCleanup(self.resources.close)
        # Short Unix socket paths also work on hosts with restrictive sun_path.
        self.directory = Path(self.resources.enter_context(
            tempfile.TemporaryDirectory(prefix="shutdown-")))
        self.overlay = self.directory / "disk.qcow2"
        self.overlay.write_bytes(b"SIMULATED overlay; not a VM disk\n")
        self.namespace = {
            "Path": Path, "os": os, "signal": signal, "time": time,
            "json": json, "socket": socket, "fcntl": fcntl,
            "DIRECTORY": self.directory, "TIMEOUTS": dict(TIMEOUTS),
        }
        exec(REMOTE_CODE, self.namespace)
        self.assertEqual(FUNCTION_NAMES - self.namespace.keys(), set(),
                         "remote shutdown API is missing extracted functions")

    def child(self, **kwargs):
        return self.resources.enter_context(fake_qemu(self.directory, **kwargs))

    def qmp_peer(self, child=None, mode="quit", name="qmp.sock", **kwargs):
        return self.resources.enter_context(
            FakeQmp(self.directory / name, child, mode, **kwargs))

    def call_stop(self):
        started = time.monotonic()
        detail = self.namespace["stop"]()
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, STOP_SECONDS + SCHEDULER_SLACK)
        for key in ("exit_status", "timed_out", "stopped", "escalated", "phases"):
            self.assertIn(key, detail)
        return detail

    def assert_dead(self, child):
        child.wait(timeout=1)
        self.assertFalse(self.namespace["running"]())

    def test_graceful_qmp_quit_returns_zero(self):
        child = self.child()
        peer = self.qmp_peer(child)
        self.assertEqual(self.namespace["recorded_qemu"]()[0], child.pid)
        detail = self.call_stop()
        self.assertEqual(detail["exit_status"], 0)
        self.assertFalse(detail["timed_out"])
        self.assertFalse(detail["escalated"])
        self.assertTrue(detail["stopped"])
        self.assertEqual([phase["operation"] for phase in detail["phases"]],
                         ["qmp_quit"])
        self.assertTrue(detail["phases"][0]["returned"])
        self.assertEqual(peer.commands, ["qmp_capabilities", "quit"])
        self.assert_dead(child)
        self.assertEqual(child.returncode, 0)

    def test_hung_qmp_term_ignoring_child_requires_kill(self):
        child = self.child(ignore_term=True)
        peer = self.qmp_peer(child, mode="hang")
        detail = self.call_stop()
        self.assertTrue(peer.accepted.is_set())
        self.assertNotEqual(detail["exit_status"], 0)
        self.assertTrue(detail["escalated"])
        self.assertTrue(detail["stopped"])
        self.assertEqual([phase["operation"] for phase in detail["phases"]],
                         ["qmp_quit", "SIGTERM", "SIGKILL"])
        self.assertTrue(detail["phases"][0]["timed_out"])
        self.assertTrue(all(phase["sent"] for phase in detail["phases"][1:]))
        self.assert_dead(child)
        self.assertEqual(child.returncode, -signal.SIGKILL)

    def test_quit_ack_without_exit_escalates_to_term_nonzero(self):
        child = self.child()
        self.qmp_peer(child, mode="ack-only")
        detail = self.call_stop()
        self.assertNotEqual(detail["exit_status"], 0)
        self.assertTrue(detail["escalated"])
        self.assertTrue(detail["stopped"])
        self.assertEqual([phase["operation"] for phase in detail["phases"]],
                         ["qmp_quit", "SIGTERM"])
        self.assertTrue(detail["phases"][1]["sent"])
        self.assert_dead(child)
        # The simulated TERM handler exits zero; the operation still must fail.
        self.assertEqual(child.returncode, 0)

    def test_debug_qmp_socket_is_preferred_for_shutdown(self):
        child = self.child()
        ordinary = self.qmp_peer(child, mode="hang")
        debug = self.qmp_peer(child, name="qmp-debug.sock")
        detail = self.call_stop()
        self.assertEqual(detail["exit_status"], 0)
        self.assertEqual(debug.commands, ["qmp_capabilities", "quit"])
        self.assertFalse(ordinary.accepted.is_set())
        self.assert_dead(child)

    def test_event_flood_obeys_total_handshake_and_command_deadline(self):
        peer = self.qmp_peer(mode="flood", handshake_delay=0.12)
        started = time.monotonic()
        with self.assertRaises((TimeoutError, socket.timeout)):
            self.namespace["qmp"]("quit")
        elapsed = time.monotonic() - started
        self.assertEqual(peer.commands, ["qmp_capabilities", "quit"])
        # The 120ms handshake is part of, not added to, the command budget.
        self.assertLess(elapsed, TIMEOUTS["qmp"] + 0.10)

    def test_partial_line_trickle_obeys_absolute_deadline(self):
        peer = self.qmp_peer(mode="trickle")
        started = time.monotonic()
        with self.assertRaises((TimeoutError, socket.timeout)):
            self.namespace["qmp"]("quit")
        self.assertLess(time.monotonic() - started, TIMEOUTS["qmp"] + 0.10)
        self.assertEqual(peer.commands, ["qmp_capabilities", "quit"])

    def test_unrelated_recorded_pid_is_never_signaled(self):
        child = self.child(matching=False)
        self.assertIsNone(self.namespace["recorded_qemu"]())
        with mock.patch.object(os, "kill", wraps=os.kill) as kill:
            detail = self.call_stop()
        self.assertEqual(detail["exit_status"], 0)
        self.assertTrue(detail["stopped"])
        self.assertEqual(detail["phases"], [])
        self.assertIsNone(child.poll())
        self.assertFalse(any(call.args[1] != 0 for call in kill.call_args_list))

    def test_recorded_pid_does_not_authorize_another_matching_child(self):
        child = self.child(matching=False)
        unrecorded = self.child(record=False)
        detail = self.call_stop()
        self.assertTrue(detail["stopped"])
        self.assertIsNone(child.poll())
        self.assertIsNone(unrecorded.poll())

    def test_held_flock_is_bounded_then_shutdown_overrides_lock(self):
        for action in ("down", "reset"):
            with self.subTest(action=action), contextlib.ExitStack() as resources:
                self.overlay.write_bytes(b"SIMULATED overlay\n")
                child = resources.enter_context(fake_qemu(self.directory))
                resources.enter_context(FakeQmp(self.directory / "qmp.sock", child))
                holder = resources.enter_context((self.directory / "lock").open("a"))
                contender = resources.enter_context((self.directory / "lock").open("a"))
                fcntl.flock(holder, fcntl.LOCK_EX)
                # A regressed blocking flock is released by this test-owned
                # timer; it fails the bound rather than wedging the test run.
                release = threading.Timer(2, fcntl.flock,
                                          args=(holder, fcntl.LOCK_UN))
                release.start()
                try:
                    started = time.monotonic()
                    acquired = self.namespace["acquire_slot_lock"](contender, action)
                    elapsed = time.monotonic() - started
                    self.assertFalse(acquired)
                    self.assertLess(elapsed, TIMEOUTS["stop_lock"] + SCHEDULER_SLACK)
                    started = time.monotonic()
                    record = self.namespace["shutdown"](action, acquired)
                    self.assertLess(time.monotonic() - started,
                                    STOP_SECONDS + SCHEDULER_SLACK)
                    self.assertNotEqual(record["exit_status"], 0)
                    self.assertTrue(record["shutdown"]["stopped"])
                    if action == "reset":
                        self.assertFalse(record["overlay_reset"])
                        self.assertTrue(self.overlay.exists())
                    self.assert_dead(child)
                finally:
                    release.cancel()
                    release.join(timeout=3)
                    fcntl.flock(holder, fcntl.LOCK_UN)

    def test_reset_removes_overlay_after_confirmed_forced_stop(self):
        child = self.child(ignore_term=True)
        self.qmp_peer(child, mode="ack-only")
        record = self.namespace["shutdown"]("reset", True)
        self.assertNotEqual(record["exit_status"], 0)
        self.assertTrue(record["shutdown"]["stopped"])
        self.assertTrue(record["shutdown"]["escalated"])
        self.assert_dead(child)
        self.assertEqual(child.returncode, -signal.SIGKILL)
        self.assertFalse(self.overlay.exists())
        self.assertTrue(record["overlay_reset"])

    def test_reset_retains_overlay_when_target_cannot_be_stopped(self):
        child = self.child(ignore_term=True)
        self.qmp_peer(child, mode="ack-only")
        real_kill = os.kill

        def simulated_unkillable(pid, signum):
            self.assertEqual(pid, child.pid, "only the owned fake may be signaled")
            if signum == signal.SIGKILL:
                raise PermissionError("simulated unkillable test child")
            return real_kill(pid, signum)

        with mock.patch.object(os, "kill", side_effect=simulated_unkillable):
            started = time.monotonic()
            record = self.namespace["shutdown"]("reset", True)
            self.assertLess(time.monotonic() - started,
                            STOP_SECONDS + SCHEDULER_SLACK)
        self.assertNotEqual(record["exit_status"], 0)
        self.assertFalse(record["shutdown"]["stopped"])
        self.assertFalse(record["overlay_reset"])
        self.assertTrue(self.overlay.exists())
        self.assertIsNone(child.poll())

    def test_reset_retains_overlay_when_new_recorded_matching_child_appears(self):
        old = self.child()
        replacement = self.child(record=False)
        self.qmp_peer(old)
        actual_stop = self.namespace["stop"]

        def stop_then_replace_recorded_identity():
            detail = actual_stop()
            self.assertTrue(detail["stopped"])
            (self.directory / "qemu.pid").write_text(str(replacement.pid))
            return detail

        with mock.patch.dict(self.namespace, stop=stop_then_replace_recorded_identity):
            record = self.namespace["shutdown"]("reset", True)
        old.wait(timeout=1)
        self.assertNotEqual(record["exit_status"], 0)
        self.assertFalse(record["overlay_reset"])
        self.assertTrue(self.overlay.exists())
        self.assertIsNone(replacement.poll())
        self.assertEqual(self.namespace["recorded_qemu"]()[0], replacement.pid)


if __name__ == "__main__":
    unittest.main()
