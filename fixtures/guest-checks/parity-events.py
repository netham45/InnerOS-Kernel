#!/usr/bin/env python3
"""Disposable-guest-only A1 checks; invoke as root with the named guest hostname.

--fixture is a separately built Linux fixtures/parity_events.c executable. No
compiler, modules, physical devices or networking helper is invoked here.
Default output is exactly four GUESTCHK records and one GUESTCHK_DONE record.
Each --cases name is independently runnable. This is not a host feature test.
"""
import argparse
import array
import ctypes
import errno
import json
import os
from pathlib import Path
import re
import select
import selectors
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

CASES = {
    "parity_fanotify": ("fanotify_notify", "fanotify_permission"),
    "parity_anon_vma": ("anon_vma_name",),
    "parity_proc_connector": ("connector_privilege", "connector_events", "connector_loss"),
    "parity_configfs": ("configfs_netconsole",),
}
RECORD = re.compile(r"GUESTCHK ([a-zA-Z0-9_]+) (PASS|FAIL)(?: (.*))?")
SUMMARY = re.compile(r"GUESTCHK_DONE total=([0-9]+) fail=([0-9]+)")


def parse_results(text, expected):
    """Require exact inventory, unique records and a single consistent final summary."""
    expected = set(expected)
    records = {}
    summary = None
    for line in text.splitlines():
        if re.search(r"(?<![-\w])skip(?:ped|ping)?(?![-\w])", line, re.I):
            raise ValueError("skipped coverage is not a result")
        if not line.startswith("GUESTCHK"):
            continue
        if summary is not None:
            raise ValueError("result after final summary")
        match = RECORD.fullmatch(line)
        if match:
            name, status, detail = match.groups()
            if name not in expected or name in records:
                raise ValueError("unknown or duplicate result: " + name)
            records[name] = (status, detail or "")
            continue
        match = SUMMARY.fullmatch(line)
        if not match:
            raise ValueError("malformed result: " + line)
        summary = tuple(map(int, match.groups()))
    if set(records) != expected or summary is None:
        raise ValueError("missing results or final summary")
    failures = sum(status != "PASS" for status, _ in records.values())
    if summary != (len(expected), failures):
        raise ValueError("inconsistent final summary")
    if failures:
        raise ValueError("fixture reported FAIL: " + ",".join(
            name for name, (status, _) in records.items() if status != "PASS"))
    return records


def guard(hostname, release):
    if (os.uname().sysname != "Linux" or os.getuid() != 0 or os.geteuid() != 0
            or socket.gethostname() != hostname or os.uname().release != release):
        raise RuntimeError("requires root in the explicitly named disposable Linux guest and kernel release")


class Mounts:
    """Only called after guard(); never enter user, PID or network namespaces."""
    def __init__(self):
        self.libc = ctypes.CDLL(None, use_errno=True)
        self.libc.unshare.argtypes = [ctypes.c_int]
        self.libc.unshare.restype = ctypes.c_int
        self.libc.mount.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                   ctypes.c_ulong, ctypes.c_char_p]
        self.libc.mount.restype = ctypes.c_int
        self.libc.umount2.argtypes = [ctypes.c_char_p, ctypes.c_int]
        self.libc.umount2.restype = ctypes.c_int
        self.check(self.libc.unshare(0x20000), "unshare mount namespace")
        self.check(self.libc.mount(None, b"/", None, (1 << 14) | (1 << 18), None),
                   "make mount propagation recursively private")

    @staticmethod
    def check(rc, operation):
        if rc:
            error = ctypes.get_errno()
            raise OSError(error, operation + ": " + os.strerror(error))

    def mount(self, kind, target):
        data = b"size=1m,mode=0700" if kind == "tmpfs" else None
        self.check(self.libc.mount(kind.encode(), os.fsencode(target), kind.encode(),
                                   2 | 4 | 8, data), "mount " + kind)

    def unmount(self, target):
        # No lazy/forced unmount: a busy owned mount is a real cleanup failure.
        self.check(self.libc.umount2(os.fsencode(target), 0), "unmount owned filesystem")


