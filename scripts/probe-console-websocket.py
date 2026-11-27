#!/usr/bin/env python3
"""Browser-equivalent RFC 6455 client for the LKL xterm console gate."""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import socket
import select
import struct
import sys
import time

MAGIC = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def receive_exact(connection, count):
    chunks = []
    while count:
        chunk = connection.recv(count)
        if not chunk:
            raise EOFError("WebSocket closed in a frame")
        chunks.append(chunk)
        count -= len(chunk)
    return b"".join(chunks)


def send_frame(connection, opcode, payload):
    mask = os.urandom(4)
    first = 0x80 | opcode
    length = len(payload)
    if length < 126:
        header = bytes((first, 0x80 | length))
    elif length <= 0xFFFF:
        header = bytes((first, 0x80 | 126)) + struct.pack("!H", length)
    else:
        header = bytes((first, 0x80 | 127)) + struct.pack("!Q", length)
    masked = bytes(value ^ mask[index & 3]
                   for index, value in enumerate(payload))
    connection.sendall(header + mask + masked)


def receive_frame(connection):
    first, second = receive_exact(connection, 2)
    if not first & 0x80:
        raise RuntimeError("fragmented server frame")
    if second & 0x80:
        raise RuntimeError("masked server frame")
    length = second & 0x7F
    if length == 126:
        length = struct.unpack("!H", receive_exact(connection, 2))[0]
    elif length == 127:
        length = struct.unpack("!Q", receive_exact(connection, 8))[0]
    return first & 0x0F, receive_exact(connection, length)


def send_resize(connection, cols=120, rows=40):
    payload = (
        f'{{"type":"resize","cols":{cols},"rows":{rows}}}'
    ).encode("ascii")
    send_frame(connection, 1, payload)


def http_get(host, port, target, timeout, method="GET", headers=()):
    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            connection = socket.create_connection((host, port), timeout=2)
            break
        except OSError as error:
            last_error = error
            time.sleep(0.1)
    else:
        raise RuntimeError(f"console did not listen: {last_error}")
    try:
        connection.settimeout(timeout)
        extra_headers = "".join(f"{header}\r\n" for header in headers)
        connection.sendall(
            f"{method} {target} HTTP/1.1\r\nHost: {host}:{port}\r\n"
            f"{extra_headers}Connection: close\r\nContent-Length: 0\r\n\r\n"
            .encode("ascii")
        )
        response = bytearray()
        while True:
            chunk = connection.recv(65536)
            if not chunk:
                break
            response.extend(chunk)
    finally:
        connection.close()
    header, separator, body = bytes(response).partition(b"\r\n\r\n")
    if not separator:
        raise RuntimeError("incomplete HTTP response")
    first = header.split(b"\r\n", 1)[0].split()
    if len(first) < 2:
        raise RuntimeError("malformed HTTP response")
    return int(first[1]), body


