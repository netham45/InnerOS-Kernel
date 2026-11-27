#!/usr/bin/env python3
"""Synthetic tests for scripts/analyze-boot-budget.py (no real measurements).

Run: python3 scripts/test-analyze-boot-budget.py
"""

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location(
    "analyze_boot_budget", Path(__file__).with_name("analyze-boot-budget.py"))
ab = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ab)

HZ = 2_048_000_000          # 1 u (1024 cycles) = 0.5 us
U = 1024
MULT = 1000
UNIT_S = U / HZ             # seconds per value unit

# One scale unit of the cumulative counters (value units, i.e. cycles/1024).
BASE_EV = {
    "sys": [1000, 10, 20, 30, 400, 50, 60],
    "flt": [100, 1, 2, 3, 4, 5, 6],
    "ftc": [10, 1, 1, 1, 1, 1, 1],
    "oth": [5, 0, 0, 0, 0, 0, 0],
}
BASE_EV_TOTAL = sum(sum(v[1:]) for v in BASE_EV.values())   # 597
BASE_RUN = {"guest": 1000, "xl": [20, 30], "cp": [50, 5], "pr": [40, 4], "mm": [3, 2]}
BASE_TOTAL = BASE_EV_TOTAL + 1000 + 30                      # 1627
BASE_LEASE = {"gets": 1000, "waits": 200, "wait": 500, "maxw": 7,
              "h": [100, 20, 10, 5, 50, 300], "t": [400, 40, 30, 10, 100, 20000],
              "wh": [500, 200, 100, 100, 50, 30, 15, 5]}
BASE_LIFE = {"spawn": [10, 2000], "fork": [10, 300], "exec": [8, 1000],
             "exit": [10, 100], "reap": [10, 50], "kexec": [8, 400],
             "kimg": [8, 200], "kexit": [10, 60], "kmm": [10, 30]}
FUTEX_LK = 380              # of the 400 syscall in-LKL units per scale


def scaled(value, factor):
    if isinstance(value, dict):
        return {k: scaled(v, factor) for k, v in value.items()}
    if isinstance(value, list):
        return [v * factor for v in value]
    return value * factor


def head(point, seq, wall_ms, **extra):
    base = {"event": "lkl_acct", "v": 1, "point": point, "seq": seq, "part": 1,
            "parts": 1, "wall_ms": wall_ms, "tsc_hz": HZ, "u": U}
    base.update(extra)
    return base


def body(scale):
    f = scale * MULT
    return {"ev": scaled(BASE_EV, f), "run": scaled(BASE_RUN, f),
            "lease": scaled(BASE_LEASE, f) | {"maxw": 7},
            "life": scaled(BASE_LIFE, f), "thr": {"slots": 12, "ovf": 0}}


def sysline(point, seq, scale):
    f = scale * MULT
    return {"event": "lkl_acct_sys", "v": 1, "point": point, "seq": seq, "u": U,
            "top": [[202, 300 * f, 5 * f, FUTEX_LK * f, 5 * f],
                    [110, 500 * f, 10 * f, 20 * f, 10 * f]]}


def single(point, seq, wall_ms, scale):
    return head(point, seq, wall_ms, **body(scale))


def multipart(point, seq, wall_ms, scale):
    full = body(scale)
    first = head(point, seq, wall_ms, parts=2, ev=full["ev"], run=full["run"])
    second = head(point, seq, wall_ms, part=2, parts=2, lease=full["lease"],
                  life=full["life"], thr=full["thr"])
    return first, second


def j(obj):
    return json.dumps(obj, separators=(",", ":"))


def fixture_text():
    p1 = single("periodic", 1, 30000, 1)
    p2a, p2b = multipart("periodic", 2, 60000, 2)
    stop = single("runtime_stop", 3, 90000, 3)
    lines = [
        "[10 ms] lklfb-ubuntu-init: booting kernel something",
        "[30100 ms] lklfb-ubuntu-init: RUNTIME " + j(p1),
        "[30101 ms] lklfb-ubuntu-init: RUNTIME " + j(sysline("periodic", 1, 1)),
        # truncated record: counted as garbage
        '[31000 ms] lklfb-ubuntu-init: RUNTIME {"event":"lkl_acct","v":1,"point":"periodic","seq":9,"part":1,"pa',
        "[60100 ms] lklfb-ubuntu-init: RUNTIME " + j(p2a),
        "random interleaved console garbage {not json",
        j(p2b),                                    # bare line, no prefix
        "[60102 ms] lklfb-ubuntu-init: RUNTIME " + j(sysline("periodic", 2, 2)),
        "[90100 ms] lklfb-ubuntu-init: RUNTIME " + j(stop) + " trailing noise",
        "[90101 ms] lklfb-ubuntu-init: RUNTIME " + j(sysline("runtime_stop", 3, 3)),
        "[90102 ms] lklfb-ubuntu-init: RUNTIME {\"event\":\"linux_process_runtime_stop\"}",
    ]
    return "\n".join(lines) + "\n"


