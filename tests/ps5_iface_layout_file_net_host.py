#!/usr/bin/env python3
"""Typed live-uio and real socket observations, not target console execution."""
import ctypes
import select
import socket
import tempfile
import unittest

from ps5_iface_function_socket_host import (ROOT, Iovec, Uio, check_manifest,
                                            compile_predicates, load_contract)


class FileNetLayoutHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="ps5-file-net-host-")
        cls.lib = compile_predicates(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_exact_live_layout_bindings(self):
        records, manifests = check_manifest(self, "layout_file_net")
        cases = manifests["layout_file_net"]["cases"]
        self.assertEqual(len(cases), 11)
        self.assertEqual(sum(c["execution"] == "live_object" for c in cases), 11)
        self.assertFalse(any(c["execution"] == "NOT_IMPLEMENTED" for c in cases))
        self.assertEqual(records["helpers.mbuf.ext_supported_size"]["value"], 256)
        self.assertEqual(records["helpers.m_freem"]["status"], "proven")
        source = (ROOT / "ps5/iface/families/layout_file_net.h").read_text()
        self.assertNotIn("ps5_iface_callback_free", source)
        self.assertNotIn("PS5_BINDING_HELPERS_FREE_TEXT_OFFSET", source)
        self.assertLessEqual(self.lib.host_mbuf_owner_size(), 256)
        for case in cases:
            self.assertEqual(case["binding"]["offset"], records[case["id"]]["offset"])
            if case["id"].startswith("kabi.offset.mbuf."):
                self.assertEqual((case["phase"], case["callback_rank"],
                                  case["callback_timeout_ms"]), ("callback", 60, 256))
                self.assertEqual(case["kernel_callbacks"], ["ps5_io_ext_free"])
                self.assertIn("helpers.mbuf.ext_supported_size", case["supporting_bindings"])
                self.assertIn("helpers.mbuf_external_init", case["supporting_bindings"])
                self.assertIn("kimports.pause_sbt", case["supporting_bindings"])
                self.assertIn("helpers.M_WAITOK", case["supporting_bindings"])
                self.assertIn("helpers.mbuf.m_flags", case["supporting_bindings"])
                self.assertIn("helpers.mbuf.ext_flag", case["supporting_bindings"])
                self.assertIn("kimports.malloc", case["supporting_bindings"])
                self.assertIn("kimports.free", case["supporting_bindings"])
                self.assertIn(
                    "never free the <=256-byte M_TEMP callback owner or either 256-byte external payload buffer, even on success or timeout",
                    case["cleanup"])
            else:
                self.assertEqual(case["kernel_callbacks"], [])

    def test_real_datagram_and_consumed_uio_offsets(self):
        records, _ = load_contract()
        payload = b"iface native datagram\0"
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            sender.bind(("127.0.0.1", 0))
            receiver.bind(("127.0.0.1", 0))
            sender.connect(receiver.getsockname())
            receiver.setblocking(False)
            self.assertEqual(sender.send(payload), len(payload))
            self.assertTrue(select.select([receiver], [], [], 1)[0])
            got = ctypes.create_string_buffer(len(payload))
            iov, uio = Iovec(), Uio()
            self.lib.host_uio(ctypes.byref(uio), ctypes.byref(iov), got,
                              len(payload), 0, ctypes.c_void_p(0x12340000))
            received = receiver.recv(len(payload))
            ctypes.memmove(got, received, len(received))
            uio.resid -= len(received)
            uio.offset += len(received)
            expected = {"uio_iov": ctypes.addressof(iov), "uio_iovcnt": 1,
                        "uio_offset": len(payload), "uio_resid": 0,
                        "uio_segflg": 1, "uio_rw": 0, "uio_td": 0x12340000}
            for name, value in expected.items():
                record = records[f"kabi.offset.uio.{name}"]
                width = ctypes.c_uint32 if name in ("uio_iovcnt", "uio_segflg", "uio_rw") else ctypes.c_uint64
                actual = width.from_address(ctypes.addressof(uio) + record["offset"]).value
                self.assertEqual(actual, value, name)
            self.assertNotEqual(ctypes.c_uint64.from_address(ctypes.addressof(uio) +
                                records["kabi.offset.uio.uio_resid"]["offset"] + 16).value, 0)
            sent = ctypes.create_string_buffer(payload)
            self.assertEqual(self.lib.host_transfer(uio.resid, got, sent, len(payload)).failed, 0)
            uio.resid = 1
            self.assertGreater(self.lib.host_transfer(uio.resid, got, sent, len(payload)).failed, 0)

    def test_owned_external_mbuf_fields_and_callback_oracles(self):
        records, _ = load_contract()
        data = records["kabi.offset.mbuf.m_data"]["offset"]
        length = records["kabi.offset.mbuf.m_len"]["offset"]
        next_field = records["kabi.offset.mbuf.m_next"]["offset"]
        size = records["helpers.mbuf.ext_supported_size"]["value"]
        self.assertEqual((data, length, next_field, size), (16, 24, 0, 256))
        self.assertEqual(self.lib.host_ext_size(size).failed, 0)
        self.assertGreater(self.lib.host_ext_size(16).failed, 0)
        self.assertEqual(self.lib.host_callback_wait(2, 0), 0)
        self.assertEqual(self.lib.host_callback_wait(2, 1), 1)
        mbufs = [ctypes.create_string_buffer(0xe0) for _ in range(2)]
        buffers = [ctypes.create_string_buffer(size) for _ in range(2)]
        for i, mbuf in enumerate(mbufs):
            base = ctypes.addressof(mbuf)
            ctypes.c_void_p.from_address(base + data).value = ctypes.addressof(buffers[i])
            ctypes.c_uint32.from_address(base + length).value = size
            ctypes.c_void_p.from_address(base + next_field).value = (
                ctypes.addressof(mbufs[1]) if i == 0 else None)
            self.assertEqual(ctypes.c_void_p.from_address(base + data).value,
                             ctypes.addressof(buffers[i]))
            self.assertEqual(ctypes.c_uint32.from_address(base + length).value, size)
        first, second = (ctypes.addressof(item) for item in mbufs)
        self.assertEqual(ctypes.c_void_p.from_address(first + next_field).value, second)
        self.assertIsNone(ctypes.c_void_p.from_address(second + next_field).value)
        self.assertEqual(self.lib.host_ext_callback(first, first, 0, 1).failed, 0)
        self.assertEqual(self.lib.host_ext_callback(second, second, 0, 1).failed, 0)
        for delivered, extra, calls in ((second, 0, 1), (first, 1, 1),
                                        (first, 0, 0), (first, 0, 2)):
            self.assertGreater(self.lib.host_ext_callback(first, delivered,
                               extra, calls).failed, 0)
        ctypes.c_uint32.from_address(first + length).value = 16
        self.assertNotEqual(ctypes.c_uint32.from_address(first + length).value, size)

    def test_unknown_layout_and_callback_dispatch(self):
        self.assertEqual((self.lib.host_dispatch(2, 0xffffffff) >> 32) & 0xff, 3)
        records, _ = load_contract()
        for name in ("kabi.offset.file.f_data", "kabi.offset.mbuf.m_data",
                     "kabi.offset.mbuf.m_len", "kabi.offset.mbuf.m_next"):
            result = self.lib.host_dispatch(2, records[name]["runnable_index"])
            self.assertEqual((result >> 32) & 0xff, 2)
            self.assertEqual(result & 0xffff, 1)


if __name__ == "__main__":
    unittest.main()
