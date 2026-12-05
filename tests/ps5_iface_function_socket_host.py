#!/usr/bin/env python3
"""Host-only IO assertion/ABI checks with real owned sockets, never PS5 evidence.

The compiled code is the production family headers and shared native predicates.
Host OS observations feed those predicates; no fake kernel file/socket/mbuf is
constructed, and raw PS5 kernel functions are never invoked on the host.
"""
import ctypes
import json
import os
from pathlib import Path
import re
import select
import socket
import subprocess
import threading
import tempfile
import time
import unittest
from ps5_iface_fw_fixture import golden_preamble

ROOT = Path(__file__).resolve().parents[1]
FAMILIES = ("function_file_vfs", "function_socket", "layout_file_net")
FIELDS = ("address", "address_space", "function", "prototype", "offset", "value")


def load_contract():
    table = json.loads((ROOT / "ps5/iface/ps5_bindings.json").read_text())
    records = {r["id"]: r for r in table["records"]}
    records.update({f"helpers.{name}": dict(helper, id=f"helpers.{name}")
                    for name, helper in table["helpers"].items()})
    manifests = {f: json.loads((ROOT / f"ps5/iface/cases/{f}.json").read_text())
                 for f in FAMILIES}
    return records, manifests


def validate_case(case, record):
    if case["binding"]["id"] != record["id"] or case["id"] != record["id"]:
        raise ValueError("binding identity drift")
    for field in FIELDS:
        if record.get(field) is not None and case["binding"].get(field) != record[field]:
            raise ValueError(f"typed {field} drift")
    if case["execution"] in ("call", "live_object"):
        if record["status"] != "proven" or record.get("exec_forbidden"):
            raise ValueError("unproven/exec_forbidden execution")
        if not case.get("macro"):
            raise ValueError("missing generated dispatch macro")
    elif case["execution"] == "NOT_IMPLEMENTED":
        if not case.get("reason"):
            raise ValueError("NI lacks a concrete reason")
    else:
        raise ValueError("unexpected IO execution mode")


def check_manifest(test, family):
    records, manifests = load_contract()
    manifest = manifests[family]
    split = json.loads((ROOT / 'tests/fixtures/ps5-family-split-1.json').read_text())
    test.assertEqual(manifest["family"], family)
    test.assertEqual(manifest["firmware"], "10.60")
    test.assertEqual(sorted(c["id"] for c in manifest["cases"]),
                     sorted(split["families"][family]["ids"]))
    for case in manifest["cases"]:
        for field in ("native_fixture", "binding", "invariant", "setup", "cleanup"):
            test.assertTrue(case[field], (case["id"], field))
        record = records[case["id"]]
        validate_case(case, record)
        for helper in case.get("supporting_bindings", []):
            test.assertEqual(records[helper]["status"], "proven", (case["id"], helper))
            test.assertFalse(records[helper].get("exec_forbidden") or
                             records[helper].get("module_callback_policy", "").startswith("forbidden"),
                             (case["id"], helper))
        if case["execution"] == "NOT_IMPLEMENTED" and record["status"] == "proven":
            if case["reason"] != "CFI callback (O9)":
                test.assertTrue(case.get("prerequisite_ids"), case["id"])
                for prerequisite in case["prerequisite_ids"]:
                    test.assertEqual(records[prerequisite]["status"], "unproven",
                                     (case["id"], prerequisite))
                    test.assertIn(prerequisite, case["reason"])
        forbidden = dict(record, exec_forbidden=True)
        if case["execution"] in ("call", "live_object"):
            with test.assertRaisesRegex(ValueError, "exec_forbidden"):
                validate_case(case, forbidden)
        wrong = dict(case, binding=dict(case["binding"]))
        field = "offset" if record.get("offset") is not None else "address"
        wrong["binding"][field] = 4095 if field == "offset" else "0x1"
        with test.assertRaisesRegex(ValueError, "drift"):
            validate_case(wrong, record)
    return records, manifests


class Checks(ctypes.Structure):
    _fields_ = [("count", ctypes.c_uint), ("failed", ctypes.c_uint)]


class Uio(ctypes.Structure):
    _fields_ = [("iov", ctypes.c_void_p), ("iovcnt", ctypes.c_int32),
                ("padding", ctypes.c_int32), ("offset", ctypes.c_int64),
                ("resid", ctypes.c_int64), ("segflg", ctypes.c_int32),
                ("rw", ctypes.c_int32), ("td", ctypes.c_void_p)]


