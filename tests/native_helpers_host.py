#!/usr/bin/env python3
"""Exercise real native collector JSON, enabled profiling, log cursors and media codecs."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import wave
import zlib

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/native-helpers-host"


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "native_helpers_host"
    png, wav = OUT / "frame.png", OUT / "audio.wav"
    sources = ["tests/native_helpers_host.c", "src/lkl/acct.c",
               "src/lkl/kobs_drain.c", "src/lkl/profile_ledger.c",
               "src/lkl/profile_stdio.c", "host/freebsd/config.c",
               "host/freebsd/display_presenter.c"]
    command = [os.environ.get("CC", "cc"), "-std=gnu11", "-O1", "-g", "-pthread",
               "-Wall", "-Wextra", "-Werror", "-Iinclude", "-Icore/include",
               "-Ihost/freebsd", *sources, "-o", str(exe)]
    build = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    result = {"test": "native_helpers_host", "build_exit": build.returncode,
              "build_stderr": build.stderr, "ok": False}
    if build.returncode == 0:
        try:
            run = subprocess.run([str(exe), str(png), str(wav)], cwd=ROOT,
                                 capture_output=True, text=True, timeout=30)
            result.update(exit=run.returncode, timed_out=False,
                          stdout=run.stdout, stderr=run.stderr)
            if run.returncode == 0:
                rows = [json.loads(line) for line in run.stdout.splitlines()]
                core = next(r for r in rows if r.get("kind") == "core")
                assert core["vec_syscalls"] == 101
                assert core["boot_flags"] != 0 and core["fast_enabled"] == 1
                assert core["sched_stale_new"] == 9 and core["sched_stale_new_pid"] == 4242
                assert (core["host_nkthread"], core["host_nparked"],
                        core["host_nwaiters"], core["host_entries_open"]) == (7, 2, 3, 4)
                cpu = next(r for r in rows if r.get("kind") == "cpu")
                assert (cpu["gets"], cpu["waits"], cpu["held_tsc"][2]) == (503, 17, 701)
                irqs = next(r for r in rows if r.get("kind") == "irq-timer")
                assert len(irqs["sirq_count"]) == 10 and len(irqs["irq_tsc"]) == 64
                assert (irqs["sirq_count"][1], irqs["irq_tsc"][63], irqs["timer_set"]) == (31, 41, 71)
                ext = next(r for r in rows if r.get("kind") == "ext-user")
                assert (ext["fault_calls"], ext["fault_class_cycles"][3], ext["inval_count"][2][3]) == (607, 809, 907)
                census = next(r for r in rows if r.get("kind") == "census")
                assert (census["scanned"], census["sleep_base"]) == (3, 4096)
                assert (census["entries"][0]["pid"], census["entries"][0]["sleep_pc"][0]) == (31, -17)
                e0 = census["entries"][0]
                assert census["valid"] == 5, census          # blocked + lockinfo, no 12-frame claim
                assert len(e0["sleep_pc"]) == 12 and e0["sleep_pc"][11] == -29, e0["sleep_pc"]        # 12 frames
                assert (e0["blocked_since_ms"], e0["lock_owner_pid"], e0["lock_owner_state"], e0["lock_waiters"], e0["mm_id"]) == (123456, 777, 2, 5, 99), e0
                task = next(r for r in rows if r.get("kind") == "tasks")["entries"][0]
                assert (task["linux_pid"], task["linux_tid"], task["bsd_pid"], task["bsd_tid"]) == (31, 32, 41, 42)
                assert (task["utime_ns"], task["stime_ns"]) == (1234567, 7654321)
                assert task["comm"] == 'a"b\\c\n'
                lease = next(r for r in rows if r.get("kind") == "lease")
                assert (lease["irqs_pending"], lease["irq_pump_armed"],
                        lease["host_irq_pending"]) == (1, 0, 17)
                assert lease["softirq_pending"] == 0, lease        # the lease snapshot carries the pending softirq mask (bits 8..23 of irq_flags)
                assert (lease["count"], lease["handoffs"],
                        lease["sleepers"]) == (2, 3, 5)
                assert "spinners" not in lease, lease
                controller = (ROOT / "tools/lklctl/lklctl.c").read_text()
                assert 'a.reserved[0] = LKL_SNAPF_THREADS;' in controller
                assert 'threads && snapshot_threads(out)' in controller
                assert 'return status();' in controller
                windows = [r for r in rows if r.get("event") == "profile_window"]
                assert len(windows) == 1 and not windows[0]["incomplete"]
                assert windows[0]["end_ns"] >= windows[0]["start_ns"]
                phases = [r for r in rows if r.get("event") == "profile_phase"]
                assert len(phases) == 5 and all(r["cycles"] > 0 for r in phases)
                assert any(r.get("event") == "profile_controller" and r["count"] > 0 and r["ns"] > 0 for r in rows)
                assert any(r.get("event") == "profile_stdio" and r["bytes"] > 0 for r in rows)
                data = png.read_bytes()
                assert data[:8] == b"\x89PNG\r\n\x1a\n"
                pos, compressed = 8, bytearray()
                while pos < len(data):
                    size = struct.unpack_from(">I", data, pos)[0]
                    kind = data[pos + 4:pos + 8]
                    payload = data[pos + 8:pos + 8 + size]
                    crc = struct.unpack_from(">I", data, pos + 8 + size)[0]
                    assert zlib.crc32(kind + payload) == crc
                    if kind == b"IHDR": assert struct.unpack_from(">II", payload) == (2, 1)
                    if kind == b"IDAT": compressed.extend(payload)
                    pos += 12 + size
                assert zlib.decompress(compressed) == b"\x00\xff\x00\x00\x00\xff\x00"
                with wave.open(str(wav), "rb") as stream:
                    assert (stream.getnchannels(), stream.getframerate(), stream.getsampwidth(), stream.getnframes()) == (1, 48000, 2, 3)
                    assert stream.readframes(3) == struct.pack("<hhh", -32768, 0, 32767)
                result["ok"] = True
        except subprocess.TimeoutExpired:
            result.update(exit=None, timed_out=True)
        except (AssertionError, ValueError, OSError) as error:
            result["assertion"] = str(error)
    (OUT / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
