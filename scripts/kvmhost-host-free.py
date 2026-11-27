#!/usr/bin/env python3
"""Publish host free bytes atomically to each configured VM, without guest polling."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shlex
import subprocess
import time


def publish(slot):
    space = os.statvfs(slot.get("filesystem", "/root"))
    record = f"{int(time.time())} {space.f_bavail * space.f_frsize}\n"
    # Root owns /var/run; guests may read, but builder cannot replace the sample.
    command = (
        "set -eu; umask 077; tmp=$(mktemp /var/run/host-free.XXXXXX); "
        "trap 'rm -f \"$tmp\"' EXIT; cat > \"$tmp\"; "
        "chmod 644 \"$tmp\"; mv -f \"$tmp\" /var/run/host-free"
    )
    user = slot.get("user", "root")
    if user != "root":
        command = "sudo -n sh -c " + shlex.quote(command)
    ssh = ["ssh", "-i", slot["key"], "-p", str(slot["port"]),
           "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes",
           "-o", "ConnectTimeout=4", "-o", "StrictHostKeyChecking=accept-new",
           "-o", f"UserKnownHostsFile={slot['known_hosts']}",
           f"{user}@127.0.0.1", command]
    try:
        result = subprocess.run(ssh, input=record, text=True,
                                capture_output=True, timeout=12, check=False)
        if result.returncode:
            print(f"{slot['name']}: publish failed ({result.returncode}): "
                  f"{result.stderr.strip()}", flush=True)
            return False
    except (OSError, subprocess.TimeoutExpired) as error:
        print(f"{slot['name']}: publish failed: {error}", flush=True)
        return False
    print(f"{slot['name']}: {record.strip()}", flush=True)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path,
                        default=Path("/etc/lkl-host-free.json"))
    args = parser.parse_args()
    slots = json.loads(args.config.read_text())
    with ThreadPoolExecutor(max_workers=8) as pool:
        results = list(pool.map(publish, slots))
    return 0 if all(results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
