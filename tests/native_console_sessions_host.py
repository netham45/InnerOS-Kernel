#!/usr/bin/env python3
"""UNIT: preserve WebSocket session gates against the real native server.

Only the typed control syscall is doubled. This is not a Linux guest, FreeBSD
VM receipt, or selectable production console backend. Guest geometry and WAIT
semantics are separately exercised by the retained native VM probe.
"""
import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/native-console-sessions-host"


def main():
    if len(sys.argv) != 1:
        print("usage: native_console_sessions_host.py (UNIT host test only)", file=sys.stderr)
        return 2
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "native_console_sessions_host"
    sources = ["tests/native_console_sessions_host.c", "host/freebsd/console_server.c",
               "src/lkl/kobs_drain.c", "src/lkl/profile_ledger.c", "src/lkl/profile_stdio.c",
               "src/lkl/acct.c", "host/freebsd/config.c", "ps5/storage/sha256.c",
               "host/freebsd/xterm_assets.S"]
    command = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
               "-pthread", "-Wall", "-Wextra", "-Werror", "-Iinclude", "-Icore/include",
               "-Ihost/freebsd", *sources, "-o", str(exe)]
    result = dict(test="native_console_sessions_host", scope="unit", ok=False,
                  command=command, client=None, server=None, cleanup=False)
    process = None
    try:
        build = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=120)
        result.update(build_exit=build.returncode, build_stderr=build.stderr)
        if build.returncode:
            raise RuntimeError("UNIT harness compilation failed")
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        token = "host-unit-console-4b18f753c2fd8a61"
        log = OUT / "server.log"
        output = OUT / "server.stdout"
        with log.open("wb") as errors, output.open("wb") as stream:
            process = subprocess.Popen([str(exe), str(port), token, "30"], cwd=ROOT,
                                       stdout=stream, stderr=errors)
            until = time.monotonic() + 10
            while b"UNIT_NATIVE_CONSOLE_READY\n" not in log.read_bytes():
                if process.poll() is not None:
                    raise RuntimeError("UNIT server exited before readiness")
                if time.monotonic() >= until:
                    raise TimeoutError("UNIT server readiness timed out")
                time.sleep(0.02)
            client = subprocess.run(
                [sys.executable, "scripts/probe-console-websocket.py", "--session-gates",
                 "--port", str(port), "--token", token, "--timeout", "55",
                 "--transcript", str(OUT / "transcript")],
                cwd=ROOT, capture_output=True, text=True, timeout=100)
            result["client"] = dict(exit=client.returncode, stdout=client.stdout,
                                    stderr=client.stderr, timed_out=False)
            process.wait(timeout=10)
        rows = [json.loads(line) for line in output.read_text().splitlines()]
        server = next(row for row in rows if row.get("test") == "native_console_sessions_host")
        result["server"] = dict(exit=process.returncode, observations=server,
                                stderr=log.read_text(), timed_out=False)
        client_rows = [json.loads(line) for line in client.stdout.splitlines()]
        result["ok"] = (client.returncode == 0 and process.returncode == 0
                        and server.get("scope") == "unit" and server.get("ok") is True
                        and any(row.get("case") == "lkl_console_stage0_sessions"
                                and row.get("passed") is True for row in client_rows))
    except subprocess.TimeoutExpired as error:
        result.update(error=str(error), timed_out=True)
    except (OSError, RuntimeError, ValueError, StopIteration, TimeoutError) as error:
        result["error"] = str(error)
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
        result["cleanup"] = process is None or process.poll() is not None
        if process is not None:
            report = result.setdefault("server", None) or {}
            report.update(exit=process.returncode, stdout=output.read_text(), stderr=log.read_text())
            result["server"] = report
    return finish(result)


def finish(result):
    (OUT / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