class Args:
    adjust = True
    top = 12
    tsc_hz = 0
    wall_ms = 0


def analyze(text, **overrides):
    args = Args()
    for key, value in overrides.items():
        setattr(args, key, value)
    return ab.analyze_log(text, "fixture", args)


class ParseTests(unittest.TestCase):
    def test_prefix_multipart_and_garbage(self):
        records, stats = ab.parse_text(fixture_text())
        self.assertEqual([(r["point"], r["seq"]) for r in records],
                         [("periodic", 1), ("periodic", 2), ("runtime_stop", 3)])
        self.assertEqual(stats["garbage"], 1)       # only the truncated record line
        multi = records[1]
        self.assertEqual((multi["parts_seen"], multi["parts_expected"]), (2, 2))
        self.assertFalse(multi["incomplete"])
        # part 1 gave ev/run, part 2 gave lease/life/thr; header fields kept once
        for key in ("ev", "run", "lease", "life", "thr", "wall_ms", "tsc_hz", "u"):
            self.assertIn(key, multi["merged"])
        self.assertIsNotNone(multi["sys"])
        self.assertEqual(records[2]["sys"]["point"], "runtime_stop")

    def test_missing_second_part_is_incomplete(self):
        first, _ = multipart("runtime_stop", 5, 1000, 1)
        records, _ = ab.parse_text(j(first) + "\n")
        self.assertTrue(records[0]["incomplete"])
        result = analyze(j(first) + "\n")
        self.assertTrue(any("missing parts" in w for w in result["warnings"]))
        self.assertIsNotNone(result["report"])

    def test_duplicate_seq_starts_new_record(self):
        text = j(single("periodic", 1, 1000, 1)) + "\n" + j(single("periodic", 1, 2000, 2)) + "\n"
        records, _ = ab.parse_text(text)
        self.assertEqual(len(records), 2)


