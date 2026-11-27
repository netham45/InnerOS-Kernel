#!/usr/bin/env python3
"""Stage verified shared inputs; executed over stdin on the Linux KVM host."""
from __future__ import annotations

import datetime
import fcntl
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys

# INJECT_SETUP_TRANSPORT

BASE = Path("/root/klkl")
IMAGES = BASE / "images"
MANIFEST = IMAGES / "inputs.json"
ROOT_SHA256 = "4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6"
NAMES = ("rootfs.base.ext4", "scratch.base.ext4", "hello-linux",
         "ext_user_mm-linux", "systemd_service_proof-linux", "cidata.img")
GUEST_DIRECTORY = "/home/builder/lkl-inputs"


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def main(request):
    slot = int(request["slot"])
    if slot not in range(1, 7):
        raise ValueError("invalid slot")
    timeout = int(request.get("timeout", 600))
    if timeout < 1:
        raise ValueError("timeout must be positive")
    directory = BASE / f"slot{slot}"
    record = {"command": "stage-inputs", "slot": slot, "exit_status": None,
              "timed_out": False, "manifest": str(MANIFEST), "steps": [],
              "guest_directory": GUEST_DIRECTORY, "inputs": {}}

    def run(command):
        step = {"command": command, "exit_status": None, "transport_attempts": []}
        record["steps"].append(step)
        try:
            result = run_setup_transport(command, attempts=step["transport_attempts"],
                                         capture_output=True, text=True,
                                         timeout=timeout, check=False)
        finally:
            if step["transport_attempts"]:
                last = step["transport_attempts"][-1]
                step.update(exit_status=last["exit_status"],
                            stdout=last["stdout"], stderr=last["stderr"],
                            duration_seconds=sum(item["duration_seconds"]
                                                 for item in step["transport_attempts"]))
        if result.returncode:
            record["exit_status"] = result.returncode
            raise RuntimeError(f"command failed: {shlex.join(command)}")
        return result.stdout

    try:
        # Share the lifecycle lock with remote.py; never start or stop a VM here.
        with (directory / "lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            manifest = json.loads(MANIFEST.read_text())
            entries = manifest["inputs"]
            for name in NAMES:
                entry = entries[name]
                path = IMAGES / name
                if entry["path"] != str(path):
                    raise ValueError(f"unexpected shared path for {name}")
                actual = digest(path)
                if actual != entry["sha256"] or path.stat().st_size != entry["bytes"]:
                    raise ValueError(f"shared input verification failed: {name}")
                if name == "rootfs.base.ext4" and actual != ROOT_SHA256:
                    raise ValueError("shared root image does not match required SHA256")
                if name == "scratch.base.ext4" and path.stat().st_size != 64 * 1024 * 1024:
                    raise ValueError("scratch image must be exactly 64 MiB")
                guest_name = "scratch.ext4" if name == "scratch.base.ext4" else name
                record["inputs"][name] = {"shared_path": str(path),
                    "guest_path": GUEST_DIRECTORY + "/" + guest_name,
                    "sha256": actual, "bytes": entry["bytes"], "verified": False}
            ssh = ["ssh", "-i", str(BASE / "id_ed25519"), "-o", "BatchMode=yes",
                   "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=no",
                   "-o", "UserKnownHostsFile=/dev/null", "-o", "ConnectTimeout=3",
                   "-o", "ServerAliveInterval=3", "-o", "ServerAliveCountMax=2",
                   "-p", str(2300 + slot * 10)]
            target = "root@127.0.0.1"
            run(ssh + [target, "install -d -o root -g wheel -m 0755 " + GUEST_DIRECTORY])
            # Force a fresh per-guest scratch copy even if size/mtime match.
            for name in NAMES:
                entry = record["inputs"][name]
                run(["rsync", "-aS", "--ignore-times", "-e", shlex.join(ssh), "--",
                     entry["shared_path"], target + ":" + entry["guest_path"]])
            root_owned = [entry["guest_path"] for name, entry in record["inputs"].items()
                          if name != "scratch.base.ext4"]
            fixture_paths = [record["inputs"][name]["guest_path"] for name in NAMES[2:5]]
            root_path = record["inputs"]["rootfs.base.ext4"]["guest_path"]
            seed_path = record["inputs"]["cidata.img"]["guest_path"]
            scratch_path = record["inputs"]["scratch.base.ext4"]["guest_path"]
            command = " && ".join([
                "chown root:wheel " + shlex.join(root_owned),
                "chmod 0444 " + shlex.join([root_path, seed_path]),
                "chmod 0555 " + shlex.join(fixture_paths),
                "chown builder:builder " + shlex.quote(scratch_path),
                "chmod 0600 " + shlex.quote(scratch_path)])
            run(ssh + [target, command])
            for name in NAMES:
                entry = record["inputs"][name]
                actual = run(ssh + [target, "sha256 -q " + shlex.quote(entry["guest_path"])]).strip()
                entry["guest_sha256"] = actual
                if actual != entry["sha256"]:
                    raise ValueError(f"guest input verification failed: {name}")
                entry["verified"] = True
                entry["mode"] = "0600" if name == "scratch.base.ext4" else (
                    "0444" if name in ("rootfs.base.ext4", "cidata.img") else "0555")
                entry["owner"] = "builder:builder" if name == "scratch.base.ext4" else "root:wheel"
            record["exit_status"] = 0
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        record["error"] = str(error)
        record["timed_out"] = isinstance(error, subprocess.TimeoutExpired)
    record["timestamp"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
    if directory.is_dir():
        with (directory / "records.jsonl").open("a") as output:
            output.write(json.dumps(record) + "\n")
    print(json.dumps(record), flush=True)
    return 0 if record["exit_status"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main(json.loads(sys.argv[1])))
