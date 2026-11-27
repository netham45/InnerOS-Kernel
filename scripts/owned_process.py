#!/usr/bin/env python3
"""Run and terminate an exactly identified process group."""

import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time


ABORTED_STATUS = 125
POLL_SECONDS = 0.1


def atomic_write(path, payload):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    descriptor = os.open(
        temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600
    )
    try:
        with os.fdopen(descriptor, "w") as output:
            json.dump(payload, output, sort_keys=True)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
    except BaseException:
        temporary.unlink(missing_ok=True)
        raise


def group_exists(group):
    try:
        os.killpg(group, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def signal_group(group, signum):
    try:
        os.killpg(group, signum)
    except ProcessLookupError:
        return False
    return True


def wait_for_group_exit(group, timeout):
    deadline = time.monotonic() + timeout
    while group_exists(group):
        if time.monotonic() >= deadline:
            return False
        time.sleep(POLL_SECONDS)
    return True


def terminate_group(group, grace):
    if not signal_group(group, signal.SIGTERM):
        return True
    if wait_for_group_exit(group, grace):
        return True
    signal_group(group, signal.SIGKILL)
    return wait_for_group_exit(group, grace)


def read_owner(path, token):
    try:
        record = json.loads(Path(path).read_text())
    except FileNotFoundError:
        return None
    except (OSError, json.JSONDecodeError) as error:
        raise RuntimeError(f"cannot read owner record {path}: {error}") from error
    if record.get("schema") != 1 or record.get("token") != token:
        raise RuntimeError(f"owner record {path} does not match token")
    group = record.get("process_group")
    if type(group) is not int or group <= 1:
        raise RuntimeError(f"owner record {path} has invalid process group")
    return group


def remove_matching_owner(path, token, group):
    try:
        current = json.loads(Path(path).read_text())
    except (FileNotFoundError, OSError, json.JSONDecodeError):
        return
    if (current.get("token") == token and
            current.get("process_group") == group):
        Path(path).unlink(missing_ok=True)


def normalized_status(status):
    return status if status >= 0 else 128 - status


def run_owned(args):
    owner = Path(args.owner_file)
    abort = Path(args.abort_file)
    process = None
    group = None
    requested_signal = None
    kill_deadline = None

    def request_stop(signum):
        nonlocal kill_deadline
        if kill_deadline is None:
            kill_deadline = time.monotonic() + args.grace
        if group is not None:
            signal_group(group, signum)

    def handle_signal(signum, _frame):
        nonlocal requested_signal
        if requested_signal is None:
            requested_signal = signum
        request_stop(signum)

    previous_handlers = {}
    for signum in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
        previous_handlers[signum] = signal.signal(signum, handle_signal)

    try:
        if requested_signal is not None:
            return 128 + requested_signal
        if abort.exists():
            owner.unlink(missing_ok=True)
            return ABORTED_STATUS

        process = subprocess.Popen(args.command, start_new_session=True)
        group = process.pid
        if requested_signal is not None:
            request_stop(requested_signal)
        elif abort.exists():
            request_stop(signal.SIGTERM)

        atomic_write(owner, {
            "schema": 1,
            "token": args.token,
            "process_group": group,
        })
        # Close the window between the pre-launch check and publication. A
        # terminator that timed out waiting for this record has already left
        # the durable abort marker behind.
        if requested_signal is not None:
            request_stop(requested_signal)
        elif abort.exists():
            request_stop(signal.SIGTERM)

        while process.poll() is None:
            if kill_deadline is not None and time.monotonic() >= kill_deadline:
                signal_group(group, signal.SIGKILL)
                kill_deadline = None
            time.sleep(POLL_SECONDS)
        status = process.wait()
        if group_exists(group) and not terminate_group(group, args.grace):
            print(
                f"OWNED_PROCESS_CLEANUP_FAILED group={group}",
                file=sys.stderr, flush=True,
            )
            return 1
        if requested_signal is not None:
            return 128 + requested_signal
        return normalized_status(status)
    finally:
        if process is not None and process.poll() is None:
            signal_group(group, signal.SIGTERM)
            try:
                process.wait(timeout=args.grace)
            except subprocess.TimeoutExpired:
                signal_group(group, signal.SIGKILL)
                process.wait()
        cleanup_failed = (
            group is not None and group_exists(group) and
            not terminate_group(group, args.grace)
        )
        for signum, handler in previous_handlers.items():
            signal.signal(signum, handler)
        if group is not None:
            remove_matching_owner(owner, args.token, group)
        if cleanup_failed:
            raise RuntimeError(f"process group {group} survived cleanup")


def request_abort(path, token):
    atomic_write(path, {
        "schema": 1,
        "token": token,
        "requested_by": os.getpid(),
    })


def terminate_owned(args):
    request_abort(args.abort_file, args.token)
    deadline = time.monotonic() + args.owner_wait
    group = None
    while True:
        group = read_owner(args.owner_file, args.token)
        if group is not None:
            break
        if time.monotonic() >= deadline:
            return 0
        time.sleep(POLL_SECONDS)

    try:
        if os.getpgid(group) != group or os.getsid(group) != group:
            raise RuntimeError(
                f"recorded process {group} is not its process-group session leader"
            )
    except ProcessLookupError:
        return 0

    if not terminate_group(group, args.grace):
        raise RuntimeError(f"process group {group} survived SIGKILL")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="action", required=True)

    run_parser = subparsers.add_parser("run")
    run_parser.add_argument("--owner-file", required=True)
    run_parser.add_argument("--abort-file", required=True)
    run_parser.add_argument("--token", required=True)
    run_parser.add_argument("--grace", type=float, default=10.0)
    run_parser.add_argument("command", nargs=argparse.REMAINDER)
    run_parser.set_defaults(handler=run_owned)

    terminate_parser = subparsers.add_parser("terminate")
    terminate_parser.add_argument("--owner-file", required=True)
    terminate_parser.add_argument("--abort-file", required=True)
    terminate_parser.add_argument("--token", required=True)
    terminate_parser.add_argument("--owner-wait", type=float, default=10.0)
    terminate_parser.add_argument("--grace", type=float, default=10.0)
    terminate_parser.set_defaults(handler=terminate_owned)

    args = parser.parse_args()
    if args.action == "run":
        if args.command and args.command[0] == "--":
            args.command = args.command[1:]
        if not args.command:
            parser.error("run requires a command after --")
    if args.grace <= 0:
        parser.error("--grace must be positive")
    if getattr(args, "owner_wait", 1) < 0:
        parser.error("--owner-wait cannot be negative")
    try:
        return args.handler(args)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"OWNED_PROCESS_ERROR={error}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
