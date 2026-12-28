#!/usr/bin/env python3
"""Control isolated FreeBSD kernel-test VMs through ssh kvmhost."""
from __future__ import annotations

import argparse
import base64
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
HELPERS = Path(__file__).with_suffix("")
sys.path.insert(0, str(HELPERS))
from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS, STOP_BUDGET_SECONDS, TIMEOUTS
from vm_key import resolve_ssh_key
from setup_transport import run_setup_transport


def setup_step(command, slot, hop, **options):
    attempts = []
    try:
        return run_setup_transport(command, attempts=attempts, **options)
    finally:
        last = attempts[-1] if attempts else {}
        print(json.dumps({"kind": "setup_transport", "command": "setup-transport",
                          "slot": slot, "hop": hop, "transport_command": command,
                          "transport_exit_status": last.get("exit_status"),
                          "transport_timed_out": last.get("timed_out", False),
                          "transport_attempts": attempts}), flush=True)

def forward_ports(value: str) -> list[int]:
    fields = value.split(":")
    if len(fields) != 2 or not all(field.isdecimal() for field in fields):
        raise argparse.ArgumentTypeError("forward must be HOST_PORT:GUEST_PORT (numeric ports only)")
    ports = [int(field) for field in fields]
    if not all(1 <= port <= 65535 for port in ports):
        raise argparse.ArgumentTypeError("forward ports must be between 1 and 65535")
    if ports[0] in (2310, 2320, 2330, 2340, 2350, 2360):
        raise argparse.ArgumentTypeError("forward host port is reserved for a slot's management SSH")
    return ports



def mem_mib(value: str) -> int:
    try:
        number = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError("--mem-mib must be an integer")
    if not 1024 <= number <= 16384 or number % 256:
        raise argparse.ArgumentTypeError("--mem-mib must be a multiple of 256 between 1024 and 16384")
    return number


