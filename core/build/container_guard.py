#!/usr/bin/env python3
"""Bound one named Podman build and reap it if its invoking build wrapper dies.

The guard starts in a separate session before Podman, so killing an invoking
shell cannot leave conmon running make indefinitely. Podman's own --timeout
provides a second, container-side bound even if the guard itself disappears.
"""
import argparse
import json
import os
import select
import subprocess
import sys
import time


def report(name, reason, exit_status, **fields):
    try:
        print(json.dumps(dict(kind="core_container_build", name=name, reason=reason,
                              exit_status=exit_status, **fields)), file=sys.stderr, flush=True)
    except BrokenPipeError:
        pass                    # The invoking shell may have closed its log pipe.


def stop_container(process, name):
    if process.poll() is None:
        process.terminate()     # Podman CLI, not conmon: the named container is removed below.
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pass            # Still remove the named container even if Podman CLI remains stuck.
    try:
        removed = subprocess.run(["podman", "rm", "--force", "--ignore", "--time", "5", name],
                                 capture_output=True, text=True, timeout=20, check=False)
    except (OSError, subprocess.TimeoutExpired) as error:
        return str(error)
    return removed.stderr.strip() if removed.returncode else None


def run(parent_pid, name, timeout_seconds, command):
    if not hasattr(os, "pidfd_open"):
        report(name, "pidfd_unavailable", 125)
        return 125
    try:
        parent = os.pidfd_open(parent_pid)
    except OSError as error:
        report(name, "parent_missing_before_start", 125, error=str(error))
        return 125
    try:
        deadline = time.monotonic() + timeout_seconds
        try:
            process = subprocess.Popen(command)
        except OSError as error:
            report(name, "start_failed", 125, error=str(error))
            return 125
        poller = select.poll()
        poller.register(parent, select.POLLIN)
        while True:
            exit_status = process.poll()
            if exit_status is not None:
                if exit_status < 0:
                    exit_status = 128 - exit_status
                if exit_status:
                    report(name, "build_failed", exit_status)
                return exit_status
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                reason, exit_status = "timeout", 124
                break
            if poller.poll(min(1000, max(1, int(remaining * 1000)))):
                reason, exit_status = "parent_exited", 125
                break
        cleanup_error = stop_container(process, name)
        actual_status = exit_status if cleanup_error is None else 126
        report(name, reason, actual_status, timeout_seconds=timeout_seconds, cleanup_error=cleanup_error)
        return actual_status
    finally:
        os.close(parent)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-pid", required=True, type=int)
    parser.add_argument("--name", required=True)
    parser.add_argument("--timeout-seconds", required=True, type=int)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command and args.command[0] == "--" else args.command
    if args.timeout_seconds < 1 or args.parent_pid < 1 or command[:2] != ["podman", "run"]:
        parser.error("expected a positive timeout and a Podman run command")
    if "--rm" not in command or "--name" not in command or "--timeout" not in command:
        parser.error("Podman run must name and bound an auto-removing container")
    if command[command.index("--name") + 1] != args.name or command[command.index("--timeout") + 1] != str(args.timeout_seconds):
        parser.error("guard and Podman container identity or wall-clock bound differ")
    return run(args.parent_pid, args.name, args.timeout_seconds, command)


if __name__ == "__main__":
    sys.exit(main())
