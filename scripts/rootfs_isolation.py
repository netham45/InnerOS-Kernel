#!/usr/bin/env python3
"""Run image-backed tools against a disposable rootfs and guard the source."""

import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOTFS_PLACEHOLDER = "@ROOTFS@"
DEFAULT_MARKER = "CANONICAL_ROOTFS_SHA256"
GUEST_RESERVE_BYTES = 2 * 1024 ** 3
HOST_RESERVE_BYTES = 10 * 1024 ** 3
HOST_SAMPLE_MAX_AGE = 90


class RootfsIsolationError(RuntimeError):
    """The disposable image could not be prepared or the source changed."""


def file_sha256(path):
    path = Path(path)
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def image_hash_marker(output, marker):
    prefix = marker.encode() + b"="
    for line in output.splitlines():
        if not line.startswith(prefix):
            continue
        value = line[len(prefix):].decode("ascii", errors="strict")
        if len(value) == 64 and all(character in "0123456789abcdef"
                                    for character in value):
            return value
    return None


def _reserve_bytes(name, minimum):
    value = os.environ.get(name, str(minimum))
    if not value.isascii() or not value.isdecimal():
        raise RootfsIsolationError(f"{name} must be a nonnegative byte count")
    return max(minimum, int(value))


def check_headroom(canonical, directory):
    """Fail closed on low space or missing/stale host telemetry."""
    allocated = Path(canonical).stat().st_blocks * 512
    guest_reserve = _reserve_bytes(
        "LKL_ROOTFS_GUEST_RESERVE_BYTES", GUEST_RESERVE_BYTES)
    host_reserve = _reserve_bytes(
        "LKL_ROOTFS_HOST_RESERVE_BYTES", HOST_RESERVE_BYTES)
    space = os.statvfs(directory)
    guest_free = space.f_bavail * space.f_frsize
    if guest_free < allocated + guest_reserve:
        raise RootfsIsolationError(
            f"guest headroom insufficient: free={guest_free} bytes "
            f"required={allocated + guest_reserve} "
            f"(image allocated={allocated} + reserve={guest_reserve})")
    sample = Path(os.environ.get("LKL_ROOTFS_HOST_FREE_FILE",
                                 "/var/run/host-free"))
    try:
        with sample.open("r", encoding="ascii") as stream:
            fields = stream.read(129).split()
        if (len(fields) != 2 or
                any(not field.isascii() or not field.isdecimal()
                    for field in fields)):
            raise ValueError("expected 'unix_timestamp free_bytes'")
        timestamp, host_free = map(int, fields)
    except (OSError, UnicodeError, ValueError) as error:
        raise RootfsIsolationError(
            f"cannot read host headroom from {sample}: {error}; "
            "install/repair the kvmhost lkl-host-free.timer") from error
    age = time.time() - timestamp
    if age < -30 or age > HOST_SAMPLE_MAX_AGE:
        raise RootfsIsolationError(
            f"host headroom sample {sample} is stale or clock-skewed "
            f"(age={age:.1f}s, maximum={HOST_SAMPLE_MAX_AGE}s); "
            "check kvmhost lkl-host-free.timer and guest clock")
    if host_free < allocated + host_reserve:
        raise RootfsIsolationError(
            f"host headroom insufficient: free={host_free} bytes "
            f"required={allocated + host_reserve} "
            f"(image allocated={allocated} + reserve={host_reserve})")