def cpu_model(value: str) -> str:
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.=,+-]*", value):
        raise argparse.ArgumentTypeError("CPU model must be a nonempty model[,property=value] token")
    return value


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    for action in ("up", "room", "down", "reset", "sync", "run", "kmod-build", "savecore", "stage-inputs", "fragment-memory"):
        cmd = sub.add_parser(action)
        cmd.add_argument("--slot", type=int, choices=range(1, 7), required=True)
        cmd.add_argument("--host", default="kvmhost")
        if action == "up":
            cmd.add_argument("--tier", choices=("14", "11", "11.0", "14d", "11d", "14m"), required=True)
            cmd.add_argument("--cpu-model", type=cpu_model, default="host",
                             help="QEMU CPU model and optional properties (default: host)")
            cmd.add_argument("--smp", type=int, choices=range(1, 13), default=2, metavar="N",
                             help="FreeBSD VM vCPUs, 1..12 (default: 2)")
            cmd.add_argument("--mem-mib", type=mem_mib, default=4096,
                             help="guest RAM in MiB, a multiple of 256 in 1024..16384 (default 4096); above the default kvmhost's free RAM is checked first and the run is refused if it does not fit")
            cmd.add_argument("--base-image", help="absolute path on kvmhost of a prepared FreeBSD qcow2 to overlay instead of the tier's own")
            cmd.add_argument("--data-disk", action="append", default=[], help="absolute path on kvmhost of a raw disk attached read-only, from the VM's third disk on; repeatable")
            cmd.add_argument("--scratch-disk", action="append", default=[], help="absolute path on kvmhost of a raw disk for the VM to write, kept by nobody (a flush does nothing); after the others, repeatable")
            cmd.add_argument("--usb-stick", help="absolute path on kvmhost of a raw file plugged in as a USB stick")
            cmd.add_argument("--forward", dest="forwards", action="append",
                             type=forward_ports, default=[], metavar="HOST_PORT:GUEST_PORT",
                             help="extra TCP forward bound only to 127.0.0.1 on kvmhost; repeatable")
        if action == "room":
            cmd.add_argument("--mem-mib", type=mem_mib, default=4096, help="says whether `up` with this much would fit now: exit 1 with the reason if not")
            cmd.add_argument("--beside-mib", type=int, default=0, help="what else will be taken before that `up`")
            cmd.add_argument("--free-mib", type=int, default=0, help="how much must be available in all")
        if action in ("up", "run", "kmod-build", "savecore", "stage-inputs", "fragment-memory"):
            cmd.add_argument("--timeout", type=int, default=300)
        if action == "sync":
            cmd.add_argument("paths", nargs="+")
        if action == "run":
            cmd.add_argument("--setup-transport", action="store_true",
                             help="retry only SSH connect/banner timeouts for an infrastructure setup command")
            cmd.add_argument("command", nargs=argparse.REMAINDER)
        if action == "kmod-build":
            cmd.add_argument("directory")
        if action == "fragment-memory":
            cmd.add_argument("phase", choices=("prepare", "status", "release"))
            cmd.add_argument("--mib", type=int, default=3584)
            cmd.add_argument("--free-every", type=int, default=4)
            cmd.add_argument("--coverage", type=int, choices=(0, 1), default=1)
            cmd.add_argument("--output", type=Path)
    args = parser.parse_args()
    if getattr(args, "timeout", 1) < 1:
        parser.error("--timeout must be positive")
    if args.action == "fragment-memory":
        command = [sys.executable, str(HELPERS / "fragment-memory.py"), args.phase,
                   "--slot", str(args.slot), "--host", args.host, "--timeout", str(args.timeout),
                   "--mib", str(args.mib), "--free-every", str(args.free_every),
                   "--coverage", str(args.coverage)]
        if args.output is not None:
            command += ["--output", str(args.output)]
        return subprocess.call(command)
    if args.action == "up":
        args.forwards.sort()
        if len({ports[0] for ports in args.forwards}) != len(args.forwards):
            parser.error("forward host ports must be unique")
    request = vars(args).copy()
    if args.action == "run":
        command = args.command[1:] if args.command[:1] == ["--"] else args.command
        if not command:
            parser.error("run requires a command after --")
        request["command"] = command[0] if len(command) == 1 else shlex.join(command)
    if args.action == "kmod-build":
        path = Path(args.directory)
        if path.is_absolute() or ".." in path.parts:
            parser.error("directory must be repository-relative")
        request["directory"] = str(path)
    if args.action == "sync":
        paths = []
        for entry in args.paths:
            path = (ROOT / entry).resolve()
            try:
                relative = path.relative_to(ROOT)
            except ValueError:
                parser.error("sync paths must be inside the repository")
            if not path.exists():
                parser.error(f"missing sync path: {entry}")
            paths.append(str(relative))
        try:
            key = resolve_ssh_key(ROOT)
        except (OSError, ValueError) as error:
            parser.error(str(error))
        # The guest-side rsync uses a loopback-only forward on kvmhost.
        transport = shlex.join([
            "ssh", "-i", str(key), "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes",
            "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", f"ProxyCommand=ssh {shlex.quote(args.host)} -W %h:%p",
            "-p", str(2300 + args.slot * 10),
        ])
        command = ["rsync", "-aR", "--exclude=.git", "-e", transport, "--"]
        command += ["./" + p for p in paths]
        command += ["root@127.0.0.1:/home/builder/lkl-kernel/"]
        result = setup_step(command, args.slot, "workstation-to-guest-rsync",
                            cwd=ROOT, capture_output=True, text=True, check=False)
        if result.returncode:
            print(json.dumps({"command": command, "exit_status": result.returncode,
                              "timed_out": False, "stdout": result.stdout, "stderr": result.stderr}))
            return result.returncode
        request = {"action": "run", "slot": args.slot, "timeout": 60,
                   "setup_transport": True,
                   "command": "chown -R builder:builder /home/builder/lkl-kernel && sync"}
    request["timeouts"] = TIMEOUTS
    request["recovery_budget_seconds"] = RUN_RECOVERY_BUDGET_SECONDS
    source = (HELPERS / ("inputs.py" if args.action == "stage-inputs" else "remote.py")).read_text()
    source = source.replace("# INJECT_SETUP_TRANSPORT",
                            (HELPERS / "setup_transport.py").read_text(), 1)
    if args.action != "stage-inputs":
        source = source.replace("# INJECT_SHARED_DEBUG_FINDINGS",
                                (HELPERS / "debug_findings.py").read_text(), 1)
    remote = "python3 - " + shlex.quote(json.dumps(request))
    transport = ["ssh", "-o", "ConnectTimeout=" + str(TIMEOUTS["host_connect"]),
                 args.host, remote]
    if args.action in ("down", "reset"):
        # Capture bytes so an incomplete remote record cannot corrupt timeout JSON.
        # Successful transport completion must forward the original streams verbatim.
        try:
            result = subprocess.run(transport, input=source.encode(), capture_output=True,
                                    timeout=STOP_BUDGET_SECONDS, check=False)
        except subprocess.TimeoutExpired as error:
            output, binary = {}, {}
            for name, raw in (("stdout", error.stdout), ("stderr", error.stderr)):
                raw = raw or b""
                try:
                    output[name] = raw.decode("utf-8")
                except UnicodeDecodeError:
                    output[name] = raw.decode("utf-8", errors="replace")
                    binary[name + "_base64"] = base64.b64encode(raw).decode("ascii")
            print(json.dumps({"command": args.action, "slot": args.slot,
                              "exit_status": None, "timed_out": True,
                              "stop_budget_seconds": STOP_BUDGET_SECONDS,
                              "error": str(error), **output, "non_utf8_output": binary}))
            return 1
        sys.stdout.buffer.write(result.stdout)
        sys.stdout.buffer.flush()
        sys.stderr.buffer.write(result.stderr)
        sys.stderr.buffer.flush()
    elif args.action in ("up", "sync", "stage-inputs", "kmod-build") or getattr(args, "setup_transport", False):
        result = setup_step(transport, args.slot, "workstation-to-kvmhost",
                            input=source, capture_output=True, text=True, check=False)
        sys.stdout.write(result.stdout or "")
        sys.stderr.write(result.stderr or "")
    else:
        result = subprocess.run(transport, input=source, text=True, check=False)
    return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
