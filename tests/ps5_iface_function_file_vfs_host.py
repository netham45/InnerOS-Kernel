#!/usr/bin/env python3
"""Host-only ownership and typed-contract checks; never PS5 execution evidence."""
import os
import unittest

from ps5_iface_function_socket_host import check_manifest, compile_predicates, load_contract
import tempfile


class FileVfsHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="ps5-vfs-host-")
        cls.lib = compile_predicates(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_exact_manifest_and_unproven_fsync_prerequisites(self):
        records, manifests = check_manifest(self, "function_file_vfs")
        cases = manifests["function_file_vfs"]["cases"]
        self.assertEqual(sum(c["execution"] == "call" for c in cases), 20)
        self.assertEqual([c["id"] for c in cases if c["execution"] == "NOT_IMPLEMENTED"],
                         ["kimports.kern_fsync", "loader.kern_fsync"])
        for case in cases:
            if case["execution"] == "NOT_IMPLEMENTED":
                self.assertIn("helpers.kern_unlinkat", case["prerequisite_ids"])
                for prerequisite in case["prerequisite_ids"]:
                    self.assertIn(prerequisite, case["reason"])
            else:
                self.assertEqual(case["kernel_callbacks"], [])
                self.assertTrue(case["supporting_bindings"])
        self.assertEqual(records["loader.vn_rdwr"]["status"], "proven")

    def test_real_owned_null_fd_and_bad_native_predicates(self):
        fd = os.open("/dev/null", os.O_RDWR)
        try:
            self.assertEqual(os.read(fd, 1), b"")
            self.assertEqual(os.write(fd, b"x"), 1)
            self.assertEqual(self.lib.host_file_hold(2, 3).failed, 0)
            self.assertGreater(self.lib.host_file_hold(1, 3).failed, 0)
            self.assertGreater(self.lib.host_file_hold(2, 1).failed, 0)
            self.assertEqual(self.lib.host_errno(0, 0).failed, 0)
            self.assertGreater(self.lib.host_errno(9, 0).failed, 0)
            self.assertEqual(self.lib.host_drop(0).failed, 0)
            self.assertGreater(self.lib.host_drop(9).failed, 0)
        finally:
            os.close(fd)
        with self.assertRaises(OSError):
            os.fstat(fd)

    def test_fsync_ni_and_unknown_dispatch(self):
        records, _ = load_contract()
        for ident in ("kimports.kern_fsync", "loader.kern_fsync"):
            result = self.lib.host_dispatch(0, records[ident]["runnable_index"])
            self.assertEqual((result >> 32) & 0xff, 3)
            self.assertEqual(result & 0xffff, 1)
        self.assertEqual((self.lib.host_dispatch(0, 0xffffffff) >> 32) & 0xff, 3)
        result = self.lib.host_dispatch(0, records["loader.vn_rdwr"]["runnable_index"])
        self.assertEqual((result >> 32) & 0xff, 2)


if __name__ == "__main__":
    unittest.main()
