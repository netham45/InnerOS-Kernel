#!/usr/bin/env python3
"""Small Linux/FreeBSD regressions for sparse rootfs copies and fail-closed guards."""

import os
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import rootfs_isolation as isolation


class DiskGuardTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="disk-guard-test-")
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.source = self.root / "source.ext4"
        with self.source.open("wb") as stream:
            stream.write(b"source block\n" * 300)
            stream.seek(4 * 1024 ** 2)
            stream.write(b"middle block\n" * 300)
            stream.truncate(8 * 1024 ** 2)
        self.work = self.root / "work.ext4"
        self.sample = self.root / "host-free"
        self.allocated = self.source.stat().st_blocks * 512
        self.record(2 ** 60)
        self.environment = patch.dict(os.environ, {
            "LKL_ROOTFS_HOST_FREE_FILE": str(self.sample),
            "LKL_ROOTFS_GUEST_RESERVE_BYTES": "0",
            "LKL_ROOTFS_HOST_RESERVE_BYTES": "0",
        })
        self.environment.start()
        self.addCleanup(self.environment.stop)

    def record(self, free, age=0):
        self.sample.write_text(f"{int(time.time()) - age} {free}\n")

    def refuse(self, message):
        # A refusal must not delete even an already-existing work path.
        self.work.write_bytes(b"untouched")
        with self.assertRaisesRegex(isolation.RootfsIsolationError, message):
            isolation.prepare_image(self.source, self.work)
        self.assertEqual(self.work.read_bytes(), b"untouched")

    def test_missing_sample_refuses(self):
        self.sample.unlink()
        self.refuse("cannot read host headroom")

    def test_stale_or_future_sample_refuses(self):
        for age in (120, -120):
            with self.subTest(age=age):
                self.record(2 ** 60, age)
                self.refuse("stale or clock-skewed")

    def test_malformed_sample_refuses(self):
        for record in ("123", "now 100000000000", "123 -1", "1 2 3"):
            with self.subTest(record=record):
                self.sample.write_text(record)
                self.refuse("cannot read host headroom")

    def test_low_host_space_refuses(self):
        self.record(self.allocated + isolation.HOST_RESERVE_BYTES - 1)
        self.refuse("host headroom insufficient")

    def test_low_guest_space_refuses(self):
        free = self.allocated + isolation.GUEST_RESERVE_BYTES - 1
        with patch.object(isolation.os, "statvfs", return_value=SimpleNamespace(
                f_bavail=free, f_frsize=1)):
            self.refuse("guest headroom insufficient")

    def test_exact_threshold_passes(self):
        self.record(self.allocated + isolation.HOST_RESERVE_BYTES)
        free = self.allocated + isolation.GUEST_RESERVE_BYTES
        with patch.object(isolation.os, "statvfs", return_value=SimpleNamespace(
                f_bavail=free, f_frsize=1)):
            isolation.check_headroom(self.source, self.root)

    def test_artificially_high_reserve_refuses(self):
        with patch.dict(os.environ, {"LKL_ROOTFS_HOST_RESERVE_BYTES": str(2 ** 61)}):
            self.refuse("host headroom insufficient")

    def test_sparse_copy_preserves_hash_size_and_cleanup(self):
        expected = isolation.file_sha256(self.source)
        with isolation.DisposableRootfs(self.source) as active:
            self.assertEqual(active.before, expected)
            self.assertEqual(active.work.stat().st_size, self.source.stat().st_size)
            # Plain dense cp can preserve hash yet allocate the entire 8 MiB.
            self.assertLess(active.work.stat().st_blocks * 512, 1024 ** 2)
            self.assertEqual(isolation.file_sha256(active.work), expected)
            self.assertEqual(active.work.stat().st_mode & 0o777, 0o600)
            work = active.work
        self.assertFalse(work.exists())
        self.assertEqual(active.after, expected)

    def test_context_refusal_creates_no_image(self):
        self.sample.unlink()
        with self.assertRaises(isolation.RootfsIsolationError):
            with isolation.DisposableRootfs(self.source):
                self.fail("guard did not refuse")
        self.assertEqual(list(self.root.glob("rootfs-run-*.ext4")), [])

    def test_late_refusal_removes_temporary_image(self):
        with patch.object(isolation, "check_headroom", side_effect=[
                None, isolation.RootfsIsolationError("host space dropped")]):
            with self.assertRaisesRegex(isolation.RootfsIsolationError, "dropped"):
                with isolation.DisposableRootfs(self.source):
                    self.fail("guard did not refuse")
        self.assertEqual(list(self.root.glob("rootfs-run-*.ext4")), [])


if __name__ == "__main__":
    unittest.main()