class ReportTests(unittest.TestCase):
    def setUp(self):
        self.result = analyze(fixture_text())
        self.report = self.result["report"]
        self.cats = {c["id"]: c for c in self.report["categories"]}

    def test_uses_last_runtime_stop(self):
        self.assertEqual(self.report["record"]["point"], "runtime_stop")
        self.assertEqual(self.report["record"]["seq"], 3)
        self.assertEqual(self.result["warnings"], [])
        self.assertEqual(self.report["record"]["wall_s"], 90.0)

    def test_partition_sums(self):
        self.assertEqual(len(self.report["categories"]), 26)  # 4x6 + guest + xl
        expected = BASE_TOTAL * 3 * MULT * U
        self.assertEqual(self.report["total_cycles"], expected)
        self.assertEqual(sum(c["cycles"] for c in self.report["categories"]), expected)
        self.assertAlmostEqual(sum(c["pct"] for c in self.report["categories"]), 100.0)
        # memo lines are inclusive and are not part of the sum
        self.assertEqual([m["id"] for m in self.report["memo"]],
                         ["memo.cp", "memo.pr", "memo.mm"])
        self.assertNotIn("memo.cp", self.cats)
        self.assertEqual(self.report["memo"][0]["cycles"], 5 * 3 * MULT * U)
        self.assertEqual(self.report["memo"][0]["count"], 50 * 3 * MULT)

    def test_ranking_order(self):
        order = [c["id"] for c in self.report["categories"]]
        self.assertEqual(order[:4], ["guest", "syscall.lk", "syscall.rr", "syscall.lr"])
        cycles = [c["cycles"] for c in self.report["categories"]]
        self.assertEqual(cycles, sorted(cycles, reverse=True))

    def test_percent_and_rate_math(self):
        total = BASE_TOTAL * 3 * MULT * U
        guest = self.cats["guest"]
        self.assertAlmostEqual(guest["pct"], 1000 / BASE_TOTAL * 100)
        self.assertAlmostEqual(guest["seconds"], guest["cycles"] / HZ)
        self.assertAlmostEqual(guest["thr_eq"], guest["seconds"] / 90.0)
        self.assertAlmostEqual(guest["pct_wall"], guest["cycles"] / (90.0 * HZ) * 100)
        # thr_eq * 100 equals pct_wall by construction
        self.assertAlmostEqual(guest["thr_eq"] * 100, guest["pct_wall"])
        self.assertAlmostEqual(self.report["total_seconds"], total / HZ)
        self.assertAlmostEqual(self.report["thread_equivalents"], total / HZ / 90.0)
        tp = self.cats["syscall.tp"]
        self.assertEqual(tp["count"], 1000 * 3 * MULT)
        self.assertAlmostEqual(tp["mean_cycles"], tp["cycles"] / tp["count"])
        self.assertAlmostEqual(tp["mean_us"], tp["mean_cycles"] / HZ * 1e6)
        xl = self.cats["xl"]
        self.assertEqual(xl["count"], 20 * 3 * MULT)

    def test_blocking_adjustment(self):
        removed = FUTEX_LK * 3 * MULT * U
        adj = self.report["adjusted"]
        self.assertEqual(adj["removed_cycles"], removed)
        self.assertEqual(adj["blocking_nrs_seen"], [202])
        self.assertEqual(adj["total_cycles"], self.report["total_cycles"] - removed)
        self.assertEqual(self.cats["syscall.lk"]["adj"],
                         (400 - FUTEX_LK) * 3 * MULT * U)
        self.assertEqual(self.cats["guest"]["adj"], self.cats["guest"]["cycles"])
        self.assertAlmostEqual(self.cats["guest"]["adj_pct"],
                               1000 / (BASE_TOTAL - FUTEX_LK) * 100)
        raw = [r["nr"] for r in self.report["syscalls"]]
        adjusted = [r["nr"] for r in self.report["syscalls_adjusted"]]
        self.assertEqual(raw, [202, 110])          # futex looks hottest raw ...
        self.assertEqual(adjusted, [110, 202])     # ... but is guest sleep
        futex = self.report["syscalls"][0]
        self.assertEqual((futex["name"], futex["blocking"]), ("futex", True))
        self.assertAlmostEqual(self.report["syscalls_adjusted"][1]["adj_total"],
                               10 * 3 * MULT * U)
        # verdict ranks on adjusted shares
        v = self.report["verdict"]
        self.assertEqual(len(v), 5)
        self.assertEqual(v[0]["id"], "guest")
        self.assertNotEqual(v[1]["id"], "syscall.lk")
        self.assertTrue(all(x["hint"] for x in v))
        self.assertEqual([x["adj_pct"] for x in v],
                         sorted((x["adj_pct"] for x in v), reverse=True))

    def test_no_adjust(self):
        report = analyze(fixture_text(), adjust=False)["report"]
        self.assertEqual(report["adjusted"]["removed_cycles"], 0)
        self.assertEqual(report["adjusted"]["total_cycles"], report["total_cycles"])
        self.assertEqual(report["verdict"][1]["id"], "syscall.lk")

    def test_lease_table(self):
        lease = self.report["lease"]
        scale = 3 * MULT
        syscall = lease["kinds"][0]
        self.assertEqual((syscall["kind"], syscall["holds"]), ("syscall", 100 * scale))
        self.assertEqual(syscall["cycles"], 400 * scale * U)
        self.assertAlmostEqual(syscall["pct_wall"], syscall["cycles"] / (90.0 * HZ) * 100)
        self.assertAlmostEqual(syscall["mean_us"],
                               syscall["cycles"] / syscall["holds"] / HZ * 1e6)
        self.assertEqual(lease["gets"], 1000 * scale)
        self.assertEqual(lease["waits"], 200 * scale)
        self.assertAlmostEqual(lease["pct_gets_waited"], 20.0)
        self.assertAlmostEqual(lease["mean_wait_us"],
                               500 * scale * U / (200 * scale) / HZ * 1e6)
        self.assertEqual(lease["max_waiters"], 7)
        self.assertEqual([h["bucket"] for h in lease["hist"]],
                         ["0", "1", "2", "3-4", "5-8", "9-16", "17-32", "33+"])
        self.assertAlmostEqual(lease["hist"][0]["pct"], 50.0)
        self.assertAlmostEqual(sum(h["pct"] for h in lease["hist"]), 100.0)

    def test_life_table(self):
        life = {l["id"]: l for l in self.report["life"]}
        self.assertEqual(len(life), 9)
        spawn = life["spawn"]
        self.assertEqual(spawn["count"], 10 * 3 * MULT)
        self.assertAlmostEqual(spawn["seconds"], 2000 * 3 * MULT * U / HZ)
        self.assertAlmostEqual(spawn["mean_ms"], spawn["seconds"] * 1000 / spawn["count"])
        self.assertAlmostEqual(spawn["pct_wall"], spawn["seconds"] / 90.0 * 100)

    def test_syscall_names(self):
        for nr, name in ((0, "read"), (1, "write"), (7, "poll"), (9, "mmap"),
                         (10, "mprotect"), (11, "munmap"), (23, "select"),
                         (35, "nanosleep"), (56, "clone"), (59, "execve"),
                         (61, "wait4"), (110, "getppid"), (202, "futex"),
                         (230, "clock_nanosleep"), (232, "epoll_wait"),
                         (247, "waitid"), (257, "openat"), (270, "pselect6"),
                         (271, "ppoll"), (281, "epoll_pwait"), (334, "rseq")):
            self.assertEqual(ab.syscall_name(nr), name)
        self.assertEqual(len(ab.SYSCALL_NAMES) >= 335, True)
        self.assertEqual(ab.syscall_name(511), "sys_511")
        self.assertNotIn(0, ab.BLOCKING)    # read is never labelled blocking

    def test_render_contains_sections(self):
        text = "\n".join(ab.render(self.result, True, 12))
        for needle in ("(1) guest-thread time partition", "(2) LKL CPU lease",
                       "(3) lifecycle", "(4) top syscalls", "(5) series",
                       "(6) verdict", ab.BLOCK_NOTE, "adjusted view",
                       "guest native execution", "runner-local translation",
                       "skipped"):
            self.assertIn(needle, text)


