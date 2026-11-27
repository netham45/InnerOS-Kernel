#!/usr/bin/env python3
"""Core blob container lifecycle regressions; fake Podman never starts a container."""
import contextlib
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "core/build"))
import build

GUARD = ROOT / "core/build/container_guard.py"


class ContainerBuildTests(unittest.TestCase):
    def test_present_toolchain_still_runs_make_without_container(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source"
            source.mkdir()
            runner = Mock(return_value=SimpleNamespace(returncode=0))
            with (patch.object(build, "ROOT", root), patch.object(build, "check_open"),
                  patch.object(build, "build_lock", return_value=contextlib.nullcontext()),
                  patch.object(build.shutil, "which", return_value="/usr/bin/tool"),
                  patch.object(build.subprocess, "check_output",
                               side_effect=AssertionError("native toolchain selected Podman")),
                  patch.object(build.subprocess, "run", runner),
                  patch.object(sys, "argv", ["build.py", "--target", "core-blob-native",
                                             "--source", str(source), "--cache", str(root / "cache"),
                                             "--build", str(root / "output"),
                                             "--kernel-build", str(root / "kernel")])):
                self.assertEqual(build.main(), 0)
            command = runner.call_args.args[0]
            self.assertEqual(command[0], "gmake" if sys.platform.startswith("freebsd") else "make")
            self.assertFalse(runner.call_args.kwargs["start_new_session"])

    def test_build_wrapper_names_and_bounds_the_container(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / ".private-source.json").write_text("{}\n")
            source = root / "source"
            source.mkdir()
            runner = Mock(return_value=SimpleNamespace(returncode=0))
            with (patch.object(build, "ROOT", root), patch.object(build, "check_open"),
                  patch.object(build, "build_lock", return_value=contextlib.nullcontext()),
                  patch.object(build.shutil, "which", side_effect=lambda name: None if name == "flex" else "/bin/" + name),
                  patch.object(build.subprocess, "check_output", return_value="image-id\n"),
                  patch.object(build.subprocess, "run", runner),
                  patch.object(sys, "argv", ["build.py", "--target", "core-blob-native", "--source", str(source),
                                             "--cache", str(root / "cache"), "--build", str(root / "output"),
                                             "--kernel-build", str(root / "kernel")])):
                self.assertEqual(build.main(), 0)
            command = runner.call_args.args[0]
            self.assertEqual(command[:2], [sys.executable, str(root / "core/build/container_guard.py")])
            self.assertEqual(runner.call_args.kwargs["start_new_session"], True)
            self.assertEqual(command[command.index("--parent-pid") + 1], str(os.getpid()))
            name = command[command.index("--name") + 1]
            podman = command[command.index("--") + 1:]
            self.assertEqual(podman[:2], ["podman", "run"])
            self.assertEqual(podman[podman.index("--name") + 1], name)
            self.assertEqual(podman[podman.index("--timeout") + 1], "7200")
            self.assertIn("--rm", podman)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        podman = self.root / "podman"
        podman.write_text("""#!/usr/bin/env python3
import os, pathlib, signal, sys, time
root = pathlib.Path(os.environ['FAKE_PODMAN_STATE'])
args = sys.argv[1:]
if args[0] == 'run':
    name = args[args.index('--name') + 1]
    (root / 'started').write_text(name + ' ' + str(os.getpid()))
    while True: time.sleep(.1)
if args[0] == 'rm':
    if os.getenv('FAKE_PODMAN_RM_FAIL') == '1':
        print('synthetic removal failure', file=sys.stderr)
        raise SystemExit(5)
    name = args[-1]
    (root / 'removed').write_text(name)
    raise SystemExit(0)
raise SystemExit(2)
""")
        podman.chmod(0o755)
        self.env = dict(os.environ, PATH=str(self.root) + os.pathsep + os.environ["PATH"], FAKE_PODMAN_STATE=str(self.root))

    def cleanup_fake(self):
        marker = self.root / "started"
        if marker.exists() and not (self.root / "removed").exists():
            pid = int(marker.read_text().split()[1])
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

    def test_timeout_kills_only_named_container_and_fails(self):
        try:
            name = "guard-timeout-test"
            result = subprocess.run([sys.executable, str(GUARD), "--parent-pid", str(os.getpid()),
                                     "--name", name, "--timeout-seconds", "1", "--",
                                     "podman", "run", "--rm", "--timeout", "1", "--name", name], env=self.env, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 124, result.stderr)
            self.assertEqual((self.root / "removed").read_text(), name)
            self.assertIn('"reason": "timeout"', result.stderr)
        finally:
            self.cleanup_fake()

    def test_cleanup_failure_reports_actual_nonzero_status(self):
        try:
            name = "guard-cleanup-failure-test"
            env = dict(self.env, FAKE_PODMAN_RM_FAIL="1")
            result = subprocess.run([sys.executable, str(GUARD), "--parent-pid", str(os.getpid()),
                                     "--name", name, "--timeout-seconds", "1", "--",
                                     "podman", "run", "--rm", "--timeout", "1", "--name", name],
                                    env=env, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 126, result.stderr)
            self.assertIn('"exit_status": 126', result.stderr)
            self.assertIn("synthetic removal failure", result.stderr)
        finally:
            self.cleanup_fake()


    def test_parent_death_cleans_only_its_named_container(self):
        parent = self.root / "parent.py"
        parent.write_text("""import os, subprocess, sys
subprocess.run([sys.executable, sys.argv[1], '--parent-pid', str(os.getpid()), '--name', 'guard-parent-test', '--timeout-seconds', '10', '--',
                'podman', 'run', '--rm', '--timeout', '10', '--name', 'guard-parent-test'], start_new_session=True, check=False,
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
""")
        process = subprocess.Popen([sys.executable, str(parent), str(GUARD)], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            deadline = time.monotonic() + 5
            while not (self.root / "started").exists() and time.monotonic() < deadline:
                time.sleep(.02)
            self.assertTrue((self.root / "started").exists(), "fake container never started")
            os.kill(process.pid, signal.SIGKILL)
            process.wait(timeout=3)
            while not (self.root / "removed").exists() and time.monotonic() < deadline:
                time.sleep(.02)
            self.assertEqual((self.root / "removed").read_text(), "guard-parent-test")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=3)
            self.cleanup_fake()


if __name__ == "__main__":
    unittest.main()