def kill_group(process, sig):
    # WNOWAIT retains the leader's PID/PGID even when it has already exited.
    # Never signal a numeric group after losing ownership of its leader.
    try:
        os.waitid(os.P_PID, process.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
    except ChildProcessError as error:
        raise RuntimeError("leader no longer owned; refusing group cancellation") from error
    try:
        os.killpg(process.pid, sig)
    except ProcessLookupError:
        pass


def ignore_connector(connection):
    port, _ = connection.getsockname()
    message = (struct.pack("=IHHII", 40, 3, 0, 0, port) +
               struct.pack("=IIIIHH", 1, 1, 0, 0, 4, 0) + struct.pack("=I", 2))
    connection.settimeout(1)
    if connection.sendto(message, (0, 0)) != len(message):
        raise RuntimeError("short PROC_CN_MCAST_IGNORE")


def cleanup_record(path, status, **fields):
    event = {"status": status, "time": time.time(), **fields}
    data = (json.dumps(event, sort_keys=True) + "\n").encode()
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
    try:
        if os.write(descriptor, data) != len(data):
            raise RuntimeError("short cleanup receipt write")
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def close_other_descriptors(keep):
    # /proc is already required. Close the few actually open descriptors rather
    # than issuing up to RLIMIT_NOFILE close calls on an emulated syscall path.
    for name in os.listdir("/proc/self/fd"):
        descriptor = int(name)
        if descriptor in keep:
            continue
        try:
            os.close(descriptor)
        except OSError as error:
            if error.errno != errno.EBADF:  # listdir's directory fd is already closed.
                raise


def await_sender_cleanup(connection, owner, channel, receipt, poller):
    """The detached owner, unlike its caller, must not time out and release refs."""
    last_error = None
    def report(error):
        nonlocal last_error
        if str(error) != last_error:
            try:
                cleanup_record(receipt, "retained", error=str(error), worker_pid=os.getpid())
            except (OSError, RuntimeError):
                pass  # A failed receipt write must not release an unresolved socket.
            last_error = str(error)
    while True:
        try:
            events = poller.poll(1000)
            if not events:
                continue
            if (len(events) != 1 or events[0][0] != owner or
                    not events[0][1] & select.POLLIN or
                    events[0][1] & ~(select.POLLIN | select.POLLHUP)):
                raise RuntimeError("unexpected connector-owner pidfd flags; references retained")
            # Only actual sender termination authorizes the final IGNORE.
            ignore_connector(connection)
        except (OSError, RuntimeError) as error:
            report(error)
            time.sleep(1)
            continue
        errors = []
        try:
            connection.close()
        except OSError as error:
            errors.append(str(error))
        try:
            os.close(owner)
        except OSError as error:
            errors.append(str(error))
        try:
            cleanup_record(receipt, "failed" if errors else "complete",
                           worker_pid=os.getpid(), errors=errors)
        except (OSError, RuntimeError) as error:
            errors.append(str(error))
        try:
            channel.send(b"F" if errors else b"D")
        except OSError:
            pass  # The caller may have timed out; the recorded owner still finishes.
        channel.close()
        return


class CleanupKeeper:
    """A recorded, detached owner exists before the fixture is allowed to LISTEN."""
    def __init__(self, connection, owner, sender_pid):
        self.directory = Path(tempfile.mkdtemp(prefix="parity-events-cleanup-"))
        self.receipt = self.directory / "owner.jsonl"
        self.channel, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        starter = -1
        try:
            cleanup_record(self.receipt, "starting", sender_pid=sender_pid)
            starter = os.fork()
            if starter == 0:
                self.channel.close()
                try:
                    # The short-lived intermediate is reaped before LISTEN. The
                    # keeper is reparented, so a timed-out caller cannot leave a zombie.
                    if os.fork() != 0:
                        os._exit(0)
                    os.setsid()
                    signal.signal(signal.SIGTERM, signal.SIG_IGN)
                    signal.signal(signal.SIGINT, signal.SIG_IGN)
                    close_other_descriptors({connection.fileno(), owner, child.fileno()})
                    poller = select.poll()
                    poller.register(owner, select.POLLIN)
                    cleanup_record(self.receipt, "waiting", sender_pid=sender_pid,
                                   worker_pid=os.getpid())
                    child.send(b"R" + struct.pack("=I", os.getpid()))
                except BaseException:
                    os._exit(1)  # No readiness ACK, so this socket cannot have LISTENed.
                # Do not let an unexpected Python error drop a registered reference.
                fault = None
                while True:
                    try:
                        await_sender_cleanup(connection, owner, child, self.receipt, poller)
                        os._exit(0)
                    except BaseException as error:
                        if str(error) != fault:
                            try:
                                cleanup_record(self.receipt, "retained", worker_pid=os.getpid(),
                                               error=str(error))
                            except (OSError, RuntimeError):
                                pass
                            fault = str(error)
                        time.sleep(1)
            child.close()
            poller = select.poll()
            poller.register(self.channel, select.POLLIN)
            events = poller.poll(2000)
            if (len(events) != 1 or not events[0][1] & select.POLLIN or
                    events[0][1] & ~(select.POLLIN | select.POLLHUP)):
                raise RuntimeError("durable cleanup owner did not become ready")
            ready = self.channel.recv(16)
            if len(ready) != 5 or ready[:1] != b"R":
                raise RuntimeError("invalid durable cleanup owner readiness")
            self.worker_pid = struct.unpack("=I", ready[1:])[0]
            deadline = time.monotonic() + 1
            while True:
                waited, status = os.waitpid(starter, os.WNOHANG)
                if waited == starter:
                    starter = -1
                    if not os.WIFEXITED(status) or os.WEXITSTATUS(status) != 0:
                        raise RuntimeError("cleanup owner starter failed")
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError("cleanup owner starter did not exit")
                time.sleep(0.01)
        except BaseException as error:
            child.close()
            self.channel.close()
            if starter > 0:
                os.waitpid(starter, os.WNOHANG)
            raise RuntimeError("cleanup owner startup failed; receipt=%s: %s" %
                               (self.receipt, error)) from error

    def finish(self, timeout=5):
        poller = select.poll()
        poller.register(self.channel, select.POLLIN)
        events = poller.poll(timeout * 1000)
        if (len(events) != 1 or not events[0][1] & select.POLLIN or
                events[0][1] & ~(select.POLLIN | select.POLLHUP)):
            raise RuntimeError("cleanup remains owned by worker_pid=%d receipt=%s" %
                               (self.worker_pid, self.receipt))
        if self.channel.recv(16) != b"D":
            raise RuntimeError("cleanup worker failed; worker_pid=%d receipt=%s" %
                               (self.worker_pid, self.receipt))
        self.receipt.unlink()
        self.directory.rmdir()

    def close_channel(self):
        # Closing this status channel does not terminate the detached cleanup owner.
        self.channel.close()


def validate_sender_pidfd(descriptor, sender_pid):
    # Both paths reference our received descriptor, not a reusable numeric task ID.
    if os.readlink("/proc/self/fd/%d" % descriptor) != "anon_inode:[pidfd]":
        raise RuntimeError("registration owner descriptor is not a pidfd")
    with open("/proc/self/fdinfo/%d" % descriptor) as stream:
        pids = [line.split()[1:] for line in stream if line.startswith("Pid:")]
    if len(pids) != 1 or len(pids[0]) != 1 or int(pids[0][0]) not in (sender_pid, -1):
        raise RuntimeError("registration pidfd does not identify the sender")
    # Pid:-1 means this exact pinned task already exited, never a replacement.


class ConnectorSupervisor:
    """Authorize LISTEN only after a durable owner holds the socket and sender pidfd."""
    def __init__(self):
        if not callable(getattr(os, "waitid", None)) or not isinstance(getattr(os, "WNOWAIT", None), int):
            raise RuntimeError("requires Linux waitid(WNOWAIT) cleanup helpers")
        self.channel, self.child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        try:
            self.channel.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
        except BaseException:
            self.close_channels()
            raise
        self.references = []

    def receive(self, process):
        size = socket.CMSG_SPACE(array.array("i").itemsize * 2) + socket.CMSG_SPACE(12)
        data, ancillary, flags, _ = self.channel.recvmsg(8, size)
        if not data and not ancillary:
            return False
        descriptors, credentials = [], []
        invalid = bool(flags)
        connection = None
        owner = None
        try:
            for level, kind, payload in ancillary:
                if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                    rights = array.array("i")
                    rights.frombytes(payload[:len(payload) - len(payload) % rights.itemsize])
                    descriptors.extend(rights)
                    invalid |= len(payload) % rights.itemsize != 0
                elif level == socket.SOL_SOCKET and kind == socket.SCM_CREDENTIALS and len(payload) == 12:
                    credentials.append(struct.unpack("=iii", payload))
                else:
                    invalid = True
            if invalid or len(data) != 8 or len(descriptors) != 2 or len(credentials) != 1:
                raise RuntimeError("invalid connector cleanup registration")
            version, group = struct.unpack("=II", data)
            pid, uid, _ = credentials[0]
            if version != 1 or pid <= 0 or uid not in (0, 65534) or group != process.pid:
                raise RuntimeError("connector sender is not an owned fixture task")
            owner = descriptors.pop(1)
            os.set_inheritable(owner, False)
            validate_sender_pidfd(owner, pid)
            descriptor = descriptors.pop(0)
            try:
                connection = socket.socket(fileno=descriptor)
            except BaseException:
                os.close(descriptor)
                raise
            os.set_inheritable(connection.fileno(), False)
            if (connection.family != socket.AF_NETLINK or connection.proto != 11
                    or connection.type != socket.SOCK_DGRAM or connection.getsockname()[1] != 1):
                raise RuntimeError("registration is not a process connector socket")
            keeper = CleanupKeeper(connection, owner, pid)
            self.references.append((connection, owner, keeper))
            connection, owner = None, None
            # The detached owner now survives both tester and caller cancellation.
            if self.channel.send(b"R") != 1:
                raise RuntimeError("short connector cleanup registration ACK")
            return True
        finally:
            for descriptor in descriptors:
                os.close(descriptor)
            if connection is not None:
                connection.close()
            if owner is not None:
                os.close(owner)

    def close_channels(self):
        self.channel.close()
        self.child.close()

    def cleanup(self):
        errors = []
        for connection, owner, keeper in self.references:
            try:
                # A timeout is FAIL, but the detached keeper retains its copies
                # until actual sender termination and the subsequent final IGNORE.
                keeper.finish()
            except (OSError, RuntimeError) as error:
                errors.append(str(error))
            finally:
                try:
                    connection.close()  # Never the final reference while unresolved.
                except OSError as error:
                    errors.append(str(error))
                try:
                    os.close(owner)
                except OSError as error:
                    errors.append(str(error))
                keeper.close_channel()
        self.references.clear()
        if errors:
            raise RuntimeError("connector cleanup failed: " + "; ".join(errors))


def capture_ready(selector, output, supervisor=None, process=None, delay=0.05):
    for key, _ in selector.select(delay):
        if key.data == "control":
            if not supervisor.receive(process):
                selector.unregister(key.fileobj)
        else:
            chunk = os.read(key.fileobj.fileno(), 65536)
            if chunk:
                output[key.data].append(chunk)
            else:
                selector.unregister(key.fileobj)


def capture_until_exit(process, selector, output, supervisor, timeout):
    deadline, stage = time.monotonic() + timeout, 0
    while True:
        status = os.waitid(os.P_PID, process.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
        if status is not None:
            return stage != 0
        now = time.monotonic()
        if now >= deadline:
            if stage == 2:
                raise RuntimeError("fixture timeout; leader did not exit after SIGKILL")
            kill_group(process, signal.SIGTERM if stage == 0 else signal.SIGKILL)
            stage += 1
            deadline = now + 5
        capture_ready(selector, output, supervisor, process)


def drain_output(selector, output):
    deadline = time.monotonic() + 5
    while selector.get_map():
        if time.monotonic() >= deadline:
            raise RuntimeError("fixture output pipes did not close after cancellation")
        capture_ready(selector, output)


def run_fixture(argv, timeout=20):
    supervisor = ConnectorSupervisor()
    process, selector = None, None
    output = {"stdout": [], "stderr": []}
    timed_out = False
    try:
        child_fd = supervisor.child.fileno()
        command = argv + ["--supervisor-fd", str(child_fd)]
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   pass_fds=(child_fd,), start_new_session=True)
        supervisor.child.close()
        selector = selectors.DefaultSelector()
        selector.register(process.stdout, selectors.EVENT_READ, "stdout")
        selector.register(process.stderr, selectors.EVENT_READ, "stderr")
        selector.register(supervisor.channel, selectors.EVENT_READ, "control")
        timed_out = capture_until_exit(process, selector, output, supervisor, timeout)
    finally:
        errors = []
        if process is not None:
            try:
                # No communicate(), poll(), wait() or consuming waitpid before this.
                kill_group(process, signal.SIGKILL)
            except (OSError, RuntimeError) as error:
                errors.append(str(error))
        if selector is not None:
            try:
                selector.unregister(supervisor.channel)
            except KeyError:
                pass
        supervisor.close_channels()
        if selector is not None:
            try:
                drain_output(selector, output)
            except (OSError, RuntimeError) as error:
                errors.append(str(error))
            finally:
                selector.close()
        try:
            supervisor.cleanup()
        except (OSError, RuntimeError) as error:
            errors.append(str(error))
        if process is not None:
            try:
                # All cancellation and socket IGNOREs precede this consuming wait.
                process.wait(timeout=5)
            except subprocess.SubprocessError as error:
                errors.append(str(error))
            finally:
                process.stdout.close()
                process.stderr.close()
        if errors:
            raise RuntimeError("fixture cleanup failed: " + "; ".join(errors))
    stdout = b"".join(output["stdout"]).decode("utf-8")
    stderr = b"".join(output["stderr"]).decode("utf-8", errors="replace")
    if timed_out:
        raise RuntimeError("fixture timeout; stdout=%r stderr=%r" % (stdout, stderr))
    return subprocess.CompletedProcess(argv, process.returncode, stdout, stderr)


def remove_owned_object(path):
    try:
        path.rmdir()
    except FileNotFoundError:
        pass


def run_subcase(case, fixture, hostname, release, mounts, timeout=20):
    """Keep the mount in the orchestrator so hard-kill cleanup can remove objects."""
    # Never use recursive TemporaryDirectory cleanup across a possibly live mount.
    work = Path(tempfile.mkdtemp(prefix="parity-events-"))
    root = work / "mount"
    mounted = False
    owned_objects = []
    kind = "tmpfs" if case.startswith("fanotify_") else (
        "configfs" if case == "configfs_netconsole" else None)
    try:
        root.mkdir(mode=0o700)
        token = work.name
        if kind:
            mounts.mount(kind, root)
            mounted = True
        if kind == "configfs":
            for name in (token, token + "-denied"):
                path = root / "netconsole" / name
                if os.path.lexists(path):
                    raise RuntimeError("refusing pre-existing configfs object " + str(path))
            # These exact random names were absent; never touch other targets.
            owned_objects = [root / "netconsole" / token,
                             root / "netconsole" / (token + "-denied")]
        argv = [str(fixture), "--disposable-guest", hostname, release, case,
                str(root), "--object", token]
        result = run_fixture(argv, timeout)
        if result.stderr:
            print(case + ": " + result.stderr.rstrip(), file=sys.stderr)
        parse_results(result.stdout, (case,))
        if result.returncode != 0:
            raise RuntimeError("fixture exit status %d" % result.returncode)
    finally:
        errors = []
        for path in owned_objects:
            try:
                remove_owned_object(path)
            except OSError as error:
                errors.append(str(error))
        if mounted:
            try:
                mounts.unmount(root)
                mounted = False
            except OSError as error:
                errors.append(str(error))
        if not mounted:
            for path in (root, work):
                try:
                    path.rmdir()
                except FileNotFoundError:
                    pass
                except OSError as error:
                    errors.append(str(error))
        if errors:
            raise RuntimeError("owned-resource cleanup failed at %s: %s" %
                               (work, "; ".join(errors)))


def run_checks(names, fixture, hostname, release, timeout=20):
    try:
        guard(hostname, release)
        fixture = Path(fixture).resolve(strict=True)
        if not fixture.is_file() or not os.access(fixture, os.X_OK):
            raise RuntimeError("missing executable C fixture")
        mounts = Mounts()
        setup_error = None
    except (OSError, RuntimeError) as error:
        setup_error = str(error)
    failures = 0
    for name in names:
        errors = [setup_error] if setup_error else []
        if not setup_error:
            for case in CASES[name]:
                try:
                    run_subcase(case, fixture, hostname, release, mounts, timeout)
                except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                    errors.append(case + ": " + str(error))
        failures += bool(errors)
        detail = " ".join("; ".join(errors).split()) if errors else ""
        print("GUESTCHK %s %s%s" % (name, "FAIL" if errors else "PASS",
                                     " " + detail if detail else ""), flush=True)
    print("GUESTCHK_DONE total=%d fail=%d" % (len(names), failures), flush=True)
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--expected-guest-hostname", required=True)
    parser.add_argument("--expected-guest-release", default="6.12.0")
    parser.add_argument("--fixture", required=True, type=Path)
    parser.add_argument("--cases", default=",".join(CASES))
    parser.add_argument("--timeout", default=20, type=int)
    args = parser.parse_args()
    names = args.cases.split(",")
    if (not names or len(set(names)) != len(names) or set(names) - CASES.keys()
            or not 1 <= args.timeout <= 60):
        parser.error("--cases must be unique known names; --timeout must be 1..60 seconds")
    return run_checks(names, args.fixture, args.expected_guest_hostname,
                      args.expected_guest_release, args.timeout)


if __name__ == "__main__":
    raise SystemExit(main())