class SeriesTests(unittest.TestCase):
    def test_interval_deltas(self):
        series = analyze(fixture_text())["series"]
        self.assertEqual([s["end_ms"] for s in series], [30000, 60000, 90000])
        self.assertEqual([s["point"] for s in series],
                         ["periodic", "periodic", "runtime_stop"])
        self.assertEqual([s["interval_s"] for s in series], [30.0, 30.0, 30.0])
        # counters grow linearly (1, 2, 3 units), so every interval is one unit
        # of the adjusted partition: BASE_TOTAL minus the futex in-LKL units.
        for s in series:
            self.assertEqual(s["total_cycles"], (BASE_TOTAL - FUTEX_LK) * MULT * U)
            self.assertEqual(len(s["top"]), 3)
            self.assertEqual(s["top"][0]["id"], "guest")
            self.assertAlmostEqual(s["top"][0]["pct"], 1000 / (BASE_TOTAL - FUTEX_LK) * 100)
            self.assertAlmostEqual(s["thread_equivalents"],
                                   s["total_cycles"] / HZ / 30.0)


class ToleranceTests(unittest.TestCase):
    def test_fallback_to_periodic_with_warning(self):
        text = j(single("periodic", 1, 30000, 1)) + "\n"
        result = analyze(text)
        self.assertTrue(any("no runtime_stop" in w for w in result["warnings"]))
        self.assertEqual(result["report"]["record"]["point"], "periodic")

    def test_no_records(self):
        result = analyze("nothing here\n")
        self.assertIsNone(result["report"])
        self.assertTrue(any("no lkl_acct" in w for w in result["warnings"]))
        self.assertIn("WARNING", "\n".join(ab.render(result, True, 12)))

    def test_missing_fields_default_zero_and_print_na(self):
        sparse = {"event": "lkl_acct", "point": "runtime_stop", "seq": 1,
                  "wall_ms": 1000, "tsc_hz": HZ, "ev": {"sys": [5, 1, 2]}}
        result = analyze(j(sparse) + "\n")
        report = result["report"]
        self.assertEqual(report["record"]["u"], U)          # u defaults to 1024
        cats = {c["id"]: c for c in report["categories"]}
        self.assertEqual(cats["syscall.tp"]["cycles"], U)
        self.assertEqual(cats["syscall.pc"]["cycles"], 2 * U)
        self.assertFalse(cats["syscall.tp"]["missing"])
        self.assertTrue(cats["syscall.cl"]["missing"])
        self.assertEqual(cats["syscall.cl"]["cycles"], 0)
        self.assertTrue(cats["guest"]["missing"])
        self.assertTrue(cats["fault.lk"]["missing"])
        self.assertEqual(report["total_cycles"], 3 * U)
        self.assertEqual(report["lease"]["gets"], 0)
        self.assertFalse(report["lease"]["gets_known"])
        self.assertTrue(all(k["missing"] for k in report["lease"]["kinds"]))
        self.assertEqual(report["syscalls"], [])
        text = "\n".join(ab.render(result, True, 12))
        self.assertIn("n/a", text)
        self.assertIn("no lkl_acct_sys record", text)

    def test_missing_tsc_hz_and_wall(self):
        record = {"event": "lkl_acct", "point": "runtime_stop", "seq": 1,
                  "ev": {"sys": [5, 1, 2, 3, 4, 5, 6]}}
        result = analyze(j(record) + "\n")
        report = result["report"]
        self.assertIsNone(report["total_seconds"])
        self.assertIsNone(report["categories"][0]["seconds"])
        self.assertEqual(len(result["warnings"]), 2)
        self.assertIn("n/a", "\n".join(ab.render(result, False, 12)))
        # command-line overrides supply the missing values
        fixed = analyze(j(record) + "\n", tsc_hz=HZ, wall_ms=10000)["report"]
        self.assertAlmostEqual(fixed["total_seconds"], 21 * U / HZ)
        self.assertAlmostEqual(fixed["thread_equivalents"], 21 * U / HZ / 10.0)

    def test_wall_from_log_prefix_when_wall_ms_missing(self):
        a = {"event": "lkl_acct", "point": "periodic", "seq": 1, "tsc_hz": HZ,
             "ev": {"sys": [1, 1, 1, 1, 1, 1, 1]}}
        b = dict(a, point="runtime_stop", seq=2)
        text = "[1000 ms] x: RUNTIME %s\n[6000 ms] x: RUNTIME %s\n" % (j(a), j(b))
        report = analyze(text)["report"]
        self.assertEqual(report["record"]["wall_s"], 5.0)
        self.assertEqual(report["record"]["wall_source"],
                         "log prefix delta from first record")

    def test_short_arrays_and_bad_entries(self):
        record = single("runtime_stop", 1, 1000, 1)
        record["run"] = {"guest": 5, "xl": [3]}
        record["life"] = {"spawn": [2]}
        text = j(record) + "\n" + j({"event": "lkl_acct_sys", "point": "runtime_stop",
                                     "seq": 1, "top": [[1, 2], "x", [202, 1, 1, 1, 1]]}) + "\n"
        report = analyze(text)["report"]
        cats = {c["id"]: c for c in report["categories"]}
        self.assertEqual(cats["guest"]["cycles"], 5 * U)
        self.assertTrue(cats["xl"]["missing"])
        self.assertTrue(next(l for l in report["life"] if l["id"] == "spawn")["missing"])
        self.assertEqual([r["nr"] for r in report["syscalls"]], [202])


class CliTests(unittest.TestCase):
    def run_cli(self, *argv):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = ab.main(list(argv))
        return code, out.getvalue()

    def test_text_and_json(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "04-payload-log.stdout"
            path.write_text(fixture_text())
            code, text = self.run_cli(str(path), "--series")
            self.assertEqual(code, 0)
            self.assertIn("(5) series", text)
            self.assertIn("point=runtime_stop seq=3", text)
            code, raw = self.run_cli(str(path), "--json")
            self.assertEqual(code, 0)
            data = json.loads(raw)
            self.assertEqual(len(data["logs"]), 1)
            self.assertEqual(data["logs"][0]["parse"]["garbage"], 1)
            self.assertEqual(data["logs"][0]["report"]["record"]["seq"], 3)
            empty = Path(directory) / "empty.log"
            empty.write_text("no records\n")
            code, _ = self.run_cli(str(empty))
            self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
