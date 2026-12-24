#!/usr/bin/env python3
"""Game load report from a collector log: one row per game launch (SotTR, BL4, ...) and one per boot's Steam startup.

usage: load_report.py <logs-9530.log> [--window SEC] [--no-grep] [--app NAME]

A boot starts at the guest's "Kernel command line:" line.  A launch is the first "Adding process N for gameID G" line of
a boot (steam's own stdout, delivered live through the guest-process relay; the Steam console_log lines are replayed on
every later boot and cannot date a launch).  All times are the compositor's "[<ms> ms]" clock, which only needs to be
consistent inside one boot, so no UTC map is required.

For the WINDOW seconds (default 300) after a launch the row gives, from the guest's own samples:
  read GiB / ops        guest virtio-blk reads, `blkdiag durs rd=ops/KiB` (cumulative since boot, difference over the window)
  host read us, >1ms    weighted mean of `blkdiag disk=vda read_to_host n= avg_us= gt1ms=` (what a host pread cost, incl. BFS waits)
  swap in/out MiB       /proc/vmstat pswpin/pswpout (pages x 4 KiB; with zswap a page the pool took is not counted)
  refault MiB           workingset_refault_file: page-cache pages evicted and read again (a guest that thrashes its cache)
  majflt                pgmajfault
  MemTotal min/max MiB  /proc/meminfo MemTotal: the difference is RAM taken from or given to the guest during the window
Steam startup is the boot's first `gpu ctx create ... name=steam` and `name=steamwebhelper` in seconds after the boot line.

The extraction shells out to `grep -a -b` (an 18 GB log is 1-2 minutes that way, minutes more in Python); --no-grep reads in
Python (tests, small logs).
"""
import argparse
import re
import subprocess
import sys

PATTERN = (r"guest-sample /proc/(meminfo|vmstat)|blkdiag durs rd=|blkdiag disk=vda read_to_host|Kernel command line|"
           r"gpu ctx create id=[0-9]+ .*name=(steam|steamwebhelper) |Adding process [0-9]+ for gameID|host-disk: file open_flags")
LINE = re.compile(r"^\[(\d+) ms\] (.*)$")
KV = re.compile(r"([A-Za-z_()0-9]+)=(\d+)")
NAMES = {"750920": "SotTR", "1285190": "BL4", "230410": "Warframe"}


def _lines(path, use_grep):
    if use_grep:
        p = subprocess.Popen(["grep", "-a", "-b", "-E", PATTERN, path], stdout=subprocess.PIPE, text=True, errors="replace")
        for l in p.stdout:
            off, _, rest = l.partition(":")
            yield int(off), rest.rstrip("\n")
        p.wait()
        return
    rx = re.compile(PATTERN)
    off = 0
    with open(path, "rb") as f:
        for raw in f:
            l = raw.decode("utf-8", "replace")
            if rx.search(l):
                yield off, l.rstrip("\n")
            off += len(raw)


def scan(path, use_grep=True):
    """Return boots: list of dicts with 'ms', 'mem_mib', 'zswap', 'direct', 'ctx', 'launches', and per-kind sample lists."""
    boots = []
    pending_flags = []
    for off, line in _lines(path, use_grep):
        m = LINE.match(line)
        if not m:
            continue
        ms, tx = int(m.group(1)), m.group(2)
        mm = re.search(r"host-disk: file open_flags=(0x[0-9a-f]+|0)\b", tx)
        if mm:
            pending_flags.append(int(mm.group(1), 16))     # opened before the guest's boot line: belongs to the next boot
            continue
        if "guest-console" in tx and "Kernel command line:" in tx:
            mem = re.search(r"mem=(\d+)K", tx)
            boots.append(dict(off=off, ms=ms, mem_mib=int(mem.group(1)) // 1024 if mem else 0, zswap="zswap.enabled=1" in tx,
                              direct=bool(pending_flags) and all(f & 0x10000 for f in pending_flags),
                              ctx={}, launches={}, durs=[], rth=[], kv=[]))
            pending_flags = []
            continue
        if not boots:
            continue
        b = boots[-1]
        mm = re.search(r"gpu ctx create id=\d+ .*name=(steam|steamwebhelper) ", tx)
        if mm:
            b["ctx"].setdefault(mm.group(1), ms)
            continue
        mm = re.search(r"kubuntu steam\[\d+\]: Adding process \d+ for gameID (\d+)", tx)
        if mm:
            b["launches"].setdefault(mm.group(1), ms)
            continue
        mm = re.search(r"blkdiag durs rd=(\d+)/(\d+) ", tx)
        if mm and "deep id" not in tx:
            b["durs"].append((ms, int(mm.group(1)), int(mm.group(2))))
            continue
        mm = re.search(r"blkdiag disk=vda read_to_host n=(\d+) avg_us=(\d+) max_us=(\d+) gt1ms=(\d+)", tx)
        if mm:
            b["rth"].append((ms,) + tuple(int(x) for x in mm.groups()))
            continue
        mm = re.search(r"guest-sample /proc/(meminfo|vmstat) (.*)$", tx)
        if mm:
            kv = {k: int(v) for k, v in KV.findall(mm.group(2))}
            if kv:
                b["kv"].append((ms, kv))
    return boots