def connect(host, port, token, timeout, offset=0, boot="console-stage",
            expected_status=101, receive_buffer=None):
    deadline = time.monotonic() + timeout
    last_error = None
    connection = None
    while time.monotonic() < deadline:
        try:
            connection = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            if receive_buffer is not None:
                connection.setsockopt(
                    socket.SOL_SOCKET, socket.SO_RCVBUF, receive_buffer
                )
            connection.settimeout(2)
            connection.connect((host, port))
            break
        except OSError as error:
            last_error = error
            if connection is not None:
                connection.close()
            time.sleep(0.1)
    else:
        raise RuntimeError(f"console did not listen: {last_error}")
    connection.settimeout(timeout)
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    request = (
        f"GET /ws?token={token}&from={offset}&boot={boot} HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    ).encode("ascii")
    connection.sendall(request)
    response = bytearray()
    while not response.endswith(b"\r\n\r\n"):
        response.extend(receive_exact(connection, 1))
        if len(response) > 8192:
            raise RuntimeError("oversized HTTP upgrade response")
    header = response.decode("iso-8859-1")
    status = int(header.split(None, 2)[1])
    if status != expected_status:
        connection.close()
        raise RuntimeError(
            f"upgrade status {status}, expected {expected_status}: "
            f"{header.splitlines()[0]}"
        )
    if status != 101:
        return connection
    expected = base64.b64encode(
        hashlib.sha1((key + MAGIC).encode("ascii")).digest()
    ).decode("ascii")
    fields = {}
    for line in header.split("\r\n")[1:]:
        if ":" in line:
            name, value = line.split(":", 1)
            fields[name.lower()] = value.strip()
    if fields.get("sec-websocket-accept") != expected:
        connection.close()
        raise RuntimeError("invalid Sec-WebSocket-Accept")
    return connection


def receive_one(connection, state):
    """Read exactly one frame and fold it into `state`; returns the output bytes of a data frame, None for a ping/pong.

    Callers that also watch another socket (the slow-viewer loop) must use this and not receive_output(): receive_output() keeps
    waiting for a data frame, and a server that pings every 15 s resets its socket timeout forever."""
    opcode, payload = receive_frame(connection)
    if opcode == 9:
        send_frame(connection, 10, payload)
        state["pings"] = state.get("pings", 0) + 1
        return None
    if opcode == 10:
        return None
    if opcode == 8:
        raise EOFError("console closed")
    if opcode not in (1, 2) or len(payload) < 8:
        raise RuntimeError(f"invalid output frame opcode={opcode} bytes={len(payload)}")
    offset = struct.unpack("!Q", payload[:8])[0]
    data = payload[8:]
    expected = state.get("offset")
    if expected is not None and offset != expected:
        raise RuntimeError(
            f"console offset gap expected={expected} observed={offset}"
        )
    state["offset"] = offset + len(data)
    state.setdefault("output", bytearray()).extend(data)
    return data


def receive_output(connection, state):
    while True:
        data = receive_one(connection, state)
        if data is not None:
            return data


def receive_until(connection, state, marker, timeout):
    deadline = time.monotonic() + timeout
    while marker not in state.setdefault("output", bytearray()):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise RuntimeError(f"console marker not received: {marker!r}")
        connection.settimeout(remaining)
        receive_output(connection, state)


def watch_slow_viewer(kept, kept_state, slow, started, window, read_kept=receive_one):
    """Watch the kept viewer and the slow viewer until the slow one is closed by the server (True) or `window` seconds after `started` pass (False).

    `read_kept` must return after ONE frame (receive_one): the server pings every 15 s, and a reader that waits for a data frame swallows the ping, re-arms
    the socket timeout and stops watching `slow` (the loaded-host hang: the slow viewer's EOF arrived after the first ping and the probe sat there until the
    server's own lifetime ended)."""
    while time.monotonic() - started < window:
        readable, _, _ = select.select([kept, slow], [], [], 1)
        if kept in readable:
            read_kept(kept, kept_state)
        if slow in readable:
            try:
                payload = slow.recv(65536)
            except (ConnectionResetError, BrokenPipeError):
                return True
            if not payload:
                return True
    return False


def run_session_gates(args):
    boot = "stage0-session"
    preboot = b"guest-before-viewer\nkernel-before-viewer\n"
    first = connect(args.host, args.port, args.token, args.timeout, 0, boot)
    second = connect(args.host, args.port, args.token, args.timeout, 0, boot)
    send_resize(first, 132, 43)
    time.sleep(0.1)
    send_resize(second, 100, 30)
    first_state = {"offset": 0, "output": bytearray()}
    second_state = {"offset": 0, "output": bytearray()}
    receive_until(first, first_state, b"kernel-before-viewer\n", args.timeout)
    receive_until(second, second_state, b"kernel-before-viewer\n", args.timeout)
    if bytes(first_state["output"]) != preboot:
        raise RuntimeError(f"pre-attach replay mismatch: {first_state['output']!r}")
    if first_state["output"] != second_state["output"]:
        raise RuntimeError("simultaneous viewers received different replay bytes")

    send_frame(first, 2, b"from-first\n")
    receive_until(first, first_state, b"echo:from-first\n", args.timeout)
    receive_until(second, second_state, b"echo:from-first\n", args.timeout)
    send_frame(second, 2, b"from-second\n")
    receive_until(first, first_state, b"echo:from-second\n", args.timeout)
    receive_until(second, second_state, b"echo:from-second\n", args.timeout)
    if first_state["output"] != second_state["output"]:
        raise RuntimeError("shared viewers diverged after bidirectional input")

    reconnect_offset = first_state["offset"]
    send_frame(first, 8, b"")
    first.close()
    send_frame(second, 2, b"after-detach\n")
    receive_until(second, second_state, b"echo:after-detach\n", args.timeout)
    reconnected = connect(
        args.host, args.port, args.token, args.timeout, reconnect_offset, boot
    )
    reconnect_state = {"offset": reconnect_offset, "output": bytearray()}
    receive_until(
        reconnected, reconnect_state, b"echo:after-detach\n", args.timeout
    )
    expected_suffix = bytes(second_state["output"])[
        reconnect_offset:second_state["offset"]
    ]
    if bytes(reconnect_state["output"]) != expected_suffix:
        raise RuntimeError("offset reconnect had duplicate or missing bytes")

    third = connect(
        args.host, args.port, args.token, args.timeout,
        second_state["offset"], boot, receive_buffer=4096
    )
    fourth = connect(
        args.host, args.port, args.token, args.timeout,
        second_state["offset"], boot
    )
    refused = connect(
        args.host, args.port, args.token, args.timeout,
        second_state["offset"], boot, expected_status=503
    )
    refused.close()
    send_frame(fourth, 8, b"")
    fourth.close()
    send_frame(reconnected, 8, b"")
    reconnected.close()
    time.sleep(0.25)

    flood_started = time.monotonic()
    send_frame(second, 2, b"FLOOD\n")
    receive_until(second, second_state, b"flood-complete\n", args.timeout)
    third.setblocking(False)
    second.settimeout(args.timeout)
    slow_closed = watch_slow_viewer(second, second_state, third, flood_started, 35)
    third.close()
    if not slow_closed:
        raise RuntimeError("non-reading viewer was not dropped within 35 seconds")
    slow_elapsed = time.monotonic() - flood_started

    ping_seen = second_state.get("pings", 0) > 0
    ping_deadline = time.monotonic() + 17
    second.settimeout(17)
    while not ping_seen and time.monotonic() < ping_deadline:
        opcode, payload = receive_frame(second)
        if opcode == 9:
            send_frame(second, 10, payload)
            ping_seen = True
        elif opcode in (1, 2):
            if len(payload) < 8:
                raise RuntimeError("short output frame while waiting for ping")
            offset = struct.unpack("!Q", payload[:8])[0]
            if offset != second_state["offset"]:
                raise RuntimeError("offset changed while waiting for ping")
            second_state["offset"] = offset + len(payload) - 8
            second_state["output"].extend(payload[8:])
        elif opcode == 8:
            raise RuntimeError("primary viewer closed before ping")
    if not ping_seen:
        raise RuntimeError("server ping was not observed")

    wrong_stop_status, _ = http_get(
        args.host, args.port, "/linux/stop?token=wrong-token", args.timeout,
        method="POST", headers=("X-LKL-Launcher: 1",)
    )
    no_csrf_status, _ = http_get(
        args.host, args.port, f"/linux/stop?token={args.token}", args.timeout,
        method="POST"
    )
    desktop_start_status, _ = http_get(
        args.host, args.port, f"/desktop/start?token={args.token}", args.timeout,
        method="POST", headers=("X-LKL-Launcher: 1",)
    )
    desktop_stop_status, _ = http_get(
        args.host, args.port, f"/desktop/stop?token={args.token}", args.timeout,
        method="POST", headers=("X-LKL-Launcher: 1",)
    )
    stop_status, _ = http_get(
        args.host, args.port, f"/linux/stop?token={args.token}", args.timeout,
        method="POST", headers=("X-LKL-Launcher: 1",)
    )
    if (wrong_stop_status != 401 or no_csrf_status != 403
            or desktop_start_status != 202 or desktop_stop_status != 202
            or stop_status != 202):
        raise RuntimeError(
            "action control policy failed "
            f"wrong_token={wrong_stop_status} no_csrf={no_csrf_status} "
            f"desktop_start={desktop_start_status} "
            f"desktop_stop={desktop_stop_status} linux_stop={stop_status}"
        )

    send_frame(second, 2, b"STOP\n")
    try:
        receive_until(second, second_state, b"session-stopped\n", args.timeout)
    except EOFError:
        pass
    try:
        send_frame(second, 8, b"")
    except OSError:
        pass
    second.close()
    args.transcript.write_bytes(second_state["output"])
    record = {
        "case": "lkl_console_stage0_sessions",
        "pre_attach_bytes": len(preboot),
        "shared_bytes": reconnect_offset,
        "reconnect_bytes": len(reconnect_state["output"]),
        "fifth_viewer_status": 503,
        "slow_viewer_drop_seconds": slow_elapsed,
        "ping_seen": ping_seen,
        "stop_control": True,
        "passed": True,
    }
    print(json.dumps(record, sort_keys=True))
    return 0
def run_observer(args):
    connection = connect(args.host, args.port, args.token, args.timeout)
    state = {"offset": 0, "output": bytearray()}
    deadline = time.monotonic() + args.timeout
    closed = False
    while time.monotonic() < deadline:
        connection.settimeout(deadline - time.monotonic())
        try:
            receive_output(connection, state)
        except (EOFError, ConnectionResetError):
            closed = True
            break
    connection.close()
    output = bytes(state["output"])
    args.transcript.write_bytes(output)
    missing = [
        marker for marker in args.expect if marker.encode("utf-8") not in output
    ]
    record = {
        "case": "lkl_console_observer",
        "closed": closed,
        "received_bytes": len(output),
        "output_sha256": hashlib.sha256(output).hexdigest(),
        "required_markers": args.expect,
        "missing_markers": missing,
        "passed": closed and not missing,
    }
    print(json.dumps(record, sort_keys=True))
    return 0 if record["passed"] else 1




def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--token", required=True)
    parser.add_argument("--timeout", type=float, default=120)
    parser.add_argument("--session-gates", action="store_true")
    parser.add_argument("--observe", action="store_true")
    parser.add_argument("--expect", action="append", default=[])
    parser.add_argument("--transcript", type=Path, required=True)
    args = parser.parse_args()

    unauthorized_status, unauthorized_body = http_get(
        args.host, args.port, "/xterm.js?token=wrong-token", args.timeout
    )
    html_status, html = http_get(
        args.host, args.port, f"/?token={args.token}", args.timeout
    )
    javascript_status, javascript = http_get(
        args.host, args.port, f"/xterm.js?token={args.token}", args.timeout
    )
    stylesheet_status, stylesheet = http_get(
        args.host, args.port, f"/xterm.css?token={args.token}", args.timeout
    )
    fit_status, fit_javascript = http_get(
        args.host, args.port, f"/addon-fit.js?token={args.token}", args.timeout
    )
    if unauthorized_status != 401:
        raise RuntimeError(f"unauthorized HTTP status {unauthorized_status}")
    if b"Terminal" in unauthorized_body or len(unauthorized_body) > 64:
        raise RuntimeError("unauthorized response exposed asset bytes")
    if (
        html_status != 200
        or b"new Terminal(" not in html
        or b"new FitAddon.FitAddon()" not in html
        or b"convertEol:true" not in html
        or b"orientationchange" not in html
        or b'id="desktop-start"' not in html
        or b'id="desktop-stop"' not in html
        or b'id="stop-linux"' not in html
        or b"X-LKL-Launcher" not in html
    ):
        raise RuntimeError("authenticated fitted terminal HTML was not served")
    if javascript_status != 200 or len(javascript) < 200000:
        raise RuntimeError("vendored xterm.js was not served")
    if fit_status != 200 or len(fit_javascript) < 1000:
        raise RuntimeError("vendored xterm fit addon was not served")
    if stylesheet_status != 200 or len(stylesheet) < 4000:
        raise RuntimeError("vendored xterm.css was not served")
    if args.observe:
        if not args.expect:
            parser.error("--observe requires at least one --expect marker")
        return run_observer(args)
    if args.session_gates:
        return run_session_gates(args)

    commands = (
        "printf 'P5_BEGIN\\n'\n"
        "size=$(stty size); s=$?; "
        "printf 'P5_TTY_SIZE=%s STATUS=%s\\n' \"$size\" \"$s\"\n"
        "ls / >/tmp/p5-ls; s=$?; grep -qx console-only.txt /tmp/p5-ls; "
        "g=$?; printf 'P5_LS_STATUS=%s GREP_STATUS=%s\\n' \"$s\" \"$g\"\n"
        "cat /console-only.txt; s=$?; printf 'P5_CAT_STATUS=%s\\n' \"$s\"\n"
        "/bin/sh -c \"printf 'P5_FORK_EXEC_OK\\\\n'; exit 7\"; s=$?; "
        "printf 'P5_FORK_EXEC_STATUS=%s\\n' \"$s\"\n"
        "exit 0\n"
    ).encode("utf-8")
    connection = connect(args.host, args.port, args.token, args.timeout)
    send_resize(connection)
    send_frame(connection, 2, commands)
    state = {"offset": 0, "output": bytearray()}
    deadline = time.monotonic() + args.timeout
    while time.monotonic() < deadline:
        try:
            receive_output(connection, state)
        except (EOFError, ConnectionResetError):
            break
    else:
        raise RuntimeError("console did not close")
    connection.close()
    output = state["output"]
    args.transcript.write_bytes(output)
    text = output.decode("utf-8", "replace").replace("\r", "")
    lines = text.splitlines()
    normalized_lines = {
        line[2:] if line.startswith("# ") else line for line in lines
    }
    required = {
        "P5_BEGIN",
        "P5_TTY_SIZE=40 120 STATUS=0",
        "P5_LS_STATUS=0 GREP_STATUS=0",
        "LKL_CONSOLE_ONLY_FILE",
        "P5_CAT_STATUS=0",
        "P5_FORK_EXEC_OK",
        "P5_FORK_EXEC_STATUS=7",
    }
    missing = sorted(required.difference(normalized_lines))
    record = {
        "case": "lkl_console_websocket",
        "http_statuses": {
            "unauthorized": unauthorized_status,
            "html": html_status,
            "javascript": javascript_status,
            "fit_addon": fit_status,
            "stylesheet": stylesheet_status,
        },
        "received_bytes": len(output),
        "required_lines": sorted(required),
        "missing_lines": missing,
        "passed": not missing,
    }
    print(json.dumps(record, sort_keys=True))
    return 0 if not missing else 1


if __name__ == "__main__":
    sys.exit(main())