def prepare_image(canonical, work):
    canonical = Path(canonical)
    work = Path(work)
    check_headroom(canonical, work.parent)
    before = file_sha256(canonical)
    # Hashing a large image takes time; check the latest sample again before I/O.
    check_headroom(canonical, work.parent)
    work.unlink(missing_ok=True)
    try:
        # Both FreeBSD and GNU dd support conv=sparse. Unlike plain FreeBSD cp,
        # this seeks over zero blocks instead of allocating them in the guest
        # and growing its host qcow2 overlay.
        subprocess.run(
            ["dd", f"if={canonical}", f"of={work}", "bs=65536", "conv=sparse"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        work.chmod(0o600)
        copied = file_sha256(work)
    except BaseException:
        work.unlink(missing_ok=True)
        raise
    if copied != before:
        work.unlink(missing_ok=True)
        raise RootfsIsolationError(
            f"disposable rootfs hash mismatch: copied={copied} source={before}"
        )
    return before


def cleanup_image(canonical, work, expected_hash):
    canonical = Path(canonical)
    work = Path(work)
    try:
        after = file_sha256(canonical)
    finally:
        work.unlink(missing_ok=True)
    if after != expected_hash:
        raise RootfsIsolationError(
            "canonical rootfs changed during run: "
            f"before={expected_hash} after={after}"
        )
    return after


class DisposableRootfs:
    def __init__(self, canonical, prefix="rootfs-run"):
        self.canonical = Path(canonical)
        self.prefix = prefix
        self.work = None
        self.before = None
        self.after = None

    def __enter__(self):
        check_headroom(self.canonical, self.canonical.parent)
        descriptor, name = tempfile.mkstemp(
            prefix=f"{self.prefix}-", suffix=".ext4",
            dir=self.canonical.parent,
        )
        os.close(descriptor)
        self.work = Path(name)
        try:
            self.before = prepare_image(self.canonical, self.work)
        except BaseException:
            self.work.unlink(missing_ok=True)
            raise
        return self

    def __exit__(self, exception_type, exception, traceback):
        try:
            self.after = cleanup_image(
                self.canonical, self.work, self.before
            )
        except BaseException as cleanup_error:
            if exception is not None:
                raise cleanup_error from exception
            raise
        return False


def _emit(marker, suffix, value):
    print(f"{marker}_{suffix}={value}", flush=True)


def _run_command(args):
    command = [part.replace(ROOTFS_PLACEHOLDER, str(args.work_image))
               for part in args.command]
    environment = os.environ.copy()
    environment["LKL_ROOTFS_ISOLATED"] = str(args.work_image)
    return subprocess.run(command, env=environment, check=False).returncode


def _run(args):
    isolation = DisposableRootfs(args.canonical, args.prefix)
    status = 1
    with isolation as active:
        args.work_image = active.work
        _emit(args.marker, "BEFORE", active.before)
        status = _run_command(args)
    _emit(args.marker, "AFTER", isolation.after)
    _emit(args.marker, "STABLE", "true")
    return status if status >= 0 else 128 - status


def _prepare(args):
    before = prepare_image(args.canonical, args.work)
    _emit(args.marker, "BEFORE", before)
    return 0


def _cleanup(args):
    after = cleanup_image(args.canonical, args.work, args.expected)
    _emit(args.marker, "AFTER", after)
    _emit(args.marker, "STABLE", "true")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="action", required=True)

    run_parser = subparsers.add_parser("run")
    run_parser.add_argument("--canonical", type=Path, required=True)
    run_parser.add_argument("--prefix", default="rootfs-run")
    run_parser.add_argument("--marker", default=DEFAULT_MARKER)
    run_parser.add_argument("command", nargs=argparse.REMAINDER)
    run_parser.set_defaults(handler=_run)

    prepare_parser = subparsers.add_parser("prepare")
    prepare_parser.add_argument("--canonical", type=Path, required=True)
    prepare_parser.add_argument("--work", type=Path, required=True)
    prepare_parser.add_argument("--marker", default=DEFAULT_MARKER)
    prepare_parser.set_defaults(handler=_prepare)

    cleanup_parser = subparsers.add_parser("cleanup")
    cleanup_parser.add_argument("--canonical", type=Path, required=True)
    cleanup_parser.add_argument("--work", type=Path, required=True)
    cleanup_parser.add_argument("--expected", required=True)
    cleanup_parser.add_argument("--marker", default=DEFAULT_MARKER)
    cleanup_parser.set_defaults(handler=_cleanup)

    args = parser.parse_args()
    if args.action == "run":
        if args.command and args.command[0] == "--":
            args.command = args.command[1:]
        if not args.command:
            parser.error("run requires a command after --")
        if not any(ROOTFS_PLACEHOLDER in part for part in args.command):
            parser.error(f"run command must contain {ROOTFS_PLACEHOLDER}")
    try:
        return args.handler(args)
    except (OSError, subprocess.SubprocessError,
            RootfsIsolationError) as error:
        print(f"ROOTFS_ISOLATION_ERROR={error}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