def _at(series, ms):
    """Last (ms, ...) record at or before ms; None before the first."""
    last = None
    for r in series:
        if r[0] > ms:
            break
        last = r
    return last


def _kv_delta(kv, key, t0, t1):
    a = b = None
    for ms, d in kv:
        if key in d:
            if ms <= t0:
                a = d[key]
            if ms <= t1:
                b = d[key]
    return None if a is None or b is None else b - a


def launch_row(b, app, t0, window):
    t1 = t0 + window * 1000
    # a boot that ends before the window closes (crash, reboot) is cut at its last sample
    end = max([r[0] for r in b["durs"]] + [t0])
    t1 = min(t1, end)
    row = dict(app=NAMES.get(app, app), secs=(t1 - t0) / 1000.0)
    d0, d1 = _at(b["durs"], t0), _at(b["durs"], t1)
    d0 = d0 or (t0, 0, 0)
    row["read_gib"] = (d1[2] - d0[2]) / 1048576.0 if d1 else None
    row["read_ops"] = d1[1] - d0[1] if d1 else None
    rows = [r for r in b["rth"] if t0 < r[0] <= t1 + 8000]
    n = sum(r[1] for r in rows)
    row["host_us"] = sum(r[1] * r[2] for r in rows) / n if n else None
    row["gt1ms_pct"] = 100.0 * sum(r[4] for r in rows) / n if n else None
    for key, name in (("pswpin", "swin_mib"), ("pswpout", "swout_mib"), ("workingset_refault_file", "refault_mib")):
        v = _kv_delta(b["kv"], key, t0, t1)
        row[name] = None if v is None else v * 4 / 1024.0
    row["majflt"] = _kv_delta(b["kv"], "pgmajfault", t0, t1)
    tot = [d["MemTotal"] // 1024 for ms, d in b["kv"] if "MemTotal" in d and t0 <= ms <= t1]
    row["memtotal_min"], row["memtotal_max"] = (min(tot), max(tot)) if tot else (None, None)
    return row


def report(boots, window=300, app=None):
    out = []
    for i, b in enumerate(boots):
        steam = b["ctx"].get("steam")
        web = b["ctx"].get("steamwebhelper")
        head = "boot %2d mem=%5d MiB zswap=%-3s O_DIRECT=%-3s steam=%s steamwebhelper=%s" % (
            i, b["mem_mib"], "yes" if b["zswap"] else "no", "yes" if b["direct"] else "no",
            "%3ds" % ((steam - b["ms"]) // 1000) if steam else "  -", "%3ds" % ((web - b["ms"]) // 1000) if web else "  -")
        out.append(head)
        for gid, t0 in sorted(b["launches"].items(), key=lambda kv: kv[1]):
            name = NAMES.get(gid, gid)
            if app and name.lower() != app.lower():
                continue
            r = launch_row(b, gid, t0, window)
            f = lambda x, fmt: (fmt % x) if x is not None else "-"
            out.append("    %-8s +%4ds  first %3.0fs: read %s GiB %s ops | host read %s us, >1ms %s%% | swap in/out %s/%s MiB | refault %s MiB | majflt %s | MemTotal %s..%s MiB" % (
                r["app"], (t0 - b["ms"]) // 1000, r["secs"], f(r["read_gib"], "%.2f"), f(r["read_ops"], "%d"), f(r["host_us"], "%.0f"),
                f(r["gt1ms_pct"], "%.1f"), f(r["swin_mib"], "%.0f"), f(r["swout_mib"], "%.0f"), f(r["refault_mib"], "%.0f"),
                f(r["majflt"], "%d"), f(r["memtotal_min"], "%d"), f(r["memtotal_max"], "%d")))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("log")
    ap.add_argument("--window", type=int, default=300)
    ap.add_argument("--no-grep", action="store_true")
    ap.add_argument("--app")
    a = ap.parse_args(argv)
    print("\n".join(report(scan(a.log, not a.no_grep), a.window, a.app)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
