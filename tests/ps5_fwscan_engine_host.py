#!/usr/bin/env python3
"""Host-only synthetic and image-backed contract checks for the C firmware scanner."""
import ctypes
import hashlib
import json
import pathlib
import struct
import subprocess
import tempfile
import time
import unittest
from ps5_fw_corpus import require_image

ROOT = pathlib.Path(__file__).resolve().parents[1]
BIN = ROOT / "ps5/fwscan/build/ps5-fwscan"
BASE = 0xFFFFFFFF9BC50000


def recipe(id_, steps, *, deps=(), validators=(), alternates=()):
    return dict(id=id_, deps=list(deps), trunk=steps, alternates=list(alternates),
                validators=list(validators), why="synthetic contract witness")


def c(value):
    return {"op": "const", "value": hex(value)}


def pat(bytes_, *, scope=None, take="start", **kwargs):
    return dict(op="pattern", scope=scope or {"in": "text"}, bytes=bytes_,
                take=take, **kwargs)


class Engine(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make", "-C", str(ROOT / "ps5/fwscan")], check=True,
                       capture_output=True, text=True)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="fwscan-")
        self.addCleanup(self.temp.cleanup)
        self.work = pathlib.Path(self.temp.name)

    def run_scan(self, image=None, records=None, *, registry=None, base=BASE,
                 text_end=0x400, data_start=0x400, expected=None, env=None, pages=None):
        recipes = self.work / "recipes"
        recipes.mkdir(exist_ok=True)
        (recipes / "first.json").write_text(json.dumps(dict(schema=1, family="first",
                helpers=[r for r in records if r["id"].startswith("h.")],
                recipes=[r for r in records if not r["id"].startswith("h.")])))
        (recipes / "second.json").write_text(json.dumps(dict(schema=1, family="second",
                                                          helpers=[], recipes=[])))
        if isinstance(image, (bytes, bytearray)):
            path = self.work / "image.bin"
            path.write_bytes(image)
        else:
            path = image or self.work / "image.bin"
            if image is None:
                path.write_bytes(bytes(8192))
        size = expected if expected is not None else path.stat().st_size
        out = self.work / "result.json"
        cmd = [str(BIN), "--image", str(path), "--base", hex(base),
               "--size-check", str(size), "--text-end", hex(text_end),
               "--data-start", hex(data_start), "--recipes", str(recipes),
               "--out", str(out)]
        if registry is not None:
            registry_path = self.work / "registry.json"
            registry_path.write_text(json.dumps(dict(schema=1, records=[{"id": i} for i in registry])))
            cmd += ["--registry", str(registry_path)]
        if pages is not None:
            sidecar = self.work / "image.pages"
            sidecar.write_bytes(pages)
            cmd += ["--page-sidecar", str(sidecar)]
        for key, value in (env or {}).items():
            cmd += ["--env", f"{key}={hex(value)}"]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode:
            return result, None
        report = json.loads(out.read_text())
        with path.open("rb") as source:
            self.assertEqual(report["image"]["sha256"], hashlib.file_digest(source, "sha256").hexdigest())
        return result, report

    def good(self, image, records, id_="r", value=None, **kwargs):
        proc, report = self.run_scan(image, records, **kwargs)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        row = report["ids"][id_]
        self.assertEqual(row["status"], "resolved", row)
        if value is not None:
            self.assertEqual(int(row["value"], 16), value)
        return report

    def test_const_and_add_signed(self):
        self.good(None, [recipe("r", [c(0x31), {"op": "add", "n": "-0x8"}])], value=0x29)

    def test_eq_selects_by_firmware(self):
        by = lambda fw, value: [{"op": "env", "key": "firmware"}, {"op": "eq", "mask": "0xffff0000", "value": fw}, c(value)]
        row = recipe("r", by("0x10600000", 5), alternates=[{"steps": by("0x13600000", 6)}])
        self.good(None, [row], value=5, env={"firmware": 0x10600006})
        self.good(None, [row], value=6, env={"firmware": 0x13600000})
        _, report = self.run_scan(None, [row], env={"firmware": 0x11400000})
        self.assertEqual(report["ids"]["r"]["reason"], "nomatch")

    def test_ref_forward_helper(self):
        self.good(None, [recipe("r", [{"op": "ref", "id": "h.k"}], deps=["h.k"]),
                         recipe("h.k", [c(0x37)])], value=0x37)
    def test_image_context_values(self):
        records = [recipe(name, [{"op": "image", "key": key}])
                   for name, key in (("r", "size"), ("text", "text_end"),
                                     ("data", "data_start"), ("bad", "unknown"))]
        report = self.good(None, records, text_end=0x300, data_start=0x500,
                           value=8192)
        self.assertEqual(report["ids"]["text"]["value"], "0x300")
        self.assertEqual(report["ids"]["data"]["value"], "0x500")
        self.assertEqual(report["ids"]["bad"]["status"], "unresolved")


    def test_pattern_start_end_align(self):
        image = bytearray(8192)
        image[0x20:0x24] = b"\xaa\x21\x99\xbb"
        self.good(image, [recipe("r", [pat("aa ?? 99 bb", take="end", align=4)])], value=0x24)

    def test_pattern_gaps_nongreedy(self):
        image = bytearray(8192)
        image[0x30:0x35] = b"\xaa\x01\xbb\x02\xbb"
        self.good(image, [recipe("r", [pat("aa ?{0,4} bb", take="end")])], value=0x33)
    def test_leading_gap_anchor(self):
        image = bytearray(8192)
        image[0x32] = 0xcc
        self.good(image, [recipe("r", [pat("?{2,2} cc")])], value=0x30)

    def test_env_identity_and_missing_key(self):
        records = [recipe("r", [{"op": "env", "key": "firmware"}])]
        self.good(None, records, value=0x10600006, env={"firmware": 0x10600006})
        _, report = self.run_scan(None, records)
        self.assertEqual(report["ids"]["r"]["lists"][0]["status"], "nomatch")
        self.good(None, [recipe("r", [{"op": "env", "key": "soc_id"}])],
                  value=0x840f80, env={"soc_id": 0x840f80})

    def test_add_ref_positive_negative(self):
        self.good(None, [recipe("r", [c(0x40), {"op": "add_ref", "id": "h.delta"},
                                      {"op": "add_ref", "id": "h.delta", "neg": True}],
                                deps=["h.delta"]), recipe("h.delta", [c(8)])], value=0x40)

    def test_pack_runtime_pair_and_field_overflow(self):
        pattern = "48 8d 05 [rel32:high] 48 8d 0d [rel32:low]"
        image = bytearray(8192)
        image[0x30:0x3e] = (b"\x48\x8d\x05" + struct.pack("<i", 0x480-0x37) +
                            b"\x48\x8d\x0d" + struct.pack("<i", 0x500-0x3e))
        high = pat(pattern, take="high")
        low = pat(pattern, take="low")
        records = [recipe("r", [{"op": "pack", "high": [high], "low": [low]}])]
        self.good(image, records, value=(1 << 63) | (0x480 << 32) | 0x500)
        image[0x30:0x3e] = b"\0" * 14
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["r"]["status"], "unresolved")
        records = [recipe("r", [{"op": "pack", "high": [c(0x80000000)], "low": [c(0x500)]}])]
        _, report = self.run_scan(None, records)
        self.assertEqual(report["ids"]["r"]["status"], "unresolved")
        records[0]["trunk"][0]["high"] = [c(0x480)]
        records[0]["trunk"][0]["low"] = [c(0x100000000)]
        _, report = self.run_scan(None, records)
        self.assertEqual(report["ids"]["r"]["status"], "unresolved")

    def test_bytes_read_const_agree_and_conflict(self):
        image = bytearray(8192)
        image[0x80:0x84] = b"\xfe\xde\xbe\xef"
        records = [recipe("r", [c(0x80), {"op": "bytes", "len": 4}],
                 alternates=[dict(steps=[{"op": "bytes_const", "value": "fedebeef"}],
                                  why="same", added_for="13.60")])]
        proc, report = self.run_scan(image, records)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(report["ids"]["r"]["value"], "fedebeef")
        self.assertEqual([x["value"] for x in report["ids"]["r"]["lists"]],
                         ["fedebeef", "fedebeef"])
        records[0]["alternates"][0]["steps"][0]["value"] = "feedbeef"
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["r"]["status"], "conflict")

    @staticmethod
    def route_image():
        image = bytearray(8192)
        for thunk, landing in [(0x100, 0x200), (0x108, 0x230)]:
            image[thunk:thunk+8] = b"\xe9" + struct.pack("<i", landing-thunk-5) + b"\xcc"*3
            image[landing:landing+32] = b"\xcc"*32
        struct.pack_into("<Q", image, 0x480, BASE+0x100)
        struct.pack_into("<Q", image, 0x488, BASE+0x200)
        return image

    @staticmethod
    def route_records(*, rank=0, forbid=False, exclude=()):
        step = dict(op="cfi_route", table="h.table", entries="h.entries",
                    rank=rank, exclude=list(exclude), landing_len=32,
                    forbid_data_refs=forbid)
        return [recipe("r", [step], deps=["h.table", "h.entries", *exclude]),
                recipe("h.table", [c(0x100)]), recipe("h.entries", [c(2)])]

    def test_cfi_route_own_edge_and_data_refs(self):
        proc, report = self.run_scan(self.route_image(), self.route_records())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(report["ids"]["r"]["status"], "resolved", report)
        self.assertEqual(report["ids"]["r"]["value"], dict(
            table="0x100", entries="0x2", thunk="0x100", landing="0x200"))
        self.assertEqual(report["ids"]["r"]["data_refs"], ["0x480", "0x488"])

    def test_cfi_route_forbid_data_and_rank(self):
        image = self.route_image()
        _, report = self.run_scan(image, self.route_records(forbid=True))
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x108")
        _, report = self.run_scan(image, self.route_records(rank=1))
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x108")

    def test_gated_cfi_route_and_checker_return(self):
        image = self.route_image()
        image[0x200:0x240] = b"\xcc" * 64
        image[0x40:0x45] = b"\xe8" + struct.pack("<i", 0x100 - 0x45)
        checker = b"\x48\x8d\x05" + struct.pack("<i", 0x100 - 0x67) + b"\x48\x83\xf8\x42\xff\xd0"
        image[0x60:0x60 + len(checker)] = checker
        ret = dict(op="cfi_return", table="h.table", scope={"in": "text"},
                   bytes="48 8d 05 [rel32:table] 48 83 f8 42 ff d0")
        route = dict(op="cfi_route", table="h.table", entries="h.entries",
                     rank=0, exclude=[], landing_len=64, gated=True, allow_code_refs=True)
        records = [recipe("return", [ret], deps=["h.table"]),
                   recipe("gated", [route], deps=["h.table", "h.entries"]),
                   recipe("ungated", [{**route, "gated": False, "allow_code_refs": False}],
                          deps=["h.table", "h.entries"]),
                   recipe("bad_bypass", [{**route, "gated": False}],
                          deps=["h.table", "h.entries"]),
                   recipe("h.table", [c(0x100)]), recipe("h.entries", [c(1)])]
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["return"]["value"], hex(0x60 + len(checker)))
        self.assertEqual(report["ids"]["gated"]["value"]["thunk"], "0x100")
        self.assertEqual(report["ids"]["ungated"]["status"], "unresolved")
        self.assertEqual(report["ids"]["bad_bypass"]["status"], "unresolved")
        image[0x63] ^= 1
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["return"]["status"], "unresolved")

    def test_cfi_route_exclude_and_code_xrefs(self):
        image = self.route_image()
        first = recipe("h.first", [dict(op="cfi_route", table="h.table",
            entries="h.entries", rank=0, exclude=[], landing_len=32)],
            deps=["h.table", "h.entries"])
        records = self.route_records(exclude=["h.first"]) + [first]
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x108")
        image[0x40:0x45] = b"\xe8" + struct.pack("<i", 0x100-0x45)
        _, report = self.run_scan(image, self.route_records())
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x108")
        image[0x40:0x45] = b"\0"*5
        image[0x50:0x57] = b"\x48\x8d\x05" + struct.pack("<i", 0x200-0x57)
        _, report = self.run_scan(image, self.route_records())
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x108")

    def test_route_assembly_and_field(self):
        image = self.route_image()
        assembled = dict(op="route", table="h.table", entries="h.entries",
                         thunk="h.thunk", landing="h.landing")
        records = self.route_records()
        records[0]["alternates"] = [dict(steps=[assembled], added_for="13.60", why="agreement")]
        records[0]["deps"] += ["h.thunk", "h.landing"]
        records += [recipe("h.thunk", [c(0x100)]), recipe("h.landing", [c(0x200)]),
                    recipe("field", [{"op": "ref", "id": "r"},
                                     {"op": "route_field", "field": "landing"}], deps=["r"])]
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["r"]["status"], "resolved")
        self.assertEqual(report["ids"]["field"]["value"], "0x200")
        records[3]["trunk"] = [c(0x230)]
        _, report = self.run_scan(image, records)
        self.assertEqual(report["ids"]["r"]["status"], "conflict")


    def test_pattern_capture_kinds(self):
        image = bytearray(8192)
        samples = [("rel32", 4, (0x90 - 0x84)), ("rel32@2", 4, (0x90 - 0x86)),
                   ("rel8", 1, 0x10), ("s8", 1, -8), ("s32", 4, -0x123),
                   ("u8", 1, 0xa5), ("u16", 2, 0x1234),
                   ("u32", 4, 0x12345678), ("u64", 8, 0x123456789abcdef0)]
        for index, (kind, width, value) in enumerate(samples):
            pos = 0x80 if index < 2 else 0x100 + index * 24
            image[pos] = 0xfa
            image[pos + 1:pos + 1 + width] = value.to_bytes(width, "little", signed=value < 0)
            if index == 0:
                image[pos] = 0xfb
            if index == 1:
                image[pos] = 0xfc
            token = kind.replace("@2", "") + ":x" + ("@2" if "@2" in kind else "")
            marker = "fb" if index == 0 else "fc" if index == 1 else "fa"
            self.good(image, [recipe("r", [pat(f"{marker} [{token}]", take="x",
                                scope={"in": "range", "from": "$", "len": 0x400})])],
                      value=(pos + 1 + width + (2 if index == 1 else 0) + value) if kind.startswith("rel") else value & ((1 << 64) - 1))
            image[pos] = 0

    def test_thunk(self):
        image = bytearray(8192)
        image[0x40:0x45] = b"\xe9" + struct.pack("<i", 0x90 - 0x45)
        self.good(image, [recipe("r", [c(0x40), {"op": "thunk"}])], value=0x90)

    def test_read_widths_and_pointer(self):
        image = bytearray(8192)
        for n, value in [(1, 0x52), (2, 0x1234), (4, 0x12345678), (8, BASE + 0x987)]:
            image[0x410:0x410+n] = value.to_bytes(n, "little")
            self.good(image, [recipe("r", [c(0x400), {"op": "read", "width": n,
                                                    "at_off": 0x10}])],
                      value=0x987 if n == 8 else value)

    def test_table(self):
        image = bytearray(8192)
        struct.pack_into("<Q", image, 0x460, BASE + 0x123)
        self.good(image, [recipe("r", [{"op": "table", "base": "h.table", "stride": 0x30,
                                        "index": 2, "field": 0}]), recipe("h.table", [c(0x400)])],
                  value=0x123)

    def test_struct_scan_eq_seq_kptr(self):
        image = bytearray(8192)
        for i, n in enumerate([0, 1, 0, 3]):
            struct.pack_into("<I", image, 0x440 + i*0x30, n)
            struct.pack_into("<Q", image, 0x448 + i*0x30, BASE + 0x80)
            struct.pack_into("<H", image, 0x458 + i*0x30, 0xabcd)
        step = dict(op="struct_scan", scope={"in": "data"}, stride=0x30, count=4,
                    elems=[dict(off=0, width=4, seq=[0, 1, 0, 3]),
                           dict(off=0x18, width=2, eq="0xabcd")], kptr=[8])
        self.good(image, [recipe("r", [step])], value=0x440)

    def test_xref_u64(self):
        image = bytearray(8192)
        struct.pack_into("<Q", image, 0x480, BASE + 0x42)
        self.good(image, [recipe("r", [c(0x42), {"op": "xref_u64", "scope": {"in": "data"},
                                                 "to": "$"}])], value=0x480)

    def test_variant(self):
        image = bytearray(8192)
        image[0x30:0x33] = b"\xa1\xb2\xc3"
        variants = [dict(n=0, steps=[pat("de ad")]), dict(n=7, steps=[pat("a1 b2 c3")])]
        self.good(image, [recipe("r", [dict(op="variant", variants=variants)])], value=7)

    def test_variant_ambiguous(self):
        step = dict(op="variant", variants=[dict(n=0, steps=[c(1)]), dict(n=1, steps=[c(2)])])
        _, report = self.run_scan(None, [recipe("r", [step])])
        self.assertEqual(report["ids"]["r"]["lists"][0]["status"], "ambiguous")

    def test_validator_func_start(self):
        image = bytearray(8192)
        image[0x1f] = 0xcc
        self.good(image, [recipe("r", [c(0x20)], validators=[dict(v="func_start")])], value=0x20)
        image[0x1f] = 0x42
        _, report = self.run_scan(image, [recipe("r", [c(0x20)], validators=[dict(v="func_start")])])
        self.assertEqual(report["ids"]["r"]["lists"][0]["status"], "validator")
        image[0x1e:0x20] = b"\xeb\xcf"
        self.good(image, [recipe("r", [c(0x20)], validators=[dict(v="func_start")])], value=0x20)


    def test_validator_in_text(self):
        self.good(None, [recipe("r", [c(0x20)], validators=[dict(v="in_text")])])
        _, report = self.run_scan(None, [recipe("r", [c(0x420)], validators=[dict(v="in_text")])])
        self.assertFalse(report["go"])

    def test_validator_in_data(self):
        self.good(None, [recipe("r", [c(0x420)], validators=[dict(v="in_data")])])
        _, report = self.run_scan(None, [recipe("r", [c(0x20)], validators=[dict(v="in_data")])])
        self.assertFalse(report["go"])

    def test_validator_value_eq_min_max(self):
        image = bytearray(8192)
        struct.pack_into("<I", image, 0x410, 0x1234)
        for key, val in [("eq", "0x1234"), ("min", "0x1233"), ("max", "0x1235")]:
            self.good(image, [recipe("r", [c(0x410)], validators=[dict(v="value", width=4,
                                                                **{key: val})])])
        _, report = self.run_scan(image, [recipe("r", [c(0x410)],
                                     validators=[dict(v="value", width=4, max="0x1200")])])
        self.assertEqual(report["ids"]["r"]["lists"][0]["status"], "validator")
    def test_cli_page_sidecar_full_and_data_only(self):
        image = bytes(3 * 4096)
        records = [recipe("r", [c(0x2000)], validators=[
            dict(v="value", width=4, eq="0x1234")])]
        for bitmap in (b"\x01\x00\x01", b"\x00\x01"):
            proc, report = self.run_scan(image, records, text_end=4096,
                                         data_start=4096, pages=bitmap)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(report["ids"]["r"]["status"], "unresolved")
        proc, report = self.run_scan(image, records, text_end=4096,
                                     data_start=4096, pages=b"\x01\x01\x00")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(report["ids"]["r"]["status"], "resolved")
        self.assertEqual(report["ids"]["r"]["lists"][0]["unchecked"], 1)
        proc, _ = self.run_scan(image, records, text_end=4096,
                                data_start=4096, pages=b"\x01")
        self.assertNotEqual(proc.returncode, 0)

    def test_value_absent_page_is_unchecked(self):
        shared = self.work / "libfwscan.so"
        subprocess.run(["cc", "-shared", "-fPIC", "-std=c11", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-o", str(shared),
                        str(ROOT / "ps5/fwscan/fwscan.c")], check=True, capture_output=True)
        lib = ctypes.CDLL(str(shared))
        lib.fwscan_init.restype = ctypes.c_void_p
        lib.fwscan_init.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                                    ctypes.c_uint64, ctypes.c_size_t, ctypes.c_size_t]
        lib.fwscan_pages.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                     ctypes.c_size_t, ctypes.c_size_t]
        lib.fwscan_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
        lib.fwscan_resolve.argtypes = [ctypes.c_void_p]
        lib.fwscan_emit.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.fwscan_emit.restype = ctypes.c_void_p
        lib.fwscan_free.argtypes = [ctypes.c_void_p]
        image = ctypes.create_string_buffer(12288)
        ctypes.memmove(ctypes.addressof(image)+0x100,
                       b"\xe9" + struct.pack("<i", 0x200-0x105) + b"\xcc"*3, 8)
        ctypes.memset(ctypes.addressof(image)+0x200, 0xcc, 32)
        ctypes.memmove(ctypes.addressof(image)+0x1100, b"\xfa\xce", 2)
        struct.pack_into("<Q", image, 0x1180, BASE+0x100)
        ctypes.memmove(ctypes.addressof(image)+0xfff, b"\xaa", 1)
        ctypes.memmove(ctypes.addressof(image)+0x2000, b"\xbb", 1)
        present = (ctypes.c_ubyte * 3)(1, 0, 1)
        context = lib.fwscan_init(image, 12288, BASE, 0x400, 0x400)
        self.assertTrue(context)
        try:
            self.assertEqual(lib.fwscan_pages(context, present, 3, 4096), 0)
            records = [
                recipe("r", [c(0x1000)], validators=[
                    dict(v="value", width=4, eq="0xdeadbeef")]),
                recipe("hidden.pattern", [pat("fa ce", scope={"in": "data"})]),
                recipe("hidden.gap", [pat("aa ?{4096,4096} bb",
                                           scope={"in": "all"})]),
                recipe("hidden.read", [c(0x1100), {"op": "read", "width": 1}]),
                recipe("hidden.bytes", [c(0x1100), {"op": "bytes", "len": 2}]),
                recipe("hidden.table", [{"op": "table", "base": "h.data",
                                          "stride": 8, "index": 0, "field": 0}],
                       deps=["h.data"]),
                recipe("hidden.xref", [c(0x100), {"op": "xref_u64",
                        "scope": {"in": "data"}, "to": "$"}]),
                recipe("hidden.struct", [dict(op="struct_scan", scope={"in": "data"},
                       stride=16, count=1,
                       elems=[dict(off=0, width=1, eq="0xfa")], kptr=[])]),
                recipe("route", [dict(op="cfi_route", table="h.table",
                       entries="h.entries", rank=0, exclude=[],
                       landing_len=32, forbid_data_refs=True)],
                       deps=["h.table", "h.entries"]),
                recipe("h.table", [c(0x100)]), recipe("h.entries", [c(1)]),
                recipe("h.data", [c(0x1180)]),
            ]
            data = json.dumps(dict(schema=1, family="bitmap",
                                   helpers=[r for r in records if r["id"].startswith("h.")],
                                   recipes=[r for r in records if not r["id"].startswith("h.")])).encode()
            self.assertEqual(lib.fwscan_load(context, data, len(data)), 0)
            self.assertEqual(lib.fwscan_resolve(context), 0)
            ptr = lib.fwscan_emit(context, b"0" * 64)
            self.assertTrue(ptr)
            try:
                report = json.loads(ctypes.string_at(ptr))
                self.assertEqual(report["ids"]["r"]["lists"][0]["unchecked"], 1)
                self.assertEqual(report["ids"]["r"]["status"], "resolved")
                for name in ("hidden.pattern", "hidden.gap", "hidden.read",
                             "hidden.bytes", "hidden.table", "hidden.xref",
                             "hidden.struct"):
                    self.assertEqual(report["ids"][name]["status"], "unresolved", name)
                self.assertEqual(report["ids"]["route"]["value"]["thunk"], "0x100")
                self.assertEqual(report["ids"]["route"]["data_refs"], [])
            finally:
                ctypes.CDLL(None).free(ctypes.c_void_p(ptr))
        finally:
            lib.fwscan_free(context)

    def test_pattern_scope_function_and_anchor_after_wildcard(self):
        image = bytearray(8192)
        image[0x42:0x45] = b"\x90\xab\x7c"
        self.good(image, [recipe("r", [
            {"op": "ref", "id": "h.func"},
            pat("?? [u8:x] 7c", take="x",
                scope={"in": "func", "of": "$", "len": 16})], deps=["h.func"]),
            recipe("h.func", [c(0x42)])], value=0xab)

    def test_struct_scan_respects_scope_end(self):
        image = bytearray(8192)
        image[0x7ff] = 0xfa
        step = dict(op="struct_scan", scope={"in": "range", "from": "$", "len": 0x400},
                    stride=16, count=1, elems=[dict(off=0, width=1, eq="0xfa")],
                    kptr=[])
        self.good(image, [recipe("r", [c(0x400), step])], value=0x7ff)


    def test_validator_pattern(self):
        image = bytearray(8192)
        image[0x80:0x83] = b"\xf1\xf2\xf3"
        self.good(image, [recipe("r", [c(0x80)], validators=[dict(v="pattern", bytes="f1 f2 f3",
                                                          scope={"in": "text"})])])
        image[0x90:0x93] = image[0x80:0x83]
        _, report = self.run_scan(image, [recipe("r", [c(0x80)], validators=[dict(v="pattern",
                                      bytes="f1 f2 f3", scope={"in": "text"})])])
        self.assertFalse(report["go"])

    def test_validator_agree(self):
        self.good(None, [recipe("r", [c(0x21)], deps=["h.k"], validators=[dict(v="agree", id="h.k")]),
                         recipe("h.k", [c(0x21)])])
        _, report = self.run_scan(None, [recipe("r", [c(0x22)], deps=["h.k"],
                                        validators=[dict(v="agree", id="h.k")]),
                                        recipe("h.k", [c(0x21)])])
        self.assertFalse(report["go"])

    def test_validator_lt(self):
        self.good(None, [recipe("r", [c(0x20)], validators=[dict(v="lt", n="0x21")])])
        _, report = self.run_scan(None, [recipe("r", [c(0x21)], validators=[dict(v="lt", n="0x21")])])
        self.assertFalse(report["go"])

    def test_uniqueness_and_mutations(self):
        image = bytearray(8192)
        image[0x80:0x84] = b"\x51\x22\x33\x61"
        r = recipe("r", [pat("51 22 33 61")])
        self.good(image, [r], value=0x80)
        image[0x82] = 0
        _, report = self.run_scan(image, [r])
        self.assertEqual(report["ids"]["r"]["lists"][0]["matches"], 0)
        image[0x82] = 0x33
        image[0xa0:0xa4] = image[0x80:0x84]
        _, report = self.run_scan(image, [r])
        self.assertEqual(report["ids"]["r"]["lists"][0]["status"], "ambiguous")
        self.assertEqual(report["ids"]["r"]["lists"][0]["matches"], 2)

    def test_alternates_agreement_and_conflict(self):
        base = recipe("r", [c(0x22)], alternates=[dict(steps=[c(0x22)], added_for="13.60", why="same")])
        report = self.good(None, [base], value=0x22)
        self.assertEqual([x["status"] for x in report["ids"]["r"]["lists"]], ["match", "match"])
        base["alternates"].append(dict(steps=[c(0x23)], added_for="13.60", why="different"))
        _, report = self.run_scan(None, [base])
        self.assertEqual(report["ids"]["r"]["status"], "conflict")
        self.assertEqual(report["counts"]["conflict"], 1)

    def test_dependency_failure_propagates(self):
        _, report = self.run_scan(None, [recipe("r", [{"op": "ref", "id": "h.missing"}],
                                    deps=["h.missing"]), recipe("h.missing", [pat("ff ee dd")])])
        self.assertEqual(report["ids"]["r"]["reason"], "dep")
        self.assertEqual(report["ids"]["r"]["lists"][0]["status"], "dep")

    def test_dependency_cycles_error(self):
        result, _ = self.run_scan(None, [recipe("r", [c(1)], deps=["h.k"]),
                                         recipe("h.k", [c(2)], deps=["r"])])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cycle", result.stderr)

    def test_registry_norecipe_and_go(self):
        report = self.good(None, [recipe("r", [c(1)])], registry=["r"], value=1)
        self.assertTrue(report["go"])
        _, report = self.run_scan(None, [recipe("r", [c(1)])], registry=["r", "missing"])
        self.assertFalse(report["go"])
        self.assertEqual(report["ids"]["missing"]["reason"], "norecipe")
        self.assertEqual(report["ids"]["missing"]["lists"], [])
        self.assertEqual(report["counts"]["norecipe"], 1)
    def test_registry_gates_only_its_ids(self):
        _, report = self.run_scan(None, [recipe("r", [c(1)]),
                                         recipe("other", [pat("ff ee dd")])], registry=["r"])
        self.assertTrue(report["go"])


    def test_invalid_json_and_size_check(self):
        proc, _ = self.run_scan(None, [recipe("r", [c(1)])], expected=9000)
        self.assertNotEqual(proc.returncode, 0)
        proc, _ = self.run_scan(None, [recipe("r", [c(1)])])
        self.assertEqual(proc.returncode, 0)
        (self.work / "recipes/first.json").write_text('{"schema":1,')
        proc = subprocess.run([str(BIN), "--image", str(self.work / "image.bin"),
                 "--base", hex(BASE), "--size-check", "8192", "--text-end", "0x400",
                 "--data-start", "0x400", "--recipes", str(self.work / "recipes"),
                 "--out", str(self.work / "result.json")], capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        (self.work / "recipes/first.json").write_text(
            '{"schema":1,"schema":1,"family":"duplicate","helpers":[],"recipes":[]}')
        proc = subprocess.run([str(BIN), "--image", str(self.work / "image.bin"),
                 "--base", hex(BASE), "--size-check", "8192", "--text-end", "0x400",
                 "--data-start", "0x400", "--recipes", str(self.work / "recipes"),
                 "--out", str(self.work / "result.json")], capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)


    def test_performance_100mb(self):
        image = self.work / "image.bin"
        with image.open("wb") as f:
            f.truncate(100 * 1024 * 1024)
            f.seek(90 * 1024 * 1024)
            f.write(bytes.fromhex("a1 b2 c3 d4 e5 f6 79"))
        start = time.monotonic()
        report = self.good(image, [recipe("r", [pat("a1 b2 c3 d4 e5 f6 79",
                                scope={"in": "all"})])], text_end=0x400,
                           data_start=0x400, value=90 * 1024 * 1024)
        self.assertTrue(report["go"])
        _, missing = self.run_scan(image, [recipe("r", [pat(
            "?{1,4096} de ad be ef", scope={"in": "all"})])],
            text_end=0x400, data_start=0x400)
        self.assertEqual(missing["ids"]["r"]["status"], "unresolved")
        self.assertLess(time.monotonic() - start, 15, "100 MB full-text scan took too long")
    def test_real_cfi_route_1060(self):
        _, path = require_image("10.60")
        records = [recipe("r", [dict(op="cfi_route", table="h.table", entries="h.entries",
                  rank=0, exclude=[], landing_len=32)], deps=["h.table", "h.entries"]),
                  recipe("h.table", [c(0x2ae950)]), recipe("h.entries", [c(0x41)])]
        _, report = self.run_scan(path, records, text_end=0xcc0000, data_start=0xcc0000)
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x2ae988")
        self.assertEqual(report["ids"]["r"]["value"]["landing"], "0x1624d0")


    def test_real_gated_sendsig_thunk_1360(self):
        _, path = require_image("13.60")
        records = [recipe("r", [dict(op="cfi_route", table="h.table", entries="h.entries",
                  rank=0, exclude=[], landing_len=64, gated=True, allow_code_refs=True)], deps=["h.table", "h.entries"]),
                  recipe("h.table", [c(0x268440)]), recipe("h.entries", [c(0x43)])]
        _, report = self.run_scan(path, records, base=0xffffffff9e3f0000,
                                  text_end=0xcc0000, data_start=0xcc0000)
        self.assertEqual(report["ids"]["r"]["value"]["thunk"], "0x268578")
        self.assertEqual(report["ids"]["r"]["value"]["landing"], "0x3bb0")

    def test_real_kernel_sysent_1060_and_1360(self):
        values = [0, 1, 0, 3, 3, 3, 1, 4, 0, 2, 1, 0, 1, 1, 3, 2, 3, 0, 0, 0, 0, 4, 2, 1]
        step = dict(op="struct_scan", scope={"in": "data"}, stride=0x30,
                    count=24, elems=[dict(off=0, width=4, seq=values)], kptr=[8])
        cases = [("kernel_1060.bin", BASE, 0xcc0000, 0xe6d120),
                 ("kernel-13.60-live.bin", 0xffffffff9e3f0000, 0, 0xe76e50)]
        for name, base, data_start, result in cases:
            with self.subTest(image=name):
                path = require_image("10.60" if name == "kernel_1060.bin" else "13.60")[1]
                self.good(path, [recipe("r", [step])], base=base,
                          text_end=data_start, data_start=data_start, value=result)


if __name__ == "__main__":
    unittest.main()