class Iovec(ctypes.Structure):
    _fields_ = [("base", ctypes.c_void_p), ("length", ctypes.c_uint64)]


def compile_predicates(directory):
    records, manifests = load_contract()
    defines = []
    for manifest in manifests.values():
        for case in manifest["cases"]:
            if not case.get("macro"):
                continue
            r = records[case["id"]]
            defines.append(f"#define {case['macro']}_INDEX {r['runnable_index']}u")
            if r.get("offset") is not None:
                defines.append(f"#define {case['macro']}_FIELD_OFFSET {r['offset']}u")
            if r.get("address"):
                defines.append(f"#define {case['macro']}_{r['address_space'].upper()}_OFFSET "
                               f"{int(r['address'], 0)}u")
    supporting = {name for manifest in manifests.values() for case in manifest["cases"]
                  for name in case.get("supporting_bindings", [])}
    for name in sorted(supporting):
        proof = records[name]
        stem = re.sub(r"[^A-Za-z0-9]+", "_", name).strip("_").upper()
        if proof.get("address"):
            suffix = proof["address_space"].upper()
            defines.append(f"#define PS5_BINDING_{stem}_{suffix}_OFFSET "
                           f"{int(proof['address'], 0)}u")
        if proof.get("offset") is not None:
            defines.append(f"#define PS5_BINDING_{stem}_FIELD_OFFSET "
                           f"{proof['offset']}u")
        if proof.get("value") is not None:
            defines.append(f"#define PS5_BINDING_{stem}_VALUE {proof['value']}u")
    source = golden_preamble() + "\n".join(defines) + r'''
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
struct iface_checks { unsigned count, failed; };
static void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *c, int valid, const char *message)
{ (void)message; c->count++; c->failed += !valid; return valid; }
#define IFACE_STATUS_PASS 1u
#define IFACE_STATUS_FAIL 2u
#define IFACE_STATUS_NOT_IMPLEMENTED 3u
#define IFACE_STATUS_CALLBACK_TIMEOUT 4u
#define IFACE_WORD(s,c,f) (0x4946410000000000ULL | ((uint64_t)(s)<<32) | ((uint64_t)(c)<<16) | (f))
#include "kmod/lkl_ifacetest/iface_shared_cases.h"
#include "ps5/iface/families/function_file_vfs.h"
#include "ps5/iface/families/layout_file_net.h"
struct iface_checks host_addr(unsigned family, unsigned address, unsigned port)
{
    struct iface_checks c = {0,0};
    struct ps5_io_addr a = {16, (uint8_t)family, (uint16_t)port, {address}, {0}};
    IFACE_SHARED_BOUND_ADDR(&c, &a, 2, 0x0100007f);
    return c;
}
struct iface_checks host_socket(unsigned is_socket, unsigned nonblock)
{
    struct iface_checks c = {0,0};
    IFACE_SHARED_SOCKET_FILE(&c, is_socket ? 2 : 1, nonblock ? 4 : 0, 2, 4);
    return c;
}
struct iface_checks host_transfer(int64_t resid, const void *got, const void *sent, unsigned length)
{
    struct iface_checks c = {0,0};
    IFACE_SHARED_UIO_TRANSFER(&c, resid, ps5_io_equal(got, sent, length));
    return c;
}
struct iface_checks host_empty(int64_t resid, uint64_t length)
{
    struct iface_checks c = {0,0};
    IFACE_SHARED_UIO_EMPTY(&c, resid, (int64_t)length);
    return c;
}
struct iface_checks host_file_hold(unsigned count, unsigned flags)
{
    struct iface_checks c = {0,0};
    IFACE_SHARED_FILE_HOLD(&c, count, flags, 3);
    return c;
}
struct iface_checks host_drop(int error)
{
    struct iface_checks c = {0,0};
    IFACE_SHARED_FDROP(&c, error);
    return c;
}
struct iface_checks host_errno(int error, int expected)
{
    struct iface_checks c = {0,0};
    IFACE_SHARED_SOCKET_ERRNO(&c, error, expected, "host errno");
    return c;
}
void host_uio(struct ps5_io_uio *uio, struct ps5_io_iovec *iov, void *bytes,
              uint64_t length, int rw, void *td)
{ ps5_io_uio_init(uio, iov, bytes, length, rw, td); }
static int host_pause(const char *name, int64_t interval, int64_t precision, int flags)
{
    struct timespec tick = {0, 1000000};
    if (!name || interval != PS5_IO_READY_TICK_SBT || precision != 0 ||
        (flags != 0x800 && flags != 0x100))
        return 22;
    return nanosleep(&tick, NULL) == 0 ? 35 : errno;
}
struct iface_checks host_wait_tick(void)
{
    struct iface_checks c = {0,0};
    uint64_t uap[6] = {0};
    uap[1] = (uintptr_t)&host_pause - PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET;
    ps5_io_wait_tick(&c, uap);
    return c;
}
int host_callback_wait(unsigned deadline_ms, int completed)
{
    struct ps5_iface_callback_completion completion = {0};
    if (completed)
        ps5_iface_callback_mark(&completion);
    return ps5_iface_callback_wait(
        (uintptr_t)&host_pause - PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET,
        &completion, deadline_ms);
}
unsigned host_ready_attempts(void) { return PS5_IO_READY_ATTEMPTS; }
unsigned host_socket_owner_size(void) { return sizeof(struct ps5_io_upcall_state); }
unsigned host_mbuf_owner_size(void) { return 2 * sizeof(struct ps5_io_ext_state); }
/* Host-only registration race: this models the target's receive lock around
 * both delivery and clear; the tested callback body is the production one. */
static struct {
    pthread_mutex_t lock;
    struct ps5_io_upcall_state state;
    int registered;
} host_hook = { .lock = PTHREAD_MUTEX_INITIALIZER };
void host_hook_start(uintptr_t receiver)
{
    pthread_mutex_lock(&host_hook.lock);
    host_hook.state = (struct ps5_io_upcall_state){0};
    host_hook.state.expected = (struct socket *)receiver;
    host_hook.registered = 1;
    pthread_mutex_unlock(&host_hook.lock);
}
void host_hook_deliver(uintptr_t delivered, int nowait)
{
    pthread_mutex_lock(&host_hook.lock);
    if (host_hook.registered)
        ps5_io_upcall((struct socket *)delivered, &host_hook.state, nowait);
    pthread_mutex_unlock(&host_hook.lock);
}
void host_hook_clear(void)
{
    pthread_mutex_lock(&host_hook.lock);
    host_hook.registered = 0;
    pthread_mutex_unlock(&host_hook.lock);
}
struct iface_checks host_hook_result(unsigned expected)
{
    struct iface_checks checks = {0, 0};
    pthread_mutex_lock(&host_hook.lock);
    iface_check(&checks, ps5_iface_callback_count(&host_hook.state.completion) ==
        expected, "exactly expected callback deliveries");
    iface_check(&checks, host_hook.state.invalid == 0,
                "callback identity and M_NOWAIT match");
    pthread_mutex_unlock(&host_hook.lock);
    return checks;
}

struct iface_checks host_ext_size(unsigned size)
{
    struct iface_checks checks = {0, 0};
    iface_check(&checks, size == PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE,
                "external initializer accepts only proven supported extent");
    return checks;
}
struct iface_checks host_ext_callback(uintptr_t expected, uintptr_t delivered,
                                      int extra_argument, unsigned calls)
{
    struct iface_checks checks = {0, 0};
    struct ps5_io_ext_state state = {0};
    state.expected = (struct mbuf *)expected;
    for (unsigned i = 0; i < calls; ++i)
        ps5_io_ext_free((struct mbuf *)delivered, &state,
                        extra_argument ? &state : NULL);
    iface_check(&checks, ps5_iface_callback_count(&state.completion) == 1 &&
        state.invalid == 0, "one matching three-argument ext-free callback");
    return checks;
}
uint64_t host_dispatch(unsigned family, unsigned index)
{
    if (family == 0) return ps5_iface_function_file_vfs(index, NULL, NULL);
    if (family == 1) return ps5_iface_function_socket(index, NULL, NULL);
    return ps5_iface_layout_file_net(index, NULL, NULL);
}
'''
    src = Path(directory) / "io_host.c"
    lib = Path(directory) / "io_host.so"
    src.write_text(source)
    command = [os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-Wno-unused-function", "-pthread", "-fPIC", "-shared", "-I", str(ROOT), str(src), "-o", str(lib)]
    compiled = subprocess.run(command, capture_output=True, text=True)
    if compiled.returncode:
        raise AssertionError(compiled.stderr)
    loaded = ctypes.CDLL(str(lib))
    for symbol in ("host_addr", "host_socket", "host_transfer", "host_empty", "host_file_hold", "host_drop", "host_errno", "host_hook_result", "host_ext_size", "host_ext_callback"):
        getattr(loaded, symbol).restype = Checks
    loaded.host_wait_tick.restype = Checks
    loaded.host_ready_attempts.restype = ctypes.c_uint
    loaded.host_socket_owner_size.restype = ctypes.c_uint
    loaded.host_mbuf_owner_size.restype = ctypes.c_uint
    loaded.host_addr.argtypes = [ctypes.c_uint, ctypes.c_uint, ctypes.c_uint]
    loaded.host_socket.argtypes = [ctypes.c_uint, ctypes.c_uint]
    loaded.host_transfer.argtypes = [ctypes.c_int64, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint]
    loaded.host_empty.argtypes = [ctypes.c_int64, ctypes.c_uint64]
    loaded.host_file_hold.argtypes = [ctypes.c_uint, ctypes.c_uint]
    loaded.host_drop.argtypes = [ctypes.c_int]
    loaded.host_errno.argtypes = [ctypes.c_int, ctypes.c_int]
    loaded.host_uio.argtypes = [ctypes.POINTER(Uio), ctypes.POINTER(Iovec), ctypes.c_void_p,
                               ctypes.c_uint64, ctypes.c_int, ctypes.c_void_p]
    loaded.host_uio.restype = None
    loaded.host_dispatch.argtypes = [ctypes.c_uint, ctypes.c_uint]
    loaded.host_dispatch.restype = ctypes.c_uint64
    loaded.host_hook_start.argtypes = [ctypes.c_size_t]
    loaded.host_hook_deliver.argtypes = [ctypes.c_size_t, ctypes.c_int]
    loaded.host_hook_result.argtypes = [ctypes.c_uint]
    loaded.host_callback_wait.argtypes = [ctypes.c_uint, ctypes.c_int]
    loaded.host_ext_size.argtypes = [ctypes.c_uint]
    loaded.host_ext_callback.argtypes = [ctypes.c_size_t, ctypes.c_size_t,
                                        ctypes.c_int, ctypes.c_uint]
    return loaded


class SocketHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="ps5-io-host-")
        cls.lib = compile_predicates(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def good(self, result):
        self.assertGreater(result.count, 0)
        self.assertEqual(result.failed, 0)

    def bad(self, result):
        self.assertGreater(result.failed, 0)

    def test_exact_manifest_and_binding_rejection(self):
        _, manifests = check_manifest(self, "function_socket")
        cases = manifests["function_socket"]["cases"]
        self.assertEqual(sum(c["execution"] == "call" for c in cases), 26)
        self.assertFalse(any(c["execution"] == "NOT_IMPLEMENTED" for c in cases))
        source = (ROOT / "ps5/iface/families/function_socket.h").read_text()
        self.assertNotIn("ps5_iface_callback_free", source)
        self.assertLessEqual(self.lib.host_socket_owner_size(), 256)
        for case in cases:
            if case["id"].endswith("soupcall_clear"):
                self.assertEqual((case["phase"], case["callback_rank"],
                                  case["callback_timeout_ms"]), ("callback", 50, 256))
                self.assertEqual(case["kernel_callbacks"], ["ps5_io_upcall"])
                self.assertIn("kimports.pause_sbt", case["supporting_bindings"])
                self.assertIn("helpers.M_WAITOK", case["supporting_bindings"])
                self.assertIn("kimports.malloc", case["supporting_bindings"])
                self.assertIn("kimports.free", case["supporting_bindings"])
                self.assertIn("never free the <=256-byte M_TEMP callback owner",
                              case["cleanup"])

    def test_real_owned_udp_roundtrip_and_bad_oracles(self):
        payload = b"iface native datagram\0"
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            sender.setblocking(False)
            receiver.setblocking(False)
            sender.bind(("127.0.0.1", 0))
            receiver.bind(("127.0.0.1", 0))
            endpoint = receiver.getsockname()
            self.good(self.lib.host_addr(2, int.from_bytes(socket.inet_aton(endpoint[0]), "little"), endpoint[1]))
            self.bad(self.lib.host_addr(2, 0, endpoint[1]))
            self.bad(self.lib.host_addr(2, 0x0100007f, 0))
            self.good(self.lib.host_socket(1, not receiver.getblocking()))
            self.bad(self.lib.host_socket(1, 0))
            with self.assertRaises(BlockingIOError):
                receiver.recv(128)
            self.good(self.lib.host_empty(len(payload), len(payload)))
            self.bad(self.lib.host_empty(1, 2))
            sender.connect(endpoint)
            self.assertEqual(sender.send(payload), len(payload))
            self.assertTrue(select.select([receiver], [], [], 1)[0])
            received = receiver.recv(128)
            self.assertEqual(received, payload)
            sent = ctypes.create_string_buffer(payload)
            got = ctypes.create_string_buffer(received)
            self.good(self.lib.host_transfer(0, got, sent, len(payload)))
            self.bad(self.lib.host_transfer(1, got, sent, len(payload)))
            corrupted = ctypes.create_string_buffer(b"X" + received[1:])
            self.bad(self.lib.host_transfer(0, corrupted, sent, len(payload)))
            with self.assertRaises(BlockingIOError):
                receiver.recv(128)
            sender_fd = sender.fileno()
        with self.assertRaises(OSError):
            os.fstat(sender_fd)

    def test_unfed_socket_reaches_real_bounded_timeout(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            receiver.bind(("127.0.0.1", 0))
            receiver.setblocking(False)
            started = time.monotonic()
            for _ in range(self.lib.host_ready_attempts()):
                if select.select([receiver], [], [], 0)[0]:
                    self.fail("unfed socket unexpectedly became readable")
                self.good(self.lib.host_wait_tick())
            elapsed = time.monotonic() - started
            self.assertGreaterEqual(elapsed, 0.20)
            with self.assertRaises(BlockingIOError):
                receiver.recv(1)

    def test_real_option_roundtrip_and_accept(self):
        with socket.socket() as listener, socket.socket() as client:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self.assertEqual(listener.getsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR), 1)
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.setblocking(False)
            with self.assertRaises(BlockingIOError):
                listener.accept()
            client.settimeout(1)
            client.connect(listener.getsockname())
            self.assertTrue(select.select([listener], [], [], 1)[0])
            accepted, _ = listener.accept()
            with accepted:
                self.assertEqual(accepted.getpeername(), client.getsockname())

    def test_callback_identity_and_late_retirement_on_real_udp(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            receiver.bind(("127.0.0.1", 0))
            sender.connect(receiver.getsockname())
            receiver_identity = receiver.fileno() + 1
            self.lib.host_hook_start(receiver_identity)
            self.assertEqual(sender.send(b"callback-owned"), len(b"callback-owned"))
            self.assertEqual(receiver.recv(64), b"callback-owned")
            self.lib.host_hook_deliver(receiver_identity, 1)
            self.lib.host_hook_clear()
            self.good(self.lib.host_hook_result(1))
            self.lib.host_hook_start(receiver_identity)
            self.lib.host_hook_deliver(receiver_identity + 1, 1)
            self.lib.host_hook_clear()
            self.bad(self.lib.host_hook_result(1))
            self.lib.host_hook_start(receiver_identity)
            self.lib.host_hook_deliver(receiver_identity, 0)
            self.lib.host_hook_clear()
            self.bad(self.lib.host_hook_result(1))
            self.lib.host_hook_start(receiver_identity)
            queued = threading.Event()
            retired = threading.Event()
            def late_delivery():
                queued.set()
                retired.wait(timeout=1)
                self.lib.host_hook_deliver(receiver_identity, 1)
            worker = threading.Thread(target=late_delivery)
            worker.start()
            self.assertTrue(queued.wait(timeout=1))
            self.assertEqual(self.lib.host_callback_wait(3, 0), 0)
            self.assertEqual(self.lib.host_callback_wait(3, 1), 1)
            self.lib.host_hook_clear()
            retired.set()
            worker.join(timeout=1)
            self.assertFalse(worker.is_alive())
            self.good(self.lib.host_hook_result(0))

    def test_invalid_kernel_context_and_callback_dispatch(self):
        records, _ = load_contract()
        for name in ("kimports.soupcall_clear", "loader.soupcall_clear",
                     "kimports.kern_socket"):
            word = self.lib.host_dispatch(1, records[name]["runnable_index"])
            self.assertEqual((word >> 32) & 0xff, 2)
            self.assertEqual(word & 0xffff, 1)
        self.assertEqual((self.lib.host_dispatch(1, 0xffffffff) >> 32) & 0xff, 3)


if __name__ == "__main__":
    unittest.main()
