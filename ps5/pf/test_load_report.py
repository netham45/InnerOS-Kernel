#!/usr/bin/env python3
"""Host regression: load_report.py reads the real emitter formats and reports a launch's window from the guest's own samples."""
import importlib.util
import pathlib
import tempfile

SCRIPT = pathlib.Path(__file__).with_name("load_report.py")
spec = importlib.util.spec_from_file_location("load_report", SCRIPT)
lr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lr)

C = "ps5wl-compositor: [../../../compositor/src/session_ps5.c:158] guest-console: "
P = "ps5wl-compositor: [../../../compositor/src/session_ps5.c:160] guest-process: "


def boot(ms, mem_kib, direct):
    fl = "0x10002" if direct else "0x2"
    return [
        "[%d ms] ps5wl-compositor: [../../../compositor/src/session_ps5.c:127] host-disk: file open_flags=%s size=8589934592 blocks512=1 blksize=65536 dev=1 ino=2" % (ms - 100, fl),
        "[%d ms] %s[    0.000000] Kernel command line:  mem=%dK lkl_vcpus=16 zswap.enabled=1 pf=core_rec" % (ms, C, mem_kib),
    ]


def durs(ms, ops, kib):
    return "[%d ms] %sps5: blkdiag durs rd=%d/%d wr=1/1 fl=0 err=0 partial=0 errno=0 dev=14 workers=22" % (ms, C, ops, kib)


def rth(ms, n, avg, mx, gt1):
    return "[%d ms] %sps5: blkdiag disk=vda read_to_host n=%d avg_us=%d max_us=%d gt1ms=%d gt10ms=0 gt100ms=0 lifetime_n=1 p99_le_us=64" % (ms, C, n, avg, mx, gt1)


def sample(ms, path, body):
    return "[%d ms] %sguest-sample %s %s" % (ms, P, path, body)


LINES = (
    boot(100000, 5046272, True)
    + ["[124000 ms] %sps5: gpu ctx create id=14 cap=2 init=0x00000002 name=steam live=14" % C,
       "[133000 ms] %sps5: gpu ctx create id=15 cap=2 init=0x00000002 name=steamwebhelper live=15" % C,
       "[133500 ms] %sps5: gpu ctx create id=16 cap=2 init=0x00000002 name=steam live=15" % C,   # only the first counts
       "[150000 ms] " + P + "[   88.202822] kubuntu steam[1505]: Adding process 2627 for gameID 1285190",
       "[150100 ms] " + P + "[   88.302822] kubuntu steam[1505]: Adding process 2630 for gameID 1285190",  # only the first counts
       durs(149000, 1000, 1048576),
       sample(150000, "/proc/meminfo", "MemTotal=4955136k MemFree=1000k MemAvailable=2k Cached=3k"),
       sample(150000, "/proc/vmstat", "nr_dirtied=1 nr_written=2 pswpin=100 pswpout=1000 allocstall_normal=0 pgmajfault=50 workingset_refault_file=2000"),
       rth(160000, 1000, 100, 5000, 10),
       rth(200000, 3000, 500, 90000, 300),
       sample(250000, "/proc/meminfo", "MemTotal=4396032k MemFree=1000k MemAvailable=2k Cached=3k"),
       sample(250000, "/proc/vmstat", "nr_dirtied=1 nr_written=2 pswpin=2148 pswpout=257144 allocstall_normal=0 pgmajfault=10050 workingset_refault_file=514000"),
       durs(250000, 21000, 3145728),
       rth(500000, 9999, 99999, 99999, 9999),                # outside the 300 s window
       durs(500000, 90000, 9145728),
       ]
    + boot(900000, 2949120, False)
    + ["[950000 ms] " + P + "[   40.000000] kubuntu steam[1505]: Adding process 9 for gameID 750920",
       durs(960000, 10, 1024), durs(1100000, 20, 2048)]
)


def parse():
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d) / "logs-9530.log"
        p.write_text("\n".join(LINES) + "\n")
        return lr.scan(str(p), use_grep=False)


def test_boots_and_steam():
    boots = parse()
    assert [b["mem_mib"] for b in boots] == [4928, 2880]
    assert [b["direct"] for b in boots] == [True, False]            # the flags logged before a boot line belong to that boot
    assert boots[0]["zswap"] and boots[1]["zswap"]
    assert boots[0]["ctx"] == {"steam": 124000, "steamwebhelper": 133000}
    assert boots[0]["launches"] == {"1285190": 150000}
    assert boots[1]["launches"] == {"750920": 950000}


def test_launch_window():
    b = parse()[0]
    r = lr.launch_row(b, "1285190", 150000, 300)
    assert r["app"] == "BL4"
    assert abs(r["read_gib"] - 2.0) < 1e-9 and r["read_ops"] == 20000     # 3145728-1048576 KiB, 21000-1000 ops
    assert abs(r["host_us"] - 400.0) < 1e-9                              # (1000*100 + 3000*500) / 4000; the sample past the window is not counted
    assert abs(r["gt1ms_pct"] - 7.75) < 1e-9
    assert r["swin_mib"] == 2048 * 4 / 1024 and r["swout_mib"] == 256144 * 4 / 1024
    assert abs(r["refault_mib"] - 512000 * 4 / 1024) < 1e-9 and r["majflt"] == 10000
    assert (r["memtotal_min"], r["memtotal_max"]) == (4293, 4839)       # RAM taken from the guest during the window is the difference


def test_window_ends_with_the_boot():
    b = parse()[1]
    r = lr.launch_row(b, "750920", 950000, 300)
    assert r["secs"] == 150.0 and abs(r["read_gib"] - 2048 / 1048576.0) < 1e-12   # counters start at 0 at boot


def test_report_text():
    text = "\n".join(lr.report(parse(), 300))
    assert "steam= 24s steamwebhelper= 33s" in text and "O_DIRECT=yes" in text and "BL4" in text and "SotTR" in text


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_"):
            fn()
            print("ok", name)
