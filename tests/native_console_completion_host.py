#!/usr/bin/env python3
"""Host-only console completion/backpressure/deadline regressions; no VM receipt."""
import errno
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/native-console-completion-host"


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    # Linux has no FreeBSD sysctl header. Compile the actual, self-contained CLI
    # function verbatim rather than duplicating its implementation in the test.
    source = (ROOT / "tools/lklctl/lklctl.c").read_text()
    start = source.index("static int console_transfer(")
    end = source.index("static int logs(", start)
    (OUT / "console_transfer.inc").write_text(
        '#line 1 "tools/lklctl/lklctl.c:console_transfer"\n' + source[start:end])
    relay = (ROOT / "host/freebsd/console_server.c").read_text()
    sections = []
    for first, following in (
        ("static uint64_t\nmonotonic_milliseconds(", "static void\nring_append("),
        ("static int\nnative_console(", "static void *\nnative_source_thread("),
        ("static int\nconsole_send_input(", "static bool\nviewer_over_queue("),
        ("static int\ndrain_console(", "void\nlkl_console_server_stop("),
    ):
        start = relay.index(first)
        end = relay.index(following, start)
        sections.append(relay[start:end])
    (OUT / "console_resize.inc").write_text(
        '#line 1 "host/freebsd/console_server.c:native-relay"\n' + "\n".join(sections))
    exe = OUT / "native_console_completion_host"
    command = [os.environ.get("CC", "cc"), "-std=gnu11", "-O1", "-g", "-pthread",
               "-Wall", "-Wextra", "-Werror", "-ffunction-sections", "-fdata-sections",
               "-Iinclude", "-Icore/include", "-Ihost/freebsd", "-Isrc/lkl",
               "-I" + str(OUT), "tests/native_console_completion_host.c",
               "host/freebsd/display_presenter.c", "-Wl,--gc-sections", "-o", str(exe)]
    build = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    result = dict(test="native_console_completion_host", build_exit=build.returncode,
                  build_stderr=build.stderr, runs=[], ok=False)
    expected = {"partial": (6, 0), "tty": (6, 0), "empty": (0, 0),
                "zero": (2, errno.EAGAIN), "again": (2, errno.EAGAIN),
                "first-zero": (0, errno.EAGAIN),
                "error": (2, errno.EIO), "oversize": (2, errno.EPROTO),
                "hup-error": (6, errno.EIO)}
    if build.returncode == 0:
        try:
            for case in [*expected, "rfb-cases", "deadline-1", "deadline-2", "spawn-deadline", "resize-cases", "relay-cases", "winsize", "winsize-error"]:
                run = subprocess.run([str(exe), case], cwd=ROOT, capture_output=True,
                                     text=True, timeout=10)
                result["runs"].append(dict(case=case, exit=run.returncode,
                                           stdout=run.stdout, stderr=run.stderr,
                                           timed_out=False))
                assert run.returncode == 0, case
                if case == "winsize-error":
                    assert not run.stdout
                    continue
                rows = [json.loads(line) for line in run.stdout.splitlines()]
                if case in expected:
                    row = rows[-1]
                    accepted, error = expected[case]
                    assert (row["out_len"], row["errno"]) == (accepted, error), case
                    if error:
                        assert f"accepted {accepted} of 6 bytes" in run.stderr, case
                elif case.startswith("deadline-") or case == "spawn-deadline":
                    assert rows[-1]["ok"] is False and rows[-1]["errno"] == errno.ETIMEDOUT, case
                elif case == "winsize":
                    assert rows[-1]["action"] == "winsize" and rows[-1]["errno"] == 0
                    assert (rows[-1]["rows"], rows[-1]["cols"]) == (37, 111)
                else:
                    assert rows[-1]["ok"] is True, case
            result["ok"] = True
        except subprocess.TimeoutExpired as error:
            result["runs"].append(dict(case=case, exit=None, timed_out=True,
                                       stdout=str(error.stdout), stderr=str(error.stderr)))
        except (AssertionError, ValueError, OSError) as error:
            result["assertion"] = str(error)
    (OUT / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
