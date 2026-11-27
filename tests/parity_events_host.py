#!/usr/bin/env python3
"""Pure host regressions for parity-events orchestration and strict result parsing.

No C fixture, namespace operation, mount, credential change, network socket or
feature-enforcement operation is run. All guest operations are mocked.
Run: python3 tests/parity_events_host.py
"""
import contextlib
import array
import errno
import importlib.util
import io
from pathlib import Path
import signal
import struct
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location(
    "parity_events_driver", ROOT / "fixtures/guest-checks/parity-events.py")
DRIVER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DRIVER)


def transcript(names, failed=()):
    failed = set(failed)
    return "".join("GUESTCHK %s %s\n" % (name, "FAIL" if name in failed else "PASS")
                   for name in names) + "GUESTCHK_DONE total=%d fail=%d\n" % (len(names), len(failed))


class ResultContract(unittest.TestCase):
    def test_complete_inventory(self):
        self.assertEqual(set(DRIVER.parse_results(transcript(DRIVER.CASES), DRIVER.CASES)),
                         set(DRIVER.CASES))

    def test_commentary_is_not_evidence(self):
        text = "boot commentary\n" + transcript(["a"]) + "ordinary trailing commentary\n"
        self.assertEqual(DRIVER.parse_results(text, ["a"])["a"][0], "PASS")

    def test_reject_missing_duplicate_and_failing_output(self):
        good = transcript(["a", "b"])
        cases = {
            "empty": "",
            "summary_only": "GUESTCHK_DONE total=0 fail=0\n",
            "missing_check": transcript(["a"]),
            "missing_summary": "GUESTCHK a PASS\nGUESTCHK b PASS\n",
            "duplicate_check": "GUESTCHK a PASS\n" + good,
            "duplicate_summary": good + "GUESTCHK_DONE total=2 fail=0\n",
            "unknown_check": transcript(["a", "c"]),
            "failure": transcript(["a", "b"], ["b"]),
            "false_failure_count": good.replace("fail=0", "fail=1"),
            "false_total": good.replace("total=2", "total=1"),
            "fail_disguised_as_pass": transcript(["a", "b"], ["b"]).replace("fail=1", "fail=0"),
            "record_after_summary": good + "GUESTCHK a PASS\n",
            "skip": good.replace("a PASS", "a SKIP"),
            "malformed": good.replace("a PASS", "a PASSING"),
            "summary_junk": good.replace("fail=0", "fail=0 ignored"),
        }
        for name, text in cases.items():
            with self.subTest(name=name), self.assertRaises(ValueError):
                DRIVER.parse_results(text, ["a", "b"])


    def test_skip_annotations_cannot_approve_missing_coverage(self):
        good = transcript(["a", "b"])
        for text in (
                good.replace("GUESTCHK a PASS", "GUESTCHK a PASS SKIP missing feature"),
                "SKIP missing feature\n" + good,
                good + "skipping unavailable feature\n"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                DRIVER.parse_results(text, ["a", "b"])


class ProcessLifecycle(unittest.TestCase):
    def exercise(self, timed_out=False, capture_error=None, stdout=b"output"):
        process = mock.Mock(pid=43210, returncode=0)
        supervisor = mock.Mock()
        supervisor.child.fileno.return_value = 90
        selector = mock.Mock()
        order = []
        def capture(process, selector, output, supervisor, timeout):
            order.append("capture")
            if capture_error:
                raise capture_error
            output["stdout"].append(stdout)
            output["stderr"].append(b"diagnostic")
            return timed_out
        def kill(process, sig):
            self.assertNotIn("reap", order)
            order.append("cancel")
        def cleanup():
            self.assertIn("cancel", order)
            self.assertNotIn("reap", order)
            order.append("IGNORE")
        def reap(timeout):
            self.assertIn("IGNORE", order)
            order.append("reap")
            return 0
        supervisor.cleanup.side_effect = cleanup
        process.wait.side_effect = reap
        with mock.patch.object(DRIVER, "ConnectorSupervisor", return_value=supervisor), \
                mock.patch.object(DRIVER.subprocess, "Popen", return_value=process) as start, \
                mock.patch.object(DRIVER.selectors, "DefaultSelector", return_value=selector), \
                mock.patch.object(DRIVER, "capture_until_exit", side_effect=capture), \
                mock.patch.object(DRIVER, "drain_output"), \
                mock.patch.object(DRIVER, "kill_group", side_effect=kill):
            try:
                result = DRIVER.run_fixture(["guest-fixture"], 7)
            finally:
                self.assertEqual(order, ["capture", "cancel", "IGNORE", "reap"])
                process.communicate.assert_not_called()
                process.poll.assert_not_called()
                process.wait.assert_called_once_with(timeout=5)
                supervisor.close_channels.assert_called_once()
                start.assert_called_once_with(
                    ["guest-fixture", "--supervisor-fd", "90"],
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                    pass_fds=(90,), start_new_session=True)
        return result

    def test_cancel_and_ignore_precede_consuming_reap(self):
        result = self.exercise()
        self.assertEqual((result.returncode, result.stdout, result.stderr),
                         (0, "output", "diagnostic"))

    def test_timeout_stays_failure_after_successful_cleanup(self):
        with self.assertRaisesRegex(RuntimeError, "fixture timeout"):
            self.exercise(timed_out=True, stdout=transcript(["a"]).encode())

    def test_capture_exception_still_cancels_ignores_and_reaps(self):
        with self.assertRaisesRegex(OSError, "capture failed"):
            self.exercise(capture_error=OSError(errno.EIO, "capture failed"))

    def test_numeric_group_cancellation_requires_unreaped_owned_leader(self):
        process = mock.Mock(pid=43210)
        with mock.patch.object(DRIVER.os, "waitid", return_value=object()) as observe, \
                mock.patch.object(DRIVER.os, "killpg") as kill:
            DRIVER.kill_group(process, signal.SIGKILL)
        observe.assert_called_once_with(
            DRIVER.os.P_PID, 43210, DRIVER.os.WEXITED | DRIVER.os.WNOHANG | DRIVER.os.WNOWAIT)
        kill.assert_called_once_with(43210, signal.SIGKILL)
        with mock.patch.object(DRIVER.os, "waitid", side_effect=ChildProcessError), \
                mock.patch.object(DRIVER.os, "killpg") as kill:
            with self.assertRaisesRegex(RuntimeError, "refusing group cancellation"):
                DRIVER.kill_group(process, signal.SIGKILL)
        kill.assert_not_called()

    def test_timeout_term_grace_then_kill_without_reaping(self):
        state = {"clock": 0, "exited": False}
        signals = []
        process = mock.Mock(pid=43210)
        def ready(*args):
            state["clock"] += 1
            if signal.SIGKILL in signals:
                state["exited"] = True
        def observe(*args):
            self.assertEqual(args[2], DRIVER.os.WEXITED | DRIVER.os.WNOHANG | DRIVER.os.WNOWAIT)
            return object() if state["exited"] else None
        with mock.patch.object(DRIVER.time, "monotonic", side_effect=lambda: state["clock"]), \
                mock.patch.object(DRIVER.os, "waitid", side_effect=observe), \
                mock.patch.object(DRIVER, "capture_ready", side_effect=ready), \
                mock.patch.object(DRIVER, "kill_group", side_effect=lambda p, sig: signals.append(sig)):
            self.assertTrue(DRIVER.capture_until_exit(process, mock.Mock(), {}, mock.Mock(), 1))
        self.assertEqual(signals, [signal.SIGTERM, signal.SIGKILL])
        process.wait.assert_not_called()
        process.poll.assert_not_called()


class ConnectorOwnership(unittest.TestCase):
    def supervisor(self):
        supervisor = object.__new__(DRIVER.ConnectorSupervisor)
        supervisor.channel = mock.Mock()
        supervisor.child = mock.Mock()
        supervisor.references = []
        return supervisor
    def test_missing_waitid_helper_fails_before_creating_any_socket(self):
        with mock.patch.object(DRIVER.os, "WNOWAIT", new=None), \
                mock.patch.object(DRIVER.os, "waitid", new=None), \
                mock.patch.object(DRIVER.socket, "socketpair") as pair:
            with self.assertRaisesRegex(RuntimeError, "waitid.*cleanup helpers"):
                DRIVER.ConnectorSupervisor()
        pair.assert_not_called()


    def test_dropped_uid_sender_is_pinned_before_permission_to_listen(self):
        supervisor = self.supervisor()
        rights = array.array("i", [61, 51]).tobytes()
        supervisor.channel.recvmsg.return_value = (
            struct.pack("=II", 1, 43210), [(DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_RIGHTS, rights),
                   (DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_CREDENTIALS,
                    struct.pack("=iii", 456, 65534, 65534))], 0, None)
        connection = mock.Mock(family=DRIVER.socket.AF_NETLINK, proto=11, type=DRIVER.socket.SOCK_DGRAM)
        connection.fileno.return_value = 61
        connection.getsockname.return_value = (756, 1)
        keeper = mock.Mock()
        def acknowledge(data):
            self.assertEqual(data, b"R")
            self.assertEqual(supervisor.references, [(connection, 51, keeper)])
            return 1
        supervisor.channel.send.side_effect = acknowledge
        with mock.patch.object(DRIVER.os, "getpgid", side_effect=AssertionError("numeric PID lookup forbidden")), \
                mock.patch.object(DRIVER.os, "pidfd_open", side_effect=AssertionError("numeric PID reopen forbidden")) as pin, \
                mock.patch.object(DRIVER, "validate_sender_pidfd") as validate, \
                mock.patch.object(DRIVER.socket, "socket", return_value=connection), \
                mock.patch.object(DRIVER.os, "set_inheritable"), \
                mock.patch.object(DRIVER.os, "close") as close, \
                mock.patch.object(DRIVER, "CleanupKeeper", return_value=keeper) as retain:
            self.assertTrue(supervisor.receive(mock.Mock(pid=43210)))
        pin.assert_not_called()
        validate.assert_called_once_with(51, 456)
        retain.assert_called_once_with(connection, 51, 456)
        close.assert_not_called()
        connection.close.assert_not_called()

    def test_registration_failure_never_authorizes_listen_and_closes_received_fd(self):
        supervisor = self.supervisor()
        supervisor.channel.recvmsg.return_value = (
            b"C", [(DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_RIGHTS,
                    array.array("i", [61]).tobytes())], 0, None)
        with mock.patch.object(DRIVER.os, "close") as close:
            with self.assertRaisesRegex(RuntimeError, "invalid connector cleanup registration"):
                supervisor.receive(mock.Mock(pid=43210))
        close.assert_called_once_with(61)
        supervisor.channel.send.assert_not_called()
        self.assertEqual(supervisor.references, [])

    def test_received_pidfd_validated_through_own_descriptor_even_after_sender_exit(self):
        for pid in (456, -1):
            with self.subTest(pid=pid), \
                    mock.patch.object(DRIVER.os, "readlink", return_value="anon_inode:[pidfd]") as link, \
                    mock.patch("builtins.open", mock.mock_open(read_data="flags:\t02\nPid:\t%d\n" % pid)) as opened:
                DRIVER.validate_sender_pidfd(51, 456)
            link.assert_called_once_with("/proc/self/fd/51")
            opened.assert_called_once_with("/proc/self/fdinfo/51")

    def test_received_descriptor_cannot_identify_another_task_or_another_file_type(self):
        for label, info in (("anon_inode:[pidfd]", "Pid:\t999\n"),
                            ("anon_inode:[eventfd]", "Pid:\t456\n"),
                            ("anon_inode:[pidfd]", "Pid:\t456\nPid:\t456\n")):
            with self.subTest(label=label, info=info), \
                    mock.patch.object(DRIVER.os, "readlink", return_value=label), \
                    mock.patch("builtins.open", mock.mock_open(read_data=info)):
                with self.assertRaises(RuntimeError):
                    DRIVER.validate_sender_pidfd(51, 456)

    def test_received_pidfd_validation_failure_closes_both_rights_without_listen_ack(self):
        supervisor = self.supervisor()
        supervisor.channel.recvmsg.return_value = (
            struct.pack("=II", 1, 43210),
            [(DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_RIGHTS,
              array.array("i", [61, 51]).tobytes()),
             (DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_CREDENTIALS,
              struct.pack("=iii", 456, 65534, 65534))], 0, None)
        with mock.patch.object(DRIVER.os, "set_inheritable"), \
                mock.patch.object(DRIVER, "validate_sender_pidfd", side_effect=RuntimeError("bad pidfd")), \
                mock.patch.object(DRIVER.os, "close") as close, \
                mock.patch.object(DRIVER, "CleanupKeeper") as keeper:
            with self.assertRaisesRegex(RuntimeError, "bad pidfd"):
                supervisor.receive(mock.Mock(pid=43210))
        self.assertEqual(close.call_args_list, [mock.call(61), mock.call(51)])
        keeper.assert_not_called()
        supervisor.channel.send.assert_not_called()

    def test_durable_owner_startup_failure_never_authorizes_listen(self):
        supervisor = self.supervisor()
        supervisor.channel.recvmsg.return_value = (
            struct.pack("=II", 1, 43210), [(DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_RIGHTS,
                    array.array("i", [61, 51]).tobytes()),
                   (DRIVER.socket.SOL_SOCKET, DRIVER.socket.SCM_CREDENTIALS,
                    struct.pack("=iii", 456, 65534, 65534))], 0, None)
        connection = mock.Mock(family=DRIVER.socket.AF_NETLINK, proto=11,
                               type=DRIVER.socket.SOCK_DGRAM)
        connection.fileno.return_value = 61
        connection.getsockname.return_value = (756, 1)
        with mock.patch.object(DRIVER.os, "getpgid", side_effect=AssertionError("numeric PID lookup forbidden")), \
                mock.patch.object(DRIVER.os, "pidfd_open", side_effect=AssertionError("numeric PID reopen forbidden")), \
                mock.patch.object(DRIVER, "validate_sender_pidfd"), \
                mock.patch.object(DRIVER.socket, "socket", return_value=connection), \
                mock.patch.object(DRIVER.os, "set_inheritable"), \
                mock.patch.object(DRIVER.os, "close") as close, \
                mock.patch.object(DRIVER, "CleanupKeeper", side_effect=RuntimeError("startup failed")):
            with self.assertRaisesRegex(RuntimeError, "startup failed"):
                supervisor.receive(mock.Mock(pid=43210))
        supervisor.channel.send.assert_not_called()
        self.assertEqual(supervisor.references, [])
        connection.close.assert_called_once()
        close.assert_called_once_with(51)

    def test_keeper_readiness_and_starter_reap_before_return(self):
        channel, child, poller = mock.Mock(), mock.Mock(), mock.Mock()
        poller.poll.return_value = [(90, DRIVER.select.POLLIN)]
        channel.recv.return_value = b"R" + struct.pack("=I", 765)
        with mock.patch.object(DRIVER.tempfile, "mkdtemp", return_value="/mock-cleanup"), \
                mock.patch.object(DRIVER.socket, "socketpair", return_value=(channel, child)), \
                mock.patch.object(DRIVER, "cleanup_record"), \
                mock.patch.object(DRIVER.os, "fork", return_value=321) as fork, \
                mock.patch.object(DRIVER.os, "waitpid", return_value=(321, 0)) as reap, \
                mock.patch.object(DRIVER.select, "poll", return_value=poller):
            keeper = DRIVER.CleanupKeeper(mock.Mock(), 51, 456)
        self.assertEqual(keeper.worker_pid, 765)
        self.assertEqual(keeper.receipt, Path("/mock-cleanup/owner.jsonl"))
        fork.assert_called_once()
        reap.assert_called_once_with(321, DRIVER.os.WNOHANG)
        channel.close.assert_not_called()
        child.close.assert_called_once()

    def test_worker_does_not_hold_caller_pipes_or_unrelated_descriptors(self):
        with mock.patch.object(DRIVER.os, "listdir", return_value=["0", "1", "2", "51", "61", "90", "100"]), \
                mock.patch.object(DRIVER.os, "close") as close:
            DRIVER.close_other_descriptors({51, 61, 90})
        self.assertEqual(close.call_args_list,
                         [mock.call(0), mock.call(1), mock.call(2), mock.call(100)])

    def test_worker_owner_exit_then_ignore_then_final_socket_close(self):
        connection, channel, poller = mock.Mock(), mock.Mock(), mock.Mock()
        order = []
        def poll(timeout):
            self.assertEqual(timeout, 1000)
            if not order:
                order.append("still-alive")
                ignore.assert_not_called()
                connection.close.assert_not_called()
                return []
            order.append("owner-exited")
            return [(51, DRIVER.select.POLLIN | DRIVER.select.POLLHUP)]
        poller.poll.side_effect = poll
        connection.close.side_effect = lambda: order.append("close")
        with mock.patch.object(DRIVER, "cleanup_record"), \
                mock.patch.object(DRIVER, "ignore_connector",
                                  side_effect=lambda sock: order.append("IGNORE")) as ignore, \
                mock.patch.object(DRIVER.os, "close") as close:
            DRIVER.await_sender_cleanup(connection, 51, channel, "/receipt", poller)
        self.assertEqual(order, ["still-alive", "owner-exited", "IGNORE", "close"])
        close.assert_called_once_with(51)
        channel.send.assert_called_once_with(b"D")

    def test_unresponsive_owner_reports_failure_and_remains_with_recorded_keeper(self):
        supervisor = self.supervisor()
        connection, keeper = mock.Mock(), mock.Mock()
        keeper.finish.side_effect = RuntimeError(
            "cleanup remains owned by worker_pid=765 receipt=/record/owner.jsonl")
        supervisor.references = [(connection, 51, keeper)]
        with mock.patch.object(DRIVER, "ignore_connector") as ignore, \
                mock.patch.object(DRIVER.os, "close") as close:
            with self.assertRaisesRegex(RuntimeError, "worker_pid=765 receipt=/record/owner.jsonl"):
                supervisor.cleanup()
        # Only duplicate caller references close; the established detached keeper
        # continues holding its copies. No caller-side early IGNORE is authorized.
        ignore.assert_not_called()
        keeper.finish.assert_called_once()
        keeper.close_channel.assert_called_once()
        connection.close.assert_called_once()
        close.assert_called_once_with(51)

    def test_keeper_timeout_preserves_receipt_and_does_not_cancel_worker(self):
        keeper = object.__new__(DRIVER.CleanupKeeper)
        keeper.channel, keeper.receipt, keeper.directory = mock.Mock(), mock.Mock(), mock.Mock()
        keeper.worker_pid = 765
        poller = mock.Mock()
        poller.poll.return_value = []
        with mock.patch.object(DRIVER.select, "poll", return_value=poller), \
                mock.patch.object(DRIVER, "ignore_connector") as ignore, \
                mock.patch.object(DRIVER.os, "kill") as kill:
            with self.assertRaisesRegex(RuntimeError, "worker_pid=765"):
                keeper.finish(timeout=2)
        poller.poll.assert_called_once_with(2000)
        keeper.receipt.unlink.assert_not_called()
        keeper.directory.rmdir.assert_not_called()
        keeper.channel.close.assert_not_called()
        ignore.assert_not_called()
        kill.assert_not_called()

    def test_worker_retains_references_on_unexpected_pidfd_flags(self):
        connection, channel, poller = mock.Mock(), mock.Mock(), mock.Mock()
        poller.poll.side_effect = [[(51, DRIVER.select.POLLERR)],
                                   [(51, DRIVER.select.POLLIN)]]
        def pause(seconds):
            self.assertEqual(seconds, 1)
            ignore.assert_not_called()
            connection.close.assert_not_called()
            close.assert_not_called()
        with mock.patch.object(DRIVER, "cleanup_record") as record, \
                mock.patch.object(DRIVER.time, "sleep", side_effect=pause), \
                mock.patch.object(DRIVER, "ignore_connector") as ignore, \
                mock.patch.object(DRIVER.os, "close") as close:
            DRIVER.await_sender_cleanup(connection, 51, channel, "/receipt", poller)
        self.assertEqual(record.call_args_list[0].args[1], "retained")
        ignore.assert_called_once_with(connection)
        connection.close.assert_called_once()
        close.assert_called_once_with(51)

    def test_worker_retains_references_until_ignore_actually_succeeds(self):
        connection, channel, poller = mock.Mock(), mock.Mock(), mock.Mock()
        poller.poll.return_value = [(51, DRIVER.select.POLLIN)]
        def pause(seconds):
            connection.close.assert_not_called()
            close.assert_not_called()
        with mock.patch.object(DRIVER, "cleanup_record"), \
                mock.patch.object(DRIVER.time, "sleep", side_effect=pause), \
                mock.patch.object(DRIVER, "ignore_connector",
                                  side_effect=[OSError(errno.ENOMEM, "retry owned cleanup"), None]) as ignore, \
                mock.patch.object(DRIVER.os, "close") as close:
            DRIVER.await_sender_cleanup(connection, 51, channel, "/receipt", poller)
        self.assertEqual(ignore.call_count, 2)
        connection.close.assert_called_once()
        close.assert_called_once_with(51)

    def test_cleanup_emits_actual_ignore_operation_not_final_close_only(self):
        connection = mock.Mock()
        connection.getsockname.return_value = (756, 1)
        connection.sendto.return_value = 40
        DRIVER.ignore_connector(connection)
        message, destination = connection.sendto.call_args.args
        self.assertEqual(destination, (0, 0))
        self.assertEqual(struct.unpack("=IHHII", message[:16]), (40, 3, 0, 0, 756))
        self.assertEqual(struct.unpack("=IIIIHH", message[16:36]), (1, 1, 0, 0, 4, 0))
        self.assertEqual(struct.unpack("=I", message[36:]), (2,))


class FakeMounts:
    """An ordinary temporary directory, not a filesystem-feature simulation."""
    def __init__(self):
        self.operations = []
        self.before_unmount = None
        self.mount_error = None
        self.unmount_error = None
        self.preexisting = False

    def mount(self, kind, root):
        self.operations.append(("mount", kind))
        if self.mount_error:
            raise self.mount_error
        if kind == "configfs":
            (root / "netconsole").mkdir()
            if self.preexisting:
                (root / "netconsole" / root.parent.name).mkdir()

    def unmount(self, root):
        self.operations.append(("unmount",))
        if self.before_unmount:
            self.before_unmount(root)
        if self.unmount_error:
            raise self.unmount_error
        subsystem = root / "netconsole"
        if subsystem.exists():
            # A pre-existing dummy represents global state that vanishes from
            # this view at unmount, not an object the driver may delete.
            if self.preexisting:
                (subsystem / root.parent.name).rmdir()
            subsystem.rmdir()


class OwnedResources(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.work = Path(self.temporary.name) / "parity-events-host-mock"
        self.work.mkdir()
        self.mounts = FakeMounts()
        self.patch = mock.patch.object(DRIVER.tempfile, "mkdtemp", return_value=str(self.work))
        self.patch.start()
        self.addCleanup(self.patch.stop)

    def run_case(self, case="configfs_netconsole"):
        return DRIVER.run_subcase(case, Path("/mock/fixture"), "guest", "6.12.0", self.mounts, 3)

    def output(self, argv, timeout):
        self.assertEqual(timeout, 3)
        return subprocess.CompletedProcess(argv, 0, transcript([argv[4]]), "")

    def test_success_cleanup_and_guarded_arguments(self):
        with mock.patch.object(DRIVER, "run_fixture", side_effect=self.output) as run:
            self.run_case()
        self.assertFalse(self.work.exists())
        argv = run.call_args.args[0]
        self.assertEqual(argv[:5], ["/mock/fixture", "--disposable-guest", "guest", "6.12.0", "configfs_netconsole"])
        self.assertEqual(argv[6:], ["--object", "parity-events-host-mock"])
        self.assertEqual(self.mounts.operations, [("mount", "configfs"), ("unmount",)])

    def test_timeout_cleans_created_object_before_unmount(self):
        def failed(argv, timeout):
            (Path(argv[5]) / "netconsole" / argv[7]).mkdir()
            (Path(argv[5]) / "netconsole" / (argv[7] + "-denied")).mkdir()
            raise RuntimeError("fixture timeout")
        def clean(root):
            self.assertEqual(list((root / "netconsole").iterdir()), [])
        self.mounts.before_unmount = clean
        with mock.patch.object(DRIVER, "run_fixture", side_effect=failed):
            with self.assertRaisesRegex(RuntimeError, "fixture timeout"):
                self.run_case()
        self.assertFalse(self.work.exists())
        self.assertEqual(self.mounts.operations[-1], ("unmount",))

    def test_preexisting_configfs_object_never_removed(self):
        self.mounts.preexisting = True
        self.mounts.before_unmount = lambda root: self.assertTrue(
            (root / "netconsole" / root.parent.name).exists())
        with mock.patch.object(DRIVER, "run_fixture") as run, \
                mock.patch.object(DRIVER, "remove_owned_object") as remove:
            with self.assertRaisesRegex(RuntimeError, "pre-existing"):
                self.run_case()
        run.assert_not_called()
        remove.assert_not_called()
        self.assertFalse(self.work.exists())

    def test_busy_mount_preserves_tree_instead_of_recursive_deletion(self):
        self.mounts.unmount_error = OSError(errno.EBUSY, "busy owned mount")
        def run(argv, timeout):
            (Path(argv[5]) / "netconsole" / "unrelated-target").mkdir()
            return self.output(argv, timeout)
        with mock.patch.object(DRIVER, "run_fixture", side_effect=run):
            with self.assertRaisesRegex(RuntimeError, "cleanup failed"):
                self.run_case()
        self.assertTrue((self.work / "mount/netconsole/unrelated-target").is_dir())

    def test_mount_failure_never_invokes_fixture_or_unmount(self):
        self.mounts.mount_error = OSError(errno.ENODEV, "missing subsystem")
        with mock.patch.object(DRIVER, "run_fixture") as run:
            with self.assertRaises(OSError):
                self.run_case()
        run.assert_not_called()
        self.assertEqual(self.mounts.operations, [("mount", "configfs")])
        self.assertFalse(self.work.exists())

    def test_missing_duplicate_fail_and_nonzero_always_clean_mount(self):
        for bad in ("", transcript(["configfs_netconsole"], ["configfs_netconsole"]),
                    "GUESTCHK configfs_netconsole PASS\n" + transcript(["configfs_netconsole"]),
                    transcript(["configfs_netconsole"])):
            with self.subTest(output=bad):
                if not self.work.exists():
                    self.work.mkdir()
                result = subprocess.CompletedProcess([], 9 if bad.endswith("fail=0\n") else 0, bad, "")
                with mock.patch.object(DRIVER, "run_fixture", return_value=result):
                    with self.assertRaises((ValueError, RuntimeError)):
                        self.run_case()
                self.assertFalse(self.work.exists())

    def test_unmounted_case_does_not_request_privileged_mount(self):
        with mock.patch.object(DRIVER, "run_fixture", side_effect=self.output):
            self.run_case("anon_vma_name")
        self.assertEqual(self.mounts.operations, [])
        self.assertFalse(self.work.exists())


class AggregateContract(unittest.TestCase):
    def run_checks(self, failure=None):
        captured = io.StringIO()
        def subcase(case, *args):
            if case == failure:
                raise RuntimeError("real fixture failed")
        with mock.patch.object(DRIVER, "guard"), \
                mock.patch.object(DRIVER.Path, "resolve", return_value=Path("/mock/fixture")), \
                mock.patch.object(DRIVER.Path, "is_file", return_value=True), \
                mock.patch.object(DRIVER.os, "access", return_value=True), \
                mock.patch.object(DRIVER, "Mounts"), \
                mock.patch.object(DRIVER, "run_subcase", side_effect=subcase) as run, \
                contextlib.redirect_stdout(captured):
            status = DRIVER.run_checks(list(DRIVER.CASES), "/mock/fixture", "guest", "6.12.0")
        return status, captured.getvalue(), run

    def test_four_names_and_all_seven_real_subcases_are_required(self):
        status, text, run = self.run_checks()
        self.assertEqual(status, 0)
        DRIVER.parse_results(text, DRIVER.CASES)
        self.assertEqual([call.args[0] for call in run.call_args_list],
                         ["fanotify_notify", "fanotify_permission", "anon_vma_name",
                          "connector_privilege", "connector_events", "connector_loss", "configfs_netconsole"])

    def test_each_subcase_failure_fails_aggregate_without_skipping_others(self):
        for failed in (case for group in DRIVER.CASES.values() for case in group):
            with self.subTest(case=failed):
                status, text, run = self.run_checks(failed)
                self.assertEqual(status, 1)
                self.assertEqual(run.call_count, 7)
                self.assertIn("GUESTCHK_DONE total=4 fail=1", text)
                with self.assertRaises(ValueError):
                    DRIVER.parse_results(text, DRIVER.CASES)

    def test_guard_failure_is_fail_not_skip_and_never_mounts(self):
        captured = io.StringIO()
        with mock.patch.object(DRIVER, "guard", side_effect=RuntimeError("wrong guest")), \
                mock.patch.object(DRIVER, "Mounts") as mounts, \
                mock.patch.object(DRIVER, "run_subcase") as run, \
                contextlib.redirect_stdout(captured):
            status = DRIVER.run_checks(list(DRIVER.CASES), "/missing", "guest", "6.12.0")
        self.assertEqual(status, 1)
        self.assertEqual(captured.getvalue().count(" FAIL "), 4)
        self.assertIn("GUESTCHK_DONE total=4 fail=4", captured.getvalue())
        mounts.assert_not_called()
        run.assert_not_called()

    def test_missing_helper_fails_before_mounts(self):
        captured = io.StringIO()
        with mock.patch.object(DRIVER, "guard"), \
                mock.patch.object(DRIVER.Path, "resolve", side_effect=FileNotFoundError("fixture absent")), \
                mock.patch.object(DRIVER, "Mounts") as mounts, \
                contextlib.redirect_stdout(captured):
            status = DRIVER.run_checks(["parity_fanotify"], "/missing", "guest", "6.12.0")
        self.assertEqual(status, 1)
        self.assertIn("GUESTCHK parity_fanotify FAIL", captured.getvalue())
        self.assertIn("GUESTCHK_DONE total=1 fail=1", captured.getvalue())
        mounts.assert_not_called()


if __name__ == "__main__":
    unittest.main()
