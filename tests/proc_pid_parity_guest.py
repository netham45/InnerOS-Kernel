#!/usr/bin/env python3
"""Run fixtures/proc_pid_parity.c in an already-booted interactive LKL guest (scripts/core-interactive.py up).

Builds the static fixture here, uploads it over ssh (via the kvmhost jump host, slot N -> port 2300+N*10+2),
runs it once as the ordinary user and once as root, and writes the transcript. Exit 0 only if both runs
report fail=0 with the full check inventory. Guest-only; never touches the PS5.
Usage: KVM_KMOD_KEY=<key> python3 tests/proc_pid_parity_guest.py --slot N --out DIR
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from proc_pid_parity_native import REQUIRED, SOURCE  # noqa: E402


def ssh(slot, key, remote, stdin=None, timeout=180):
    cmd = ["ssh", "-J", "kvmhost", "-p", str(2300 + slot * 10 + 2), "-i", key, "-o", "IdentitiesOnly=yes",
           "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
           "-o", "ConnectTimeout=30", "-o", "LogLevel=ERROR", "ubuntu@127.0.0.1", remote]
    return subprocess.run(cmd, input=stdin, capture_output=True, timeout=timeout)


def verdict(text):
    results = dict(re.findall(r"^GUESTCHK (\S+) (PASS|FAIL)", text, re.M))
    done = re.search(r"GUESTCHK_DONE total=(\d+) fail=(\d+)", text)
    missing = [n for n in REQUIRED if n not in results]
    failed = sorted(n for n, s in results.items() if s != "PASS")
    ok = bool(done) and int(done.group(2)) == 0 and not missing and not failed
    return ok, failed, missing, done.group(0) if done else "no GUESTCHK_DONE"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--slot", type=int, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    key = os.environ["KVM_KMOD_KEY"]
    args.out.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "proc_pid_parity"
        subprocess.run(["cc", "-O1", "-static", "-Wall", "-Wextra", "-Werror", "-pthread", str(SOURCE), "-o", str(binary)],
                       check=True)
        guest = "/tmp/proc_pid_parity.%d" % os.getpid()
        up = ssh(args.slot, key, "cat > %s && chmod 755 %s" % (guest, guest), stdin=binary.read_bytes())
        if up.returncode:
            print("upload failed: %s" % up.stderr.decode(), file=sys.stderr)
            return 2
    status = 0
    for who, prefix in (("user", ""), ("root", "sudo -n ")):
        done = ssh(args.slot, key, "PROC_PARITY_MARK=1 %s env PROC_PARITY_MARK=1 %s; echo exit=$?" % (prefix, guest))
        text = done.stdout.decode(errors="replace") + done.stderr.decode(errors="replace")
        (args.out / ("%s.txt" % who)).write_text(text)
        ok, failed, missing, line = verdict(text)
        print("%s: %s failed=%s missing=%s" % (who, line, failed, missing))
        status |= 0 if ok else 1
    ssh(args.slot, key, "rm -f %s" % guest)
    return status


if __name__ == "__main__":
    sys.exit(main())
